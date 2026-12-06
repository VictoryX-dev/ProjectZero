// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-D: WindowProvider (USER32/GDI32) host-side unit tests. Every window is created in
// WindowMode::Headless: nothing is ever shown, activated or focused on the desktop.

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <future>
#include <set>
#include <string>
#include <thread>

#include "m11_desktop_test_support.hpp"
#include "pz/abi/window_provider.hpp"
#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::abi::test {
namespace {

#define PZ_USER32_FNS(X)                                                                                         \
    X(RegisterClassExW) X(RegisterClassW) X(UnregisterClassW) X(CreateWindowExW) X(DestroyWindow) X(ShowWindow)  \
    X(UpdateWindow) X(GetMessageW) X(PeekMessageW) X(DefWindowProcW) X(PostMessageW) X(SendMessageW)             \
    X(BeginPaint) X(EndPaint) X(ValidateRect) X(InvalidateRect) X(SetWindowPos) X(SetWindowTextW)                \
    X(GetWindowLongPtrW) X(SetWindowLongPtrW) X(GetWindowLongW) X(LoadCursorW) X(LoadIconW) X(SetForegroundWindow) \
    X(SetFocus) X(GetForegroundWindow) X(GetFocus) X(GetActiveWindow) X(IsWindowVisible) X(IsIconic)            \
    X(GetKeyState) X(GetAsyncKeyState) X(MessageBoxW) X(MessageBoxA) X(MsgWaitForMultipleObjects)              \
    X(MsgWaitForMultipleObjectsEx) X(TranslateMessage) X(DispatchMessageW) X(PostQuitMessage) X(IsWindow)       \
    X(GetClientRect) X(CallWindowProcW)

struct User32 {
#define PZ_DECLARE_FN(name) decltype(&::name) name{nullptr};
    PZ_USER32_FNS(PZ_DECLARE_FN)
#undef PZ_DECLARE_FN
};

User32 load_user32(const exec::HostImportRegistry& reg) {
    User32 u{};
#define PZ_LOAD_FN(name) u.name = import_fn<decltype(&::name)>(reg, "user32.dll", #name);
    PZ_USER32_FNS(PZ_LOAD_FN)
#undef PZ_LOAD_FN
    return u;
}

// What the guest window procedure observed.
struct ProcLog {
    std::atomic<int> paints{0};
    std::atomic<int> creates{0};
    std::atomic<int> destroys{0};
    std::atomic<bool> validate{false};
    std::atomic<bool> paint_via_defproc{false};
    std::atomic<HINSTANCE> create_hinstance{nullptr};
    std::atomic<DWORD> last_thread{0};
};

ProcLog* g_log = nullptr;
const User32* g_u = nullptr;

LRESULT CALLBACK guest_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (g_log != nullptr) {
        g_log->last_thread.store(GetCurrentThreadId());
    }
    switch (m) {
        case WM_CREATE: {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(l);
            if (g_log != nullptr) {
                g_log->creates.fetch_add(1);
                g_log->create_hinstance.store(cs->hInstance);
            }
            return 0;
        }
        case WM_DESTROY:
            if (g_log != nullptr) g_log->destroys.fetch_add(1);
            return 0;
        case WM_PAINT:
            if (g_log != nullptr) {
                g_log->paints.fetch_add(1);
                if (g_log->paint_via_defproc.load()) {
                    return g_u->DefWindowProcW(h, m, w, l);
                }
                if (g_log->validate.load()) {
                    PAINTSTRUCT ps{};
                    if (g_u->BeginPaint(h, &ps) != nullptr) {
                        g_u->EndPaint(h, &ps);
                    }
                }
            }
            return 0;
        default:
            break;
    }
    return g_u->DefWindowProcW(h, m, w, l);
}

class WindowProviderTest : public ::testing::Test {
protected:
    void SetUp() override {
        fake_hinstance_ = static_cast<HINSTANCE>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READONLY));
        ASSERT_NE(fake_hinstance_, nullptr);
        g_log = &log_;
        attach(WindowProviderConfig{});
    }

    void TearDown() override {
        detach();
        drain_thread_messages();
        g_log = nullptr;
        g_u = nullptr;
        if (fake_hinstance_ != nullptr) {
            VirtualFree(fake_hinstance_, 0, MEM_RELEASE);
        }
    }

    void attach(const WindowProviderConfig& cfg) {
        process_ = TestProcess::create(WindowMode::Headless);
        process_->set_image_base(reinterpret_cast<std::uintptr_t>(fake_hinstance_));
        auto p = WindowProvider::create(cfg);
        ASSERT_TRUE(p.has_value());
        provider_ = std::move(*p);
        registry_ = std::make_unique<exec::HostImportRegistry>();
        ledger_.clear();
        ASSERT_TRUE(provider_->attach(AbiProviderContext{registry_.get(), &ledger_, process_.get()}).has_value());
        u_ = load_user32(*registry_);
        g_u = &u_;
    }

    void detach() {
        if (provider_ != nullptr) {
            const auto before = provider_->stats();
            provider_->on_guest_process_exit();
            const auto after = provider_->stats();
            EXPECT_EQ(after.live_windows, 0u);
            EXPECT_EQ(after.live_classes, 0u);
            EXPECT_EQ(after.leaked_at_exit, before.leaked_at_exit);
            provider_.reset();
        }
    }

    ATOM register_class(const wchar_t* name, WNDPROC proc = &guest_proc) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = proc;
        wc.hInstance = fake_hinstance_;
        wc.lpszClassName = name;
        return u_.RegisterClassExW(&wc);
    }

    HWND create(const wchar_t* cls, DWORD style = WS_OVERLAPPEDWINDOW, HWND parent = nullptr) {
        return u_.CreateWindowExW(0, cls, L"pz m11 test", style, 0, 0, 200, 150, parent, nullptr, fake_hinstance_,
                                  nullptr);
    }

    // Retrieves and dispatches messages until `max` WM_PAINT were seen or the queue is empty
    // (other host messages, e.g. IME notifications, are dispatched but not counted).
    int pump(int max, HWND filter = nullptr) {
        int paints = 0;
        for (int i = 0; i < max + 64 && paints < max; ++i) {
            MSG msg{};
            if (u_.PeekMessageW(&msg, filter, 0, 0, PM_REMOVE) == FALSE) {
                break;
            }
            if (msg.message == WM_QUIT) {
                break;
            }
            if (msg.message == WM_PAINT) {
                ++paints;
            }
            u_.TranslateMessage(&msg);
            u_.DispatchMessageW(&msg);
        }
        return paints;
    }

    HINSTANCE fake_hinstance_{nullptr};
    ProcLog log_{};
    std::unique_ptr<TestProcess> process_{};
    std::unique_ptr<WindowProvider> provider_{};
    std::unique_ptr<exec::HostImportRegistry> registry_{};
    TestLedger ledger_{};
    User32 u_{};
};

