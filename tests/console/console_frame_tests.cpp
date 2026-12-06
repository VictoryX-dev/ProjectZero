// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063: the console frame reaches a window. A console guest without deliberate gaps
// (console_frame_app.c) sets a frame interval, waits for its frames, draws a triangle of a different
// colour each frame and presents it with its queue's PresentX; the console runtime provider shows the
// frames in a window of its own (hidden here), captures one at the presentation boundary and calls the
// present hook for every present.

#include <gtest/gtest.h>

#include <windows.h>

#include <dxgi.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "pz/abi/console_runtime.hpp"
#include "pz/abi/frame_limiter.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/graphics/swapchain_presenter.hpp"

namespace {

using namespace pz::abi;

// What console_frame_app.c draws (its header comment).
constexpr std::uint64_t kFrames = 30u;
constexpr std::uint32_t kWidth = 320u;
constexpr std::uint32_t kHeight = 180u;
constexpr std::uint64_t kCapturedPresent = 7u;
constexpr std::uint32_t kRgba8Unorm = 28u;  // DXGI_FORMAT_R8G8B8A8_UNORM

struct Rgb {
    std::uint32_t r, g, b;
};
constexpr Rgb kClear{0x10u, 0x20u, 0x30u};
constexpr Rgb triangle_colour(std::uint64_t frame) {
    return Rgb{static_cast<std::uint32_t>(8u * frame), static_cast<std::uint32_t>(255u - 8u * frame), 0x40u};
}

class CountingHook final : public PresentHook {
public:
    std::atomic<std::uint64_t> calls{0};
    std::atomic<std::uint64_t> complete_frames{0};  // queue and swap chain given, swap chain id 1
    std::atomic<std::uint64_t> in_order{0};         // present_index equal to the call's number
    std::atomic<std::uint64_t> released{0};
    std::atomic<std::uint64_t> exits{0};
    std::atomic<std::uint64_t> after_exit{0};

    void before_present(const PresentHookFrame& frame) noexcept override {
        if (exits.load() != 0u) {
            ++after_exit;
        }
        const std::uint64_t n = calls.fetch_add(1u);
        if (frame.queue != nullptr && frame.swapchain != nullptr && frame.swapchain_id == 1u) {
            ++complete_frames;
        }
        if (frame.present_index == n) {
            ++in_order;
        }
    }
    void on_swapchain_released(std::uint32_t /*swapchain_id*/) noexcept override { ++released; }
    void on_guest_exit() noexcept override { ++exits; }
};

class KeepingSink final : public FrameCaptureSink {
public:
    std::mutex mu;
    std::vector<FrameCapture> frames;
    std::vector<std::pair<std::uint64_t, std::int32_t>> completed;  // present index, present HRESULT

