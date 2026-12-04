// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/frame_pacer.hpp"
#include "pz/graphics/frame_telemetry.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/guest_command_stream.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/swapchain_presenter.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

namespace pz::graphics::tests {
namespace {

[[nodiscard]] GraphicsRuntimeConfig make_m6_gbv_config() noexcept {
    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    return cfg;
}

TEST(M6SwapchainPacingAndSceneTest, WindowedSwapchainPresentResizeAndZeroLeaks) {
    auto rt_res = GraphicsRuntime::create(make_m6_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    SwapchainConfig sc_cfg{};
    sc_cfg.width = 640;
    sc_cfg.height = 360;
    sc_cfg.buffer_count = 3;
    sc_cfg.max_frame_latency = 2;
    sc_cfg.vsync = false;
    sc_cfg.create_visible_window = false;
    sc_cfg.headless_offscreen_fallback = false;

    auto sc_res = SwapchainPresenter::create(rt->device(), rt->direct_queue(), rt->descriptors(), sc_cfg);
    ASSERT_TRUE(sc_res.has_value()) << sc_res.error().message;
    auto sc = std::move(*sc_res);

    EXPECT_FALSE(sc->is_headless_offscreen());
    EXPECT_NE(sc->native_hwnd(), nullptr);
    EXPECT_NE(sc->native_swapchain(), nullptr);
    EXPECT_EQ(sc->width(), 640u);
    EXPECT_EQ(sc->height(), 360u);

    auto pacer_res = FramePacer::create(FramePacerConfig{
        .frames_in_flight = 2,
        .target_fps = 0,
        .wait_on_dxgi_latency_object = true,
    });
    ASSERT_TRUE(pacer_res.has_value());
    auto pacer = std::move(*pacer_res);
    pacer->set_phase(PacingPhase::SteadyState);

    auto render_and_present = [&](std::uint32_t expected_w, std::uint32_t expected_h) {
        (void)sc->pump_window_messages();
        auto begin = pacer->begin_frame(rt->direct_queue(), sc.get());
        ASSERT_TRUE(begin.has_value()) << begin.error().message;

        auto bb = sc->acquire_back_buffer();
        ASSERT_TRUE(bb.has_value()) << bb.error().message;
        EXPECT_EQ(bb->width, expected_w);
        EXPECT_EQ(bb->height, expected_h);

        auto lease = rt->command_pool().acquire_context(GpuQueueType::Direct);
        ASSERT_TRUE(lease.has_value());
        auto& rec = lease->recorder();
        rec.transition_resource(bb->resource, GpuResourceState::Common, GpuResourceState::RenderTarget);
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = *rt->descriptors().resolve_cpu_handle(bb->rtv_handle);
        const std::array<float, 4> clear_col{0.08f, 0.14f, 0.22f, 1.0f};
        rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv, 1}, nullptr);
        rec.clear_render_target(rtv, clear_col.data());
        rec.transition_resource(bb->resource, GpuResourceState::RenderTarget, GpuResourceState::Common);

        auto ticket = rt->command_pool().submit_and_recycle(std::move(*lease), rt->direct_queue());
        ASSERT_TRUE(ticket.has_value());

        auto pres = sc->present(ticket->epoch);
        ASSERT_TRUE(pres.has_value()) << pres.error().message;
        EXPECT_FALSE(pres->device_lost);
        (void)pacer->end_frame(begin->slot_index, ticket->epoch, begin->frame_start_ts);
    };

    render_and_present(640u, 360u);
    render_and_present(640u, 360u);

    // Safe ResizeBuffers: releases back buffers and waits for epochs
    ASSERT_TRUE(sc->resize(800u, 600u).has_value());
    EXPECT_EQ(sc->width(), 800u);
    EXPECT_EQ(sc->height(), 600u);

    render_and_present(800u, 600u);

    const auto stats = pacer->compute_stats(PacingPhase::SteadyState);
    EXPECT_EQ(stats.frame_count, 3u);

