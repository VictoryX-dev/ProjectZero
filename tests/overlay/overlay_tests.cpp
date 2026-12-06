// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <span>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "pz/graphics/swapchain_presenter.hpp"
#include "pz/overlay/dialog.hpp"
#include "pz/overlay/frame_stats.hpp"
#include "pz/overlay/overlay.hpp"
#include "pz/overlay/pad_navigation.hpp"
#include "pz/overlay/quick_settings.hpp"
#include "pz/overlay/system_metrics.hpp"

using Microsoft::WRL::ComPtr;
using namespace pz::overlay;

namespace {

constexpr std::uint64_t kMs = 1'000'000ULL;

// ---------------------------------------------------------------------------------------------
// Frame statistics
// ---------------------------------------------------------------------------------------------

TEST(OverlayFrameStats, BaseAndOutputFpsWithoutFrameGeneration) {
    FrameStats stats;
    std::uint64_t t = 1'000'000'000ULL;
    for (int i = 0; i < 300; ++i) {
        stats.record(t, FrameKind::Rendered);
        t += 10 * kMs;
    }
    const std::uint64_t now = t - 10 * kMs;
    const FrameStatsSnapshot s = stats.snapshot(now);
    ASSERT_TRUE(s.has_data);
    EXPECT_NEAR(s.base_fps, 100.0, 1e-6);
    EXPECT_NEAR(s.output_fps, 100.0, 1e-6);
    EXPECT_FALSE(s.frame_generation_active);
    EXPECT_NEAR(s.last_frame_ms, 10.0, 1e-9);
    EXPECT_NEAR(s.avg_frame_ms, 10.0, 1e-6);
    EXPECT_EQ(s.total_rendered_frames, 300U);
    EXPECT_EQ(s.total_generated_frames, 0U);
}

TEST(OverlayFrameStats, FrameGenerationSeparatesBaseFromOutput) {
    FrameStats stats;
    std::uint64_t t = 5'000'000'000ULL;
    for (int i = 0; i < 200; ++i) {
        stats.record(t, FrameKind::Rendered);
        stats.record(t + 10 * kMs, FrameKind::Generated);
        t += 20 * kMs;
    }
    const std::uint64_t now = t - 10 * kMs;  // timestamp of the last generated frame
    const FrameStatsSnapshot s = stats.snapshot(now);
    ASSERT_TRUE(s.has_data);
    EXPECT_TRUE(s.frame_generation_active);
    EXPECT_NEAR(s.base_fps, 50.0, 0.6);
    EXPECT_NEAR(s.output_fps, 100.0, 1.0);
    EXPECT_NEAR(s.last_frame_ms, 10.0, 1e-9);
    EXPECT_NEAR(s.last_base_frame_ms, 20.0, 1e-9);
    EXPECT_NEAR(s.avg_base_frame_ms, 20.0, 1e-6);
    EXPECT_EQ(s.total_rendered_frames, 200U);
    EXPECT_EQ(s.total_generated_frames, 200U);
}

TEST(OverlayFrameStats, OnePercentAndPointOnePercentLows) {
    FrameStatsConfig cfg;
    cfg.lows_window_ns = 60'000'000'000ULL;
    FrameStats stats(cfg);
    // 2000 intervals: 2 x 100 ms, 18 x 60 ms, 1980 x 10 ms. The slow ones come first so that they
    // fall outside the 1 s FPS window but inside the lows window.
    std::uint64_t t = 1'000'000'000ULL;
    stats.record(t, FrameKind::Rendered);
    std::vector<std::uint64_t> intervals;
    intervals.insert(intervals.end(), 2, 100 * kMs);
    intervals.insert(intervals.end(), 18, 60 * kMs);
    intervals.insert(intervals.end(), 1980, 10 * kMs);
    for (const std::uint64_t d : intervals) {
        t += d;
        stats.record(t, FrameKind::Rendered);
    }
    const FrameStatsSnapshot s = stats.snapshot(t);
    ASSERT_TRUE(s.has_data);
    EXPECT_EQ(s.lows.sample_count, 2000U);
    EXPECT_TRUE(s.lows.valid_1pct);
    EXPECT_TRUE(s.lows.valid_0_1pct);
    // 0.1%: slowest ceil(2000 * 0.001) = 2 frames -> mean 100 ms -> 10 FPS.
    EXPECT_NEAR(s.lows.low_0_1pct_fps, 10.0, 1e-9);
    // 1%: slowest 20 frames -> (2 * 100 + 18 * 60) / 20 = 64 ms -> 15.625 FPS.
    EXPECT_NEAR(s.lows.low_1pct_fps, 1000.0 / 64.0, 1e-9);
    EXPECT_NEAR(s.base_fps, 100.0, 1e-6);
    ASSERT_EQ(s.history_frame_ms.size(), 240U);
    EXPECT_FLOAT_EQ(s.history_frame_ms.back(), 10.0F);
}

TEST(OverlayFrameStats, LowsNeedEnoughSamplesAndStaleDataIsNotReported) {
    FrameStats stats;
    std::uint64_t t = 1'000'000'000ULL;
    for (int i = 0; i < 50; ++i) {
        stats.record(t, FrameKind::Rendered);
        t += 16 * kMs;
    }
    const std::uint64_t last = t - 16 * kMs;
    FrameStatsSnapshot s = stats.snapshot(last);
    ASSERT_TRUE(s.has_data);
    EXPECT_FALSE(s.lows.valid_1pct);
    EXPECT_FALSE(s.lows.valid_0_1pct);
    // Five seconds without a frame: no stale FPS figure.
    s = stats.snapshot(last + 5'000 * kMs);
    EXPECT_FALSE(s.has_data);
    EXPECT_EQ(s.base_fps, 0.0);
    EXPECT_FALSE(FrameStats().snapshot(1).has_data);
}

TEST(OverlayFrameStats, RingIsBoundedAndTimestampsStayMonotonic) {
    FrameStatsConfig cfg;
    cfg.ring_capacity = 100;  // rounded up to 128
    FrameStats stats(cfg);
    EXPECT_EQ(stats.config().ring_capacity, 128U);
    std::uint64_t t = 1'000'000'000ULL;
    for (int i = 0; i < 1000; ++i) {
        stats.record(t, FrameKind::Rendered);
        t += 5 * kMs;
    }
    stats.record(t - 100 * kMs, FrameKind::Rendered);  // out of order: clamped, not negative
    const FrameStatsSnapshot s = stats.snapshot(t);
    EXPECT_LE(s.lows.sample_count, 128U);
    EXPECT_GE(s.last_frame_ms, 0.0);
    EXPECT_EQ(s.total_rendered_frames, 1001U);
}

// ---------------------------------------------------------------------------------------------
// System metrics
// ---------------------------------------------------------------------------------------------

TEST(OverlaySystemMetrics, WiredMetricsAreAvailableAndUnwiredAreNot) {
    EXPECT_DOUBLE_EQ(SystemMetricsConfig{}.sample_hz, 2.0);

    SystemMetricsConfig cfg;
    cfg.sample_hz = 20.0;
    SystemMetricsSnapshot s;
    {
        SystemMetricsSampler sampler(cfg);
        for (int i = 0; i < 100; ++i) {
            s = sampler.snapshot();
            if (s.sequence >= 4 && s.cpu_utilization_percent.available) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }  // destructor joins the sampling thread
    ASSERT_GE(s.sequence, 4U);

    ASSERT_TRUE(s.vram_usage_bytes.available) << s.vram_usage_bytes.note;
    ASSERT_TRUE(s.vram_budget_bytes.available) << s.vram_budget_bytes.note;
    EXPECT_GT(s.vram_budget_bytes.value, 0U);
    EXPECT_LE(s.vram_usage_bytes.value, s.vram_budget_bytes.value * 2);

    ASSERT_TRUE(s.ram_total_bytes.available);
    ASSERT_TRUE(s.ram_used_bytes.available);
    EXPECT_GT(s.ram_total_bytes.value, 1ULL << 30);
    EXPECT_LE(s.ram_used_bytes.value, s.ram_total_bytes.value);

    ASSERT_TRUE(s.process_working_set_bytes.available);
    ASSERT_TRUE(s.process_commit_bytes.available);
    EXPECT_GT(s.process_working_set_bytes.value, 1ULL << 20);
    EXPECT_GT(s.process_commit_bytes.value, 1ULL << 20);

    ASSERT_TRUE(s.cpu_utilization_percent.available) << s.cpu_utilization_percent.note;
    EXPECT_GE(s.cpu_utilization_percent.value, 0.0);
    EXPECT_LE(s.cpu_utilization_percent.value, 100.0);
    ASSERT_TRUE(s.process_cpu_percent.available) << s.process_cpu_percent.note;
    EXPECT_GE(s.process_cpu_percent.value, 0.0);
    EXPECT_LE(s.process_cpu_percent.value, 100.0);

    // GPU utilization comes from the Windows performance counters: report what this machine says.
    std::printf("[ overlay ] GPU utilization: %s (%.*s)\n",
                s.gpu_utilization_percent.available ? "available" : "unavailable",
                static_cast<int>(s.gpu_utilization_percent.note.size()), s.gpu_utilization_percent.note.data());
    if (s.gpu_utilization_percent.available) {
        EXPECT_GE(s.gpu_utilization_percent.value, 0.0);
        EXPECT_LE(s.gpu_utilization_percent.value, 100.0);
    } else {
        EXPECT_FALSE(s.gpu_utilization_percent.note.empty());
    }

    for (const Metric<double>* m : {&s.gpu_temperature_c, &s.cpu_temperature_c, &s.power_draw_w, &s.fan_rpm}) {
        EXPECT_FALSE(m->available);
        EXPECT_EQ(m->value, 0.0);
        EXPECT_EQ(m->note, "no vendor source wired");
    }
}

// ---------------------------------------------------------------------------------------------
// D3D12 render test
// ---------------------------------------------------------------------------------------------

constexpr std::uint32_t kWidth = 1600;
constexpr std::uint32_t kHeight = 900;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr std::uint8_t kClear[4] = {40, 44, 52, 255};

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12Resource> readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_RENDER_TARGET};
    HANDLE event{nullptr};
    UINT64 fence_value{0};
    bool warp{false};

    ~Gpu() {
        if (event != nullptr) {
            CloseHandle(event);
        }
    }

    bool init() {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            return false;
        }
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> a;
            if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                SUCCEEDED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
                break;
            }
        }
        if (!device) {
            ComPtr<IDXGIAdapter> warp_adapter;
            if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp_adapter))) &&
                SUCCEEDED(D3D12CreateDevice(warp_adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
                warp = true;
            }
        }
        if (!device) {
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                             IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return false;
        }
        list->Close();
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)))) {
            return false;
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = kWidth;
        rd.Height = kHeight;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = kFormat;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        const float clear_color[4] = {kClear[0] / 255.0F, kClear[1] / 255.0F, kClear[2] / 255.0F, 1.0F};
        D3D12_CLEAR_VALUE cv{};
        cv.Format = kFormat;
        std::copy(std::begin(clear_color), std::end(clear_color), cv.Color);
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   &cv, IID_PPV_ARGS(&target)))) {
            return false;
        }
        device->CreateRenderTargetView(target.Get(), nullptr, rtv_heap->GetCPUDescriptorHandleForHeapStart());

        UINT64 total = 0;
        device->GetCopyableFootprints(&rd, 0, 1, 0, &footprint, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES rp{};
        rp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd,
                                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&readback)));
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv() const { return rtv_heap->GetCPUDescriptorHandleForHeapStart(); }

    void transition(D3D12_RESOURCE_STATES to) {
        if (state == to) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = target.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = state;
        b.Transition.StateAfter = to;
        list->ResourceBarrier(1, &b);
        state = to;
    }

    ID3D12GraphicsCommandList* begin_frame() {
        allocator->Reset();
        list->Reset(allocator.Get(), nullptr);
        transition(D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float c[4] = {kClear[0] / 255.0F, kClear[1] / 255.0F, kClear[2] / 255.0F, 1.0F};
        list->ClearRenderTargetView(rtv(), c, 0, nullptr);
        return list.Get();
    }

    void submit_and_wait() {
        list->Close();
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++fence_value);
        if (fence->GetCompletedValue() < fence_value) {
            fence->SetEventOnCompletion(fence_value, event);
            WaitForSingleObject(event, INFINITE);
        }
    }

    std::vector<std::uint8_t> finish_with_readback() {
        transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = target.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        submit_and_wait();

        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kWidth) * kHeight * 4);
        std::uint8_t* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(footprint.Footprint.RowPitch) * kHeight};
        readback->Map(0, &range, reinterpret_cast<void**>(&mapped));
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            std::copy_n(mapped + static_cast<std::size_t>(y) * footprint.Footprint.RowPitch,
                        static_cast<std::size_t>(kWidth) * 4, pixels.data() + static_cast<std::size_t>(y) * kWidth * 4);
        }
        D3D12_RANGE none{0, 0};
        readback->Unmap(0, &none);
        return pixels;
    }
};