TEST_F(WindowProviderTest, LedgerClassifiesEverySymbolExactlyOnce) {
    EXPECT_EQ(ledger_.count("USER32.dll", ImportDisposition::Interposed), 56u);  // WP-G2: + WaitMessage
    EXPECT_EQ(ledger_.count("USER32.dll", ImportDisposition::HostForwarded), 17u);
    EXPECT_EQ(ledger_.count("USER32.dll", ImportDisposition::Rejected), 21u);
    EXPECT_EQ(ledger_.count("GDI32.dll", ImportDisposition::Interposed), 0u);
    EXPECT_EQ(ledger_.count("GDI32.dll", ImportDisposition::HostForwarded), 1u);
    EXPECT_EQ(ledger_.count("GDI32.dll", ImportDisposition::Rejected), 3u);

    std::set<std::string> seen;
    for (const auto& e : ledger_.entries()) {
        EXPECT_EQ(e.provider, std::string(WindowProvider::kProviderName));
        std::string key = e.module + "!" + e.symbol;
        for (auto& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        EXPECT_TRUE(seen.insert(key).second) << "duplicate ledger record " << key;
        const bool resolvable = registry_->resolve(e.module, e.symbol).has_value();
        EXPECT_EQ(resolvable, e.disposition != ImportDisposition::Rejected) << key;
    }
    const auto* mb = ledger_.find("USER32.dll", "MessageBoxW");
    ASSERT_NE(mb, nullptr);
    EXPECT_EQ(mb->disposition, ImportDisposition::Interposed);
    const auto* dispatch = ledger_.find("USER32.dll", "DispatchMessageW");
    ASSERT_NE(dispatch, nullptr);
    EXPECT_EQ(dispatch->disposition, ImportDisposition::HostForwarded);
    const auto* hook = ledger_.find("USER32.dll", "SetWindowsHookExW");
    ASSERT_NE(hook, nullptr);
    EXPECT_EQ(hook->disposition, ImportDisposition::Rejected);
}

TEST_F(WindowProviderTest, SecondConcurrentAttachFailsWithInvalidState) {
    auto second = WindowProvider::create();
    ASSERT_TRUE(second.has_value());
    exec::HostImportRegistry reg2;
    TestLedger ledger2;
    const auto st = (*second)->attach(AbiProviderContext{&reg2, &ledger2, process_.get()});
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().category, core::ErrorCategory::InvalidState);
    // The refused attach registered nothing and left the first provider working.
    EXPECT_FALSE(reg2.resolve("user32.dll", "CreateWindowExW").has_value());
    ASSERT_NE(register_class(L"PzM11FirstStillWorks"), 0);
    HWND h = create(L"PzM11FirstStillWorks");
    ASSERT_NE(h, nullptr);
    EXPECT_TRUE(provider_->owns_window(h));
    EXPECT_FALSE((*second)->owns_window(h));

    // Once the first provider's guest exited, the second provider attaches and works.
    provider_->on_guest_process_exit();
    EXPECT_FALSE(::IsWindow(h));
    ASSERT_TRUE((*second)->attach(AbiProviderContext{&reg2, &ledger2, process_.get()}).has_value());
    const auto create2 = import_fn<decltype(&::CreateWindowExW)>(reg2, "user32.dll", "CreateWindowExW");
    const auto register2 = import_fn<decltype(&::RegisterClassExW)>(reg2, "user32.dll", "RegisterClassExW");
    ASSERT_NE(create2, nullptr);
    ASSERT_NE(register2, nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &guest_proc;
    wc.hInstance = fake_hinstance_;
    wc.lpszClassName = L"PzM11SecondProvider";
    ASSERT_NE(register2(&wc), 0);
    HWND h2 = create2(0, L"PzM11SecondProvider", L"", WS_OVERLAPPEDWINDOW, 0, 0, 10, 10, nullptr, nullptr,
                      fake_hinstance_, nullptr);
    ASSERT_NE(h2, nullptr);
    EXPECT_TRUE((*second)->owns_window(h2));
    EXPECT_FALSE(provider_->owns_window(h2));
    // And the first provider, now detached, cannot attach while the second is attached.
    exec::HostImportRegistry reg3;
    const auto again = provider_->attach(AbiProviderContext{&reg3, &ledger2, process_.get()});
    ASSERT_FALSE(again.has_value());
    EXPECT_EQ(again.error().category, core::ErrorCategory::InvalidState);
    (*second)->on_guest_process_exit();
    EXPECT_FALSE(::IsWindow(h2));
    EXPECT_EQ((*second)->stats().live_windows, 0u);
    EXPECT_EQ((*second)->stats().live_classes, 0u);
}

TEST_F(WindowProviderTest, CreateRejectsOutOfRangeLimits) {
    auto rejected = [](const WindowProviderConfig& cfg) {
        const auto r = WindowProvider::create(cfg);
        return !r.has_value() && r.error().category == core::ErrorCategory::InvalidArgument;
    };
    WindowProviderConfig bad{};
    bad.max_windows = 0;
    EXPECT_TRUE(rejected(bad));
    bad = WindowProviderConfig{};
    bad.max_windows = WindowProviderConfig::kHardMaxWindows + 1u;
    EXPECT_TRUE(rejected(bad));
    bad = WindowProviderConfig{};
    bad.max_classes = 0;
    EXPECT_TRUE(rejected(bad));
    bad = WindowProviderConfig{};
    bad.max_classes = WindowProviderConfig::kHardMaxClasses + 1u;
    EXPECT_TRUE(rejected(bad));
    bad = WindowProviderConfig{};
    bad.max_windows = 0xFFFFFFFFu;
    bad.max_classes = 0xFFFFFFFFu;
    EXPECT_TRUE(rejected(bad));

    // Both ends of each range are accepted.
    for (const std::uint32_t w : {1u, WindowProviderConfig::kHardMaxWindows}) {
        for (const std::uint32_t c : {1u, WindowProviderConfig::kHardMaxClasses}) {
            WindowProviderConfig ok{};
            ok.max_windows = w;
            ok.max_classes = c;
            EXPECT_TRUE(WindowProvider::create(ok).has_value()) << w << " windows, " << c << " classes";
        }
    }
}

TEST_F(WindowProviderTest, GuestHInstanceIsPassedThroughUnchanged) {
    ASSERT_NE(register_class(L"PzM11HInst"), 0);
    HWND h = create(L"PzM11HInst");
    ASSERT_NE(h, nullptr);
    EXPECT_EQ(log_.creates.load(), 1);
    EXPECT_EQ(log_.create_hinstance.load(), fake_hinstance_);
    EXPECT_EQ(reinterpret_cast<HINSTANCE>(u_.GetWindowLongPtrW(h, GWLP_HINSTANCE)), fake_hinstance_);
    EXPECT_TRUE(provider_->owns_window(h));
    EXPECT_TRUE(u_.DestroyWindow(h));
    EXPECT_EQ(log_.destroys.load(), 1);
    EXPECT_FALSE(provider_->owns_window(h));
    EXPECT_TRUE(u_.UnregisterClassW(L"PzM11HInst", fake_hinstance_));
    const auto s = provider_->stats();
    EXPECT_EQ(s.windows_created, 1u);
    EXPECT_EQ(s.windows_destroyed, 1u);
    EXPECT_EQ(s.classes_registered, 1u);
    EXPECT_EQ(s.classes_unregistered, 1u);
}

TEST_F(WindowProviderTest, HeadlessWindowIsNeverShownOrFocusedOnTheDesktop) {
    ASSERT_NE(register_class(L"PzM11Headless"), 0);
    const HWND fg_before = ::GetForegroundWindow();
    HWND h = create(L"PzM11Headless", WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    ASSERT_NE(h, nullptr);
    EXPECT_FALSE(::IsWindowVisible(h));                 // Host truth.
    EXPECT_TRUE(u_.IsWindowVisible(h));                 // Guest view: WS_VISIBLE requested.
    EXPECT_NE(static_cast<DWORD>(u_.GetWindowLongW(h, GWL_STYLE)) & WS_VISIBLE, 0u);
    EXPECT_EQ(static_cast<DWORD>(::GetWindowLongW(h, GWL_STYLE)) & WS_VISIBLE, 0u);
    u_.ShowWindow(h, SW_SHOWMAXIMIZED);
    EXPECT_TRUE(u_.SetForegroundWindow(h));
    u_.SetFocus(h);
    EXPECT_FALSE(::IsWindowVisible(h));
    EXPECT_NE(::GetForegroundWindow(), h);
    EXPECT_EQ(::GetForegroundWindow(), fg_before);
    EXPECT_EQ(u_.GetForegroundWindow(), h);  // Tracked, guest-visible state.
    EXPECT_EQ(u_.GetFocus(), h);
    u_.ShowWindow(h, SW_MINIMIZE);
    EXPECT_TRUE(u_.IsIconic(h));
    EXPECT_FALSE(::IsIconic(h));
    EXPECT_EQ(u_.GetKeyState(VK_SPACE), 0);
    EXPECT_EQ(u_.GetAsyncKeyState(VK_SPACE), 0);
}

TEST_F(WindowProviderTest, HiddenWindowReceivesNoPaint) {
    ASSERT_NE(register_class(L"PzM11Hidden"), 0);
    HWND h = create(L"PzM11Hidden");
    ASSERT_NE(h, nullptr);
    // Never shown: no WM_PAINT, not after InvalidateRect and not from UpdateWindow.
    EXPECT_EQ(pump(16), 0);
    EXPECT_TRUE(u_.InvalidateRect(h, nullptr, FALSE));
    EXPECT_EQ(pump(16), 0);
    EXPECT_TRUE(u_.UpdateWindow(h));
    EXPECT_EQ(log_.paints.load(), 0);
    EXPECT_FALSE(u_.IsWindowVisible(h));

    // Shown: the (never validated) window paints, so the absence above is due to visibility.
    u_.ShowWindow(h, SW_SHOW);
    EXPECT_EQ(pump(3), 3);

    // Hidden again: painting stops although the window is still invalid, and resumes when shown.
    u_.ShowWindow(h, SW_HIDE);
    EXPECT_FALSE(u_.IsWindowVisible(h));
    EXPECT_EQ(pump(16), 0);
    EXPECT_TRUE(u_.UpdateWindow(h));
    EXPECT_EQ(log_.paints.load(), 3);
    u_.ShowWindow(h, SW_SHOW);
    EXPECT_EQ(pump(1), 1);
    EXPECT_EQ(log_.paints.load(), 4);
    EXPECT_EQ(provider_->stats().synthesized_paints, 4u);
    EXPECT_FALSE(::IsWindowVisible(h));  // Host truth throughout: never on the desktop.
}

TEST_F(WindowProviderTest, PaintIsContinuousUntilValidatedAndResumesAfterInvalidate) {
    ASSERT_NE(register_class(L"PzM11Paint"), 0);
    HWND h = create(L"PzM11Paint");
    ASSERT_NE(h, nullptr);
    u_.ShowWindow(h, SW_SHOW);

    // Never validated: every retrieval produces another WM_PAINT.
    EXPECT_EQ(pump(5), 5);
    EXPECT_EQ(log_.paints.load(), 5);

    // BeginPaint/EndPaint validates: exactly one more WM_PAINT, then none.
    log_.validate = true;
    EXPECT_EQ(pump(8), 1);
    EXPECT_EQ(pump(8), 0);

    // InvalidateRect resumes painting.
    EXPECT_TRUE(u_.InvalidateRect(h, nullptr, FALSE));
    EXPECT_EQ(pump(8), 1);
    EXPECT_EQ(pump(8), 0);

    // ValidateRect without painting also stops it.
    log_.validate = false;
    EXPECT_TRUE(u_.InvalidateRect(h, nullptr, FALSE));
    EXPECT_TRUE(u_.ValidateRect(h, nullptr));
    EXPECT_EQ(pump(8), 0);

    // GetMessage returns a pending synthesized WM_PAINT without blocking.
    EXPECT_TRUE(u_.InvalidateRect(h, nullptr, FALSE));
    MSG msg{};
    EXPECT_GT(u_.GetMessageW(&msg, nullptr, 0, 0), 0);
    EXPECT_EQ(msg.message, static_cast<UINT>(WM_PAINT));
    EXPECT_EQ(msg.hwnd, h);
    EXPECT_EQ(provider_->stats().synthesized_paints, 8u);  // 5 + 1 + 1 + 1 (GetMessage).
}

TEST_F(WindowProviderTest, DefWindowProcValidatesPaint) {
    ASSERT_NE(register_class(L"PzM11DefPaint"), 0);
    HWND h = create(L"PzM11DefPaint", WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    ASSERT_NE(h, nullptr);
    log_.paint_via_defproc = true;
    EXPECT_EQ(pump(8), 1);
    EXPECT_EQ(pump(8), 0);
}

TEST_F(WindowProviderTest, UpdateWindowSendsPaintSynchronouslyWhenInvalid) {
    ASSERT_NE(register_class(L"PzM11Update"), 0);
    HWND h = create(L"PzM11Update");
    ASSERT_NE(h, nullptr);
    u_.ShowWindow(h, SW_SHOW);
    log_.validate = true;
    EXPECT_TRUE(u_.UpdateWindow(h));
    EXPECT_EQ(log_.paints.load(), 1);
    EXPECT_TRUE(u_.UpdateWindow(h));  // Now valid: no second WM_PAINT.
    EXPECT_EQ(log_.paints.load(), 1);
}

TEST_F(WindowProviderTest, PostQuitMessageEndsGetMessageLoop) {
    ASSERT_NE(register_class(L"PzM11Quit"), 0);
    HWND h = create(L"PzM11Quit", WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    ASSERT_NE(h, nullptr);
    log_.validate = true;
    u_.PostQuitMessage(7);
    MSG msg{};
    int iterations = 0;
    BOOL r = 0;
    while ((r = u_.GetMessageW(&msg, nullptr, 0, 0)) > 0 && iterations < 100) {
        u_.DispatchMessageW(&msg);
        ++iterations;
    }
    EXPECT_EQ(r, FALSE);
    EXPECT_EQ(msg.message, static_cast<UINT>(WM_QUIT));
    EXPECT_EQ(msg.wParam, 7u);
    EXPECT_LT(iterations, 100);
}

TEST_F(WindowProviderTest, GetMessageWakesOnExitRequestedEvent) {
    std::atomic<DWORD> tid{0};
    std::promise<std::pair<BOOL, UINT>> done;
    auto fut = done.get_future();
    std::thread t([&] {
        MSG m{};
        PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);  // Create the queue.
        tid = GetCurrentThreadId();
        const BOOL r = u_.GetMessageW(&m, nullptr, 0, 0);
        done.set_value({r, m.message});
    });
    while (tid.load() == 0) {
        std::this_thread::yield();
    }
    EXPECT_EQ(fut.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);  // Blocked.
    process_->request_exit();
    const bool woke = fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!woke) {
        PostThreadMessageW(tid.load(), WM_QUIT, 0, 0);  // Never hang the suite.
    }
    t.join();
    ASSERT_TRUE(woke);
    const auto [r, message] = fut.get();
    EXPECT_EQ(r, FALSE);
    EXPECT_EQ(message, static_cast<UINT>(WM_QUIT));
    EXPECT_GE(provider_->stats().exit_cancellations, 1u);

    // Once exit is requested, Peek reports WM_QUIT and MsgWait returns immediately.
    MSG m{};
    EXPECT_TRUE(u_.PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE));
    EXPECT_EQ(m.message, static_cast<UINT>(WM_QUIT));
    EXPECT_EQ(u_.MsgWaitForMultipleObjects(0, nullptr, FALSE, INFINITE, QS_ALLINPUT), WAIT_OBJECT_0);
    process_->clear_exit();
}

TEST_F(WindowProviderTest, MsgWaitReturnsInputIndexForPendingPaint) {
    ASSERT_NE(register_class(L"PzM11MsgWait"), 0);
    HWND h = create(L"PzM11MsgWait", WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    ASSERT_NE(h, nullptr);
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    EXPECT_EQ(u_.MsgWaitForMultipleObjects(1, &ev, FALSE, 5000, QS_ALLINPUT), WAIT_OBJECT_0 + 1);
    EXPECT_EQ(u_.MsgWaitForMultipleObjectsEx(1, &ev, 5000, QS_PAINT, 0), WAIT_OBJECT_0 + 1);
    log_.validate = true;
    EXPECT_EQ(pump(4), 1);
    EXPECT_EQ(u_.MsgWaitForMultipleObjects(1, &ev, FALSE, 0, QS_ALLINPUT), static_cast<DWORD>(WAIT_TIMEOUT));
    SetEvent(ev);
    EXPECT_EQ(u_.MsgWaitForMultipleObjects(1, &ev, FALSE, 0, QS_ALLINPUT), WAIT_OBJECT_0);
    CloseHandle(ev);
}

TEST_F(WindowProviderTest, ClassAndWindowCountsAreBounded) {
    detach();
    WindowProviderConfig cfg{};
    cfg.max_classes = 2;
    cfg.max_windows = 2;
    attach(cfg);
    ASSERT_NE(register_class(L"PzM11QuotaA"), 0);
    ASSERT_NE(register_class(L"PzM11QuotaB"), 0);
    SetLastError(0);
    EXPECT_EQ(register_class(L"PzM11QuotaC"), 0);
    EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_NOT_ENOUGH_QUOTA));
    ASSERT_NE(create(L"PzM11QuotaA"), nullptr);
    ASSERT_NE(create(L"PzM11QuotaB"), nullptr);
    SetLastError(0);
    EXPECT_EQ(create(L"PzM11QuotaA"), nullptr);
    EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_NOT_ENOUGH_QUOTA));
    EXPECT_EQ(provider_->stats().quota_rejections, 2u);
    EXPECT_EQ(provider_->live_windows().size(), 2u);
    EXPECT_EQ(provider_->live_class_atoms().size(), 2u);
}

