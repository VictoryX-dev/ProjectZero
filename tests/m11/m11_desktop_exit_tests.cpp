// SPDX-License-Identifier: GPL-3.0-or-later
// D-4 regression tests (independent-verification findings W2B-1, W2B-2): real guests run through
// GuestProcess + WindowProvider + DxgiBridge, several guest processes in one host process.
//
// W2B-1: a guest that calls exit() right after ExecuteCommandLists releases its D3D12 objects from
//        static destructors while the GPU still executes the frame. Without the bridge's exit
//        drain the D3D12 device singleton is left corrupted and the NEXT guest run in the same
//        host process crashes inside D3D12Core.dll.
// W2B-2: a guest that ends while still holding DXGI factory/adapter/swapchain proxies must not
//        keep the destroyed bridge's state alive.

#include <windows.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/frame_capture.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/abi/window_provider.hpp"

namespace {

using namespace pz::abi;

const std::filesystem::path kExitAppDir{PZ_M11_DESKTOP_EXIT_DIR};
constexpr const wchar_t* kExitAppExe = L"m11_desktop_exit_app.exe";

class CollectingSink final : public FrameCaptureSink {
public:
    void on_frame_captured(const FrameCapture& capture) noexcept override {
        try {
            frames.push_back(capture);
        } catch (...) {
            dropped = true;
        }
    }
    std::vector<FrameCapture> frames{};
    bool dropped{false};
};

struct GuestRun {
    std::string error{};  // Empty when the guest process ran to an exit status.
    GuestExitStatus exit{};
    DxgiBridgeCounters counters{};
    InfoQueueSnapshot info{};                  // After teardown.
    InfoQueueSnapshot info_before_teardown{};  // After run(), before teardown (as the gate takes it).
    InfoQueueSnapshot info_repeated{};         // Taken right after info_before_teardown.
    std::vector<FrameCapture> frames{};
    std::vector<std::string> debug_output{};
    bool exit_request_accepted{false};  // What request_exit returned (run_exit_app's request_exit_after).
};

// One complete guest process: fresh providers, run, teardown, providers destroyed.
// `request_exit_after` set: a host thread asks the guest process to end (GuestProcessServices::
// request_exit with exit code `request_exit_code`) that long after run() was entered.
GuestRun run_exit_app(const wchar_t* mode, std::chrono::milliseconds timeout = std::chrono::seconds{30},
                      bool storage_mode = false, std::optional<std::chrono::milliseconds> request_exit_after = {},
                      std::uint32_t request_exit_code = 0u) {
    GuestRun out{};
    auto wp = WindowProvider::create();
    if (!wp) {
        out.error = "WindowProvider::create failed";
        return out;
    }
    CollectingSink sink;
    DxgiBridgeConfig bc{};
    bc.enable_debug_layer = true;
    bc.capture.present_indices = {0u};
    bc.capture_sink = &sink;
    bc.force_storage_mode_observation = storage_mode;
    auto bridge = DxgiBridge::create(bc, wp->get());
    if (!bridge) {
        out.error = "DxgiBridge::create failed";
        return out;
    }
    GuestProcessConfig gc{};
    gc.host_package_root = kExitAppDir;
    gc.exe_relative_path = kExitAppExe;
    gc.arguments = {mode};
    gc.providers = {wp->get(), bridge->get()};
    gc.timeout = timeout;
    auto gp = GuestProcess::create(std::move(gc));
    if (!gp) {
        out.error = "GuestProcess::create failed: " + std::string{gp.error().message};
        return out;
    }
    if (auto ld = (*gp)->load(); !ld) {
        out.error = "load failed: " + ld.error().detail + " " + ld.error().module + "!" + ld.error().symbol;
        return out;
    }
    std::thread requester;
    if (request_exit_after.has_value()) {
        requester = std::thread([&gp, &out, delay = *request_exit_after, request_exit_code] {
            std::this_thread::sleep_for(delay);
            out.exit_request_accepted = (*gp)->request_exit(request_exit_code);
        });
    }
    auto st = (*gp)->run();
    if (requester.joinable()) {
        requester.join();
    }
    if (!st) {
        out.error = "run failed: " + std::string{st.error().message};
    } else {
        out.exit = *st;
    }
    out.debug_output = (*gp)->debug_output();
    out.info_before_teardown = (*bridge)->info_queue_snapshot();
    out.info_repeated = (*bridge)->info_queue_snapshot();
    (*gp)->teardown();
    out.counters = (*bridge)->counters();
    out.info = (*bridge)->info_queue_snapshot();
    out.frames = std::move(sink.frames);
    gp->reset();
    bridge->reset();
    wp->reset();
    return out;
}

bool channel_near(std::uint8_t v, int expected) {
    return std::abs(static_cast<int>(v) - expected) <= 2;
}

// The render mode draws a solid orange (1, 0.5, 0) triangle over the window centre on a
// (0, 0.2, 0.4) clear colour.
void expect_correct_frame(const FrameCapture& f, int iteration) {
    ASSERT_GT(f.width, 8u) << "iteration " << iteration;
    ASSERT_GT(f.height, 8u) << "iteration " << iteration;
    ASSERT_EQ(f.rgba8.size(), static_cast<std::size_t>(f.width) * f.height * 4u) << "iteration " << iteration;
    auto px = [&](std::uint32_t x, std::uint32_t y) {
        return &f.rgba8[(static_cast<std::size_t>(y) * f.width + x) * 4u];
    };
    const std::uint8_t* centre = px(f.width / 2u, f.height / 2u);
    EXPECT_TRUE(channel_near(centre[0], 255) && channel_near(centre[1], 128) && channel_near(centre[2], 0) && centre[3] == 255)
        << "iteration " << iteration << ": centre pixel " << int(centre[0]) << "," << int(centre[1]) << ","
        << int(centre[2]) << "," << int(centre[3]);
    const std::uint8_t* corner = px(1u, 1u);
    EXPECT_TRUE(channel_near(corner[0], 0) && channel_near(corner[1], 51) && channel_near(corner[2], 102) && corner[3] == 255)
        << "iteration " << iteration << ": corner pixel " << int(corner[0]) << "," << int(corner[1]) << ","
        << int(corner[2]) << "," << int(corner[3]);
}

class DesktopExitTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!std::filesystem::exists(kExitAppDir / kExitAppExe)) {
            FAIL() << "regression guest not built: " << (kExitAppDir / kExitAppExe).string();
        }
    }
};