OverlayRenderTarget make_target(const Gpu& gpu) {
    OverlayRenderTarget t;
    t.rtv = gpu.rtv();
    t.width = kWidth;
    t.height = kHeight;
    t.format = kFormat;
    return t;
}

std::unique_ptr<Overlay> make_overlay(Gpu& gpu, OverlayMode mode, bool visible) {
    OverlayCreateInfo ci;
    ci.device = gpu.device.Get();
    ci.upload_queue = gpu.queue.Get();
    ci.render_target_format = kFormat;
    ci.frames_in_flight = 2;
    ci.initial_mode = mode;
    ci.initially_visible = visible;
    ci.metrics.sample_hz = 10.0;
    auto r = Overlay::create(ci);
    if (!r) {
        ADD_FAILURE() << "Overlay::create failed: " << r.error().message;
        return nullptr;
    }
    return std::move(*r);
}

// Feeds ~5 s of synthetic 60 FPS frames (30 FPS rendered + generated) ending now.
void feed_frames(Overlay& overlay, bool with_generated) {
    const std::uint64_t now = monotonic_now_ns();
    const std::uint64_t step = 16'666'667ULL;
    const int n = 300;
    for (int i = 0; i < n; ++i) {
        const std::uint64_t ts = now - static_cast<std::uint64_t>(n - 1 - i) * step;
        overlay.record_frame(ts, with_generated && (i % 2 == 1) ? FrameKind::Generated : FrameKind::Rendered);
    }
}

struct Bounds {
    std::uint32_t changed{0};
    std::uint32_t min_x{kWidth}, min_y{kHeight}, max_x{0}, max_y{0};
    std::uint32_t outside{0};  // changed pixels outside the given rectangle (with 2 px slack)
};

Bounds diff_against_clear(const std::vector<std::uint8_t>& px, const OverlayRect& rect) {
    Bounds b;
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::uint8_t* p = &px[(static_cast<std::size_t>(y) * kWidth + x) * 4];
            if (p[0] == kClear[0] && p[1] == kClear[1] && p[2] == kClear[2] && p[3] == kClear[3]) {
                continue;
            }
            ++b.changed;
            b.min_x = std::min(b.min_x, x);
            b.min_y = std::min(b.min_y, y);
            b.max_x = std::max(b.max_x, x);
            b.max_y = std::max(b.max_y, y);
            const float fx = static_cast<float>(x);
            const float fy = static_cast<float>(y);
            if (fx < rect.x - 2.0F || fy < rect.y - 2.0F || fx > rect.x + rect.width + 2.0F ||
                fy > rect.y + rect.height + 2.0F) {
                ++b.outside;
            }
        }
    }
    return b;
}

std::string write_png(const std::vector<std::uint8_t>& px, const char* name) {
    std::filesystem::create_directories(PZ_OVERLAY_TEST_OUTPUT_DIR);
    const std::string path = std::string(PZ_OVERLAY_TEST_OUTPUT_DIR) + "/" + name;
    const auto st = pz::graphics::SwapchainPresenter::save_rgba8_png(
        path, kWidth, kHeight, kWidth * 4, std::as_bytes(std::span<const std::uint8_t>(px)));
    EXPECT_TRUE(st.has_value()) << (st ? "" : std::string(st.error().message));
    return path;
}