TEST_F(WindowProviderTest, ExitDestroysEveryWindowAndUnregistersEveryClass) {
    ASSERT_NE(register_class(L"PzM11ExitA"), 0);
    ASSERT_NE(register_class(L"PzM11ExitB"), 0);
    HWND a = create(L"PzM11ExitA", WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    HWND b = create(L"PzM11ExitB");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    HWND child = create(L"PzM11ExitB", WS_CHILD | WS_VISIBLE, a);
    ASSERT_NE(child, nullptr);
    HWND sys = u_.CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 10, 10, a, nullptr, fake_hinstance_, nullptr);
    ASSERT_NE(sys, nullptr);
    EXPECT_TRUE(provider_->owns_window(sys));
    EXPECT_EQ(provider_->live_windows().size(), 4u);

    const int destroys_before = log_.destroys.load();
    provider_->on_guest_process_exit();
    EXPECT_FALSE(::IsWindow(a));
    EXPECT_FALSE(::IsWindow(b));
    EXPECT_FALSE(::IsWindow(child));
    EXPECT_FALSE(::IsWindow(sys));
    // Guest procedures are detached before teardown: no guest code runs during exit.
    EXPECT_EQ(log_.destroys.load(), destroys_before);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    EXPECT_FALSE(GetClassInfoExW(fake_hinstance_, L"PzM11ExitA", &wc));
    EXPECT_FALSE(GetClassInfoExW(fake_hinstance_, L"PzM11ExitB", &wc));
    const auto s = provider_->stats();
    EXPECT_EQ(s.live_windows, 0u);
    EXPECT_EQ(s.live_classes, 0u);
    EXPECT_EQ(s.leaked_at_exit, 0u);

    // Idempotent, and the provider can be attached again.
    provider_->on_guest_process_exit();
    registry_ = std::make_unique<exec::HostImportRegistry>();
    ASSERT_TRUE(provider_->attach(AbiProviderContext{registry_.get(), &ledger_, process_.get()}).has_value());
    u_ = load_user32(*registry_);
    ASSERT_NE(register_class(L"PzM11ExitA"), 0);
}

