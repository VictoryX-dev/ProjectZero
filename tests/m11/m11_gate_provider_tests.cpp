// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-G2: provider table additions required by the stock windowed /MD guest (item 7).
//
//   USER32.dll!WaitMessage   Interposed by pz.abi.window. The host WaitMessage would block forever
//                            while a shown headless window is invalid (the provider synthesizes
//                            WM_PAINT, the host queue never sees it) and ignores the guest exit
//                            request; the interposer applies GetMessage's wait rules.

#include <gtest/gtest.h>

#include <Windows.h>

#include <chrono>
#include <thread>

#include "pz/abi/import_ledger.hpp"
#include "pz/abi/window_provider.hpp"
#include "pz/exec/host_imports.hpp"

namespace {

using pz::abi::ImportDisposition;

class FakeProcess final : public pz::abi::GuestProcessServices {
public:
    FakeProcess() : exit_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~FakeProcess() override {
        if (exit_event_ != nullptr) {
            CloseHandle(exit_event_);
        }
    }
    FakeProcess(const FakeProcess&) = delete;
    FakeProcess& operator=(const FakeProcess&) = delete;

    [[nodiscard]] pz::core::Result<std::filesystem::path> resolve_guest_read_path(
        std::wstring_view) const noexcept override {
        return std::unexpected(pz::core::Error::make(pz::core::ErrorCategory::PermissionDenied, "test"));
    }
    [[nodiscard]] pz::kernel::SandboxedFileSystem* asset_filesystem() noexcept override { return nullptr; }
    [[nodiscard]] void* exit_requested_event() const noexcept override { return exit_event_; }
    [[nodiscard]] std::uintptr_t guest_image_base() const noexcept override {
        return reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    }
    [[nodiscard]] pz::abi::WindowMode window_mode() const noexcept override { return pz::abi::WindowMode::Headless; }

    void request_exit() const { SetEvent(exit_event_); }

private:
    HANDLE exit_event_{nullptr};
};

struct Attached {
    FakeProcess process{};
    pz::exec::HostImportRegistry registry{};
    pz::abi::ImportLedger ledger{};
    std::unique_ptr<pz::abi::WindowProvider> windows{};
    bool ok{false};

    Attached() {
        auto w = pz::abi::WindowProvider::create();
        if (!w.has_value()) {
            return;
        }
        windows = std::move(*w);
        const pz::abi::AbiProviderContext ctx{&registry, &ledger, &process};
        ok = windows->attach(ctx).has_value();
    }
    ~Attached() {
        if (windows) {
            windows->on_guest_process_exit();
        }
    }
    Attached(const Attached&) = delete;
    Attached& operator=(const Attached&) = delete;

    using WaitMessageFn = BOOL(WINAPI*)();
    [[nodiscard]] WaitMessageFn wait_message() const {
        const auto r = registry.resolve("USER32.dll", "WaitMessage");
        return r.has_value() ? reinterpret_cast<WaitMessageFn>(static_cast<std::uintptr_t>(r->value())) : nullptr;
    }
};

void drain_queue() {
    MSG m{};
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
    }
}

TEST(M11GateProviderTables, WaitMessageIsInterposedByTheWindowProviderWithOneDisposition) {
    Attached a;
    ASSERT_TRUE(a.ok);
    const auto e = a.ledger.find("USER32.dll", "WaitMessage");
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->disposition, ImportDisposition::Interposed);
    EXPECT_EQ(e->provider, pz::abi::WindowProvider::kProviderName);
    EXPECT_EQ(a.ledger.disposition_conflicts(), 0u);
    ASSERT_NE(a.wait_message(), nullptr);
    // Bound to the provider's interposer, not to the host export.
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    ASSERT_NE(user32, nullptr);
    EXPECT_NE(reinterpret_cast<void*>(a.wait_message()), reinterpret_cast<void*>(GetProcAddress(user32, "WaitMessage")));
}

TEST(M11GateProviderTables, WaitMessageReturnsWhenTheGuestExitIsRequested) {
    Attached a;
    ASSERT_TRUE(a.ok);
    drain_queue();
    const auto wait_message = a.wait_message();
    ASSERT_NE(wait_message, nullptr);
    std::thread requester([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        a.process.request_exit();
    });
    const auto t0 = std::chrono::steady_clock::now();
    const BOOL r = wait_message();
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    requester.join();
    EXPECT_NE(r, FALSE);
    EXPECT_LT(elapsed, std::chrono::seconds(5));
    // Once requested, it does not block at all.
    const auto t1 = std::chrono::steady_clock::now();
    EXPECT_NE(wait_message(), FALSE);
    EXPECT_LT(std::chrono::steady_clock::now() - t1, std::chrono::seconds(1));
}

TEST(M11GateProviderTables, WaitMessageWakesForANewlyPostedMessage) {
    Attached a;
    ASSERT_TRUE(a.ok);
    drain_queue();
    const auto wait_message = a.wait_message();
    ASSERT_NE(wait_message, nullptr);
    const DWORD self = GetCurrentThreadId();
    std::thread poster([self] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        PostThreadMessageW(self, WM_APP + 7, 1, 2);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const BOOL r = wait_message();
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    poster.join();
    EXPECT_NE(r, FALSE);
    EXPECT_LT(elapsed, std::chrono::seconds(5));
    MSG m{};
    ASSERT_TRUE(PeekMessageW(&m, nullptr, WM_APP + 7, WM_APP + 7, PM_REMOVE));
    EXPECT_EQ(m.wParam, 1u);
}

}  // namespace
