// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the game UI area: the system dialogs a title opens (profile card, text entry). Adapted to C++ from
// ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/xgameui.rs: the object table and
// the semantics of each method).
//
// Without a host nothing is shown, nothing is typed, and no choice is made for anyone: ReVIctory opens a host
// dialog for text entry and answers with what the user typed; this area does not. What a title asks that a
// person would answer is answered with the call's own cancelled result, and every such call is recorded once
// as a gap saying that no UI is shown. The message and error dialogs are different: a host that can draw them
// (pz/abi/game_ui_host.hpp; the in-game overlay) is registered with ConsoleServices::set_game_ui_host, and then
// the dialog is shown and the title's async call completes with the button a person really chose. Without a
// host (or when it cannot take the dialog) those slots fail with E_NOTIMPL and are recorded gaps; no button is
// ever invented.
//
// Implemented (one object, asked under the provider id and the interface id a title of 2026 asks; the slots
// take the public API's arguments, an async block first):
// A dialog the host took and then cannot draw (the overlay found no present that could carry it) is withdrawn
// by the host, which calls the failure callback: the title's call completes with E_FAIL, never with a button,
// the gap "game ui dialog: the host could not draw it" is recorded, and the host releases the input.
//
//   0x18 / 0x20 message dialog (XGameUiShowMessageDialogAsync: title, content, up to three button texts, the
//        default and the cancel button; XGameUiShowMessageDialogResult: the button, First = 0 .. Third = 2):
//        needs a host. The call stays in flight until the person chose; cancelling the async call withdraws
//        the dialog. A button text that is null or empty is not shown; the default and cancel buttons must be
//        shown buttons (E_INVALIDARG otherwise).
//   0x70 / 0x78 error dialog (XGameUiShowErrorDialogAsync: an HRESULT and a context string;
//        XGameUiShowErrorDialogResult): needs a host. It is this runtime's own presentation of the code (one
//        "OK" button, no localized system text), and completes S_OK when a person dismissed it.
//   0x88 / 0x90 / 0x98 text entry (XGameUiShowTextEntryAsync, ResultSize, Result): the call begins and
//        completes at once as cancelled, E_ABORT, the result ReVIctory gives a dismissed dialog and the one a
//        title treats as "the user cancelled"; the size and result calls report that same E_ABORT and write
//        nothing. Recorded as a gap: no text entry (virtual keyboard) is shown.
//   0x38 / 0x40 profile card (XGameUiShowPlayerProfileCardAsync, Result): the card has nothing a person
//        decides, ReVIctory closes it at once; so does this area (completes S_OK). Recorded as a gap: no
//        profile card is shown.
// Not implemented, each a recorded gap ("game ui method at table offset 0x.. not implemented", E_NOTIMPL;
// ReVIctory has none of them either): sending a game invite (0x28 / 0x30), achievements (0x48 / 0x50), the
// player picker (0x58 / 0x60 / 0x68) and the notification position hint (0x80). A player picker ends with a
// choice of a person, for which this runtime has no cancelled result it can name with evidence, so it states
// "not implemented" instead of picking one.

#include "console_service_internal.hpp"

#include "pz/abi/game_ui_host.hpp"

#include <cstdio>
#include <map>