TEST_F(WindowProviderTest, ExitDestroysWindowsOnTheirCreatingThread) {
    ASSERT_NE(register_class(L"PzM11XThread"), 0);
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<DWORD> owner{0};
    std::atomic<DWORD> destroy_thread{0};
    std::thread t([&] {
        owner = GetCurrentThreadId();
        HWND h = create(L"PzM11XThread");
        hwnd = h != nullptr ? h : reinterpret_cast<HWND>(static_cast<std::uintptr_t>(1));
        // Keep a live message loop so sent messages are processed on this thread.
        for (;;) {
            const DWORD w = MsgWaitForMultipleObjects(1, &stop, FALSE, 10000, QS_ALLINPUT);
            if (w != WAIT_OBJECT_0 + 1) {
                break;
            }
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                DispatchMessageW(&m);
            }
            if (h != nullptr && !::IsWindow(h) && destroy_thread.load() == 0) {
                destroy_thread = GetCurrentThreadId();
            }
        }
    });
    while (hwnd.load() == nullptr) {
        std::this_thread::yield();
    }
    HWND h = hwnd.load();
    ASSERT_NE(h, reinterpret_cast<HWND>(static_cast<std::uintptr_t>(1)));
    EXPECT_EQ(GetWindowThreadProcessId(h, nullptr), owner.load());
    provider_->on_guest_process_exit();
    EXPECT_FALSE(::IsWindow(h));
    SetEvent(stop);
    t.join();
    CloseHandle(stop);
    EXPECT_EQ(provider_->stats().live_windows, 0u);
    EXPECT_EQ(provider_->stats().leaked_at_exit, 0u);
}

TEST_F(WindowProviderTest, ExitAfterOwnerThreadEndedReleasesBookkeeping) {
    detach();
    WindowProviderConfig cfg{};
    cfg.max_windows = 1;
    attach(cfg);
    ASSERT_NE(register_class(L"PzM11DeadOwner"), 0);
    HWND h = nullptr;
    std::thread t([&] { h = create(L"PzM11DeadOwner"); });
    t.join();
    ASSERT_NE(h, nullptr);
    EXPECT_FALSE(::IsWindow(h));  // The OS destroys a thread's windows when it ends.
    EXPECT_FALSE(provider_->owns_window(h));

    // The dead window's slot is reclaimed before exit: with max_windows = 1 a new window can be
    // created (and the stale record is counted as destroyed, not leaked).
    HWND again = create(L"PzM11DeadOwner");
    ASSERT_NE(again, nullptr);
    auto s = provider_->stats();
    EXPECT_EQ(s.live_windows, 1u);
    EXPECT_EQ(s.windows_created, 2u);
    EXPECT_EQ(s.windows_destroyed, 1u);
    EXPECT_GE(s.stale_records_pruned, 1u);
    EXPECT_EQ(s.pending_window_reservations, 0u);
    EXPECT_EQ(s.owner_threads, 1u);  // The ended thread's record is gone; this thread's remains.

    provider_->on_guest_process_exit();
    s = provider_->stats();
    EXPECT_FALSE(::IsWindow(again));
    EXPECT_EQ(s.live_windows, 0u);
    EXPECT_EQ(s.live_classes, 0u);
    EXPECT_EQ(s.windows_created, s.windows_destroyed);
    EXPECT_EQ(s.classes_registered, s.classes_unregistered);
    EXPECT_EQ(s.leaked_at_exit, 0u);
    EXPECT_EQ(s.owner_threads, 0u);
}

TEST_F(WindowProviderTest, ForeignWindowsAreRejected) {
    HWND foreign = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    ASSERT_NE(foreign, nullptr);
    EXPECT_FALSE(provider_->owns_window(foreign));
    SetLastError(0);
    EXPECT_FALSE(u_.DestroyWindow(foreign));
    EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_ACCESS_DENIED));
    EXPECT_TRUE(::IsWindow(foreign));
    EXPECT_FALSE(u_.SetWindowTextW(foreign, L"x"));
    EXPECT_FALSE(u_.PostMessageW(foreign, WM_USER, 0, 0));
    EXPECT_FALSE(u_.ShowWindow(foreign, SW_SHOW));
    EXPECT_FALSE(u_.PostMessageW(HWND_BROADCAST, WM_USER, 0, 0));
    EXPECT_GE(provider_->stats().rejected_calls, 4u);
    EXPECT_TRUE(::DestroyWindow(foreign));
}

