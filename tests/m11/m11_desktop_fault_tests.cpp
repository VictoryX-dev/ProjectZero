// SPDX-License-Identifier: GPL-3.0-or-later
// D-5 regression tests (independent-verification finding W2B-14): a guest exception inside a window
// procedure, per dispatch path, through GuestProcess + WindowProvider + DxgiBridge.
//
// Natively (Windows 11 10.0.26300, the same guest EXE run directly; measured, see the D-5 report) an
// exception that leaves a window procedure entered through a kernel callback
// (ntdll!KiUserCallbackDispatcher) never reaches the guest frames above it: the process's
// unhandled-exception filter is consulted with the original exception, then the process ends with
// STATUS_FATAL_USER_CALLBACK_EXCEPTION (0xC000041D). In the host that ended the HOST process. An
// exception leaving a window procedure called directly in user mode propagates normally.
//
// Every case: the host survives; the exit status is the native one for that path; an access
// violation keeps its original code and address in the fault record; a following normal guest
// run in the same host process succeeds; window/bridge state returns to its baseline.

#include <windows.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/abi/window_provider.hpp"

namespace {

using namespace pz::abi;

const std::filesystem::path kGuestDir{PZ_M11_DESKTOP_EXIT_DIR};
constexpr const wchar_t* kFaultExe = L"m11_desktop_fault_app.exe";
constexpr const wchar_t* kRenderExe = L"m11_desktop_exit_app.exe";

constexpr std::uint32_t kAccessViolation = 0xC0000005u;
constexpr std::uint32_t kCppException = 0xE06D7363u;
constexpr std::uint32_t kFatalUserCallback = 0xC000041Du;

struct FaultRun {
    std::string error{};
    GuestExitStatus exit{};
    std::vector<std::string> debug_output{};
    WindowProviderStats stats{};  // After teardown, before the provider is destroyed.
    DxgiBridgeCounters counters{};
    std::uint32_t window_states_after{0};  // After the providers were destroyed.
    std::uint32_t bridge_states_after{0};
};

FaultRun run_guest(const wchar_t* exe, const wchar_t* mode) {
    FaultRun out{};
    auto wp = WindowProvider::create();
    if (!wp) {
        out.error = "WindowProvider::create failed";
        return out;
    }
    DxgiBridgeConfig bc{};
    auto bridge = DxgiBridge::create(bc, wp->get());
    if (!bridge) {
        out.error = "DxgiBridge::create failed";
        return out;
    }
    GuestProcessConfig gc{};
    gc.host_package_root = kGuestDir;
    gc.exe_relative_path = exe;
    gc.arguments = {mode};
    gc.providers = {wp->get(), bridge->get()};
    gc.timeout = std::chrono::seconds{30};
    auto gp = GuestProcess::create(std::move(gc));
    if (!gp) {
        out.error = "GuestProcess::create failed: " + std::string{gp.error().message};
        return out;
    }
    if (auto ld = (*gp)->load(); !ld) {
        out.error = "load failed: " + ld.error().detail + " " + ld.error().module + "!" + ld.error().symbol;
        return out;
    }
    auto st = (*gp)->run();
    if (!st) {
        out.error = "run failed: " + std::string{st.error().message};
    } else {
        out.exit = *st;
    }
    out.debug_output = (*gp)->debug_output();
    (*gp)->teardown();
    out.stats = (*wp)->stats();
    out.counters = (*bridge)->counters();
    gp->reset();
    bridge->reset();
    wp->reset();
    out.window_states_after = WindowProvider::live_state_objects();
    out.bridge_states_after = DxgiBridge::live_state_objects();
    return out;
}

// The value of "<key>0x<hex>" in the guest's debug output, or 0.
std::uint64_t debug_hex(const std::vector<std::string>& lines, const std::string& key) {
    for (const auto& l : lines) {
        if (const auto at = l.find(key); at != std::string::npos) {
            return std::strtoull(l.c_str() + at + key.size(), nullptr, 16);
        }
    }
    return 0;
}

bool debug_contains(const std::vector<std::string>& lines, const std::string& text) {
    for (const auto& l : lines) {
        if (l.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void expect_clean_teardown(const FaultRun& r, const char* mode) {
    EXPECT_EQ(r.exit.stranded_threads, 0u) << mode;
    EXPECT_EQ(r.stats.live_windows, 0u) << mode;
    EXPECT_EQ(r.stats.live_classes, 0u) << mode;
    EXPECT_EQ(r.stats.pinned_threads, 0u) << mode;
    EXPECT_EQ(r.stats.pending_window_reservations, 0u) << mode;
    EXPECT_EQ(r.stats.owner_threads, 0u) << mode;
    EXPECT_EQ(r.stats.leaked_at_exit, 0u) << mode;
    EXPECT_EQ(r.stats.windows_created, r.stats.windows_destroyed) << mode;
    EXPECT_EQ(r.window_states_after, 0u) << mode;
    EXPECT_EQ(r.bridge_states_after, 0u) << mode;
}

// The original access violation of the guest's fault_here(): a write of address 0xBAD0 by an
// instruction inside that function (the guest reported its address before faulting).
void expect_original_access_violation(const FaultRun& r, const char* mode) {
    ASSERT_TRUE(r.exit.fault.has_value()) << mode;
    EXPECT_EQ(r.exit.fault->code, kAccessViolation) << mode;
    const std::uint64_t fn = debug_hex(r.debug_output, "pz-fault-fn=0x");
    ASSERT_NE(fn, 0u) << mode << ": the guest did not report its fault site";
    EXPECT_GE(r.exit.fault->address, fn) << mode;
    EXPECT_LT(r.exit.fault->address, fn + 64u) << mode;
    EXPECT_NE(r.exit.fault->description.find("write of address 0x000000000000BAD0"), std::string::npos)
        << mode << ": " << r.exit.fault->description;
}

// After any guest ending, the next guest process in this host process runs normally.
void expect_following_runs_succeed(const char* mode) {
    const FaultRun normal = run_guest(kFaultExe, L"normal");
    ASSERT_TRUE(normal.error.empty()) << "after " << mode << ": " << normal.error;
    EXPECT_EQ(normal.exit.reason, GuestExitReason::ExitRequested) << "after " << mode;
    EXPECT_EQ(normal.exit.exit_code, 0u) << "after " << mode;
    EXPECT_FALSE(normal.exit.fault.has_value()) << "after " << mode;
    EXPECT_EQ(normal.stats.callback_boundary_faults, 0u) << "after " << mode;
    expect_clean_teardown(normal, "normal");
}

class DesktopFaultTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!std::filesystem::exists(kGuestDir / kFaultExe)) {
            FAIL() << "regression guest not built: " << (kGuestDir / kFaultExe).string();
        }
        ASSERT_EQ(WindowProvider::live_state_objects(), 0u);
        ASSERT_EQ(DxgiBridge::live_state_objects(), 0u);
    }
};

// ---- Kernel-callback paths: an access violation ---------------------------------------------------

struct CallbackCase {
    const char* name;
    const wchar_t* mode;
};

class KernelCallbackFaultTest : public DesktopFaultTest, public ::testing::WithParamInterface<CallbackCase> {};

// Native: 0xC000041D for every path below. Before the fix the host process itself ended with
// 0xC000041D (loop-paint, setwindowpos-size, send-in-paint, create), or - for the WM_PAINT that
// headless UpdateWindow synthesizes with a same-thread SendMessage - the guest ended with the
// non-native status 0xC0000005 and a guest handler around UpdateWindow could have caught it.
TEST_P(KernelCallbackFaultTest, EndsTheGuestWithTheNativeStatusAndTheOriginalFaultHostSurvives) {
    const CallbackCase& c = GetParam();
    const FaultRun r = run_guest(kFaultExe, c.mode);
    ASSERT_TRUE(r.error.empty()) << c.name << ": " << r.error;
    EXPECT_EQ(r.exit.reason, GuestExitReason::UnhandledFault) << c.name;
    EXPECT_EQ(r.exit.exit_code, kFatalUserCallback) << c.name << " (native 0xC000041D)";
    expect_original_access_violation(r, c.name);
    EXPECT_EQ(r.stats.callback_boundary_faults, 1u) << c.name;
    EXPECT_GE(r.stats.abandoned_frames, 1u) << c.name;  // The thread ended inside the callback.
    expect_clean_teardown(r, c.name);
    expect_following_runs_succeed(c.name);
}

INSTANTIATE_TEST_SUITE_P(
    Paths, KernelCallbackFaultTest,
    ::testing::Values(CallbackCase{"UpdateWindowPaint", L"av-update-paint"},
                      CallbackCase{"QueuedPaint", L"av-loop-paint"},
                      CallbackCase{"SetWindowPosSize", L"av-setwindowpos-size"},
                      CallbackCase{"SendMessageInsideQueuedPaint", L"av-send-in-paint"},
                      CallbackCase{"CreateWindowCreate", L"av-create"}),
    [](const ::testing::TestParamInfo<CallbackCase>& info) { return std::string{info.param.name}; });

// ---- Kernel-callback path: the guest's unhandled-exception filter ---------------------------------

// The guest's SetUnhandledExceptionFilter filter sees the ORIGINAL exception (natively too: it is
// called before the process ends with 0xC000041D) and returns EXCEPTION_CONTINUE_SEARCH.
// Native: 0xC000041D. Before the fix: the host process ended with 0xC000041D.
TEST_F(DesktopFaultTest, CallbackFaultConsultsTheGuestFilterWithTheOriginalException) {
    const FaultRun r = run_guest(kFaultExe, L"av-loop-paint-uef");
    ASSERT_TRUE(r.error.empty()) << r.error;
    EXPECT_EQ(r.exit.reason, GuestExitReason::UnhandledFault);
    EXPECT_EQ(r.exit.exit_code, kFatalUserCallback);
    expect_original_access_violation(r, "av-loop-paint-uef");
    ASSERT_TRUE(r.exit.fault.has_value());
    EXPECT_EQ(debug_hex(r.debug_output, "pz-uef code=0x"), kAccessViolation);
    EXPECT_EQ(debug_hex(r.debug_output, "address=0x"), r.exit.fault->address);
    EXPECT_EQ(r.stats.callback_boundary_faults, 1u);
    expect_clean_teardown(r, "av-loop-paint-uef");
    expect_following_runs_succeed("av-loop-paint-uef");
}

// A fault that ends the guest across a callback boundary is a fatal end (W2A-9): none of the
// guest's FLS callbacks, TLS callbacks or destructors run afterwards. The control run ends normally
// and its FLS callback does run, so the absence in the fault run is a measurement.
TEST_F(DesktopFaultTest, NoGuestCodeRunsAfterACallbackFaultEndedTheGuest) {
    const auto fls_ran = [](const FaultRun& r) {
        for (const auto& line : r.debug_output) {
            if (line.find("pz-fls callback ran") != std::string::npos) {
                return true;
            }
        }
        return false;
    };
    const FaultRun control = run_guest(kFaultExe, L"normal-fls");
    ASSERT_TRUE(control.error.empty()) << control.error;
    EXPECT_EQ(control.exit.reason, GuestExitReason::ExitRequested);
    EXPECT_TRUE(fls_ran(control)) << "control: the FLS callback of a normally ending guest must run";

    const FaultRun r = run_guest(kFaultExe, L"av-loop-paint-fls");
    ASSERT_TRUE(r.error.empty()) << r.error;
    EXPECT_EQ(r.exit.reason, GuestExitReason::UnhandledFault);
    EXPECT_EQ(r.exit.exit_code, kFatalUserCallback);
    EXPECT_EQ(r.stats.callback_boundary_faults, 1u);
    EXPECT_FALSE(fls_ran(r)) << "guest code ran after the fatal end";
    expect_clean_teardown(r, "av-loop-paint-fls");
}

// A guest filter that ends the process itself (ExitProcess(0x7701)) does so, as natively
// (native exit code 0x7701). Before the fix: the host process ended with 0xC000041D.
TEST_F(DesktopFaultTest, CallbackFaultGuestFilterMayEndTheProcessItself) {
    const FaultRun r = run_guest(kFaultExe, L"av-loop-paint-uef-exit");
    ASSERT_TRUE(r.error.empty()) << r.error;
    EXPECT_EQ(r.exit.reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(r.exit.exit_code, 0x7701u);
    EXPECT_FALSE(r.exit.fault.has_value());
    EXPECT_EQ(r.stats.callback_boundary_faults, 1u);
    expect_clean_teardown(r, "av-loop-paint-uef-exit");
    expect_following_runs_succeed("av-loop-paint-uef-exit");
}

// A C++ exception on the callback path never reaches the guest's catch around its message loop.
// With a filter that returns EXCEPTION_EXECUTE_HANDLER the process ends with 0xC000041D (native
// 0xC000041D; the filter saw 0xE06D7363). Before the fix: AbortOrTerminate, exit code 3 (a
// noexcept host frame terminated the search).
TEST_F(DesktopFaultTest, CallbackCppExceptionWithExecuteHandlerFilterEndsWithTheNativeStatus) {
    const FaultRun r = run_guest(kFaultExe, L"cxx-loop-paint-uef-exec");
    ASSERT_TRUE(r.error.empty()) << r.error;
    EXPECT_EQ(r.exit.reason, GuestExitReason::UnhandledFault);
    EXPECT_EQ(r.exit.exit_code, kFatalUserCallback);
    ASSERT_TRUE(r.exit.fault.has_value());
    EXPECT_EQ(r.exit.fault->code, kCppException);
    EXPECT_EQ(debug_hex(r.debug_output, "pz-uef code=0x"), kCppException);
    EXPECT_EQ(debug_hex(r.debug_output, "address=0x"), r.exit.fault->address);
    EXPECT_EQ(r.stats.callback_boundary_faults, 1u);
    expect_clean_teardown(r, "cxx-loop-paint-uef-exec");
    expect_following_runs_succeed("cxx-loop-paint-uef-exec");
}

// Without a guest filter of its own, the guest CRT's filter terminates on a C++ exception. Native:
// 0xC0000409 (abort's fast-fail); the runtime reports the same status as AbortOrTerminate (W2A-8).
// The guest's catch around the loop is not reached.
TEST_F(DesktopFaultTest, CallbackCppExceptionIsNotCaughtAroundTheMessageLoop) {
    const FaultRun r = run_guest(kFaultExe, L"cxx-loop-paint");
    ASSERT_TRUE(r.error.empty()) << r.error;
    EXPECT_EQ(r.exit.reason, GuestExitReason::AbortOrTerminate);
    EXPECT_EQ(r.exit.exit_code, 0xC0000409u);
    EXPECT_NE(r.exit.exit_code, 60u);  // 60: the guest's catch around its loop (never natively).
    EXPECT_EQ(r.stats.callback_boundary_faults, 1u);
    expect_clean_teardown(r, "cxx-loop-paint");
    expect_following_runs_succeed("cxx-loop-paint");
}

// ---- Direct (user-mode) dispatch: unchanged, native propagation ---------------------------------

struct DirectCase {
    const char* name;
    const wchar_t* mode;
    GuestExitReason reason;
    std::uint32_t exit_code;  // Native exit code of the same EXE.
    bool access_violation_record;
};

class DirectDispatchFaultTest : public DesktopFaultTest, public ::testing::WithParamInterface<DirectCase> {};

TEST_P(DirectDispatchFaultTest, PropagatesToTheGuestFramesAsNatively) {
    const DirectCase& c = GetParam();
    const FaultRun r = run_guest(kFaultExe, c.mode);
    ASSERT_TRUE(r.error.empty()) << c.name << ": " << r.error;
    EXPECT_EQ(r.exit.reason, c.reason) << c.name;
    EXPECT_EQ(r.exit.exit_code, c.exit_code) << c.name;
    if (c.access_violation_record) {
        expect_original_access_violation(r, c.name);
    } else {
        EXPECT_FALSE(r.exit.fault.has_value()) << c.name;
    }
    EXPECT_EQ(r.stats.callback_boundary_faults, 0u) << c.name;  // No boundary on these paths.
    expect_clean_teardown(r, c.name);
    expect_following_runs_succeed(c.name);
}

INSTANTIATE_TEST_SUITE_P(
    Paths, DirectDispatchFaultTest,
    ::testing::Values(
        // Native 0xC0000005: unhandled, reaches the base frame.
        DirectCase{"PostedUnhandled", L"av-post", GuestExitReason::UnhandledFault, kAccessViolation, true},
        // Native 62: the guest's __except around DispatchMessage handles it.
        DirectCase{"PostedCaughtAroundLoop", L"av-post-caught", GuestExitReason::ExitRequested, 62u, false},
        // Native 62: same-thread SendMessage from a posted message is direct too.
        DirectCase{"SameThreadSendCaughtAroundLoop", L"av-send-caught", GuestExitReason::ExitRequested, 62u, false},
        // Native 60: C++ exception caught by try/catch around the message loop.
        DirectCase{"CppPostedCaughtAroundLoop", L"cxx-post-caught", GuestExitReason::ExitRequested, 60u, false},
        // Native 60. Before the fix: AbortOrTerminate 3 (the provider's noexcept SendMessage frame).
        DirectCase{"CppSameThreadSendCaughtAroundLoop", L"cxx-send-caught", GuestExitReason::ExitRequested, 60u,
                   false}),
    [](const ::testing::TestParamInfo<DirectCase>& info) { return std::string{info.param.name}; });

// After a callback fault, a D3D12 guest renders normally in the same host process (the bridge
// and the D3D12 device singleton are unaffected).
TEST_F(DesktopFaultTest, CallbackFaultThenD3D12GuestRendersNormally) {
    if (!std::filesystem::exists(kGuestDir / kRenderExe)) {
        FAIL() << "render guest not built: " << (kGuestDir / kRenderExe).string();
    }
    for (int i = 0; i < 3; ++i) {
        const FaultRun f = run_guest(kFaultExe, L"av-loop-paint");
        ASSERT_TRUE(f.error.empty()) << "iteration " << i << ": " << f.error;
        ASSERT_EQ(f.exit.exit_code, kFatalUserCallback) << "iteration " << i;
        const FaultRun r = run_guest(kRenderExe, L"render");
        ASSERT_TRUE(r.error.empty()) << "iteration " << i << ": " << r.error;
        EXPECT_EQ(r.exit.reason, GuestExitReason::ExitRequested) << "iteration " << i;
        EXPECT_EQ(r.exit.exit_code, 0u) << "iteration " << i;
        EXPECT_EQ(r.counters.presents, 3u) << "iteration " << i;
        expect_clean_teardown(r, "render");
    }
}

}  // namespace
