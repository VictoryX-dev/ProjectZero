// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the display area: HDR mode and the screen timeout deferral. Adapted to C++ from ReVIctory
// (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/display.rs: the object tables and the
// semantics of each method). Two objects are served: HDR mode and the shell (URIs, deferrals).
//
// HDR (0x20 XDisplayTryEnableHdrMode(preference, info)): answers Disabled (2, as ReVIctory returns it for
// XDisplayHdrModeResult::Disabled; Unknown 0, Enabled 1) whatever the preference. This is true: the console
// swap chain this runtime presents is 8-bit SDR (console_frame.cpp), so the title is told to render SDR.
// The info record is left untouched (it is defined only for Enabled). Slot 0x18 is a recorded gap.
//
// Screen timeout deferral (shell 0x20 XDisplayAcquireTimeoutDeferral(out handle), 0x28
// XDisplayCloseTimeoutDeferralHandle(handle)): REALLY asks Windows to keep the display on. Each acquired
// deferral is one Windows power request (PowerCreateRequest + PowerSetRequest(PowerRequestDisplayRequired),
// Microsoft Win32 power-request documentation); the handle the title gets is an opaque number of this area,
// never the kernel handle. Closing a deferral clears and closes its request. Deferrals still held when the
// runtime ends (the object is destroyed with the guest process) are released the same way, as on the
// console ("they are released if the game exits"). Several may be held; the display is let go once all are
// closed (Windows counts the requests). If Windows refuses the request the call fails with that error
// (HRESULT_FROM_WIN32) and is recorded as a gap: nothing answers success for nothing. Not modelled: the
// console ignores deferrals while the title lacks focus; a Windows request is not tied to the window's focus.
// ConsoleServices::display_power_requests_open() / _created() count the host's power requests (process-wide,
// for tests).
//
// Shell 0x18 (launch a URI): refused with "not supported" and recorded as a gap; no browser or store is
// reached from a title. Other slots, and the screenshot / capture object, are not served.

#include "console_service_internal.hpp"

namespace pz::abi::console_services {

namespace {

std::atomic<std::uint64_t> g_open{0u};
std::atomic<std::uint64_t> g_created{0u};

HRESULT hresult_from_last_error() noexcept {
    const DWORD e = GetLastError();
    return e == 0u ? kEFail : static_cast<HRESULT>(0x80070000u | (e & 0xFFFFu));
}

}  // namespace

std::uint64_t ConsoleServices::display_power_requests_open() noexcept {
    return g_open.load(std::memory_order_acquire);
}
std::uint64_t ConsoleServices::display_power_requests_created() noexcept {
    return g_created.load(std::memory_order_acquire);
}

DisplayState::~DisplayState() {
    // Never throws: ends every request still held.
    for (auto& entry : live) {
        (void)PowerClearRequest(entry.second, PowerRequestDisplayRequired);
        (void)CloseHandle(entry.second);
        g_open.fetch_sub(1u, std::memory_order_acq_rel);
    }
}

namespace detail {

namespace {

HRESULT WINAPI hdr_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = display_hdr_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

HRESULT WINAPI shell_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = display_shell_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// HDR 0x20 XDisplayTryEnableHdrMode: returns XDisplayHdrModeResult, not an HRESULT. 2 = Disabled.
std::uint32_t WINAPI hdr_try_enable(void* /*self*/, std::uint32_t /*preference*/, void* /*info*/) noexcept {
    return 2u;
}

// Shell 0x18 XLaunchUri(user, uri)
HRESULT WINAPI shell_launch_uri(void* /*self*/, const void* /*user*/, const char* /*uri*/) noexcept {
    gap("display shell: launching a URI is not supported (no browser or store is reached from a title)");
    return kENotSupported;
}

// Shell 0x20 XDisplayAcquireTimeoutDeferral(out handle)
HRESULT WINAPI shell_acquire_deferral(void* /*self*/, void** out) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = nullptr;
    wchar_t reason[] = L"Title screen timeout deferral";
    REASON_CONTEXT context{};
    context.Version = POWER_REQUEST_CONTEXT_VERSION;
    context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    context.Reason.SimpleReasonString = reason;
    HANDLE request = PowerCreateRequest(&context);
    if (request == INVALID_HANDLE_VALUE) {
        const HRESULT hr = hresult_from_last_error();
        gap(im, "display shell: Windows refused to create a display power request");
        return hr;
    }
    if (PowerSetRequest(request, PowerRequestDisplayRequired) == FALSE) {
        const HRESULT hr = hresult_from_last_error();
        (void)CloseHandle(request);
        gap(im, "display shell: Windows refused to set the display power request");
        return hr;
    }
    std::uint64_t id = 0;
    try {
        std::lock_guard lk{im->display->mu};
        id = im->display->next_id++;
        im->display->live.emplace(id, request);
    } catch (...) {
        (void)PowerClearRequest(request, PowerRequestDisplayRequired);
        (void)CloseHandle(request);
        return kEFail;
    }
    g_created.fetch_add(1u, std::memory_order_acq_rel);
    g_open.fetch_add(1u, std::memory_order_acq_rel);
    *out = reinterpret_cast<void*>(static_cast<std::uintptr_t>(id));
    return S_OK;
}

// Shell 0x28 XDisplayCloseTimeoutDeferralHandle(handle): returns nothing. A null handle is ignored; one
// that is not a live deferral of this run is recorded.
void WINAPI shell_close_deferral(void* /*self*/, void* handle) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr || handle == nullptr) {
        return;
    }
    HANDLE request = nullptr;
    try {
        std::lock_guard lk{im->display->mu};
        const auto it = im->display->live.find(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle)));
        if (it != im->display->live.end()) {
            request = it->second;
            im->display->live.erase(it);
        }
    } catch (...) {
    }
    if (request == nullptr) {
        gap(im, "display shell: a timeout deferral handle that is not live was closed");
        return;
    }
    (void)PowerClearRequest(request, PowerRequestDisplayRequired);
    (void)CloseHandle(request);
    g_open.fetch_sub(1u, std::memory_order_acq_rel);
}

}  // namespace

std::unique_ptr<DisplayState> create_display_state() {
    return std::make_unique<DisplayState>();
}

const void* const* display_hdr_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaDisplayHdr>();
        t[0] = slot(&hdr_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[4] = slot(&hdr_try_enable);  // 0x20; 0x18 stays a recorded gap
        return t;
    }();
    return table.data();
}

const void* const* display_shell_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaDisplayShell>();
        t[0] = slot(&shell_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&shell_launch_uri);        // 0x18
        t[4] = slot(&shell_acquire_deferral);  // 0x20
        t[5] = slot(&shell_close_deferral);    // 0x28
        return t;
    }();
    return table.data();
}

}  // namespace detail

}  // namespace pz::abi::console_services