// Every failing USER32 path leaves its documented code in the host thread's last-error value
// (the provider uses ::SetLastError; ::GetLastError is what the guest's GetLastError reads).
TEST_F(WindowProviderTest, EveryFailingPathLeavesTheDocumentedLastError) {
    const auto MoveWindowFn = import_fn<decltype(&::MoveWindow)>(*registry_, "user32.dll", "MoveWindow");
    ASSERT_NE(MoveWindowFn, nullptr);
    ASSERT_NE(register_class(L"PzM11LastError"), 0);
    HWND mine = create(L"PzM11LastError");
    ASSERT_NE(mine, nullptr);
    HWND foreign = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    ASSERT_NE(foreign, nullptr);

    auto expect_error = [](bool failed, DWORD expected, const char* what) {
        const DWORD got = GetLastError();
        EXPECT_TRUE(failed) << what;
        EXPECT_EQ(got, expected) << what;
    };
    const DWORD kDenied = ERROR_ACCESS_DENIED;

    // Registration.
    SetLastError(0);
    expect_error(u_.RegisterClassExW(nullptr) == 0, ERROR_INVALID_PARAMETER, "RegisterClassExW(null)");
    WNDCLASSEXW bad_size{};
    bad_size.cbSize = sizeof(bad_size) - 1u;
    bad_size.lpfnWndProc = &guest_proc;
    bad_size.lpszClassName = L"PzM11BadSize";
    SetLastError(0);
    expect_error(u_.RegisterClassExW(&bad_size) == 0, ERROR_INVALID_PARAMETER, "RegisterClassExW(bad cbSize)");
    SetLastError(0);
    expect_error(u_.RegisterClassW(nullptr) == 0, ERROR_INVALID_PARAMETER, "RegisterClassW(null)");
    SetLastError(0);
    expect_error(u_.UnregisterClassW(L"PzM11NoSuchClass", fake_hinstance_) == FALSE, ERROR_CLASS_DOES_NOT_EXIST,
                 "UnregisterClassW(unknown)");

    // Creation.
    SetLastError(0);
    expect_error(u_.CreateWindowExW(0, L"PzM11LastError", L"", WS_OVERLAPPEDWINDOW, 0, 0, 10, 10, nullptr,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(1)), fake_hinstance_,
                                    nullptr) == nullptr,
                 ERROR_NOT_SUPPORTED, "CreateWindowExW(top-level menu)");
    SetLastError(0);
    expect_error(u_.CreateWindowExW(0, L"PzM11LastError", L"", WS_CHILD, 0, 0, 10, 10, foreign, nullptr,
                                    fake_hinstance_, nullptr) == nullptr,
                 ERROR_INVALID_WINDOW_HANDLE, "CreateWindowExW(foreign parent)");

    // Foreign targets.
    SetLastError(0);
    expect_error(u_.ShowWindow(foreign, SW_SHOW) == FALSE, kDenied, "ShowWindow(foreign)");
    SetLastError(0);
    expect_error(u_.SetWindowTextW(foreign, L"x") == FALSE, kDenied, "SetWindowTextW(foreign)");
    SetLastError(0);
    expect_error(u_.PostMessageW(foreign, WM_USER, 0, 0) == FALSE, kDenied, "PostMessageW(foreign)");
    SetLastError(0);
    expect_error(u_.PostMessageW(HWND_BROADCAST, WM_USER, 0, 0) == FALSE, kDenied, "PostMessageW(broadcast)");
    SetLastError(0);
    expect_error(u_.SendMessageW(HWND_BROADCAST, WM_USER, 0, 0) == 0, kDenied, "SendMessageW(broadcast)");
    SetLastError(0);
    expect_error(u_.SendMessageW(foreign, WM_USER, 0, 0) == 0, kDenied, "SendMessageW(foreign)");
    PAINTSTRUCT ps{};
    SetLastError(0);
    expect_error(u_.BeginPaint(foreign, &ps) == nullptr, kDenied, "BeginPaint(foreign)");
    SetLastError(0);
    expect_error(u_.InvalidateRect(foreign, nullptr, FALSE) == FALSE, kDenied, "InvalidateRect(foreign)");
    SetLastError(0);
    expect_error(u_.ValidateRect(foreign, nullptr) == FALSE, kDenied, "ValidateRect(foreign)");
    SetLastError(0);
    expect_error(u_.UpdateWindow(foreign) == FALSE, kDenied, "UpdateWindow(foreign)");
    SetLastError(0);
    expect_error(u_.SetWindowPos(foreign, nullptr, 0, 0, 1, 1, SWP_NOZORDER) == FALSE, kDenied,
                 "SetWindowPos(foreign)");
    SetLastError(0);
    expect_error(u_.SetWindowPos(mine, foreign, 0, 0, 1, 1, 0) == FALSE, kDenied, "SetWindowPos(foreign after)");
    SetLastError(0);
    expect_error(MoveWindowFn(foreign, 0, 0, 1, 1, FALSE) == FALSE, kDenied, "MoveWindow(foreign)");
    SetLastError(0);
    expect_error(u_.SetWindowLongPtrW(foreign, GWLP_USERDATA, 1) == 0, kDenied, "SetWindowLongPtrW(foreign)");
    SetLastError(0);
    expect_error(u_.SetFocus(foreign) == nullptr, ERROR_INVALID_WINDOW_HANDLE, "SetFocus(foreign, headless)");

    // Invalid arguments on the guest's own window / message calls.
    SetLastError(0);
    expect_error(u_.ShowWindow(mine, 0x7FFF) == FALSE, ERROR_INVALID_PARAMETER, "ShowWindow(bad command)");
    SetLastError(0);
    expect_error(u_.SetWindowLongPtrW(mine, GWLP_WNDPROC, 0) == 0, ERROR_INVALID_PARAMETER,
                 "SetWindowLongPtrW(GWLP_WNDPROC, 0)");
    SetLastError(0);
    expect_error(u_.GetMessageW(nullptr, nullptr, 0, 0) == -1, ERROR_INVALID_PARAMETER, "GetMessageW(null)");
    SetLastError(0);
    expect_error(u_.PeekMessageW(nullptr, nullptr, 0, 0, PM_NOREMOVE) == FALSE, ERROR_INVALID_PARAMETER,
                 "PeekMessageW(null)");
    SetLastError(0);
    expect_error(u_.MsgWaitForMultipleObjectsEx(MAXIMUM_WAIT_OBJECTS, nullptr, 0, QS_ALLINPUT, 0) == WAIT_FAILED,
                 ERROR_INVALID_PARAMETER, "MsgWaitForMultipleObjectsEx(too many handles)");

    // Guest-module resources.
    SetLastError(0);
    expect_error(u_.LoadIconW(fake_hinstance_, MAKEINTRESOURCEW(1)) == nullptr, ERROR_RESOURCE_DATA_NOT_FOUND,
                 "LoadIconW(guest module)");
    SetLastError(0);
    expect_error(u_.LoadCursorW(fake_hinstance_, MAKEINTRESOURCEW(1)) == nullptr, ERROR_RESOURCE_DATA_NOT_FOUND,
                 "LoadCursorW(guest module)");

    EXPECT_TRUE(::IsWindow(foreign));
    EXPECT_TRUE(::DestroyWindow(foreign));
}

TEST_F(WindowProviderTest, MessageBoxIsSuppressedInHeadlessMode) {
    const auto diag_before = core::CompatibilityDiagnostics::instance().category_count(
        core::DiagnosticCategory::UnsupportedGraphicsCommandOrState);
    EXPECT_EQ(u_.MessageBoxW(nullptr, L"text", L"caption", MB_OK), IDOK);
    EXPECT_EQ(u_.MessageBoxA(nullptr, "text", "caption", MB_OKCANCEL), IDOK);
    EXPECT_EQ(u_.MessageBoxW(nullptr, L"text", L"caption", MB_YESNO | MB_DEFBUTTON2), IDNO);
    EXPECT_EQ(provider_->stats().message_boxes_suppressed, 3u);
    EXPECT_GE(core::CompatibilityDiagnostics::instance().category_count(
                  core::DiagnosticCategory::UnsupportedGraphicsCommandOrState),
              diag_before + 3u);
}

TEST_F(WindowProviderTest, GuestModuleResourcesAreUnsupportedButSystemResourcesLoad) {
    const auto diag_before = core::CompatibilityDiagnostics::instance().total_count();
    EXPECT_EQ(u_.LoadIconW(fake_hinstance_, MAKEINTRESOURCEW(1)), nullptr);
    EXPECT_EQ(u_.LoadCursorW(fake_hinstance_, MAKEINTRESOURCEW(1)), nullptr);
    EXPECT_GE(core::CompatibilityDiagnostics::instance().total_count(), diag_before + 2u);
    EXPECT_NE(u_.LoadCursorW(nullptr, IDC_ARROW), nullptr);
    EXPECT_NE(u_.LoadIconW(nullptr, IDI_APPLICATION), nullptr);
}

TEST_F(WindowProviderTest, ClassAndTopLevelMenusAreRejected) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &guest_proc;
    wc.hInstance = fake_hinstance_;
    wc.lpszClassName = L"PzM11Menu";
    wc.lpszMenuName = L"MAINMENU";
    const auto before = provider_->stats();
    SetLastError(0);
    EXPECT_EQ(u_.RegisterClassExW(&wc), 0);
    EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_NOT_SUPPORTED));
    // An integer resource id and the RegisterClassW entry point are refused the same way.
    wc.lpszMenuName = MAKEINTRESOURCEW(101);
    SetLastError(0);
    EXPECT_EQ(u_.RegisterClassExW(&wc), 0);
    EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_NOT_SUPPORTED));
    WNDCLASSW legacy{};
    legacy.lpfnWndProc = &guest_proc;
    legacy.hInstance = fake_hinstance_;
    legacy.lpszClassName = L"PzM11Menu";
    legacy.lpszMenuName = L"MAINMENU";
    SetLastError(0);
    EXPECT_EQ(u_.RegisterClassW(&legacy), 0);
    EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_NOT_SUPPORTED));

    // Nothing was registered on the host, and nothing counted as a registration.
    WNDCLASSEXW probe{};
    probe.cbSize = sizeof(probe);
    EXPECT_FALSE(::GetClassInfoExW(fake_hinstance_, L"PzM11Menu", &probe));
    const auto after = provider_->stats();
    EXPECT_EQ(after.rejected_calls, before.rejected_calls + 3u);
    EXPECT_EQ(after.classes_registered, before.classes_registered);
    EXPECT_EQ(after.live_classes, 0u);

    // Without the menu the same class registers; a top-level window with a menu is refused while
    // a child window's HMENU (its control id) is accepted.
    wc.lpszMenuName = nullptr;
    ASSERT_NE(u_.RegisterClassExW(&wc), 0);
    SetLastError(0);
    EXPECT_EQ(u_.CreateWindowExW(0, L"PzM11Menu", L"", WS_OVERLAPPEDWINDOW, 0, 0, 10, 10, nullptr,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(7)), fake_hinstance_, nullptr),
              nullptr);
    EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_NOT_SUPPORTED));
    EXPECT_EQ(provider_->stats().rejected_calls, before.rejected_calls + 4u);
    HWND parent = create(L"PzM11Menu");
    ASSERT_NE(parent, nullptr);
    HWND child = u_.CreateWindowExW(0, L"PzM11Menu", L"", WS_CHILD, 0, 0, 10, 10, parent,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(7)), fake_hinstance_, nullptr);
    ASSERT_NE(child, nullptr);
    EXPECT_EQ(::GetDlgCtrlID(child), 7);
    EXPECT_EQ(provider_->stats().windows_created, before.windows_created + 2u);
}