TEST(OverlayRender, InvisibleOverlayChangesNothingAndVisibleOneDrawsOnlyInsideThePanel) {
    Gpu gpu;
    if (!gpu.init()) {
        GTEST_SKIP() << "no D3D12 device (hardware or WARP)";
    }
    std::printf("[ overlay ] D3D12 device: %s\n", gpu.warp ? "WARP" : "hardware adapter");
    auto overlay = make_overlay(gpu, OverlayMode::Detailed, false);
    ASSERT_NE(overlay, nullptr);
    feed_frames(*overlay, true);
    OverlayStatus status;
    status.render_resolution = Resolution{1280, 720};
    status.output_resolution = Resolution{1920, 1080};
    status.upscaling = "n/a-test";

    // 1. Invisible: bit-identical to the cleared target.
    {
        auto* cl = gpu.begin_frame();
        ASSERT_TRUE(overlay->render(cl, make_target(gpu), status).has_value());
        const auto px = gpu.finish_with_readback();
        const Bounds b = diff_against_clear(px, OverlayRect{});
        EXPECT_EQ(b.changed, 0U);
    }

    // 2. Detailed.
    overlay->set_visible(true);
    std::vector<std::uint8_t> detailed_px;
    OverlayRect detailed_rect;
    {
        // Let the metrics sampler deliver a couple of samples first.
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        feed_frames(*overlay, true);
        auto* cl = gpu.begin_frame();
        auto st = overlay->render(cl, make_target(gpu), status);
        ASSERT_TRUE(st.has_value()) << st.error().message;
        detailed_px = gpu.finish_with_readback();
        detailed_rect = overlay->last_panel_rect();
        ASSERT_GT(detailed_rect.width, 100.0F);
        ASSERT_GT(detailed_rect.height, 100.0F);
        const Bounds b = diff_against_clear(detailed_px, detailed_rect);
        EXPECT_GT(b.changed, 2000U) << "overlay panel did not draw";
        EXPECT_EQ(b.outside, 0U) << "pixels changed outside the overlay panel";
        // Panel content (not just the border) must be inside the panel rectangle.
        EXPECT_GE(static_cast<float>(b.min_x), detailed_rect.x - 2.0F);
        EXPECT_LE(static_cast<float>(b.max_x), detailed_rect.x + detailed_rect.width + 2.0F);
        const std::string path = write_png(detailed_px, "overlay_detailed.png");
        std::printf("[ overlay ] Detailed PNG: %s (panel %.0f,%.0f %.0fx%.0f, %u px changed)\n", path.c_str(),
                    static_cast<double>(detailed_rect.x), static_cast<double>(detailed_rect.y),
                    static_cast<double>(detailed_rect.width), static_cast<double>(detailed_rect.height), b.changed);
    }

    // 3. Developer mode draws a larger panel; Minimal a smaller one.
    overlay->set_mode(OverlayMode::Developer);
    {
        auto* cl = gpu.begin_frame();
        ASSERT_TRUE(overlay->render(cl, make_target(gpu), status).has_value());
        const auto px = gpu.finish_with_readback();
        const OverlayRect r = overlay->last_panel_rect();
        EXPECT_GT(r.height, detailed_rect.height);
        EXPECT_GT(r.width, detailed_rect.width);
        const Bounds b = diff_against_clear(px, r);
        EXPECT_GT(b.changed, 2000U);
        EXPECT_EQ(b.outside, 0U);
        const std::string path = write_png(px, "overlay_developer.png");
        std::printf("[ overlay ] Developer PNG: %s\n", path.c_str());
    }
    overlay->set_mode(OverlayMode::Minimal);
    {
        auto* cl = gpu.begin_frame();
        ASSERT_TRUE(overlay->render(cl, make_target(gpu), status).has_value());
        const auto px = gpu.finish_with_readback();
        const OverlayRect r = overlay->last_panel_rect();
        EXPECT_LT(r.height, detailed_rect.height);
        const Bounds b = diff_against_clear(px, r);
        EXPECT_GT(b.changed, 500U);
        EXPECT_EQ(b.outside, 0U);
        write_png(px, "overlay_minimal.png");
    }

    // 4. Hidden again: nothing drawn.
    overlay->toggle();
    EXPECT_FALSE(overlay->visible());
    {
        auto* cl = gpu.begin_frame();
        ASSERT_TRUE(overlay->render(cl, make_target(gpu), status).has_value());
        const auto px = gpu.finish_with_readback();
        EXPECT_EQ(diff_against_clear(px, OverlayRect{}).changed, 0U);
    }

    // 5. A wrong format is rejected, not drawn.
    overlay->set_visible(true);
    {
        auto* cl = gpu.begin_frame();
        OverlayRenderTarget t = make_target(gpu);
        t.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        EXPECT_FALSE(overlay->render(cl, t, status).has_value());
        gpu.submit_and_wait();
    }
}

// ---- appearance: position, opacity, text size -----------------------------------------------------

struct Rendered {
    std::vector<std::uint8_t> px;
    OverlayRect rect;
};

// One visible frame on the cleared target; the panel rectangle comes from the overlay itself.
Rendered render_visible_frame(Gpu& gpu, Overlay& overlay, const OverlayStatus& status) {
    Rendered r;
    auto* cl = gpu.begin_frame();
    const auto st = overlay.render(cl, make_target(gpu), status);
    EXPECT_TRUE(st.has_value()) << (st ? "" : std::string(st.error().message));
    r.px = gpu.finish_with_readback();
    r.rect = overlay.last_panel_rect();
    return r;
}

const std::uint8_t* pixel_at(const std::vector<std::uint8_t>& px, std::uint32_t x, std::uint32_t y) {
    return &px[(static_cast<std::size_t>(y) * kWidth + x) * 4];
}

// Sum over all pixels of the distance from the clear colour (how much the overlay changed).
std::uint64_t total_change(const std::vector<std::uint8_t>& px) {
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < px.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            sum += static_cast<std::uint64_t>(std::abs(static_cast<int>(px[i + static_cast<std::size_t>(c)]) -
                                                       static_cast<int>(kClear[c])));
        }
    }
    return sum;
}

TEST(OverlayAppearance, PanelSitsInTheRequestedCornerAndDrawsOnlyThere) {
    Gpu gpu;
    if (!gpu.init()) {
        GTEST_SKIP() << "no D3D12 device (hardware or WARP)";
    }
    auto overlay = make_overlay(gpu, OverlayMode::Detailed, true);
    ASSERT_NE(overlay, nullptr);
    feed_frames(*overlay, true);
    OverlayStatus status;
    status.render_resolution = Resolution{1280, 720};
    status.output_resolution = Resolution{1920, 1080};
    EXPECT_EQ(overlay->position(), OverlayPosition::TopLeft);  // the default is the schema's

    constexpr float kMargin = 16.0F;  // 1600x900 target: the height-based scale is 1.0
    struct Corner {
        OverlayPosition position;
        const char* name;
        bool right;
        bool bottom;
    };
    const Corner corners[] = {{OverlayPosition::TopLeft, "top-left", false, false},
                              {OverlayPosition::TopRight, "top-right", true, false},
                              {OverlayPosition::BottomLeft, "bottom-left", false, true},
                              {OverlayPosition::BottomRight, "bottom-right", true, true}};
    for (const Corner& c : corners) {
        overlay->set_position(c.position);
        EXPECT_EQ(overlay->position(), c.position);
        const Rendered r = render_visible_frame(gpu, *overlay, status);
        ASSERT_GT(r.rect.width, 100.0F) << c.name;
        ASSERT_GT(r.rect.height, 100.0F) << c.name;
        const float want_x = c.right ? static_cast<float>(kWidth) - kMargin - r.rect.width : kMargin;
        const float want_y = c.bottom ? static_cast<float>(kHeight) - kMargin - r.rect.height : kMargin;
        EXPECT_NEAR(r.rect.x, want_x, 1.5F) << c.name;
        EXPECT_NEAR(r.rect.y, want_y, 1.5F) << c.name;

        const Bounds b = diff_against_clear(r.px, r.rect);
        EXPECT_GT(b.changed, 2000U) << c.name << ": the panel did not draw";
        EXPECT_EQ(b.outside, 0U) << c.name << ": pixels changed outside the panel";
        // The pixels themselves are in the corner (not only the reported rectangle).
        if (c.right) {
            EXPECT_GT(b.min_x, kWidth / 2) << c.name;
            EXPECT_GE(b.max_x, kWidth - 18U) << c.name;
        } else {
            EXPECT_LT(b.max_x, kWidth / 2) << c.name;
            EXPECT_LE(b.min_x, 18U) << c.name;
        }
        if (c.bottom) {
            EXPECT_GT(b.min_y, kHeight / 2 - 100U) << c.name;
            EXPECT_GE(b.max_y, kHeight - 18U) << c.name;
        } else {
            EXPECT_LE(b.min_y, 18U) << c.name;
            EXPECT_LT(b.max_y, kHeight - 100U) << c.name;
        }
        const std::string path = write_png(r.px, (std::string("overlay_corner_") + c.name + ".png").c_str());
        std::printf("[ overlay ] corner %s PNG: %s (panel %.0f,%.0f %.0fx%.0f)\n", c.name, path.c_str(),
                    static_cast<double>(r.rect.x), static_cast<double>(r.rect.y), static_cast<double>(r.rect.width),
                    static_cast<double>(r.rect.height));
    }
}