// W2B-1. Each iteration: a guest exits via std::exit() after ExecuteCommandLists and before
// Present (static destructors release the D3D12 objects of the in-flight frame), then a normal
// guest renders in the same host process. Without the exit drain the second guest of the first
// pair crashes the test process (access violation in D3D12Core.dll on a debug-layer thread).
TEST_F(DesktopExitTest, ExitMidFrameWithGpuWorkInFlightThenNormalRunSucceedsTenTimes) {
    for (int i = 0; i < 10; ++i) {
        const GuestRun cut = run_exit_app(L"exit-midframe");
        ASSERT_TRUE(cut.error.empty()) << "iteration " << i << ": " << cut.error;
        ASSERT_EQ(cut.exit.reason, GuestExitReason::ExitRequested) << "iteration " << i;
        ASSERT_EQ(cut.exit.exit_code, 46u) << "iteration " << i;
        EXPECT_EQ(cut.exit.stranded_threads, 0u);
        // on_guest_exit_begin drained the swapchain's queue before the static destructors ran.
        EXPECT_GE(cut.counters.exit_drain_passes, 1u) << "iteration " << i;
        EXPECT_GE(cut.counters.exit_drained_queues, 1u) << "iteration " << i;
        EXPECT_EQ(cut.counters.exit_drain_timeouts, 0u) << "iteration " << i;
        EXPECT_EQ(cut.counters.exit_drain_failures, 0u) << "iteration " << i;
        EXPECT_EQ(cut.info.corruption, 0u) << "iteration " << i;
        EXPECT_EQ(cut.info.error, 0u) << "iteration " << i;

        const GuestRun normal = run_exit_app(L"render");
        ASSERT_TRUE(normal.error.empty()) << "iteration " << i << ": " << normal.error;
        ASSERT_EQ(normal.exit.reason, GuestExitReason::ExitRequested) << "iteration " << i;  // Return from WinMain.
        ASSERT_EQ(normal.exit.exit_code, 0u) << "iteration " << i;
        EXPECT_FALSE(normal.exit.fault.has_value());
        EXPECT_EQ(normal.counters.devices_created, 1u);
        EXPECT_EQ(normal.counters.swapchains_created, 1u);
        EXPECT_EQ(normal.counters.presents, 3u);
        EXPECT_EQ(normal.counters.captures_delivered, 1u);
        EXPECT_EQ(normal.counters.captures_skipped, 0u);
        ASSERT_TRUE(normal.info.available) << "iteration " << i;
        EXPECT_EQ(normal.info.corruption, 0u) << "iteration " << i;
        EXPECT_EQ(normal.info.error, 0u) << "iteration " << i;
        EXPECT_TRUE(normal.info.first_errors.empty()) << "iteration " << i << ": " << normal.info.first_errors.front();
        ASSERT_EQ(normal.frames.size(), 1u) << "iteration " << i;
        EXPECT_EQ(normal.frames[0].present_index, 0u);
        expect_correct_frame(normal.frames[0], i);
    }
}