TEST_F(WindowProviderTest, SubclassingSwapsTheGuestProcedure) {
    ASSERT_NE(register_class(L"PzM11Subclass"), 0);
    HWND h = create(L"PzM11Subclass");
    ASSERT_NE(h, nullptr);
    static std::atomic<int> sub_calls{0};
    static WNDPROC previous = nullptr;
    sub_calls = 0;
    auto sub = [](HWND hw, UINT m, WPARAM w, LPARAM l) -> LRESULT {
        if (m == WM_USER + 5) {
            sub_calls.fetch_add(1);
            return 42;
        }
        return g_u->CallWindowProcW(previous, hw, m, w, l);
    };
    previous = reinterpret_cast<WNDPROC>(
        u_.SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(static_cast<WNDPROC>(sub))));
    EXPECT_EQ(previous, &guest_proc);
    EXPECT_EQ(u_.SendMessageW(h, WM_USER + 5, 0, 0), 42);
    EXPECT_EQ(sub_calls.load(), 1);
    EXPECT_EQ(reinterpret_cast<WNDPROC>(u_.GetWindowLongPtrW(h, GWLP_WNDPROC)), static_cast<WNDPROC>(sub));
}

// The in-game overlay holds the keyboard and the mouse (input isolation): the guest's window procedure gets
// no key-down, character, mouse-move, button-down or wheel message while the input is withheld; releases and
// every other message still arrive, so nothing stays pressed.
TEST_F(WindowProviderTest, WithheldInputIsNotDeliveredToTheGuestButReleasesAndOtherMessagesAre) {
    static std::atomic<int> downs, chars, moves, button_downs, wheels, ups, button_ups, others;
    for (auto* c : {&downs, &chars, &moves, &button_downs, &wheels, &ups, &button_ups, &others}) c->store(0);
    auto proc = [](HWND hw, UINT m, WPARAM w, LPARAM l) -> LRESULT {
        switch (m) {
            case WM_KEYDOWN: downs.fetch_add(1); return 0;
            case WM_CHAR: chars.fetch_add(1); return 0;
            case WM_MOUSEMOVE: moves.fetch_add(1); return 0;
            case WM_LBUTTONDOWN: button_downs.fetch_add(1); return 0;
            case WM_MOUSEWHEEL: wheels.fetch_add(1); return 0;
            case WM_KEYUP: ups.fetch_add(1); return 0;
            case WM_LBUTTONUP: button_ups.fetch_add(1); return 0;
            case WM_USER + 9: others.fetch_add(1); return 7;
            default: break;
        }
        return g_u->DefWindowProcW(hw, m, w, l);
    };
    ASSERT_NE(register_class(L"PzM11Withheld", static_cast<WNDPROC>(proc)), 0);
    HWND h = create(L"PzM11Withheld");
    ASSERT_NE(h, nullptr);

    EXPECT_FALSE(provider_->input_withheld());
    EXPECT_EQ(u_.SendMessageW(h, WM_KEYDOWN, 'A', 0), 0);
    EXPECT_EQ(downs.load(), 1) << "open: delivered";

    provider_->set_input_withheld(true);
    EXPECT_TRUE(provider_->input_withheld());
    (void)u_.SendMessageW(h, WM_KEYDOWN, 'A', 0);
    (void)u_.SendMessageW(h, WM_CHAR, 'a', 0);
    (void)u_.SendMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(5, 5));
    (void)u_.SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(5, 5));
    (void)u_.SendMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, 120), 0);
    EXPECT_EQ(downs.load(), 1);
    EXPECT_EQ(chars.load(), 0);
    EXPECT_EQ(moves.load(), 0);
    EXPECT_EQ(button_downs.load(), 0);
    EXPECT_EQ(wheels.load(), 0);
    EXPECT_EQ(provider_->stats().input_messages_withheld, 5u);
    // Releases and unrelated messages are delivered.
    (void)u_.SendMessageW(h, WM_KEYUP, 'A', 0);
    (void)u_.SendMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(5, 5));
    EXPECT_EQ(u_.SendMessageW(h, WM_USER + 9, 0, 0), 7);
    EXPECT_EQ(ups.load(), 1);
    EXPECT_EQ(button_ups.load(), 1);
    EXPECT_EQ(others.load(), 1);
    EXPECT_EQ(provider_->stats().input_messages_withheld, 5u);

    provider_->set_input_withheld(false);
    (void)u_.SendMessageW(h, WM_KEYDOWN, 'A', 0);
    (void)u_.SendMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(6, 6));
    EXPECT_EQ(downs.load(), 2);
    EXPECT_EQ(moves.load(), 1);
}

// =================================================================================================
// Guest exit from inside a window procedure (ADR-055 exit path, verifier F8). The guest runs on an
// anchored thread; ExitProcess/ExitThread end it with exit_guest_thread(), which abandons every
// frame above the anchor (guest, provider and USER32 frames) without unwinding.
// =================================================================================================

enum class ExitPoint { Create, Close, Destroy, NestedSend, Never };

struct ExitGuest {
    const User32* u{nullptr};
    HINSTANCE hinst{nullptr};
    const wchar_t* cls{L"PzM11ExitGuest"};
    ExitPoint where{ExitPoint::Create};
    TestProcess* process{nullptr};  // Non-null: ExitProcess (requests the process exit first).
    WindowProvider* provider{nullptr};
    bool hook{false};               // Call on_guest_thread_exit() from the base frame.
    // W2B-4: call on_guest_thread_exit() from a frame 64 KiB deeper than the abandoned provider
    // frames (the runtime's notification frame is not guaranteed to lie above them).
    bool deep_hook{false};
    WindowProviderStats at_hook{};  // Stats right after the hook returned, on the ending thread.
    bool register_class{true};
    HANDLE ready{nullptr};          // Signalled once the window exists (message-loop guests).
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> returned_normally{false};
    std::atomic<int> nested_depth{0};
};

ExitGuest* g_exit = nullptr;
constexpr UINT kExitNestOuter = WM_USER + 1;
constexpr UINT kExitNestInner = WM_USER + 2;

[[noreturn]] void guest_exit(ExitGuest* g) {
    if (g->process != nullptr) {
        g->process->request_exit();  // ExitProcess: the process exit is requested, then the thread ends.
        exit_guest_thread(3u);
    }
    exit_guest_thread(4u);  // ExitThread.
}

LRESULT CALLBACK exit_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    ExitGuest* g = g_exit;
    if (m == WM_NCCREATE) {
        g->hwnd = h;
    }
    switch (g->where) {
        case ExitPoint::Create:
            if (m == WM_CREATE) guest_exit(g);
            break;
        case ExitPoint::Close:
            if (m == WM_CLOSE) guest_exit(g);
            break;
        case ExitPoint::Destroy:
            if (m == WM_DESTROY) guest_exit(g);
            break;
        case ExitPoint::NestedSend:
            if (m == kExitNestOuter) {
                g->nested_depth = 1;
                g->u->SendMessageW(h, kExitNestInner, 0, 0);  // Second level.
                return 0;
            }
            if (m == kExitNestInner) {
                g->nested_depth = 2;
                guest_exit(g);
            }
            break;
        case ExitPoint::Never:
            break;
    }
    if (m == WM_DESTROY && g->where != ExitPoint::Destroy) {
        g->u->PostQuitMessage(0);
    }
    return g->u->DefWindowProcW(h, m, w, l);
}

// A stock-style WinMain: register, create, (send/post), message loop.
void exit_guest_main(void* arg) {
    auto* g = static_cast<ExitGuest*>(arg);
    if (g->register_class) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &exit_proc;
        wc.hInstance = g->hinst;
        wc.lpszClassName = g->cls;
        if (g->u->RegisterClassExW(&wc) == 0) {
            return;
        }
    }
    HWND h = g->u->CreateWindowExW(0, g->cls, L"pz exit", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 160, 120, nullptr,
                                   nullptr, g->hinst, nullptr);
    if (h == nullptr) {
        return;
    }
    if (g->ready != nullptr) {
        SetEvent(g->ready);
    }
    if (g->where == ExitPoint::NestedSend) {
        g->u->SendMessageW(h, kExitNestOuter, 0, 0);
    } else if (g->where == ExitPoint::Close || g->where == ExitPoint::Destroy) {
        if (g->ready == nullptr) {
            g->u->PostMessageW(h, WM_CLOSE, 0, 0);
        }
    }
    MSG msg{};
    while (g->u->GetMessageW(&msg, nullptr, 0, 0) > 0) {
        g->u->TranslateMessage(&msg);
        g->u->DispatchMessageW(&msg);
    }
    g->returned_normally = true;
}

__declspec(noinline) void deep_thread_exit_hook(ExitGuest* g) {
    volatile char pad[64 * 1024];
    for (std::size_t i = 0; i < sizeof(pad); i += 4096) {
        pad[i] = 1;
    }
    g->provider->on_guest_thread_exit();
    g->at_hook = g->provider->stats();
    (void)pad[0];
}