TEST(OverlayAppearance, OpacityScalesTheAlphaOfWhatTheOverlayDraws) {
    Gpu gpu;
    if (!gpu.init()) {
        GTEST_SKIP() << "no D3D12 device (hardware or WARP)";
    }
    auto overlay = make_overlay(gpu, OverlayMode::Detailed, true);
    ASSERT_NE(overlay, nullptr);
    feed_frames(*overlay, true);
    OverlayStatus status;

    // Out-of-range values are clamped to the schema's range.
    overlay->set_opacity_percent(5);
    EXPECT_EQ(overlay->opacity_percent(), 20U);
    overlay->set_opacity_percent(500);
    EXPECT_EQ(overlay->opacity_percent(), 100U);

    // Panel background colour is (0.070, 0.074, 0.086) at alpha 0.90 times the opacity, blended
    // over the clear colour.
    const float bg[3] = {0.070F * 255.0F, 0.074F * 255.0F, 0.086F * 255.0F};
    std::uint64_t previous_change = 0;
    for (const std::uint32_t percent : {20U, 40U, 70U, 100U}) {
        overlay->set_opacity_percent(percent);
        const Rendered r = render_visible_frame(gpu, *overlay, status);
        ASSERT_GT(r.rect.width, 100.0F);
        // A background pixel in the left padding of the panel, halfway down.
        const std::uint32_t sx = static_cast<std::uint32_t>(r.rect.x) + 6U;
        const std::uint32_t sy = static_cast<std::uint32_t>(r.rect.y + r.rect.height * 0.5F);
        const std::uint8_t* p = pixel_at(r.px, sx, sy);
        const float alpha = 0.90F * static_cast<float>(percent) / 100.0F;
        for (int ch = 0; ch < 3; ++ch) {
            const float expected = alpha * bg[ch] + (1.0F - alpha) * static_cast<float>(kClear[ch]);
            EXPECT_NEAR(static_cast<float>(p[ch]), expected, 3.0F) << "opacity " << percent << " channel " << ch;
        }
        const Bounds b = diff_against_clear(r.px, r.rect);
        EXPECT_EQ(b.outside, 0U) << "opacity " << percent;
        // The less opaque, the less the frame differs from the bare target.
        const std::uint64_t change = total_change(r.px);
        EXPECT_GT(change, previous_change) << "opacity " << percent;
        previous_change = change;
        if (percent == 20U || percent == 100U) {
            write_png(r.px, percent == 20U ? "overlay_opacity_20.png" : "overlay_opacity_100.png");
        }
    }
}

TEST(OverlayAppearance, TextSizeScalesThePanelAndWhatIsDrawnInIt) {
    Gpu gpu;
    if (!gpu.init()) {
        GTEST_SKIP() << "no D3D12 device (hardware or WARP)";
    }
    auto overlay = make_overlay(gpu, OverlayMode::Minimal, true);
    ASSERT_NE(overlay, nullptr);
    feed_frames(*overlay, false);
    OverlayStatus status;

    overlay->set_text_size_percent(10);
    EXPECT_EQ(overlay->text_size_percent(), 50U);
    overlay->set_text_size_percent(900);
    EXPECT_EQ(overlay->text_size_percent(), 250U);

    // Minimal mode is 260 px wide at 100 percent (1600x900 target: the height-based scale is 1.0).
    struct Size {
        std::uint32_t percent;
        Rendered r;
        std::uint32_t changed;
    };
    std::vector<Size> sizes;
    for (const std::uint32_t percent : {50U, 100U, 200U, 250U}) {
        overlay->set_text_size_percent(percent);
        Size s{percent, render_visible_frame(gpu, *overlay, status), 0};
        const Bounds b = diff_against_clear(s.r.px, s.r.rect);
        EXPECT_EQ(b.outside, 0U) << "text size " << percent;
        s.changed = b.changed;
        EXPECT_NEAR(s.r.rect.width, 260.0F * static_cast<float>(percent) / 100.0F, 1.5F) << "text size " << percent;
        // Still on the top-left corner, its margin scaled as well.
        EXPECT_NEAR(s.r.rect.x, 16.0F * static_cast<float>(percent) / 100.0F, 1.5F) << "text size " << percent;
        if (percent == 50U || percent == 200U) {
            write_png(s.r.px, percent == 50U ? "overlay_text_size_50.png" : "overlay_text_size_200.png");
        }
        sizes.push_back(std::move(s));
    }
    const float h100 = sizes[1].r.rect.height;
    ASSERT_GT(h100, 40.0F);
    EXPECT_NEAR(sizes[0].r.rect.height / h100, 0.5F, 0.08F);
    EXPECT_NEAR(sizes[2].r.rect.height / h100, 2.0F, 0.2F);
    EXPECT_NEAR(sizes[3].r.rect.height / h100, 2.5F, 0.25F);
    // More area and more glyph pixels the larger the text.
    EXPECT_LT(sizes[0].changed, sizes[1].changed);
    EXPECT_LT(sizes[1].changed, sizes[2].changed);
    EXPECT_LT(sizes[2].changed, sizes[3].changed);
}

TEST(OverlayRender, MeasuredPerFrameCpuCost) {
    Gpu gpu;
    if (!gpu.init()) {
        GTEST_SKIP() << "no D3D12 device (hardware or WARP)";
    }
    auto overlay = make_overlay(gpu, OverlayMode::Detailed, true);
    ASSERT_NE(overlay, nullptr);
    OverlayStatus status;
    const OverlayRenderTarget target = make_target(gpu);

    constexpr int kWarmup = 30;
    constexpr int kFrames = 400;
    const auto run = [&](bool visible, bool generated) {
        overlay->set_visible(visible);
        std::uint64_t total_ns = 0;
        for (int i = 0; i < kWarmup + kFrames; ++i) {
            auto* cl = gpu.begin_frame();
            const std::uint64_t t0 = monotonic_now_ns();
            overlay->record_frame(FrameKind::Rendered);
            if (generated) {
                overlay->record_frame(FrameKind::Generated);
            }
            const auto st = overlay->render(cl, target, status);
            const std::uint64_t t1 = monotonic_now_ns();
            ASSERT_TRUE(st.has_value());
            gpu.submit_and_wait();
            if (i >= kWarmup) {
                total_ns += t1 - t0;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        std::printf("[ overlay ] CPU time of record + render per frame (%s, %s): %.1f us (avg over %d frames)\n",
                    visible ? "visible, Detailed" : "hidden", generated ? "with frame generation" : "no frame generation",
                    static_cast<double>(total_ns) / 1000.0 / kFrames, kFrames);
    };
    run(true, true);
    if (!HasFatalFailure()) {
        run(false, true);
    }
}

// ---- quick settings menu: the model (no GPU) --------------------------------------------------------

// A presenter that records what it was asked to apply; `accept` decides whether it applies it.
struct FakePresenter {
    std::vector<std::string> calls;
    bool accept{true};

    QuickSettingsPresenterControls controls(bool vsync, std::uint32_t fps) {
        QuickSettingsPresenterControls c;
        c.set_vsync = [this](bool v) {
            calls.push_back(std::string("vsync:") + (v ? "1" : "0"));
            return accept;
        };
        c.set_fps_limit = [this](std::uint32_t v) {
            calls.push_back("fps:" + std::to_string(v));
            return accept;
        };
        c.vsync = vsync;
        c.fps_limit = fps;
        return c;
    }
};

// The overlay's own settings applied to plain variables.
struct FakeOverlayState {
    bool enabled{true};
    OverlayMode mode{OverlayMode::Minimal};
    OverlayPosition position{OverlayPosition::TopLeft};
    std::uint32_t opacity{100};
    std::uint32_t text{100};

    QuickSettingsOverlayControls controls() {
        QuickSettingsOverlayControls c;
        c.set_enabled = [this](bool v) { enabled = v; return true; };
        c.set_mode = [this](OverlayMode v) { mode = v; return true; };
        c.set_position = [this](OverlayPosition v) { position = v; return true; };
        c.set_opacity_percent = [this](std::uint32_t v) { opacity = v; return true; };
        c.set_text_size_percent = [this](std::uint32_t v) { text = v; return true; };
        c.enabled = enabled;
        c.mode = mode;
        c.position = position;
        c.opacity_percent = opacity;
        c.text_size_percent = text;
        return c;
    }
};

std::size_t index_of(const QuickSettingsMenu& m, std::string_view key) {
    const auto e = m.entries();
    for (std::size_t i = 0; i < e.size(); ++i) {
        if (e[i].key == key) return i;
    }
    ADD_FAILURE() << "no entry " << key;
    return 0;
}

// Moves the selection to `key` with Up / Down presses.
void select_entry(QuickSettingsMenu& m, std::string_view key) {
    const std::size_t want = index_of(m, key);
    while (m.selected() < want) {
        ASSERT_EQ(m.handle_key(QuickSettingsKey::Down), QuickSettingsAction::Moved);
    }
    while (m.selected() > want) {
        ASSERT_EQ(m.handle_key(QuickSettingsKey::Up), QuickSettingsAction::Moved);
    }
}

TEST(OverlayQuickSettingsModel, EntriesAreOrderedWithTheSharedSchemaKeys) {
    FakePresenter fp;
    FakeOverlayState os;
    QuickSettingsMenu m(fp.controls(true, 0), os.controls());
    std::vector<std::string_view> keys;
    for (const auto& e : m.entries()) keys.push_back(e.key);
    const std::vector<std::string_view> want = {
        "graphics.fpsLimit",        "graphics.vsync",       "graphics.frameGeneration", "graphics.upscalingQuality",
        "graphics.renderScale",     "graphics.sharpness",   "audio.masterVolume",       "input.mouseSensitivity",
        "input.vibrationStrength",  "overlay.enabled",      "overlay.mode",             "overlay.position",
        "overlay.opacity",          "overlay.textSize"};
    EXPECT_EQ(keys, want);
    EXPECT_FALSE(m.open());
    EXPECT_EQ(m.selected(), 0U);
}

TEST(OverlayQuickSettingsModel, NavigationClampsAndAClosedMenuIgnoresKeys) {
    FakePresenter fp;
    FakeOverlayState os;
    QuickSettingsMenu m(fp.controls(true, 0), os.controls());
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Down), QuickSettingsAction::None);  // closed
    EXPECT_EQ(m.selected(), 0U);
    m.set_open(true);
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Up), QuickSettingsAction::None);  // clamped at the top
    EXPECT_EQ(m.selected(), 0U);
    const std::size_t n = m.entries().size();
    for (std::size_t i = 1; i < n; ++i) {
        EXPECT_EQ(m.handle_key(QuickSettingsKey::Down), QuickSettingsAction::Moved);
        EXPECT_EQ(m.selected(), i);
    }
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Down), QuickSettingsAction::None);  // clamped at the bottom
    EXPECT_EQ(m.selected(), n - 1);
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Up), QuickSettingsAction::Moved);
    EXPECT_EQ(m.selected(), n - 2);
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Escape), QuickSettingsAction::Closed);
    EXPECT_FALSE(m.open());
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Up), QuickSettingsAction::None);
    EXPECT_TRUE(fp.calls.empty());
}