namespace pz::abi::console_services::detail {

namespace {

// Tell the calls on one async block apart by address. Not const: identical constant data may be folded
// into one object by the linker, and the two must stay distinct.
char g_profile_identity = 0;
char g_text_identity = 0;
char g_message_identity = 0;
char g_error_identity = 0;

// The dialogs in flight: the registered host, and one record per dialog by its token. A leaf lock; nothing
// is called into the host or the task queue while it is held.
struct DialogRecord {
    void* block{nullptr};
    std::uint32_t button{0};            // the title's button position (First = 0 ...) once chosen
    std::array<std::uint32_t, 3> position{};  // shown button -> the title's position
    bool is_error{false};
};
std::mutex g_mu;
GameUiHost* g_host = nullptr;
std::map<std::uint64_t, DialogRecord> g_dialogs;
std::uint64_t g_next_token = 1;

constexpr std::size_t kMaxTitleBytes = 256;
constexpr std::size_t kMaxTextBytes = 2048;
constexpr std::size_t kMaxButtonBytes = 64;

std::string bounded(const char* text, std::size_t limit) {
    if (text == nullptr) {
        return {};
    }
    std::size_t n = 0;
    while (n < limit && text[n] != '\0') {
        ++n;
    }
    return std::string{text, n};
}

GameUiHost* host_now() noexcept {
    std::lock_guard lk{g_mu};
    return g_host;
}

// The dialog's answer, from the host's thread: ends the title's async call.
void dialog_chosen(std::uint64_t token, std::uint32_t shown_button) noexcept {
    void* block = nullptr;
    std::uint32_t result_size = 0;
    {
        std::lock_guard lk{g_mu};
        const auto it = g_dialogs.find(token);
        if (it == g_dialogs.end()) {
            return;  // withdrawn, or the guest process is gone
        }
        DialogRecord& r = it->second;
        r.button = shown_button < r.position.size() ? r.position[shown_button] : 0u;
        block = r.block;
        result_size = r.is_error ? 0u : static_cast<std::uint32_t>(sizeof(std::uint32_t));
    }
    (void)async_complete_pending(block, token, S_OK, result_size);
}

// The host took the dialog and then could not draw it: no one chose anything, so the call ends with a failure
// (never with a button), and the gap is recorded (once: the text is the same for every dialog).
void dialog_failed(std::uint64_t token) noexcept {
    void* block = nullptr;
    {
        std::lock_guard lk{g_mu};
        const auto it = g_dialogs.find(token);
        if (it == g_dialogs.end()) {
            return;  // withdrawn, or the guest process is gone
        }
        block = it->second.block;
    }
    gap("game ui dialog: the host could not draw it, the call failed (E_FAIL)");
    (void)async_complete_pending(block, token, kEFail, 0u);
}

void dialog_cancel(std::uint64_t token) noexcept {
    if (GameUiHost* const host = host_now(); host != nullptr) {
        host->withdraw_dialog(token);
    }
}

void dialog_result(std::uint64_t token, void* buffer) noexcept {
    std::lock_guard lk{g_mu};
    const auto it = g_dialogs.find(token);
    if (it != g_dialogs.end() && buffer != nullptr && !it->second.is_error) {
        *static_cast<std::uint32_t*>(buffer) = it->second.button;
    }
}

void dialog_cleanup(std::uint64_t token) noexcept {
    std::lock_guard lk{g_mu};
    g_dialogs.erase(token);
}

constexpr PendingHooks kDialogHooks{&dialog_cancel, &dialog_result, &dialog_cleanup};

// Begins the async call on `block` and hands the dialog to the host. The host's refusal fails the call.
HRESULT begin_dialog(void* block, const void* identity, GameUiHost* host, GameUiMessageDialog dialog,
                     const std::array<std::uint32_t, 3>& position, bool is_error) noexcept {
    std::uint64_t token = 0;
    try {
        std::lock_guard lk{g_mu};
        token = g_next_token++;
        DialogRecord r;
        r.block = block;
        r.position = position;
        r.is_error = is_error;
        g_dialogs.emplace(token, r);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    HRESULT hr = async_pending(block, identity, token, &kDialogHooks);
    if (hr < 0) {
        std::lock_guard lk{g_mu};
        g_dialogs.erase(token);
        return hr;
    }
    bool shown = false;
    try {
        shown = host->show_message_dialog(
            token, std::move(dialog), [token](std::uint32_t button) { dialog_chosen(token, button); },
            [token] { dialog_failed(token); });
    } catch (...) {
    }
    if (!shown) {
        // Nothing was shown, so the call ends with the failure; nothing was answered for anyone.
        gap("game ui dialog: the host could not show it, the call failed (E_FAIL)");
        (void)async_complete_pending(block, token, kEFail, 0u);
    }
    return S_OK;
}

HRESULT WINAPI ui_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = game_ui_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// 0x38 XGameUiShowPlayerProfileCardAsync(block, user, xuid): nothing to show, the card is closed at once.
HRESULT WINAPI ui_profile_card_async(void* /*self*/, void* block, const void* /*user*/, std::uint64_t /*xuid*/) noexcept {
    gap("game ui profile card: no UI is shown, the card was not displayed");
    return async_finished(block, &g_profile_identity, S_OK, nullptr, 0u);
}

// 0x40 XGameUiShowPlayerProfileCardResult(block)
HRESULT WINAPI ui_profile_card_result(void* /*self*/, void* block) noexcept {
    return async_get_result(block, &g_profile_identity, 0u, nullptr, nullptr);
}

// 0x88 XGameUiShowTextEntryAsync(block, title, description, default text, input scope, max length): no one
// can type, so the entry is cancelled.
HRESULT WINAPI ui_text_entry_async(void* /*self*/, void* block, const char* /*title*/, const char* /*description*/,
                                   const char* /*default_text*/, std::uint32_t /*scope*/, std::uint32_t /*max_length*/) noexcept {
    gap("game ui text entry: no UI is shown and no text can be typed, completed as cancelled (E_ABORT)");
    return async_finished(block, &g_text_identity, kEAbort, nullptr, 0u);
}

// 0x90 XGameUiShowTextEntryResultSize(block, out bytes): the failure of the call; `out` is left alone.
HRESULT WINAPI ui_text_entry_size(void* /*self*/, void* block, std::uint32_t* out) noexcept {
    std::size_t size = 0;
    const HRESULT hr = async_get_result_size(block, &size);
    if (hr < 0) {
        return hr;
    }
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = static_cast<std::uint32_t>(size);
    return S_OK;
}

// 0x98 XGameUiShowTextEntryResult(block, size, buffer, out used)
HRESULT WINAPI ui_text_entry_result(void* /*self*/, void* block, std::uint32_t size, char* buffer, std::uint32_t* used) noexcept {
    std::size_t written = 0;
    const HRESULT hr = async_get_result(block, &g_text_identity, size, buffer, &written);
    if (hr < 0 || used == nullptr) {
        return hr;
    }
    *used = static_cast<std::uint32_t>(written);
    return S_OK;
}


// 0x18 XGameUiShowMessageDialogAsync(block, title, content, first, second, third, default button, cancel
// button). Without a host this is the missing slot: E_NOTIMPL, recorded.
HRESULT WINAPI ui_message_dialog_async(void* /*self*/, void* block, const char* title, const char* content,
                                       const char* first, const char* second, const char* third,
                                       std::uint32_t default_button, std::uint32_t cancel_button) noexcept {
    GameUiHost* const host = host_now();
    if (host == nullptr) {
        note_missing(kAreaGameUi, 0x18u / 8u);
        return kENotImpl;
    }
    if (block == nullptr) {
        return kEInvalidArg;
    }
    try {
        GameUiMessageDialog d;
        d.title = bounded(title, kMaxTitleBytes);
        d.text = bounded(content, kMaxTextBytes);
        std::array<std::uint32_t, 3> position{};
        std::array<std::int32_t, 3> shown_of{-1, -1, -1};  // the title's position -> the shown button
        const char* const texts[3] = {first, second, third};
        for (std::uint32_t i = 0; i < 3; ++i) {
            std::string label = bounded(texts[i], kMaxButtonBytes);
            if (!label.empty()) {
                shown_of[i] = static_cast<std::int32_t>(d.buttons.size());
                position[d.buttons.size()] = i;
                d.buttons.push_back(std::move(label));
            }
        }
        if (d.buttons.empty() || default_button > 2u || cancel_button > 2u || shown_of[default_button] < 0 ||
            shown_of[cancel_button] < 0) {
            return kEInvalidArg;
        }
        d.default_button = static_cast<std::uint32_t>(shown_of[default_button]);
        d.cancel_button = static_cast<std::uint32_t>(shown_of[cancel_button]);
        return begin_dialog(block, &g_message_identity, host, std::move(d), position, false);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x20 XGameUiShowMessageDialogResult(block, out button)
HRESULT WINAPI ui_message_dialog_result(void* /*self*/, void* block, std::uint32_t* out) noexcept {
    if (host_now() == nullptr) {
        note_missing(kAreaGameUi, 0x20u / 8u);
        return kENotImpl;
    }
    if (out == nullptr) {
        return kEInvalidArg;
    }
    return async_get_result(block, &g_message_identity, sizeof(*out), out, nullptr);
}

// 0x70 XGameUiShowErrorDialogAsync(block, error code, context)
HRESULT WINAPI ui_error_dialog_async(void* /*self*/, void* block, std::int32_t error_code, const char* context) noexcept {
    GameUiHost* const host = host_now();
    if (host == nullptr) {
        note_missing(kAreaGameUi, 0x70u / 8u);
        return kENotImpl;
    }
    if (block == nullptr) {
        return kEInvalidArg;
    }
    try {
        char code[40]{};
        (void)std::snprintf(code, sizeof(code), "Error code: 0x%08X", static_cast<unsigned>(error_code));
        GameUiMessageDialog d;
        d.title = "Error";
        d.text = bounded(context, kMaxTextBytes);
        if (!d.text.empty()) {
            d.text += "\n\n";
        }
        d.text += code;
        d.buttons = {"OK"};
        return begin_dialog(block, &g_error_identity, host, std::move(d), {}, true);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x78 XGameUiShowErrorDialogResult(block)
HRESULT WINAPI ui_error_dialog_result(void* /*self*/, void* block) noexcept {
    if (host_now() == nullptr) {
        note_missing(kAreaGameUi, 0x78u / 8u);
        return kENotImpl;
    }
    return async_get_result(block, &g_error_identity, 0u, nullptr, nullptr);
}

}  // namespace

const void* const* game_ui_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaGameUi>();
        t[0] = slot(&ui_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&ui_message_dialog_async);   // 0x18
        t[4] = slot(&ui_message_dialog_result);  // 0x20
        t[7] = slot(&ui_profile_card_async);   // 0x38
        t[8] = slot(&ui_profile_card_result);  // 0x40
        t[14] = slot(&ui_error_dialog_async);   // 0x70
        t[15] = slot(&ui_error_dialog_result);  // 0x78
        t[17] = slot(&ui_text_entry_async);    // 0x88
        t[18] = slot(&ui_text_entry_size);     // 0x90
        t[19] = slot(&ui_text_entry_result);   // 0x98
        return t;
    }();
    return table.data();
}

void game_ui_set_host(GameUiHost* host) noexcept {
    std::lock_guard lk{g_mu};
    g_host = host;
}

// Guest process end: every dialog still open is withdrawn at the host (unanswered) and forgotten.
void game_ui_shutdown() noexcept {
    std::vector<std::uint64_t> open;
    GameUiHost* host = nullptr;
    try {
        std::lock_guard lk{g_mu};
        host = g_host;
        for (const auto& [token, record] : g_dialogs) {
            open.push_back(token);
        }
        g_dialogs.clear();
    } catch (...) {
    }
    if (host != nullptr) {
        for (const std::uint64_t token : open) {
            host->withdraw_dialog(token);
        }
    }
}

}  // namespace pz::abi::console_services::detail