void exit_guest_finish(void* arg, const AnchoredExit&) {
    auto* g = static_cast<ExitGuest*>(arg);
    if (g->deep_hook) {
        deep_thread_exit_hook(g);
    } else if (g->hook) {
        g->provider->on_guest_thread_exit();
        g->at_hook = g->provider->stats();
    }
}

class WindowProviderExitTest : public WindowProviderTest {
protected:
    // Runs one ExitProcess scenario on an anchored guest thread and checks everything the
    // provider must leave behind; `min_abandoned` is the number of provider frames (CreateWindowEx,
    // SendMessage, DefWindowProc, window-procedure trampolines) that were open at the exit.
    void run_exit_process(ExitPoint where, bool hook, std::uint64_t min_abandoned) {
        SCOPED_TRACE(hook ? "with on_guest_thread_exit" : "thread end only");
        process_->clear_exit();
        ExitGuest g{};
        g.u = &u_;
        g.hinst = fake_hinstance_;
        g.where = where;
        g.process = process_.get();
        g.provider = provider_.get();
        g.hook = hook;
        g_exit = &g;
        const auto before = provider_->stats();
        AnchoredExit how{};
        {
            AnchoredGuestThread t(&exit_guest_main, &g, &exit_guest_finish);
            how = t.join();
        }
        g_exit = nullptr;
        EXPECT_TRUE(how.exited);
        EXPECT_EQ(how.exit_code, 3u);
        EXPECT_FALSE(g.returned_normally.load());
        if (where == ExitPoint::NestedSend) {
            EXPECT_EQ(g.nested_depth.load(), 2);
        }
        const HWND h = g.hwnd.load();
        ASSERT_NE(h, nullptr);
        EXPECT_FALSE(::IsWindow(h));  // Destroyed on its creating thread (hook) or by the OS at thread end.

        const auto mid = provider_->stats();
        EXPECT_EQ(mid.pending_window_reservations, 0u);
        EXPECT_EQ(mid.pinned_threads, 0u);  // No State reference left in an abandoned frame.
        EXPECT_GE(mid.abandoned_frames - before.abandoned_frames, min_abandoned);
        if (hook) {
            EXPECT_EQ(mid.thread_teardowns - before.thread_teardowns, 1u);
            EXPECT_EQ(mid.live_windows, 0u);
        }

        provider_->on_guest_process_exit();
        const auto after = provider_->stats();
        EXPECT_EQ(after.live_windows, 0u);
        EXPECT_EQ(after.live_classes, 0u);
        EXPECT_EQ(after.pending_window_reservations, 0u);
        EXPECT_EQ(after.owner_threads, 0u);
        EXPECT_EQ(after.leaked_at_exit, before.leaked_at_exit);
        EXPECT_EQ(after.classes_registered, after.classes_unregistered);
        EXPECT_EQ(after.windows_created, after.windows_destroyed);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        EXPECT_FALSE(GetClassInfoExW(fake_hinstance_, g.cls, &wc));
        process_->clear_exit();
    }

    // Both variants, each on a fresh provider in this host process (exit, release, attach, run).
    void run_both(ExitPoint where, std::uint64_t min_abandoned) {
        const std::uint32_t states_with_fixture = WindowProvider::live_state_objects();
        run_exit_process(where, true, min_abandoned);
        provider_.reset();
        EXPECT_EQ(WindowProvider::live_state_objects(), states_with_fixture - 1u);  // Nothing pins it.
        attach(WindowProviderConfig{});
        run_exit_process(where, false, min_abandoned);
        provider_.reset();
        EXPECT_EQ(WindowProvider::live_state_objects(), states_with_fixture - 1u);
        attach(WindowProviderConfig{});
        // The provider is fully usable afterwards in the same host process.
        ASSERT_NE(register_class(L"PzM11AfterExit"), 0);
        HWND h = create(L"PzM11AfterExit", WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        ASSERT_NE(h, nullptr);
        log_.validate = true;
        EXPECT_EQ(pump(4), 1);
    }
};

TEST_F(WindowProviderExitTest, ExitProcessFromWmCreateDuringCreateWindowEx) {
    run_both(ExitPoint::Create, 2u);  // CreateWindowExW + trampoline(WM_CREATE).
}

TEST_F(WindowProviderExitTest, ExitProcessFromWmClose) {
    run_both(ExitPoint::Close, 1u);  // trampoline(WM_CLOSE) under the host DispatchMessage.
}

TEST_F(WindowProviderExitTest, ExitProcessFromWmDestroy) {
    run_both(ExitPoint::Destroy, 3u);  // trampoline(WM_CLOSE) + DefWindowProcW + trampoline(WM_DESTROY).
}

TEST_F(WindowProviderExitTest, ExitProcessFromANestedSendMessageTwoLevelsDeep) {
    run_both(ExitPoint::NestedSend, 4u);  // (SendMessageW + trampoline) x 2.
}

// W2B-4: on_guest_thread_exit pops every frame the thread recorded, regardless of where its own
// frame lies relative to them. Here it is called 64 KiB deeper than the abandoned CreateWindowExW
// and WM_CREATE trampoline frames; it must still release their window reservation and the State
// reference before it returns (previously it popped only frames below its own frame marker and
// left both to the thread-local destructor).
TEST_F(WindowProviderExitTest, ThreadExitHookPopsAbandonedFramesWhereverItsOwnFrameLies) {
    process_->clear_exit();
    ExitGuest g{};
    g.u = &u_;
    g.hinst = fake_hinstance_;
    g.where = ExitPoint::Create;
    g.process = process_.get();
    g.provider = provider_.get();
    g.deep_hook = true;
    g_exit = &g;
    const auto before = provider_->stats();
    AnchoredExit how{};
    {
        AnchoredGuestThread t(&exit_guest_main, &g, &exit_guest_finish);
        how = t.join();
    }
    g_exit = nullptr;
    EXPECT_TRUE(how.exited);
    EXPECT_EQ(how.exit_code, 3u);
    EXPECT_EQ(g.at_hook.pending_window_reservations, 0u);
    EXPECT_EQ(g.at_hook.pinned_threads, 0u);
    EXPECT_GE(g.at_hook.abandoned_frames - before.abandoned_frames, 2u);  // CreateWindowExW + trampoline.
    EXPECT_EQ(g.at_hook.thread_teardowns - before.thread_teardowns, 1u);
    EXPECT_EQ(g.at_hook.live_windows, 0u);
    provider_->on_guest_process_exit();
    process_->clear_exit();
}

// W2B-5(b): provider calls nested deeper than the 256-entry per-thread frame record still work.
// 160 levels of SendMessageW -> window procedure (two provider frames per level) and then
// CreateWindowExW at the bottom: previously that CreateWindowExW failed with
// ERROR_NOT_ENOUGH_QUOTA because its reservation could not be recorded on a frame.
struct DeepNest {
    const User32* u{nullptr};
    HINSTANCE hinst{nullptr};
    int target{0};
    int reached{0};
    HWND created{nullptr};
    DWORD error{0};
};
DeepNest* g_deep = nullptr;
constexpr UINT kDeepMsg = WM_USER + 40;

LRESULT CALLBACK deep_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    DeepNest* d = g_deep;
    if (m == kDeepMsg && d != nullptr) {
        const int level = static_cast<int>(w);
        d->reached = std::max(d->reached, level);
        if (level < d->target) {
            return d->u->SendMessageW(h, kDeepMsg, w + 1u, 0) + 1;
        }
        SetLastError(0);
        d->created = d->u->CreateWindowExW(0, L"PzM11DeepChild", L"deep", WS_OVERLAPPEDWINDOW, 0, 0, 40, 30, nullptr,
                                           nullptr, d->hinst, nullptr);
        d->error = GetLastError();
        return 1;
    }
    return g_u->DefWindowProcW(h, m, w, l);
}