TEST(OverlayQuickSettingsModel, UnsupportedEntriesAreSelectableButNeverChange) {
    FakePresenter fp;
    FakeOverlayState os;
    QuickSettingsMenu m(fp.controls(true, 60), os.controls());
    m.set_open(true);
    const char* unsupported[] = {"graphics.frameGeneration", "graphics.upscalingQuality", "graphics.renderScale",
                                 "graphics.sharpness",       "audio.masterVolume",        "input.mouseSensitivity"};
    for (const char* key : unsupported) {
        const QuickSettingEntry* e = m.find(key);
        ASSERT_NE(e, nullptr) << key;
        EXPECT_FALSE(e->supported) << key;
        EXPECT_EQ(e->note, "not supported by this runtime") << key;
        EXPECT_TRUE(e->value.empty()) << key << ": no value is shown for what cannot be applied";
        select_entry(m, key);
        EXPECT_EQ(m.selected(), index_of(m, key));
        for (const auto k : {QuickSettingsKey::Left, QuickSettingsKey::Right, QuickSettingsKey::Enter}) {
            EXPECT_EQ(m.handle_key(k), QuickSettingsAction::Unsupported) << key;
        }
        EXPECT_TRUE(m.find(key)->value.empty()) << key;
        EXPECT_FALSE(m.find(key)->supported) << key;
    }
    EXPECT_TRUE(fp.calls.empty());
    EXPECT_EQ(os.opacity, 100U);
}

TEST(OverlayQuickSettingsModel, PresenterSettingsNeedAControlAndACurrentValue) {
    FakeOverlayState os;
    {
        QuickSettingsMenu m(QuickSettingsPresenterControls{}, os.controls());
        for (const char* key : {"graphics.vsync", "graphics.fpsLimit"}) {
            ASSERT_NE(m.find(key), nullptr);
            EXPECT_FALSE(m.find(key)->supported) << key;
            EXPECT_TRUE(m.find(key)->value.empty()) << key;
        }
        // The overlay's own settings do not depend on the presenter.
        EXPECT_TRUE(m.find("overlay.opacity")->supported);
    }
    {
        FakePresenter fp;
        auto c = fp.controls(true, 0);
        c.vsync.reset();  // a setter without a current value would show a made-up value
        QuickSettingsMenu m(c, os.controls());
        EXPECT_FALSE(m.find("graphics.vsync")->supported);
        EXPECT_TRUE(m.find("graphics.fpsLimit")->supported);
    }
    {
        FakePresenter fp;
        auto c = fp.controls(true, 0);
        c.set_fps_limit = nullptr;
        QuickSettingsMenu m(c, os.controls());
        EXPECT_FALSE(m.find("graphics.fpsLimit")->supported);
        EXPECT_TRUE(m.find("graphics.vsync")->supported);
    }
    {
        QuickSettingsOverlayControls none;  // no setters: nothing of the overlay is changeable
        QuickSettingsMenu m(QuickSettingsPresenterControls{}, none);
        for (const auto& e : m.entries()) EXPECT_FALSE(e.supported) << e.key;
    }
}

TEST(OverlayQuickSettingsModel, AChangeIsShownOnlyWhenTheSinkAccepted) {
    FakePresenter fp;
    FakeOverlayState os;
    QuickSettingsMenu m(fp.controls(true, 0), os.controls());
    m.set_open(true);
    EXPECT_EQ(m.find("graphics.vsync")->value, "on");
    EXPECT_EQ(m.find("graphics.fpsLimit")->value, "unlimited");

    // Accepted: applied, then shown.
    ASSERT_EQ(m.selected(), index_of(m, "graphics.fpsLimit"));
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Changed);
    EXPECT_EQ(m.find("graphics.fpsLimit")->value, "30 FPS");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Left), QuickSettingsAction::Changed);
    EXPECT_EQ(m.find("graphics.fpsLimit")->value, "unlimited");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Left), QuickSettingsAction::None);  // clamped at the low end
    EXPECT_EQ(fp.calls, (std::vector<std::string>{"fps:30", "fps:0"}));

    // Rejected: the old value stays, the entry says the change failed.
    fp.calls.clear();
    fp.accept = false;
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Rejected);
    EXPECT_EQ(fp.calls, (std::vector<std::string>{"fps:30"}));
    EXPECT_EQ(m.find("graphics.fpsLimit")->value, "unlimited");
    EXPECT_TRUE(m.find("graphics.fpsLimit")->failed);
    EXPECT_FALSE(m.find("graphics.fpsLimit")->note.empty());
    EXPECT_TRUE(m.find("graphics.fpsLimit")->supported);  // may work later
    select_entry(m, "graphics.vsync");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Enter), QuickSettingsAction::Rejected);
    EXPECT_EQ(m.find("graphics.vsync")->value, "on");
    EXPECT_TRUE(m.find("graphics.vsync")->failed);

    // Accepted again: applied, the failure mark is gone.
    fp.accept = true;
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Enter), QuickSettingsAction::Changed);
    EXPECT_EQ(m.find("graphics.vsync")->value, "off");
    EXPECT_FALSE(m.find("graphics.vsync")->failed);
    EXPECT_TRUE(m.find("graphics.vsync")->note.empty());
    EXPECT_EQ(fp.calls, (std::vector<std::string>{"fps:30", "vsync:0", "vsync:0"}));
}

TEST(OverlayQuickSettingsModel, VibrationIsSupportedOnlyWithAControlAndACurrentValueAndAChangeIsShownOnlyWhenAccepted) {
    FakePresenter fp;
    FakeOverlayState os;
    {
        QuickSettingsMenu m(fp.controls(true, 0), os.controls());  // no input controls: not supported
        const QuickSettingEntry* e = m.find("input.vibrationStrength");
        ASSERT_NE(e, nullptr);
        EXPECT_FALSE(e->supported);
        EXPECT_TRUE(e->value.empty());
    }
    std::vector<std::uint32_t> applied;
    bool accept = true;
    QuickSettingsInputControls in;
    in.set_vibration_percent = [&](std::uint32_t v) {
        if (!accept) return false;
        applied.push_back(v);
        return true;
    };
    {
        QuickSettingsInputControls no_value = in;  // a setter without a current value would show a made-up one
        QuickSettingsMenu m(fp.controls(true, 0), os.controls(), no_value);
        EXPECT_FALSE(m.find("input.vibrationStrength")->supported);
    }
    in.vibration_percent = 100;
    QuickSettingsMenu m(fp.controls(true, 0), os.controls(), in);
    m.set_open(true);
    ASSERT_TRUE(m.find("input.vibrationStrength")->supported);
    EXPECT_EQ(m.find("input.vibrationStrength")->value, "100%");
    select_entry(m, "input.vibrationStrength");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::None);  // clamped at the top
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Left), QuickSettingsAction::Changed);
    EXPECT_EQ(m.find("input.vibrationStrength")->value, "90%");
    for (int i = 0; i < 9; ++i) EXPECT_EQ(m.handle_key(QuickSettingsKey::Left), QuickSettingsAction::Changed);
    EXPECT_EQ(m.find("input.vibrationStrength")->value, "off");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Left), QuickSettingsAction::None);
    EXPECT_EQ(applied.size(), 10u);
    EXPECT_EQ(applied.front(), 90u);
    EXPECT_EQ(applied.back(), 0u);
    accept = false;
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Rejected);
    EXPECT_EQ(m.find("input.vibrationStrength")->value, "off");  // the old value stays
    EXPECT_TRUE(m.find("input.vibrationStrength")->failed);
}