    void on_frame_captured(const FrameCapture& capture) noexcept override {
        std::lock_guard lk{mu};
        try {
            frames.push_back(capture);
        } catch (...) {
        }
    }
    void on_present_completed(std::uint64_t present_index, std::uint32_t /*swapchain_id*/, std::int32_t present_hresult,
                              std::int32_t /*device_removed_reason*/) noexcept override {
        std::lock_guard lk{mu};
        try {
            completed.emplace_back(present_index, present_hresult);
        } catch (...) {
        }
    }
};

bool within_one(std::uint32_t a, std::uint32_t b) {
    return a == b || a + 1u == b || a == b + 1u;
}

// The pixel at (x, y) of a tightly packed RGBA8 capture is within one of `c`, alpha 0xff.
::testing::AssertionResult pixel_is(const FrameCapture& f, std::uint32_t x, std::uint32_t y, Rgb c) {
    const std::uint8_t* p = f.rgba8.data() + (static_cast<std::size_t>(y) * f.width + x) * 4u;
    if (within_one(p[0], c.r) && within_one(p[1], c.g) && within_one(p[2], c.b) && p[3] == 0xffu) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << "pixel (" << x << ", " << y << ") is " << +p[0] << ", " << +p[1] << ", "
                                         << +p[2] << ", " << +p[3] << "; expected " << c.r << ", " << c.g << ", " << c.b
                                         << ", 255";
}

TEST(ConsoleFrame, ConfigurationIsChecked) {
    ConsoleRuntimeConfig many{};
    for (std::uint64_t i = 0; i <= FrameCaptureConfig::kMaxPresentIndices; ++i) {
        many.capture.present_indices.push_back(i);
    }
    EXPECT_FALSE(ConsoleRuntimeProvider::create(many).has_value());
    ConsoleRuntimeConfig texts{};
    texts.max_error_texts = ConsoleRuntimeConfig::kHardMaxErrorTexts + 1u;
    EXPECT_FALSE(ConsoleRuntimeProvider::create(texts).has_value());
    ConsoleRuntimeConfig fast{};
    fast.fps_limit = 1001u;
    EXPECT_FALSE(ConsoleRuntimeProvider::create(fast).has_value());
    fast.fps_limit = 1000u;
    EXPECT_TRUE(ConsoleRuntimeProvider::create(fast).has_value());
    auto plain = ConsoleRuntimeProvider::create();
    ASSERT_TRUE(plain.has_value());
    // Nothing ran: nothing observed, nothing evaluated.
    const ConsolePresentation p = (*plain)->presentation();
    EXPECT_FALSE(p.host_device_created);
    EXPECT_EQ(p.presents_attempted, 0u);
    EXPECT_FALSE((*plain)->unreleased_host_objects().evaluated);
}

// Runs `exe_name` (console_frame_app.exe on the older queue layout, console_frame_newer_app.exe on the newer
// one) and checks everything a clean frame run has to show; `png_name` is where the captured frame is written.
static void expect_clean_frame_run(const char* exe_name, const char* png_name) {
    const std::filesystem::path dir{PZ_CONSOLE_PAYLOAD_DIR};
    if (!std::filesystem::exists(dir / exe_name)) {
        GTEST_SKIP() << exe_name << " was not built (no dxc.exe with dxil.dll at build time)";
    }
    CountingHook hook;
    KeepingSink sink;
    ConsoleRuntimeConfig cfg{};
    cfg.present_hook = &hook;
    cfg.capture.present_indices = {kCapturedPresent};
    cfg.capture_sink = &sink;
    cfg.enable_debug_layer = true;
    cfg.hidden_window = true;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());

    GuestProcessConfig gc{};
    gc.host_package_root = dir;
    gc.exe_relative_path = std::filesystem::path{exe_name}.wstring();
    gc.providers = {console->get()};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    ASSERT_TRUE(gp.has_value()) << gp.error().message;
    auto loaded = (*gp)->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().detail << " " << loaded.error().module << "!" << loaded.error().symbol;
    const auto started = std::chrono::steady_clock::now();
    auto status = (*gp)->run();
    const auto ran_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    ASSERT_TRUE(status.has_value()) << status.error().message;
    (*gp)->teardown();

    const ConsoleRuntimeCounters c = (*console)->counters();
    const ConsolePresentation p = (*console)->presentation();
    if (status->exit_code == 0x600Eu && c.device_create_refused == 1u) {
        GTEST_SKIP() << "console device refused: " << (*console)->device_refusal_reason();
    }
    std::printf("console frame: adapter \"%s\" (vendor 0x%04x, device 0x%04x, software %s); debug layer %s; "
                "swap chain %ux%u format %u, %u buffers; %llu presents (%llu occluded) in %lld ms\n",
                p.adapter_description.c_str(), p.adapter_vendor_id, p.adapter_device_id,
                p.software_adapter ? "yes" : "no", p.debug_layer_active ? "active" : "NOT active", p.swapchain_width,
                p.swapchain_height, p.swapchain_format, p.swapchain_buffers,
                static_cast<unsigned long long>(p.presents_succeeded), static_cast<unsigned long long>(p.presents_occluded),
                static_cast<long long>(ran_ms));