    ASSERT_TRUE(sc->shutdown().has_value());
    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

TEST(M6SwapchainPacingAndSceneTest, FramePacerPhasesLowFpsMathAndTelemetryRing) {
    auto pacer_res = FramePacer::create(FramePacerConfig{.frames_in_flight = 2, .target_fps = 60});
    ASSERT_TRUE(pacer_res.has_value());
    auto pacer = std::move(*pacer_res);

    for (int i = 0; i < 10; ++i) {
        pacer->record_external_sample_ms(PacingPhase::Loading, 25.0);
    }
    for (int i = 0; i < 99; ++i) {
        pacer->record_external_sample_ms(PacingPhase::SteadyState, 10.0);
    }
    // Outlier slow frame must NEVER be dropped
    pacer->record_external_sample_ms(PacingPhase::SteadyState, 100.0);

    const auto loading_stats = pacer->compute_stats(PacingPhase::Loading);
    EXPECT_EQ(loading_stats.frame_count, 10u);
    EXPECT_NEAR(loading_stats.mean_ms, 25.0, 0.01);

    const auto steady_stats = pacer->compute_stats(PacingPhase::SteadyState);
    EXPECT_EQ(steady_stats.frame_count, 100u);
    EXPECT_NEAR(steady_stats.max_ms, 100.0, 0.01);
    EXPECT_NEAR(steady_stats.low_1pct_fps_mean_slowest, 10.0, 0.5);
    EXPECT_GT(steady_stats.low_1pct_fps_percentile, 0.0);

    // Telemetry bounded ring + JSON export
    FrameTelemetryCollector telemetry(FrameTelemetryConfig{
        .ring_capacity = 64,
        .enabled = true,
        .enable_etw_tracelogging = false,
        .enable_pix_markers = false,
    });
    for (std::uint64_t i = 0; i < 150; ++i) {
        FrameTelemetrySample s{};
        s.frame_index = i;
        s.stage_ns[static_cast<std::size_t>(TelemetryStage::FrameTotal)] = 8'000'000ULL;
        telemetry.record_frame(s);
    }
    EXPECT_EQ(telemetry.total_recorded_frames(), 150u);
    EXPECT_EQ(telemetry.snapshot_recent(256).size(), 64u);

    const auto tmp_json = std::filesystem::temp_directory_path() / "pz_m6_telemetry_test.json";
    ASSERT_TRUE(telemetry.export_json(tmp_json.string(), &steady_stats).has_value());
    EXPECT_TRUE(std::filesystem::exists(tmp_json));
    std::error_code ec;
    std::filesystem::remove(tmp_json, ec);
}

struct GuestM6TestBridge {
    GraphicsRuntime* rt{nullptr};
    PipelineCache* cache{nullptr};
    GuestCommandValidator validator{};
    std::uint64_t submitted_frames{0};
    std::uint64_t presented_frames{0};
};

GuestM6TestBridge* g_m6_test_bridge = nullptr;

extern "C" std::uint64_t pz_host_m6_submit(
    const void* guest_cmd_stream,
    std::uint32_t stream_bytes,
    std::uint32_t frame_index) {
    (void)frame_index;
    if (g_m6_test_bridge == nullptr || guest_cmd_stream == nullptr || stream_bytes == 0u) {
        return 1ULL;
    }
    auto* rt = g_m6_test_bridge->rt;
    const std::span<const std::byte> bytes{
        static_cast<const std::byte*>(guest_cmd_stream), stream_bytes};
    auto validated = g_m6_test_bridge->validator.validate_stream(
        bytes, GpuQueueType::Direct, *g_m6_test_bridge->cache, rt->gpu_memory());
    if (!validated.has_value()) {
        return 2ULL;
    }
    auto lease = rt->command_pool().acquire_context(GpuQueueType::Direct);
    if (!lease.has_value()) {
        return 3ULL;
    }
    if (!g_m6_test_bridge->validator.execute_validated_stream(*validated, lease->recorder()).has_value()) {
        return 4ULL;
    }
    auto ticket = rt->command_pool().submit_and_recycle(std::move(*lease), rt->direct_queue());
    if (!ticket.has_value()) {
        return 5ULL;
    }
    if (!rt->direct_queue().wait_for_epoch_cpu(ticket->epoch).has_value()) {
        return 6ULL;
    }
    ++g_m6_test_bridge->submitted_frames;
    return 0ULL;
}

extern "C" std::uint64_t pz_host_m6_present(
    std::uint64_t frame_index,
    std::uint64_t asset_handle) {
    (void)frame_index;
    (void)asset_handle;
    if (g_m6_test_bridge == nullptr) {
        return 1ULL;
    }
    ++g_m6_test_bridge->presented_frames;
    return 0ULL;
}

extern "C" std::uint64_t pz_host_m6_k_async_read(
    std::uint64_t, std::uint64_t, std::uint64_t, void*) {
    return 0ULL;
}
extern "C" void* pz_host_m6_k_get_shared_buf(std::uint32_t) {
    return nullptr;
}
extern "C" void pz_host_m6_k_report_checksum(std::uint32_t, std::uint64_t, std::uint64_t) {}

TEST(M6SwapchainPacingAndSceneTest, FullStackGuestPayloadM6SceneAppExecution) {
    auto gfx_cfg = make_m6_gbv_config();
    gfx_cfg.device.enable_gpu_based_validation = false;
    auto rt_res = GraphicsRuntime::create(gfx_cfg);
    ASSERT_TRUE(rt_res.has_value());
    auto rt = std::move(*rt_res);

    auto cache_res = PipelineCache::create(rt->device(), rt->retirement(), 1);
    ASSERT_TRUE(cache_res.has_value());
    auto cache = std::move(*cache_res);

    const auto sandbox_root = std::filesystem::temp_directory_path() / "pz_m6_payload_test";
    std::error_code ec;
    std::filesystem::remove_all(sandbox_root, ec);
    std::filesystem::create_directories(sandbox_root, ec);
    {
        std::ofstream ofs(sandbox_root / "scene_blob.bin", std::ios::binary | std::ios::trunc);
        const std::array<std::uint8_t, 64> bytes{0x50, 0x5A, 0x4D, 0x36};
        ofs.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }

    memory::MemoryBudgetTracker budget{memory::MemoryBudgetConfig::series_x_configurable()};
    memory::PhysicalMemoryManager phys{budget};
    memory::GuestVaConfig va_cfg{};
    va_cfg.aperture_size = memory::binary_mib(16);
    va_cfg.mode = memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *memory::GuestVaManager::create(va_cfg, budget, phys);
    exec::UnwindRegistry unwind{};
    exec::ModuleLoader loader{*va, phys, unwind};
    exec::ExecutionEngine engine{loader, *va};

    kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = sandbox_root;
    auto krt_res = kernel::KernelRuntime::create(kcfg, *va, loader, engine);
    ASSERT_TRUE(krt_res.has_value());
    auto krt = std::move(*krt_res);

    GuestM6TestBridge bridge{};
    bridge.rt = rt.get();
    bridge.cache = cache.get();
    g_m6_test_bridge = &bridge;

    exec::HostImportRegistry imports{};
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_async_read_and_wait",
        &pz_host_m6_k_async_read).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_get_shared_buffer",
        &pz_host_m6_k_get_shared_buf).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_report_checksum",
        &pz_host_m6_k_report_checksum).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_g_m6_submit_scene_frame",
        &pz_host_m6_submit).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_g_m6_pump_and_present",
        &pz_host_m6_present).has_value());

    const auto payload_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m6_scene_app.dll";
    ASSERT_TRUE(std::filesystem::exists(payload_path)) << payload_path.string();
    std::ifstream mfile(payload_path, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(mfile.is_open());
    std::vector<std::byte> mod_bytes(static_cast<std::size_t>(mfile.tellg()));
    mfile.seekg(0, std::ios::beg);
    mfile.read(reinterpret_cast<char*>(mod_bytes.data()), static_cast<std::streamsize>(mod_bytes.size()));

    auto mod_res = loader.load_module(mod_bytes, imports);
    ASSERT_TRUE(mod_res.has_value()) << mod_res.error().message;
    auto entry_fn = loader.resolve_export(*mod_res, "pz_m6_scene_entry");
    ASSERT_TRUE(entry_fn.has_value());

    GuestCommandStreamBuilder builder;
    builder.append_begin_marker("guest_m6_scene_tick");
    builder.append_nop();
    builder.append_end_marker();

    auto backing = *phys.allocate(memory::PhysicalBackingDesc{
        .size = memory::binary_kib(64),
        .max_access = platform::vm::PageAccess::ReadWrite,
    });
    auto va_h = *va->reserve(memory::VaReserveParams{memory::binary_kib(64), core::GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(va_h, core::ByteSize{0}, memory::binary_kib(64), backing, core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value());
    void* guest_mem = va->query_allocation(va_h)->host_base.as_ptr();
    std::memcpy(guest_mem, builder.data().data(), builder.size_bytes());

    struct PzM6SceneArgs {
        std::uint64_t file_handle;
        std::uint64_t asset_handle;
        std::uint64_t cmd_stream_ptr;
        std::uint32_t cmd_stream_bytes;
        std::uint32_t file_bytes;
        std::uint32_t frame_index;
        std::uint32_t reserved;
    };
    auto* args_ptr = reinterpret_cast<PzM6SceneArgs*>(static_cast<std::byte*>(guest_mem) + 4096u);
    *args_ptr = PzM6SceneArgs{
        .file_handle = 0ULL,
        .asset_handle = 1ULL,
        .cmd_stream_ptr = reinterpret_cast<std::uint64_t>(guest_mem),
        .cmd_stream_bytes = static_cast<std::uint32_t>(builder.size_bytes()),
        .file_bytes = 0u,
        .frame_index = 1u,
        .reserved = 0u,
    };

    kernel::GuestThreadDesc td{};
    td.module = *mod_res;
    td.entry_point = *entry_fn;
    td.arg0 = reinterpret_cast<std::uintptr_t>(args_ptr);
    auto thr = *krt->threads().create_thread(td);
    ASSERT_EQ(krt->threads().join_thread(thr.first, core::Duration{5'000'000'000ULL})->status, kernel::WaitStatus::Signaled);

    auto thr_obj = *krt->handles().resolve_as<kernel::GuestThread>(
        thr.first, kernel::KernelObjectType::Thread, kernel::kAccessAll);
    EXPECT_EQ(thr_obj->info().exit_code, 0ULL);
    EXPECT_EQ(bridge.submitted_frames, 1u);
    EXPECT_EQ(bridge.presented_frames, 1u);

    EXPECT_TRUE(krt->handles().close(thr.first).has_value());
    EXPECT_TRUE(loader.unload_module(*mod_res).has_value());
    EXPECT_TRUE(va->release(va_h).has_value());
    EXPECT_TRUE(phys.release(backing).has_value());
    g_m6_test_bridge = nullptr;
    ASSERT_TRUE(krt->shutdown().has_value());
    std::filesystem::remove_all(sandbox_root, ec);

    cache->shutdown();
    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

}  // namespace
}  // namespace pz::graphics::tests