TEST(OverlayQuickSettingsModel, RangesStepClampAndKeepAValueOffTheGrid) {
    FakePresenter fp;
    FakeOverlayState os;
    os.opacity = 85;  // the schema's default: on the grid
    os.text = 105;    // off the grid: shown as it is, stepping continues from it
    QuickSettingsMenu m(fp.controls(false, 75), os.controls());
    m.set_open(true);
    EXPECT_EQ(m.find("graphics.fpsLimit")->value, "75 FPS");
    EXPECT_EQ(m.find("overlay.opacity")->value, "85%");
    EXPECT_EQ(m.find("overlay.textSize")->value, "105%");

    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Changed);
    EXPECT_EQ(m.find("graphics.fpsLimit")->value, "90 FPS");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Left), QuickSettingsAction::Changed);
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Left), QuickSettingsAction::Changed);
    EXPECT_EQ(m.find("graphics.fpsLimit")->value, "60 FPS");

    select_entry(m, "overlay.opacity");
    for (int i = 0; i < 20; ++i) (void)m.handle_key(QuickSettingsKey::Right);
    EXPECT_EQ(os.opacity, 100U);  // clamped at the schema's maximum, nothing above it is requested
    EXPECT_EQ(m.find("overlay.opacity")->value, "100%");
    for (int i = 0; i < 40; ++i) (void)m.handle_key(QuickSettingsKey::Left);
    EXPECT_EQ(os.opacity, 20U);
    EXPECT_EQ(m.find("overlay.opacity")->value, "20%");

    select_entry(m, "overlay.textSize");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Changed);
    EXPECT_EQ(os.text, 110U);
    for (int i = 0; i < 40; ++i) (void)m.handle_key(QuickSettingsKey::Right);
    EXPECT_EQ(os.text, 250U);
    for (int i = 0; i < 40; ++i) (void)m.handle_key(QuickSettingsKey::Left);
    EXPECT_EQ(os.text, 50U);
}

TEST(OverlayQuickSettingsModel, ChoicesAndTheOverlayVisibilityApplyToTheOverlay) {
    FakePresenter fp;
    FakeOverlayState os;
    QuickSettingsMenu m(fp.controls(true, 0), os.controls());
    m.set_open(true);
    select_entry(m, "overlay.enabled");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Changed);
    EXPECT_FALSE(os.enabled);
    EXPECT_EQ(m.find("overlay.enabled")->value, "off");
    // The hotkey changed it outside the menu: the menu shows the real state.
    m.sync_overlay_enabled(true);
    EXPECT_EQ(m.find("overlay.enabled")->value, "on");

    select_entry(m, "overlay.mode");
    EXPECT_EQ(m.find("overlay.mode")->value, "minimal");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Changed);
    EXPECT_EQ(os.mode, OverlayMode::Detailed);
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Enter), QuickSettingsAction::Changed);
    EXPECT_EQ(os.mode, OverlayMode::Developer);
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::None);  // clamped
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Enter), QuickSettingsAction::Changed);  // Enter wraps
    EXPECT_EQ(os.mode, OverlayMode::Minimal);

    select_entry(m, "overlay.position");
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Left), QuickSettingsAction::None);
    EXPECT_EQ(m.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Changed);
    EXPECT_EQ(os.position, OverlayPosition::TopRight);
    EXPECT_EQ(m.find("overlay.position")->value, "top-right");
    EXPECT_TRUE(fp.calls.empty());
}

// ---- quick settings menu: drawn --------------------------------------------------------------------

std::uint32_t changed_pixels(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b,
                             const OverlayRect* inside, const OverlayRect* outside_of = nullptr,
                             const OverlayRect* also_outside_of = nullptr) {
    std::uint32_t n = 0;
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kWidth + x) * 4;
            if (std::equal(a.begin() + static_cast<std::ptrdiff_t>(i), a.begin() + static_cast<std::ptrdiff_t>(i) + 4,
                           b.begin() + static_cast<std::ptrdiff_t>(i))) {
                continue;
            }
            const float fx = static_cast<float>(x);
            const float fy = static_cast<float>(y);
            const auto in = [&](const OverlayRect* r) {
                return fx >= r->x - 2.0F && fy >= r->y - 2.0F && fx <= r->x + r->width + 2.0F &&
                       fy <= r->y + r->height + 2.0F;
            };
            if (inside != nullptr && !in(inside)) continue;
            if (outside_of != nullptr && in(outside_of)) continue;
            if (also_outside_of != nullptr && in(also_outside_of)) continue;
            ++n;
        }
    }
    return n;
}

Rendered render_with_menu(Gpu& gpu, Overlay& overlay, const OverlayStatus& status, const QuickSettingsMenu* menu) {
    Rendered r;
    auto* cl = gpu.begin_frame();
    const auto st = overlay.render(cl, make_target(gpu), status, menu);
    EXPECT_TRUE(st.has_value()) << (st ? "" : std::string(st.error().message));
    r.px = gpu.finish_with_readback();
    r.rect = overlay.last_menu_rect();
    return r;
}

TEST(OverlayQuickSettingsRender, AnOpenMenuDrawsInsideItsRectangleAndTheSelectionIsHighlighted) {
    Gpu gpu;
    if (!gpu.init()) {
        GTEST_SKIP() << "no D3D12 device (hardware or WARP)";
    }
    auto overlay = make_overlay(gpu, OverlayMode::Minimal, true);
    ASSERT_NE(overlay, nullptr);
    feed_frames(*overlay, false);
    FakePresenter fp;
    QuickSettingsMenu menu(fp.controls(true, 0), overlay->overlay_controls());
    OverlayStatus status;

    // Closed menu: the monitor panel only; the menu leaves no rectangle.
    const Rendered closed = render_with_menu(gpu, *overlay, status, &menu);
    const OverlayRect monitor = overlay->last_panel_rect();
    EXPECT_EQ(closed.rect.width, 0.0F);
    ASSERT_GT(monitor.width, 100.0F);

    menu.set_open(true);
    const Rendered open = render_with_menu(gpu, *overlay, status, &menu);
    const OverlayRect rect = open.rect;
    ASSERT_GT(rect.width, 300.0F);
    ASSERT_GT(rect.height, 200.0F);
    // The panel is separate from the monitor panel and centred on the target.
    EXPECT_NEAR(rect.x + rect.width * 0.5F, static_cast<float>(kWidth) * 0.5F, 2.0F);
    EXPECT_NEAR(rect.y + rect.height * 0.5F, static_cast<float>(kHeight) * 0.5F, 2.0F);
    EXPECT_EQ(overlay->last_panel_rect().x, monitor.x);
    const bool overlap = rect.x < monitor.x + monitor.width && monitor.x < rect.x + rect.width &&
                         rect.y < monitor.y + monitor.height && monitor.y < rect.y + rect.height;
    EXPECT_FALSE(overlap);
    // Open differs from closed inside the menu's rectangle and nowhere else.
    EXPECT_GT(changed_pixels(closed.px, open.px, &rect), 5000U);
    EXPECT_EQ(changed_pixels(closed.px, open.px, nullptr, &rect, &monitor), 0U);
    write_png(open.px, "overlay_quick_settings.png");

    // Moving the selection changes pixels inside the rectangle (the highlighted row) only.
    ASSERT_EQ(menu.handle_key(QuickSettingsKey::Down), QuickSettingsAction::Moved);
    const Rendered moved = render_with_menu(gpu, *overlay, status, &menu);
    EXPECT_GT(changed_pixels(open.px, moved.px, &rect), 1000U);
    EXPECT_EQ(changed_pixels(open.px, moved.px, nullptr, &rect, &monitor), 0U);

    // A change that was applied is drawn (the value text changes inside the rectangle).
    ASSERT_EQ(menu.handle_key(QuickSettingsKey::Enter), QuickSettingsAction::Changed);  // vsync off
    const Rendered changed = render_with_menu(gpu, *overlay, status, &menu);
    EXPECT_GT(changed_pixels(moved.px, changed.px, &rect), 20U);
    EXPECT_EQ(changed_pixels(moved.px, changed.px, nullptr, &rect, &monitor), 0U);

    // A greyed, unsupported row selected: still drawn, still nothing outside the rectangle.
    while (menu.selected() < index_of(menu, "graphics.frameGeneration")) (void)menu.handle_key(QuickSettingsKey::Down);
    const Rendered greyed = render_with_menu(gpu, *overlay, status, &menu);
    EXPECT_GT(changed_pixels(changed.px, greyed.px, &rect), 1000U);
    EXPECT_EQ(changed_pixels(changed.px, greyed.px, nullptr, &rect, &monitor), 0U);
    write_png(greyed.px, "overlay_quick_settings_unsupported_selected.png");
}