    EXPECT_EQ(status->reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(status->exit_code, 0u) << "0x2xx names the guest's step that failed";

    // Nothing the guest called is missing or refused.
    std::string listed;
    for (const auto& g : (*console)->unimplemented_device_methods()) {
        listed += g + "; ";
    }
    EXPECT_TRUE(listed.empty()) << listed;
    EXPECT_TRUE((*console)->unimplemented_api_queries().empty());
    EXPECT_TRUE((*console)->unimplemented_service_methods().empty());
    EXPECT_EQ(c.graphics_method_gap_calls, 0u);
    EXPECT_EQ(c.pipelines_created, 1u);
    EXPECT_EQ(c.draws_recorded, kFrames);

    // The host device, its debug layer and the output.
    EXPECT_TRUE(p.host_device_created);
    EXPECT_FALSE(p.adapter_description.empty());
    EXPECT_TRUE(p.debug_layer_requested);
    EXPECT_TRUE(p.debug_layer_active) << "the D3D12 debug layer is not available (Graphics Tools not installed?)";
    std::string errors;
    for (const auto& t : p.debug_error_texts) {
        errors += t + "\n";
    }
    EXPECT_EQ(p.debug_errors, 0u) << errors;
    EXPECT_FALSE(p.device_removed);
    EXPECT_TRUE(p.output_established) << p.output_failure;
    EXPECT_FALSE(p.window_visible);
    EXPECT_EQ(p.swapchain_width, kWidth);
    EXPECT_EQ(p.swapchain_height, kHeight);
    EXPECT_EQ(p.swapchain_format, kRgba8Unorm);
    EXPECT_EQ(p.swapchain_buffers, 3u);

    // Every frame presented, paced by the title's frame interval (a sixtieth of a second).
    EXPECT_EQ(p.presents_attempted, kFrames);
    EXPECT_EQ(p.presents_succeeded, kFrames);
    EXPECT_EQ(p.presents_failed, 0u);
    EXPECT_EQ(p.presents_refused, 0u);
    EXPECT_EQ(p.frame_interval_us, 16667u);
    // No graphics.vsync / graphics.fpsLimit configured: the host Present is made as it always was
    // (sync interval 0, no flags, no tearing swap chain) and the limiter does nothing.
    EXPECT_FALSE(p.vsync_configured);
    EXPECT_EQ(p.fps_limit, 0u);
    EXPECT_EQ(p.last_sync_interval, 0u);
    EXPECT_EQ(p.last_present_flags, 0u);
    EXPECT_EQ(p.presents_tearing, 0u);
    EXPECT_FALSE(p.swapchain_allows_tearing);
    EXPECT_EQ(p.limiter_waits, 0u);
    EXPECT_EQ(p.limiter_waited_us, 0u);
    EXPECT_EQ(p.frame_event_waits, kFrames);
    EXPECT_EQ(p.frames_begun, kFrames);
    EXPECT_EQ(p.queue_suspends, 1u);
    EXPECT_EQ(p.queue_resumes, 1u);
    EXPECT_GE(ran_ms, 450) << "30 frames at 60 per second take half a second";

    // The present hook: once per present, in order, with the host queue and swap chain; told at exit.
    EXPECT_EQ(hook.calls.load(), kFrames);
    EXPECT_EQ(hook.complete_frames.load(), kFrames);
    EXPECT_EQ(hook.in_order.load(), kFrames);
    EXPECT_EQ(hook.exits.load(), 1u);
    EXPECT_EQ(hook.released.load(), 1u);
    EXPECT_EQ(hook.after_exit.load(), 0u);
    EXPECT_EQ(p.present_hook_calls, kFrames);
    EXPECT_EQ(p.present_hook_skips, 0u);
    EXPECT_TRUE(p.present_hook_exit_notified);

    // The captured frame: the triangle in that frame's colour over the clear colour.
    EXPECT_EQ(p.captures_delivered, 1u);
    EXPECT_EQ(p.captures_skipped, 0u);
    std::lock_guard lk{sink.mu};
    ASSERT_EQ(sink.frames.size(), 1u);
    const FrameCapture& f = sink.frames[0];
    EXPECT_EQ(f.present_index, kCapturedPresent);
    EXPECT_EQ(f.swapchain_id, 1u);
    ASSERT_EQ(f.width, kWidth);
    ASSERT_EQ(f.height, kHeight);
    EXPECT_EQ(f.dxgi_format, kRgba8Unorm);
    ASSERT_EQ(f.rgba8.size(), static_cast<std::size_t>(kWidth) * kHeight * 4u);
    EXPECT_TRUE(pixel_is(f, kWidth / 2u, kHeight / 2u, triangle_colour(kCapturedPresent)));
    EXPECT_TRUE(pixel_is(f, kWidth / 2u, kHeight / 4u + 4u, triangle_colour(kCapturedPresent)));
    EXPECT_TRUE(pixel_is(f, 4u, 4u, kClear));
    EXPECT_TRUE(pixel_is(f, kWidth - 5u, kHeight - 5u, kClear));
    EXPECT_TRUE(pixel_is(f, kWidth / 2u, 4u, kClear));
    ASSERT_EQ(sink.completed.size(), 1u);
    EXPECT_EQ(sink.completed[0].first, kCapturedPresent);
    EXPECT_EQ(sink.completed[0].second, 0);

    const std::filesystem::path png = std::filesystem::path{PZ_CONSOLE_FRAME_PNG_DIR} / png_name;
    const auto saved = pz::graphics::SwapchainPresenter::save_rgba8_png(
        png.string(), f.width, f.height, f.width * 4u, std::as_bytes(std::span<const std::uint8_t>{f.rgba8}));
    EXPECT_TRUE(saved.has_value());
    std::printf("console frame: captured present %llu written to %s\n",
                static_cast<unsigned long long>(f.present_index), png.string().c_str());

    // Guest exit: everything released, nothing left alive.
    EXPECT_TRUE(p.torn_down);
    EXPECT_EQ(p.host_device_references_left, 0u);
    EXPECT_EQ(p.host_objects_abandoned, 0u);
    const HostObjectRetention kept = (*console)->unreleased_host_objects();
    EXPECT_TRUE(kept.evaluated);
    EXPECT_EQ(kept.total, 0u);
}

TEST(ConsoleFrame, CleanGuestPresentsEveryFrameToTheWindow) {
    expect_clean_frame_run("console_frame_app.exe", "console_frame_present7.png");
}

// console_frame_newer_app (console_frame_app.c with PZ_NEWER_LAYOUTS): the device created as ID3D12Device11, the
// frames presented through PresentX at the newer queue slot (0x100), Signal at 0x80, Suspend / Resume at 0xb8 / 0xc0.
TEST(ConsoleFrame, NewerQueueLayoutPresentsEveryFrameToTheWindow) {
    expect_clean_frame_run("console_frame_newer_app.exe", "console_frame_newer_present7.png");
}

// ---- graphics.vsync and graphics.fpsLimit at the console provider's host Present -------------------------

struct FrameRun {
    bool ran{false};  // false: skip, `why` says why
    std::string why;
    GuestExitReason reason{};
    std::uint32_t exit_code{0};
    ConsolePresentation p{};
    long long ran_ms{0};
};

// Runs console_frame_app.exe (30 frames) under `cfg`.
FrameRun run_frame_guest(ConsoleRuntimeConfig cfg) {
    FrameRun r;
    const std::filesystem::path dir{PZ_CONSOLE_PAYLOAD_DIR};
    if (!std::filesystem::exists(dir / "console_frame_app.exe")) {
        r.why = "console_frame_app.exe was not built (no dxc.exe with dxil.dll at build time)";
        return r;
    }
    cfg.enable_debug_layer = true;
    cfg.hidden_window = true;
    auto console = ConsoleRuntimeProvider::create(cfg);
    if (!console.has_value()) {
        r.why = "the console provider was not created";
        return r;
    }
    GuestProcessConfig gc{};
    gc.host_package_root = dir;
    gc.exe_relative_path = L"console_frame_app.exe";
    gc.providers = {console->get()};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    if (!gp.has_value() || !(*gp)->load().has_value()) {
        r.why = "the guest was not loaded";
        return r;
    }
    const auto started = std::chrono::steady_clock::now();
    auto status = (*gp)->run();
    r.ran_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    if (!status.has_value()) {
        r.why = "the guest did not run";
        return r;
    }
    (*gp)->teardown();
    r.p = (*console)->presentation();
    if (status->exit_code == 0x600Eu && (*console)->counters().device_create_refused == 1u) {
        r.why = "console device refused: " + (*console)->device_refusal_reason();
        return r;
    }
    r.reason = status->reason;
    r.exit_code = status->exit_code;
    r.ran = true;
    return r;
}

TEST(ConsoleFrame, FrameLimitHoldsPresentsBackToTheLimit) {
    ConsoleRuntimeConfig cfg{};
    cfg.fps_limit = 20u;  // 50 ms between presents; the title's own pace is 16.7 ms
    const FrameRun r = run_frame_guest(cfg);
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u);
    EXPECT_EQ(r.p.presents_succeeded, kFrames);
    EXPECT_EQ(r.p.fps_limit, 20u);
    // 29 gaps of at least 50 ms; the frame clock alone would take about half a second.
    EXPECT_GE(r.ran_ms, 1400) << "30 frames at 20 per second";
    EXPECT_LT(r.ran_ms, 6000);
    EXPECT_GE(r.p.limiter_waits, 20u);
    EXPECT_LE(r.p.limiter_waits, kFrames);
    EXPECT_GE(r.p.limiter_waited_us, 20u * 20'000u) << "the waits account for most of the run";
    EXPECT_EQ(r.p.limiter_interrupted, 0u);
    // No vsync configured: the present is the one without the setting.
    EXPECT_EQ(r.p.last_sync_interval, 0u);
    EXPECT_EQ(r.p.debug_errors, 0u);
}

// What the in-game quick settings do: a present hook changes the two settings through the
// PresentationControl while the guest runs, and the very present it was called for is already made
// with them.
class SettingsChangingHook final : public PresentHook {
public:
    explicit SettingsChangingHook(PresentationControl* control) noexcept : control_(control) {}
    std::atomic<bool> changed{false};
    std::atomic<bool> limit_accepted{false};
    std::atomic<bool> excessive_limit_refused{false};