// W2B-2. The guest ends while holding its factory, adapter and swapchain proxies, by each way a
// guest process can end: ExitProcess (no exit callbacks), std::exit (static destructors run but do
// not release the held references), an unhandled fault and the embedder's timeout. After teardown
// and bridge destruction no bridge state remains: the shells were re-homed to the inert state; they
// stay allocated until released (never, here) and are counted by orphaned_proxy_shells().
struct HoldingCase {
    const wchar_t* mode;
    int runs;
    GuestExitReason reason;
    std::uint32_t exit_code;  // Checked for ExitRequested only.
    std::chrono::milliseconds timeout;
};

TEST_F(DesktopExitTest, GuestEndingHoldingProxiesLeavesNoBridgeStateOnEveryExitPath) {
    const std::uint32_t states_before = DxgiBridge::live_state_objects();
    const std::uint32_t windows_before = WindowProvider::live_state_objects();
    const HoldingCase cases[] = {
        {L"exitprocess-holding", 10, GuestExitReason::ExitRequested, 45u, std::chrono::seconds{30}},
        {L"exit-holding", 10, GuestExitReason::ExitRequested, 47u, std::chrono::seconds{30}},
        {L"fault-holding", 10, GuestExitReason::UnhandledFault, 0u, std::chrono::seconds{30}},
        {L"hang-holding", 3, GuestExitReason::Timeout, 0u, std::chrono::milliseconds{1500}},
    };
    for (const HoldingCase& c : cases) {
        std::string mode;
        for (const wchar_t* s = c.mode; *s != L'\0'; ++s) {
            mode.push_back(static_cast<char>(*s));  // ASCII mode names.
        }
        for (int i = 0; i < c.runs; ++i) {
            SCOPED_TRACE(mode + " run " + std::to_string(i));
            const std::uint32_t orphans_before = DxgiBridge::orphaned_proxy_shells();
            const GuestRun run = run_exit_app(c.mode, c.timeout);
            ASSERT_TRUE(run.error.empty()) << run.error;
            ASSERT_EQ(run.exit.reason, c.reason);
            if (c.reason == GuestExitReason::ExitRequested) {
                ASSERT_EQ(run.exit.exit_code, c.exit_code);
            }
            if (c.reason == GuestExitReason::UnhandledFault) {
                ASSERT_TRUE(run.exit.fault.has_value());
                EXPECT_EQ(run.exit.fault->code, static_cast<std::uint32_t>(EXCEPTION_ACCESS_VIOLATION));
            }
            // Factory, adapter and swapchain proxies were still referenced at teardown.
            EXPECT_GE(run.counters.detached_proxy_shells, 3u);
            // Exit-begin drain (exit paths) or the drain at on_guest_process_exit (fault, timeout).
            EXPECT_GE(run.counters.exit_drained_queues, 1u);
            EXPECT_EQ(run.counters.exit_drain_timeouts, 0u);
            EXPECT_EQ(run.info.corruption, 0u);
            EXPECT_EQ(DxgiBridge::live_state_objects(), states_before);
            EXPECT_EQ(WindowProvider::live_state_objects(), windows_before);
            EXPECT_EQ(DxgiBridge::orphaned_proxy_shells(), orphans_before + run.counters.detached_proxy_shells);
        }
    }
    // A normal guest still renders correctly afterwards.
    const GuestRun normal = run_exit_app(L"render");
    ASSERT_TRUE(normal.error.empty()) << normal.error;
    ASSERT_EQ(normal.exit.exit_code, 0u);
    EXPECT_EQ(normal.info.corruption, 0u);
    EXPECT_EQ(normal.info.error, 0u);
    ASSERT_EQ(normal.frames.size(), 1u);
    expect_correct_frame(normal.frames[0], 0);
    EXPECT_EQ(DxgiBridge::live_state_objects(), states_before);
}