TEST(OverlayQuickSettingsRender, TheMenuAloneIsDrawnWhenTheMonitorIsHiddenAndChangesReachTheOverlay) {
    Gpu gpu;
    if (!gpu.init()) {
        GTEST_SKIP() << "no D3D12 device (hardware or WARP)";
    }
    auto overlay = make_overlay(gpu, OverlayMode::Minimal, false);
    ASSERT_NE(overlay, nullptr);
    FakePresenter fp;
    QuickSettingsMenu menu(fp.controls(true, 0), overlay->overlay_controls());
    OverlayStatus status;

    // Hidden overlay, closed menu: bit-identical to the cleared target.
    const Rendered none = render_with_menu(gpu, *overlay, status, &menu);
    EXPECT_EQ(diff_against_clear(none.px, OverlayRect{}).changed, 0U);

    // Open menu on a hidden overlay: only the menu is drawn.
    menu.set_open(true);
    const Rendered only_menu = render_with_menu(gpu, *overlay, status, &menu);
    ASSERT_GT(only_menu.rect.width, 300.0F);
    const Bounds b = diff_against_clear(only_menu.px, only_menu.rect);
    EXPECT_GT(b.changed, 5000U);
    EXPECT_EQ(b.outside, 0U);

    // The overlay's own entries act on the Overlay itself.
    select_entry(menu, "overlay.opacity");
    ASSERT_EQ(menu.handle_key(QuickSettingsKey::Left), QuickSettingsAction::Changed);
    EXPECT_EQ(overlay->opacity_percent(), 95U);
    select_entry(menu, "overlay.position");
    ASSERT_EQ(menu.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Changed);
    EXPECT_EQ(overlay->position(), OverlayPosition::TopRight);
    select_entry(menu, "overlay.mode");
    ASSERT_EQ(menu.handle_key(QuickSettingsKey::Right), QuickSettingsAction::Changed);
    EXPECT_EQ(overlay->mode(), OverlayMode::Detailed);
    EXPECT_FALSE(overlay->visible());
    // Turning the monitor on from the menu draws it next to the menu.
    select_entry(menu, "overlay.enabled");
    ASSERT_EQ(menu.handle_key(QuickSettingsKey::Enter), QuickSettingsAction::Changed);
    EXPECT_TRUE(overlay->visible());
    feed_frames(*overlay, false);
    const Rendered both = render_with_menu(gpu, *overlay, status, &menu);
    EXPECT_GT(overlay->last_panel_rect().width, 100.0F);
    EXPECT_GT(both.rect.width, 300.0F);
    // And off again: the monitor is gone, the menu stays.
    ASSERT_EQ(menu.handle_key(QuickSettingsKey::Enter), QuickSettingsAction::Changed);
    EXPECT_FALSE(overlay->visible());
    const Rendered menu_only = render_with_menu(gpu, *overlay, status, &menu);
    EXPECT_GT(menu_only.rect.width, 300.0F);
    EXPECT_EQ(diff_against_clear(menu_only.px, menu_only.rect).outside, 0U);

    // Closed again: nothing is drawn.
    menu.set_open(false);
    const Rendered after = render_with_menu(gpu, *overlay, status, &menu);
    EXPECT_EQ(diff_against_clear(after.px, OverlayRect{}).changed, 0U);
}

// ---------------------------------------------------------------------------------------------
// Controller navigation and dialogs (models; no GPU)
// ---------------------------------------------------------------------------------------------

namespace hb = pz::abi::host_pad_button;
using pz::abi::HostGamepadState;

HostGamepadState pad(std::uint16_t buttons, std::int16_t lx = 0, std::int16_t ly = 0) {
    HostGamepadState p;
    p.buttons = buttons;
    p.left_x = lx;
    p.left_y = ly;
    return p;
}

TEST(OverlayPadNavigator, TheChordNeedsAllFourButtonsAndFiresOnceOnTheFourthPress) {
    PadNavigator nav;
    EXPECT_EQ(kOverlayPadChord, hb::kLeftShoulder | hb::kRightShoulder | hb::kBack | hb::kStart);
    HostGamepadState p = pad(hb::kLeftShoulder | hb::kRightShoulder | hb::kBack);
    EXPECT_FALSE(nav.update(&p, 0, false).chord);  // three of four
    p.buttons |= hb::kStart;
    EXPECT_TRUE(nav.update(&p, 10, false).chord);
    EXPECT_FALSE(nav.update(&p, 20, false).chord) << "held: no second edge";
    p.buttons = hb::kLeftShoulder | hb::kRightShoulder | hb::kBack;  // one let go, then pressed again
    EXPECT_FALSE(nav.update(&p, 30, false).chord);
    p.buttons |= hb::kStart;
    EXPECT_TRUE(nav.update(&p, 40, false).chord);
    // Any one of them plus the face buttons is not the chord.
    PadNavigator other;
    HostGamepadState q = pad(hb::kLeftShoulder | hb::kRightShoulder | hb::kA | hb::kB);
    EXPECT_FALSE(other.update(&q, 0, false).chord);
}

TEST(OverlayPadNavigator, ADpadPressMovesOnceThenRepeatsAfterTheDelayAtTheInterval) {
    PadNavigator nav;
    HostGamepadState none = pad(0);
    (void)nav.update(&none, 0, true);
    HostGamepadState down = pad(hb::kDpadDown);
    auto out = nav.update(&down, 1000, true);
    ASSERT_EQ(out.keys.size(), 1u);
    EXPECT_EQ(out.keys[0], QuickSettingsKey::Down);
    EXPECT_TRUE(nav.update(&down, 1000 + PadNavigator::kRepeatDelayMs - 1, true).keys.empty());
    out = nav.update(&down, 1000 + PadNavigator::kRepeatDelayMs, true);
    ASSERT_EQ(out.keys.size(), 1u);
    EXPECT_TRUE(nav.update(&down, 1000 + PadNavigator::kRepeatDelayMs + PadNavigator::kRepeatIntervalMs - 1, true).keys.empty());
    out = nav.update(&down, 1000 + PadNavigator::kRepeatDelayMs + PadNavigator::kRepeatIntervalMs, true);
    ASSERT_EQ(out.keys.size(), 1u);
    // A late reading gives one repeat, not a burst.
    EXPECT_EQ(nav.update(&down, 9000, true).keys.size(), 1u);
    // Let go and press again: immediate again.
    (void)nav.update(&none, 9010, true);
    EXPECT_EQ(nav.update(&down, 9020, true).keys.size(), 1u);
}

TEST(OverlayPadNavigator, TheLeftStickMovesByItsDominantAxisAndYPositiveIsUp) {
    PadNavigator nav;
    HostGamepadState rest = pad(0);
    (void)nav.update(&rest, 0, true);
    HostGamepadState up = pad(0, 3000, 30000);
    auto out = nav.update(&up, 10, true);
    ASSERT_EQ(out.keys.size(), 1u);
    EXPECT_EQ(out.keys[0], QuickSettingsKey::Up);
    HostGamepadState left = pad(0, -30000, 5000);
    out = nav.update(&left, 20, true);
    ASSERT_EQ(out.keys.size(), 1u);
    EXPECT_EQ(out.keys[0], QuickSettingsKey::Left);
    // Below the threshold nothing moves.
    HostGamepadState weak = pad(0, 0, -10000);
    EXPECT_TRUE(nav.update(&weak, 30, true).keys.empty());
    HostGamepadState right = pad(0, 20000, 0);
    out = nav.update(&right, 40, true);
    ASSERT_EQ(out.keys.size(), 1u);
    EXPECT_EQ(out.keys[0], QuickSettingsKey::Right);
}

TEST(OverlayPadNavigator, AStickReadThroughTheConfiguredDeadZoneDoesNotMoveTheSelectionWhileADeflectionPastItStill) {
    // The embedder reads the left stick through the user's dead zone (apply_stick_deadzone) before the navigator.
    const auto through_zone = [](std::int16_t x, std::int16_t y, std::uint32_t percent) {
        HostGamepadState s = pad(0, x, y);
        pz::abi::apply_stick_deadzone(s.left_x, s.left_y, percent);
        return s;
    };
    // A drifting stick at 55% of its range moves the selection when read raw ...
    {
        PadNavigator nav;
        HostGamepadState rest = pad(0);
        (void)nav.update(&rest, 0, true);
        const HostGamepadState drift = through_zone(-18000, 0, 0);
        const auto out = nav.update(&drift, 10, true);
        ASSERT_EQ(out.keys.size(), 1u);
        EXPECT_EQ(out.keys[0], QuickSettingsKey::Left);
    }
    // ... and does not once a 30% zone is configured (the rescaled reading is 36%, below the threshold).
    {
        PadNavigator nav;
        HostGamepadState rest = pad(0);
        (void)nav.update(&rest, 0, true);
        const HostGamepadState drift = through_zone(-18000, 0, 30);
        EXPECT_TRUE(nav.update(&drift, 10, true).keys.empty());
        EXPECT_TRUE(nav.update(&drift, 1000, true).keys.empty());
        // A real deflection still navigates, and a full one reaches the full value.
        const HostGamepadState pushed = through_zone(0, 32767, 30);
        const auto out = nav.update(&pushed, 1010, true);
        ASSERT_EQ(out.keys.size(), 1u);
        EXPECT_EQ(out.keys[0], QuickSettingsKey::Up);
    }
    // The buttons are the physical ones: the zone does not touch them, so a remap of the title's buttons (which
    // lives below the title's source, not in what the overlay reads) cannot change the menu's A / B.
    {
        PadNavigator nav;
        HostGamepadState rest = pad(0);
        (void)nav.update(&rest, 0, true);
        HostGamepadState a = through_zone(0, 0, 30);
        a.buttons = hb::kA;
        const auto out = nav.update(&a, 10, true);
        ASSERT_EQ(out.keys.size(), 1u);
        EXPECT_EQ(out.keys[0], QuickSettingsKey::Enter);
    }
}