TEST_F(WindowProviderTest, CreateWindowExWorksBeyondTheTrackedFrameDepth) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &deep_proc;
    wc.hInstance = fake_hinstance_;
    wc.lpszClassName = L"PzM11Deep";
    ASSERT_NE(u_.RegisterClassExW(&wc), 0);
    ASSERT_NE(register_class(L"PzM11DeepChild"), 0);
    HWND top = create(L"PzM11Deep");
    ASSERT_NE(top, nullptr);
    DeepNest d{};
    d.u = &u_;
    d.hinst = fake_hinstance_;
    d.target = 160;
    g_deep = &d;
    const auto before = provider_->stats();
    const LRESULT levels = u_.SendMessageW(top, kDeepMsg, 1u, 0);
    g_deep = nullptr;
    EXPECT_EQ(d.reached, 160);
    EXPECT_EQ(levels, 160);
    ASSERT_NE(d.created, nullptr) << "CreateWindowExW at nesting depth 160 failed, error " << d.error;
    EXPECT_TRUE(provider_->owns_window(d.created));
    const auto after = provider_->stats();
    EXPECT_GT(after.untracked_frames, before.untracked_frames);
    EXPECT_EQ(after.quota_rejections, before.quota_rejections);
    EXPECT_EQ(after.pending_window_reservations, 0u);
    EXPECT_EQ(after.pinned_threads, 0u);
    EXPECT_EQ(after.abandoned_frames, before.abandoned_frames);  // Deep frames are not mistaken for abandoned.
    EXPECT_TRUE(u_.DestroyWindow(d.created));
}
TEST_F(WindowProviderExitTest, ExitThreadOnASecondUiThreadLeavesTheFirstThreadWorking) {
    detach();
    WindowProviderConfig cfg{};
    cfg.max_windows = 3;  // Stale records or reservations of the ended threads would exhaust this.
    attach(cfg);
    const std::uint32_t states_with_fixture = WindowProvider::live_state_objects();
    ASSERT_NE(register_class(L"PzM11MainUi"), 0);
    HWND main_window = create(L"PzM11MainUi");
    ASSERT_NE(main_window, nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &exit_proc;
    wc.hInstance = fake_hinstance_;
    wc.lpszClassName = L"PzM11ExitGuest";
    ASSERT_NE(u_.RegisterClassExW(&wc), 0);

    // 1. ExitThread from WM_CREATE on a second thread (no per-thread hook: the thread just ends).
    ExitGuest a{};
    a.u = &u_;
    a.hinst = fake_hinstance_;
    a.where = ExitPoint::Create;
    a.provider = provider_.get();
    a.register_class = false;
    g_exit = &a;
    AnchoredExit how{};
    {
        AnchoredGuestThread t(&exit_guest_main, &a, &exit_guest_finish);
        how = t.join();
    }
    EXPECT_TRUE(how.exited);
    EXPECT_EQ(how.exit_code, 4u);
    EXPECT_FALSE(::IsWindow(a.hwnd.load()));
    EXPECT_EQ(provider_->stats().pending_window_reservations, 0u);
    EXPECT_EQ(provider_->stats().pinned_threads, 0u);

    // The first UI thread keeps working: its window, and new windows within the limit.
    EXPECT_TRUE(provider_->owns_window(main_window));
    HWND second_main = create(L"PzM11MainUi");
    ASSERT_NE(second_main, nullptr) << "records of the ended thread still count against max_windows";

    // 2. ExitThread from WM_CLOSE dispatched by the second thread's own message loop, with the
    //    per-thread exit notification.
    ExitGuest b{};
    b.u = &u_;
    b.hinst = fake_hinstance_;
    b.where = ExitPoint::Close;
    b.provider = provider_.get();
    b.hook = true;
    b.register_class = false;
    b.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_exit = &b;
    {
        AnchoredGuestThread t(&exit_guest_main, &b, &exit_guest_finish);
        ASSERT_EQ(WaitForSingleObject(b.ready, 10'000), WAIT_OBJECT_0);
        const HWND hb = b.hwnd.load();
        EXPECT_EQ(provider_->live_windows().size(), 3u);
        EXPECT_TRUE(u_.PostMessageW(hb, WM_CLOSE, 0, 0));
        how = t.join();
        EXPECT_TRUE(how.exited);
        EXPECT_FALSE(::IsWindow(hb));
    }
    CloseHandle(b.ready);
    g_exit = nullptr;
    EXPECT_EQ(provider_->stats().thread_teardowns, 1u);
    EXPECT_EQ(provider_->live_windows().size(), 2u);
    HWND third_main = create(L"PzM11MainUi");
    ASSERT_NE(third_main, nullptr);

    // The first thread's windows still paint and answer messages.
    u_.ShowWindow(main_window, SW_SHOW);
    log_.validate = true;
    EXPECT_EQ(pump(4, main_window), 1);
    EXPECT_EQ(u_.SendMessageW(main_window, WM_NULL, 0, 0), 0);

    const auto before = provider_->stats();
    provider_->on_guest_process_exit();
    const auto after = provider_->stats();
    EXPECT_EQ(after.live_windows, 0u);
    EXPECT_EQ(after.live_classes, 0u);
    EXPECT_EQ(after.leaked_at_exit, before.leaked_at_exit);
    EXPECT_EQ(after.windows_created, after.windows_destroyed);
    EXPECT_FALSE(::IsWindow(main_window));
    provider_.reset();
    EXPECT_EQ(WindowProvider::live_state_objects(), states_with_fixture - 1u);
    attach(WindowProviderConfig{});
}

TEST_F(WindowProviderTest, ExitRequestEndsAMessageLoopWhoseQueueNeverEmpties) {
    static const User32* s_u = nullptr;
    s_u = &u_;
    // A guest that re-posts a message for every message it handles keeps its queue non-empty.
    auto busy = [](HWND hw, UINT m, WPARAM w, LPARAM l) -> LRESULT {
        if (m == WM_USER + 3) {
            s_u->PostMessageW(hw, WM_USER + 3, 0, 0);
            return 0;
        }
        return s_u->DefWindowProcW(hw, m, w, l);
    };
    ASSERT_NE(register_class(L"PzM11Busy", static_cast<WNDPROC>(busy)), 0);
    HWND h = create(L"PzM11Busy");
    ASSERT_NE(h, nullptr);
    ASSERT_TRUE(u_.PostMessageW(h, WM_USER + 3, 0, 0));
    MSG msg{};
    for (int i = 0; i < 16; ++i) {  // Busy before the exit request.
        ASSERT_GT(u_.GetMessageW(&msg, nullptr, 0, 0), 0);
        u_.DispatchMessageW(&msg);
    }
    process_->request_exit();
    int iterations = 0;
    BOOL r = 0;
    while ((r = u_.GetMessageW(&msg, nullptr, 0, 0)) > 0 && iterations < 1000) {
        u_.DispatchMessageW(&msg);
        ++iterations;
    }
    EXPECT_EQ(r, FALSE);
    EXPECT_EQ(msg.message, static_cast<UINT>(WM_QUIT));
    EXPECT_EQ(iterations, 0);
    EXPECT_TRUE(u_.PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE));
    EXPECT_EQ(msg.message, static_cast<UINT>(WM_QUIT));
    process_->clear_exit();
}

TEST_F(WindowProviderTest, ExitTeardownIsBoundedWhenTheOwnerIsBlockedInAGuestCallback) {
    detach();
    WindowProviderConfig cfg{};
    cfg.cross_thread_destroy_timeout_ms = 300;
    attach(cfg);
    static HANDLE s_release = nullptr;
    static const User32* s_u = nullptr;
    s_release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s_u = &u_;
    HANDLE blocked = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    static HANDLE s_blocked = nullptr;
    s_blocked = blocked;
    auto proc = [](HWND hw, UINT m, WPARAM w, LPARAM l) -> LRESULT {
        if (m == WM_USER + 7) {
            SetEvent(s_blocked);
            WaitForSingleObject(s_release, 20'000);  // The guest blocks inside its window procedure.
            return 0;
        }
        return s_u->DefWindowProcW(hw, m, w, l);
    };
    ASSERT_NE(register_class(L"PzM11Blocked", static_cast<WNDPROC>(proc)), 0);
    HWND windows[3] = {};
    std::thread owner([&] {
        for (auto& w : windows) {
            w = create(L"PzM11Blocked");
        }
        u_.SendMessageW(windows[0], WM_USER + 7, 0, 0);
        drain_thread_messages();  // Processes the teardown requests queued meanwhile, if any.
    });
    ASSERT_EQ(WaitForSingleObject(blocked, 10'000), WAIT_OBJECT_0);
    const auto t0 = std::chrono::steady_clock::now();
    provider_->on_guest_process_exit();
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    // One timeout for the blocked owner thread, not one per window.
    EXPECT_LT(elapsed, std::chrono::milliseconds(2 * 300 + 250));
    // Reported, not silently dropped: three windows, and their class (still in use).
    EXPECT_EQ(provider_->stats().leaked_at_exit, 4u);
    SetEvent(s_release);
    owner.join();
    for (HWND w : windows) {
        EXPECT_FALSE(::IsWindow(w));  // Gone once the owner ran again or ended.
    }
    EXPECT_TRUE(::UnregisterClassW(L"PzM11Blocked", fake_hinstance_));  // Host cleanup of the reported leak.
    CloseHandle(blocked);
    CloseHandle(s_release);
    provider_.reset();
    attach(WindowProviderConfig{});
}

}  // namespace
}  // namespace pz::abi::test