    void before_present(const PresentHookFrame& frame) noexcept override {
        if (frame.present_index >= 9u && !changed.exchange(true)) {  // at the tenth present
            control_->set_vsync(true);
            excessive_limit_refused = !control_->set_fps_limit(PresentationControl::kMaxFpsLimit + 1u);
            limit_accepted = control_->set_fps_limit(20u);
        }
    }
    void on_swapchain_released(std::uint32_t) noexcept override {}
    void on_guest_exit() noexcept override {}

private:
    PresentationControl* control_;
};

TEST(ConsoleFrame, PresentationControlChangesVsyncAndTheFrameLimitWhileTheGuestRuns) {
    PresentationControl control;
    SettingsChangingHook hook{&control};
    ConsoleRuntimeConfig cfg{};  // nothing configured: sync interval 0, no limit
    cfg.presentation_control = &control;
    cfg.present_hook = &hook;
    const FrameRun r = run_frame_guest(cfg);
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u);
    EXPECT_EQ(r.p.presents_succeeded, kFrames);
    EXPECT_TRUE(hook.changed.load());
    EXPECT_TRUE(hook.limit_accepted.load());
    EXPECT_TRUE(hook.excessive_limit_refused.load());
    // From the tenth present on: sync interval 1 and 20 frames per second. The tenth itself is not held
    // back (a changed limit starts from the present it changed at); the twenty after it are.
    EXPECT_TRUE(r.p.vsync_configured);
    EXPECT_TRUE(r.p.vsync_enabled);
    EXPECT_EQ(r.p.last_sync_interval, 1u);
    EXPECT_EQ(r.p.last_present_flags, 0u);
    EXPECT_EQ(r.p.fps_limit, 20u);
    EXPECT_GE(r.p.limiter_waits, 14u);
    EXPECT_LE(r.p.limiter_waits, 20u);
    EXPECT_GE(r.ran_ms, 900) << "twenty gaps of 50 ms after the change";
    EXPECT_LT(r.ran_ms, 6000);
    EXPECT_EQ(r.p.limiter_interrupted, 0u);
    EXPECT_EQ(r.p.debug_errors, 0u);
}

