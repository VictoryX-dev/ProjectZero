// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The host side of the console game UI area (src/abi/console/console_service_gameui.cpp): the system
// dialogs a console title opens (XGameUiShowMessageDialogAsync, XGameUiShowErrorDialogAsync). The
// service has no screen of its own; a GameUiHost, when the embedder supplies one, shows a dialog to the
// person at the machine and reports the button that person really chose. Same style as
// presentation_control.hpp: a small interface the embedder implements and registers
// (ConsoleServices::set_game_ui_host); the in-game overlay is the implementation of this repository.
//
// Without a host nothing is shown and nothing is answered for anyone: the service keeps those calls as
// recorded E_NOTIMPL gaps.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pz::abi {

// A message dialog: up to three buttons, the one selected when it appears, the one an "abort" (B on a
// controller, Escape on a keyboard) stands for. Indices are positions in `buttons`.
struct GameUiMessageDialog {
    std::string title{};
    std::string text{};
    std::vector<std::string> buttons{};  // 1..3 labels, none empty
    std::uint32_t default_button{0};
    std::uint32_t cancel_button{0};
};

class GameUiHost {
public:
    virtual ~GameUiHost() = default;

    // Called on the button that was chosen (an index into `buttons`), from the host's own thread and
    // never while the host holds a lock the service could need. Called at most once per dialog, and
    // not at all for a dialog that was withdrawn or never shown.
    using Chosen = std::function<void(std::uint32_t button)>;
    // Called once, instead of Chosen, for a dialog the host took (show_message_dialog returned true) and
    // then found it cannot draw (the surface it presents on will not take it): the dialog is gone, its
    // Chosen is never called, nobody pressed anything. From the host's own thread, with no lock held that
    // the service could need. Not called for a dialog that was withdrawn, answered or never shown. May be
    // empty (a caller that does not care); the host then just drops the dialog.
    using Failed = std::function<void()>;

    // Shows `dialog` modally, queued behind the dialogs already waiting. `id` names the dialog for
    // withdraw_dialog(). False, and neither callback is ever called, when the dialog cannot be shown (the
    // queue is full, the dialog is malformed, the host has ended). Exactly one of `chosen`, `failed` is
    // called for a dialog that was taken and not withdrawn. Thread-safe.
    [[nodiscard]] virtual bool show_message_dialog(std::uint64_t id, GameUiMessageDialog dialog, Chosen chosen,
                                                   Failed failed) noexcept = 0;

    // Removes the dialog `id`, shown or waiting, without an answer. Unknown ids are ignored.
    virtual void withdraw_dialog(std::uint64_t id) noexcept = 0;
};

// Registers the host the console runtime's game UI area shows its dialogs with (process-wide, as the console
// services are; null removes it). Defined by the console runtime library; see ConsoleServices::set_game_ui_host
// for the lifetime rules.
void set_console_game_ui_host(GameUiHost* host) noexcept;

}  // namespace pz::abi