// A provider (or the embedder) ends the guest on the user's behalf - what closing the runtime's
// window does: a guest that would otherwise run until its time-out ends at once with the requested
// code, and leaves nothing behind.
TEST_F(DesktopExitTest, RequestExitEndsAHangingGuestWithTheRequestedCodeAndLeavesNothing) {
    const std::uint32_t states_before = DxgiBridge::live_state_objects();
    const std::uint32_t windows_before = WindowProvider::live_state_objects();
    const auto begin = std::chrono::steady_clock::now();
    const GuestRun run = run_exit_app(L"hang-holding", std::chrono::seconds{60}, false, std::chrono::milliseconds{400}, 77u);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    ASSERT_TRUE(run.error.empty()) << run.error;
    EXPECT_TRUE(run.exit_request_accepted);
    EXPECT_EQ(run.exit.reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(run.exit.exit_code, 77u);
    EXPECT_EQ(run.exit.stranded_threads, 0u);
    EXPECT_LT(elapsed, std::chrono::seconds{20});  // far below the 60 s time-out
    EXPECT_EQ(run.counters.exit_drain_timeouts, 0u);
    EXPECT_EQ(run.info.corruption, 0u);
    EXPECT_EQ(DxgiBridge::live_state_objects(), states_before);
    EXPECT_EQ(WindowProvider::live_state_objects(), windows_before);

    // A second request, after the exit was claimed, changes nothing (covered by the guest's own exit).
    const GuestRun own = run_exit_app(L"exitprocess-holding", std::chrono::seconds{30}, false, std::chrono::milliseconds{1500}, 5u);
    ASSERT_TRUE(own.error.empty()) << own.error;
    EXPECT_FALSE(own.exit_request_accepted);
    EXPECT_EQ(own.exit.reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(own.exit.exit_code, 45u);
}

// W2B-10. The guest removes the bridge's debug-layer observation through the public D3D12 API
// (UnregisterMessageCallback on cookies 0..63, SetMuteDebugOutput, deny-all storage and retrieval
// filters, ClearStoredMessages) and then makes an invalid CreateCommittedResource. Before the fix
// the snapshot reported a clean debug layer; now the loss of observation is reported in the
// snapshot taken after run() and before teardown (where the gate takes it) and stays reported.
// Parameter: storage-mode observation forced (true) or the default callback mode (false).
class DebugLayerObservationTest : public DesktopExitTest, public ::testing::WithParamInterface<bool> {};

TEST_P(DebugLayerObservationTest, ControlRunReportsTheInvalidCreationAndNoLoss) {
    const GuestRun run = run_exit_app(L"iq-control", std::chrono::seconds{30}, GetParam());
    ASSERT_TRUE(run.error.empty()) << run.error;
    ASSERT_EQ(run.exit.exit_code, 0u);
    EXPECT_EQ(run.info_before_teardown.callback_mode, !GetParam());
    EXPECT_GE(run.info_before_teardown.error, 1u);
    EXPECT_EQ(run.info_before_teardown.observation_lost, 0u);
    EXPECT_TRUE(run.info_before_teardown.observation_loss_reasons.empty());
    EXPECT_EQ(run.info.observation_lost, 0u);
}

TEST_P(DebugLayerObservationTest, NormalRunHasNoLossAndTheCanaryIsNeverCounted) {
    const GuestRun run = run_exit_app(L"render", std::chrono::seconds{30}, GetParam());
    ASSERT_TRUE(run.error.empty()) << run.error;
    ASSERT_EQ(run.exit.exit_code, 0u);
    EXPECT_EQ(run.info_before_teardown.observation_lost, 0u);
    EXPECT_EQ(run.info.observation_lost, 0u);
    EXPECT_EQ(run.info.error, 0u);
    EXPECT_EQ(run.info.corruption, 0u);
    EXPECT_EQ(run.info.pipeline_state_creations, 1u);
    EXPECT_TRUE(run.info.first_errors.empty());
    // Each snapshot sends a canary through the queue; nothing else happens between these two, so
    // any counted canary would change the counts.
    EXPECT_EQ(run.info_repeated.message, run.info_before_teardown.message);
    EXPECT_EQ(run.info_repeated.info, run.info_before_teardown.info);
    EXPECT_EQ(run.info_repeated.error, run.info_before_teardown.error);
    EXPECT_EQ(run.info_repeated.observation_lost, 0u);
    ASSERT_EQ(run.frames.size(), 1u);
    expect_correct_frame(run.frames[0], 0);
}

TEST_P(DebugLayerObservationTest, RemovingTheObservationIsDetectedBeforeTeardownAndSticky) {
    const GuestRun run = run_exit_app(L"iq-evade", std::chrono::seconds{30}, GetParam());
    ASSERT_TRUE(run.error.empty()) << run.error;
    ASSERT_EQ(run.exit.exit_code, 0u);
    EXPECT_GE(run.info_before_teardown.observation_lost, 1u)
        << "debug-layer errors counted: " << run.info_before_teardown.error;
    ASSERT_FALSE(run.info_before_teardown.observation_loss_reasons.empty());
    EXPECT_NE(run.info_before_teardown.observation_loss_reasons.front().find(GetParam() ? "storage mode" : "callback mode"),
              std::string::npos)
        << run.info_before_teardown.observation_loss_reasons.front();
    EXPECT_GE(run.info.observation_lost, 1u);  // Sticky through teardown.
    // The device singleton outlives the guest: the next guest is observed intact again.
    const GuestRun next = run_exit_app(L"iq-control", std::chrono::seconds{30}, GetParam());
    ASSERT_TRUE(next.error.empty()) << next.error;
    EXPECT_EQ(next.info_before_teardown.observation_lost, 0u);
    EXPECT_GE(next.info_before_teardown.error, 1u);
}

INSTANTIATE_TEST_SUITE_P(Modes, DebugLayerObservationTest, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& i) { return i.param ? "StorageMode" : "CallbackMode"; });
}  // namespace