TEST(ConsoleFrame, VsyncOnPresentsWithSyncIntervalOne) {
    ConsoleRuntimeConfig cfg{};
    cfg.vsync = true;
    const FrameRun r = run_frame_guest(cfg);
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u);
    EXPECT_TRUE(r.p.vsync_configured);
    EXPECT_TRUE(r.p.vsync_enabled);
    EXPECT_EQ(r.p.presents_succeeded, kFrames);
    EXPECT_EQ(r.p.last_sync_interval, 1u);
    EXPECT_EQ(r.p.last_present_flags, 0u);
    EXPECT_EQ(r.p.presents_tearing, 0u);
    EXPECT_FALSE(r.p.swapchain_allows_tearing);
    EXPECT_EQ(r.p.debug_errors, 0u);
}

TEST(ConsoleFrame, VsyncOffPresentsWithIntervalZeroAndTearingWhereSupported) {
    ConsoleRuntimeConfig cfg{};
    cfg.vsync = false;
    const FrameRun r = run_frame_guest(cfg);
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u);
    EXPECT_TRUE(r.p.vsync_configured);
    EXPECT_FALSE(r.p.vsync_enabled);
    EXPECT_EQ(r.p.presents_succeeded, kFrames);
    EXPECT_EQ(r.p.last_sync_interval, 0u);
    // The tearing flag is on the swap chain exactly when the factory reports support, and every present
    // then carries DXGI_PRESENT_ALLOW_TEARING; otherwise none does.
    EXPECT_EQ(r.p.swapchain_allows_tearing, r.p.tearing_supported);
    if (r.p.tearing_supported) {
        EXPECT_EQ(r.p.presents_tearing, kFrames);
        EXPECT_EQ(r.p.last_present_flags, static_cast<std::uint32_t>(DXGI_PRESENT_ALLOW_TEARING));
    } else {
        EXPECT_EQ(r.p.presents_tearing, 0u);
        EXPECT_EQ(r.p.last_present_flags, 0u);
    }
    std::printf("console frame: vsync off, tearing %s\n", r.p.tearing_supported ? "supported" : "not supported");
    EXPECT_EQ(r.p.debug_errors, 0u);
}