TEST(OverlayPadNavigator, AChangesBClosesAndWhatIsHeldWhenNavigationStartsIsNotAPress) {
    PadNavigator nav;
    HostGamepadState held = pad(hb::kA | hb::kDpadUp);
    nav.reset(&held);  // the menu just opened with A and Up held
    EXPECT_TRUE(nav.update(&held, 0, true).keys.empty());
    EXPECT_TRUE(nav.update(&held, 5000, true).keys.empty()) << "a direction held through the reset does not repeat";
    HostGamepadState none = pad(0);
    (void)nav.update(&none, 5010, true);
    auto out = nav.update(&(held = pad(hb::kA)), 5020, true);
    ASSERT_EQ(out.keys.size(), 1u);
    EXPECT_EQ(out.keys[0], QuickSettingsKey::Enter);
    out = nav.update(&(held = pad(hb::kB)), 5030, true);
    ASSERT_EQ(out.keys.size(), 1u);
    EXPECT_EQ(out.keys[0], QuickSettingsKey::Escape);
    // With navigation off, buttons are not keys.
    PadNavigator off;
    HostGamepadState a = pad(hb::kA);
    EXPECT_TRUE(off.update(&a, 0, false).keys.empty());
    // A pad that is gone has no keys, and its next reading starts from nothing.
    EXPECT_TRUE(off.update(nullptr, 1, true).keys.empty());
}

DialogSpec dialog(std::uint64_t id, std::vector<std::string> buttons, std::uint32_t def, std::uint32_t cancel) {
    DialogSpec d;
    d.id = id;
    d.title = "Title";
    d.text = "Text";
    d.buttons = std::move(buttons);
    d.default_button = def;
    d.cancel_button = cancel;
    return d;
}

TEST(OverlayDialogQueue, MalformedDialogsAreRefusedAndTheQueueIsBounded) {
    DialogQueue q;
    EXPECT_FALSE(q.push(dialog(1, {}, 0, 0)));
    EXPECT_FALSE(q.push(dialog(1, {"a", "b", "c", "d"}, 0, 0)));
    EXPECT_FALSE(q.push(dialog(1, {"a", ""}, 0, 0)));
    EXPECT_FALSE(q.push(dialog(1, {"a", "b"}, 2, 0))) << "default out of range";
    EXPECT_FALSE(q.push(dialog(1, {"a", "b"}, 0, 2))) << "cancel out of range";
    EXPECT_FALSE(q.active());
    ASSERT_TRUE(q.push(dialog(1, {"a"}, 0, 0)));
    EXPECT_FALSE(q.push(dialog(1, {"a"}, 0, 0))) << "duplicate id";
    for (std::uint64_t i = 2; i <= DialogQueue::kMaxQueued; ++i) ASSERT_TRUE(q.push(dialog(i, {"a"}, 0, 0)));
    EXPECT_FALSE(q.push(dialog(99, {"a"}, 0, 0)));
}

TEST(OverlayDialogQueue, OnlyAKeyEndsADialogAndEscapeIsTheCancelButton) {
    DialogQueue q;
    ASSERT_TRUE(q.push(dialog(7, {"Yes", "No", "Later"}, 1, 2)));
    ASSERT_TRUE(q.push(dialog(8, {"OK"}, 0, 0)));
    EXPECT_EQ(q.selected(), 1u) << "the default button is selected";
    EXPECT_EQ(q.waiting(), 1u);
    EXPECT_FALSE(q.handle_key(QuickSettingsKey::Left).has_value());
    EXPECT_EQ(q.selected(), 0u);
    EXPECT_FALSE(q.handle_key(QuickSettingsKey::Left).has_value());
    EXPECT_EQ(q.selected(), 0u) << "stops at the first button";
    EXPECT_FALSE(q.handle_key(QuickSettingsKey::Right).has_value());
    EXPECT_FALSE(q.handle_key(QuickSettingsKey::Right).has_value());
    EXPECT_FALSE(q.handle_key(QuickSettingsKey::Right).has_value());
    EXPECT_EQ(q.selected(), 2u);
    auto c = q.handle_key(QuickSettingsKey::Enter);
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(c->id, 7u);
    EXPECT_EQ(c->button, 2u);
    // The next dialog is shown with its own default; Escape answers with its cancel button.
    ASSERT_NE(q.current(), nullptr);
    EXPECT_EQ(q.current()->id, 8u);
    c = q.handle_key(QuickSettingsKey::Escape);
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(c->id, 8u);
    EXPECT_EQ(c->button, 0u);
    EXPECT_FALSE(q.active());
    EXPECT_FALSE(q.handle_key(QuickSettingsKey::Enter).has_value());
}

TEST(OverlayDialogQueue, EscapeChoosesTheCancelButtonWhateverIsSelected) {
    DialogQueue q;
    ASSERT_TRUE(q.push(dialog(1, {"Delete", "Keep"}, 1, 1)));
    (void)q.handle_key(QuickSettingsKey::Left);  // selection on "Delete"
    const auto c = q.handle_key(QuickSettingsKey::Escape);
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(c->button, 1u);
}

TEST(OverlayDialogQueue, WithdrawRemovesAShownOrWaitingDialogWithoutAnAnswer) {
    DialogQueue q;
    ASSERT_TRUE(q.push(dialog(1, {"A", "B"}, 1, 0)));
    ASSERT_TRUE(q.push(dialog(2, {"C", "D"}, 0, 1)));
    EXPECT_TRUE(q.withdraw(2));
    EXPECT_FALSE(q.withdraw(2));
    EXPECT_EQ(q.waiting(), 0u);
    EXPECT_TRUE(q.withdraw(1));
    EXPECT_FALSE(q.active());
    EXPECT_EQ(q.current(), nullptr);
}

TEST(OverlayDialogRender, ADialogIsDrawnAloneOnAHiddenOverlayInsideItsRectangle) {
    Gpu gpu;
    if (!gpu.init()) {
        GTEST_SKIP() << "no D3D12 device (hardware or WARP)";
    }
    auto overlay = make_overlay(gpu, OverlayMode::Minimal, false);
    ASSERT_NE(overlay, nullptr);
    OverlayStatus status;
    DialogQueue q;
    const auto render = [&](const DialogQueue* d) {
        Rendered r;
        auto* cl = gpu.begin_frame();
        const auto st = overlay->render(cl, make_target(gpu), status, nullptr, d);
        EXPECT_TRUE(st.has_value()) << (st ? "" : std::string(st.error().message));
        r.px = gpu.finish_with_readback();
        r.rect = overlay->last_dialog_rect();
        return r;
    };
    const Rendered none = render(&q);
    EXPECT_EQ(diff_against_clear(none.px, OverlayRect{}).changed, 0U) << "no dialog, hidden overlay: nothing";

    ASSERT_TRUE(q.push(dialog(1, {"Accept", "Decline"}, 0, 1)));
    const Rendered shown = render(&q);
    ASSERT_GT(shown.rect.width, 300.0F);
    EXPECT_NEAR(shown.rect.x + shown.rect.width * 0.5F, static_cast<float>(kWidth) * 0.5F, 2.0F);
    const Bounds b = diff_against_clear(shown.px, shown.rect);
    EXPECT_GT(b.changed, 5000U);
    EXPECT_EQ(b.outside, 0U);
    write_png(shown.px, "overlay_dialog.png");

    // Moving the selection changes pixels inside the dialog only.
    (void)q.handle_key(QuickSettingsKey::Right);
    const Rendered moved = render(&q);
    EXPECT_GT(changed_pixels(shown.px, moved.px, &shown.rect), 50U);
    EXPECT_EQ(changed_pixels(shown.px, moved.px, nullptr, &shown.rect, nullptr), 0U);

    // Answered: gone again.
    (void)q.handle_key(QuickSettingsKey::Enter);
    const Rendered gone = render(&q);
    EXPECT_EQ(diff_against_clear(gone.px, OverlayRect{}).changed, 0U);
}

}  // namespace