// The limiter itself: not limited, held back to the interval, and ended by the exit request.
TEST(FrameLimiter, WaitsOutTheIntervalAndEndsOnTheExitRequest) {
    FrameLimiter off;
    off.configure(0u);
    off.released();
    EXPECT_FALSE(off.wait(nullptr).waited);

    FrameLimiter lim;
    lim.configure(50u);  // 20 ms
    EXPECT_FALSE(lim.wait(nullptr).waited) << "nothing was presented yet";
    lim.released();
    const auto t0 = std::chrono::steady_clock::now();
    const FrameLimiter::Outcome o = lim.wait(nullptr);
    const auto took = std::chrono::steady_clock::now() - t0;
    EXPECT_TRUE(o.waited);
    EXPECT_FALSE(o.interrupted);
    EXPECT_GE(took, std::chrono::milliseconds{19});
    EXPECT_LT(took, std::chrono::milliseconds{200});
    EXPECT_GE(o.waited_for, std::chrono::milliseconds{19});
    // A present that is already late is not held back.
    std::this_thread::sleep_for(std::chrono::milliseconds{40});
    EXPECT_FALSE(lim.wait(nullptr).waited);

    // One frame per second, the exit request arrives after 100 ms: the wait ends then.
    lim.configure(1u);
    lim.released();
    HANDLE exit_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(exit_event, nullptr);
    std::thread signaller{[&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        SetEvent(exit_event);
    }};
    const auto t1 = std::chrono::steady_clock::now();
    const FrameLimiter::Outcome e = lim.wait(exit_event);
    const auto took_exit = std::chrono::steady_clock::now() - t1;
    signaller.join();
    CloseHandle(exit_event);
    EXPECT_TRUE(e.waited);
    EXPECT_TRUE(e.interrupted);
    EXPECT_LT(took_exit, std::chrono::milliseconds{700}) << "the exit request ended the second-long wait";
}

// The console output window of this process (class ProjectZeroConsoleOutput), or null.
HWND find_own_output_window() {
    HWND found = nullptr;
    for (HWND w = nullptr; (w = FindWindowExW(nullptr, w, L"ProjectZeroConsoleOutput", nullptr)) != nullptr;) {
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == GetCurrentProcessId()) {
            found = w;
            break;
        }
    }
    return found;
}

// console_frame_long_app.exe is console_frame_app.c presenting a million frames (about four and a half
// hours): nothing but the outside ends it. Closing the output window ends the guest as an exit request
// with code 0, and the run leaves nothing behind.
TEST(ConsoleFrame, ClosingTheWindowEndsTheGuest) {
    const std::filesystem::path dir{PZ_CONSOLE_PAYLOAD_DIR};
    if (!std::filesystem::exists(dir / "console_frame_long_app.exe")) {
        GTEST_SKIP() << "console_frame_long_app.exe was not built (no dxc.exe with dxil.dll at build time)";
    }
    CountingHook hook;
    ConsoleRuntimeConfig cfg{};
    cfg.present_hook = &hook;
    cfg.enable_debug_layer = true;
    cfg.hidden_window = true;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());

    GuestProcessConfig gc{};
    gc.host_package_root = dir;
    gc.exe_relative_path = L"console_frame_long_app.exe";
    gc.providers = {console->get()};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    ASSERT_TRUE(gp.has_value()) << gp.error().message;
    auto loaded = (*gp)->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().detail << " " << loaded.error().module << "!" << loaded.error().symbol;

    // The user: waits until ten frames were presented, then closes the window (once).
    std::atomic<bool> give_up{false};
    std::atomic<bool> close_posted{false};
    std::atomic<std::uint64_t> presents_at_close{0};
    std::thread user{[&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
        while (!give_up.load() && std::chrono::steady_clock::now() < deadline) {
            const std::uint64_t presented = (*console)->presentation().presents_succeeded;
            if (presented >= 10u) {
                const HWND w = find_own_output_window();
                if (w != nullptr && PostMessageW(w, WM_CLOSE, 0, 0) != FALSE) {
                    presents_at_close.store(presented);
                    close_posted.store(true);
                    return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
    }};
    const auto started = std::chrono::steady_clock::now();
    auto status = (*gp)->run();
    const auto ran_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    give_up.store(true);
    user.join();
    ASSERT_TRUE(status.has_value()) << status.error().message;
    (*gp)->teardown();

    const ConsoleRuntimeCounters c = (*console)->counters();
    const ConsolePresentation p = (*console)->presentation();
    if (status->exit_code == 0x600Eu && c.device_create_refused == 1u) {
        GTEST_SKIP() << "console device refused: " << (*console)->device_refusal_reason();
    }
    std::printf("console frame: window closed after %llu presents; the guest ended after %llu presents, %lld ms\n",
                static_cast<unsigned long long>(presents_at_close.load()),
                static_cast<unsigned long long>(p.presents_succeeded), static_cast<long long>(ran_ms));

    ASSERT_TRUE(close_posted.load()) << "the output window was not found or ten frames were not presented";
    EXPECT_EQ(status->reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(status->exit_code, 0u);
    EXPECT_LT(ran_ms, 20000) << "the guest ended by the time-out, not by the closed window";
    EXPECT_EQ(p.window_close_requests, 1u);

    // Up to the close the run was a clean one, and it stopped soon after.
    EXPECT_TRUE(p.output_established) << p.output_failure;
    std::string errors;
    for (const auto& t : p.debug_error_texts) {
        errors += t + "\n";
    }
    EXPECT_EQ(p.debug_errors, 0u) << errors;
    EXPECT_FALSE(p.device_removed);
    EXPECT_GE(p.presents_succeeded, 10u);
    EXPECT_LT(p.presents_succeeded, presents_at_close.load() + 120u) << "two seconds of frames after the close";
    EXPECT_EQ(p.presents_failed, 0u);
    EXPECT_EQ(hook.exits.load(), 1u);
    EXPECT_EQ(hook.released.load(), 1u);
    EXPECT_EQ(hook.after_exit.load(), 0u);

    // Guest exit: everything released, nothing left alive, and the window is gone.
    EXPECT_TRUE(p.torn_down);
    EXPECT_EQ(p.host_device_references_left, 0u);
    EXPECT_EQ(p.host_objects_abandoned, 0u);
    const HostObjectRetention kept = (*console)->unreleased_host_objects();
    EXPECT_TRUE(kept.evaluated);
    EXPECT_EQ(kept.total, 0u);
    EXPECT_EQ(find_own_output_window(), nullptr);
}

}  // namespace
