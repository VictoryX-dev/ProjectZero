// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/graphics/asset_streamer.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_coherency.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_runtime.hpp"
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

[[nodiscard]] std::vector<std::byte> make_mip_rgba8_payload(
    std::uint32_t w,
    std::uint32_t h,
    std::uint16_t mips,
    std::uint8_t seed) {
    std::size_t total = 0;
    for (std::uint16_t m = 0; m < mips; ++m) {
        const std::uint32_t mw = (std::max)(1u, w >> m);
        const std::uint32_t mh = (std::max)(1u, h >> m);
        total += static_cast<std::size_t>(mw) * mh * 4u;
    }
    std::vector<std::byte> out(total);
    std::size_t off = 0;
    for (std::uint16_t m = 0; m < mips; ++m) {
        const std::uint32_t mw = (std::max)(1u, w >> m);
        const std::uint32_t mh = (std::max)(1u, h >> m);
        for (std::uint32_t y = 0; y < mh; ++y) {
            for (std::uint32_t x = 0; x < mw; ++x) {
                const bool checker = ((x >> 2u) ^ (y >> 2u)) & 1u;
                out[off + 0] = static_cast<std::byte>(checker ? (seed + m * 37u) : 32u);
                out[off + 1] = static_cast<std::byte>(checker ? 200u : (seed + 40u));
                out[off + 2] = static_cast<std::byte>(checker ? 90u : 220u);
                out[off + 3] = std::byte{255};
                off += 4u;
            }
        }
    }
    return out;
}

TEST(M6StreamingAndCoherencyTest, AssetStreamerTenStatesFallbackDiskIoBackpressureAndEviction) {
    auto rt_res = GraphicsRuntime::create(make_m6_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    const auto sandbox_root = std::filesystem::temp_directory_path() / "pz_m6_stream_test";
    std::error_code ec;
    std::filesystem::remove_all(sandbox_root, ec);
    std::filesystem::create_directories(sandbox_root, ec);
    ASSERT_FALSE(ec);

    const auto payload_disk = make_mip_rgba8_payload(64, 64, 4, 0x33u);
    {
        std::ofstream ofs(sandbox_root / "mip_tex.bin", std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(ofs.is_open());
        ofs.write(reinterpret_cast<const char*>(payload_disk.data()),
            static_cast<std::streamsize>(payload_disk.size()));
    }

    memory::MemoryBudgetTracker kbudget{memory::MemoryBudgetConfig::series_x_configurable()};
    memory::PhysicalMemoryManager kphys{kbudget};
    memory::GuestVaConfig kva_cfg{};
    kva_cfg.aperture_size = memory::binary_mib(16);
    kva_cfg.mode = memory::AddressingMode::DirectIdentity;
    kva_cfg.partition_count = 4;
    auto kva = *memory::GuestVaManager::create(kva_cfg, kbudget, kphys);
    exec::UnwindRegistry kunwind{};
    exec::ModuleLoader kloader{*kva, kphys, kunwind};
    exec::ExecutionEngine kengine{kloader, *kva};

    kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = sandbox_root;
    auto krt_res = kernel::KernelRuntime::create(kcfg, *kva, kloader, kengine);
    ASSERT_TRUE(krt_res.has_value()) << krt_res.error().message;
    auto krt = std::move(*krt_res);

    auto file_obj = krt->filesystem()->open_file_read_only("mip_tex.bin");
    ASSERT_TRUE(file_obj.has_value()) << file_obj.error().message;
    auto fh_res = krt->handles().insert(*file_obj, kernel::kAccessRead);
    ASSERT_TRUE(fh_res.has_value()) << fh_res.error().message;

    // Small staging budget (64 KiB) to exercise bounded backpressure
    AssetStreamerConfig scfg{};
    scfg.max_staging_bytes = 64ULL * 1024ULL;
    scfg.max_uploads_per_pump = 2;
    scfg.fallback_texture_size = 32;

    auto streamer_res = AssetStreamer::create(
        rt->device(),
        rt->gpu_memory(),
        rt->descriptors(),
        rt->copy_queue(),
        rt->direct_queue(),
        rt->command_pool(),
        rt->retirement(),
        &krt->async_io(),
        kva.get(),
        &kphys,
        scfg);
    ASSERT_TRUE(streamer_res.has_value()) << streamer_res.error().message;
    auto streamer = std::move(*streamer_res);

    const GpuDescriptorTableHandle fallback_gpu = streamer->fallback_gpu_descriptor();
    EXPECT_TRUE(fallback_gpu.is_valid());

    // 1. Disk-backed async multi-mip texture stream
    StreamTextureDesc disk_desc{};
    disk_desc.width = 64;
    disk_desc.height = 64;
    disk_desc.mip_levels = 4;
    disk_desc.priority = StreamPriority::High;
    disk_desc.file_handle = *fh_res;
    disk_desc.file_offset = 0;
    disk_desc.byte_count = payload_disk.size();
    disk_desc.debug_name = "disk_mip_tex";

    auto disk_id_res = streamer->request_texture_stream(std::move(disk_desc));
    ASSERT_TRUE(disk_id_res.has_value()) << disk_id_res.error().message;
    const StreamAssetId disk_id = *disk_id_res;

    // Hard invariant: NEVER expose asset SRV before DescriptorPublished
    EXPECT_EQ(streamer->get_descriptor_or_fallback(disk_id).gpu_handle_ptr, fallback_gpu.gpu_handle_ptr);

    // 2. Inline requests exceeding 64 KiB staging budget to trigger backpressure + cancel
    std::vector<StreamAssetId> batch_ids;
    for (int i = 0; i < 4; ++i) {
        StreamTextureDesc d{};
        d.width = 64;
        d.height = 64;
        d.mip_levels = 4;
        d.priority = (i == 3) ? StreamPriority::High : StreamPriority::Low;
        d.inline_payload = make_mip_rgba8_payload(64, 64, 4, static_cast<std::uint8_t>(0x50 + i));
        auto r = streamer->request_texture_stream(std::move(d));
        ASSERT_TRUE(r.has_value());
        batch_ids.push_back(*r);
    }

    // Cancel one before it finishes
    ASSERT_TRUE(streamer->cancel_stream(batch_ids[1]).has_value());

    // Pump until disk_id and non-canceled batch assets publish
    bool disk_published = false;
    for (int iter = 0; iter < 500; ++iter) {
        ASSERT_TRUE(streamer->pump().has_value());
        const auto st = streamer->query_status(disk_id);
        if (st.has_value() && st->state == StreamAssetState::DescriptorPublished) {
            disk_published = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(disk_published)
        << "disk_id state=" << static_cast<int>(streamer->query_status(disk_id)->state)
        << " err=" << streamer->query_status(disk_id)->last_error.message
        << " os=" << streamer->query_status(disk_id)->last_error.os_code
        << " staging_in_use=" << streamer->metrics().staging_bytes_in_use
        << " published=" << streamer->metrics().published_assets;
    EXPECT_NE(streamer->get_descriptor_or_fallback(disk_id).gpu_handle_ptr, fallback_gpu.gpu_handle_ptr);

    // Drain remaining non-canceled batch items
    for (int iter = 0; iter < 500; ++iter) {
        ASSERT_TRUE(streamer->pump().has_value());
        const auto st0 = streamer->query_status(batch_ids[0]);
        const auto st3 = streamer->query_status(batch_ids[3]);
        if (st0.has_value() && st0->state == StreamAssetState::DescriptorPublished &&
            st3.has_value() && st3->state == StreamAssetState::DescriptorPublished) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Evict disk_id -> immediately reverts to fallback descriptor!
    ASSERT_TRUE(streamer->evict_asset(disk_id).has_value());
    EXPECT_EQ(streamer->get_descriptor_or_fallback(disk_id).gpu_handle_ptr, fallback_gpu.gpu_handle_ptr);

    for (int iter = 0; iter < 50; ++iter) {
        ASSERT_TRUE(streamer->pump().has_value());
    }
    const auto sm = streamer->metrics();
    EXPECT_GE(sm.total_published, 3u);
    EXPECT_GE(sm.total_canceled, 1u);
    EXPECT_GE(sm.total_evicted, 1u);
    EXPECT_LE(sm.peak_staging_bytes, scfg.max_staging_bytes);

    ASSERT_TRUE(streamer->shutdown().has_value());
    EXPECT_TRUE(krt->handles().close(*fh_res).has_value());
    ASSERT_TRUE(krt->shutdown().has_value());
    std::filesystem::remove_all(sandbox_root, ec);

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

TEST(M6StreamingAndCoherencyTest, ConcurrentScopedPageTrapWritersAndClass7Rejection) {
    auto rt_res = GraphicsRuntime::create(make_m6_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    auto& coh = rt->coherency();

    // Class 7 must remain deterministically rejected (ADR-012 / ADR-024)
    {
        auto c7 = coh.register_resource(CoherentResourceDesc{
            .size = core::ByteSize{4096},
            .coherency_class = GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased,
        });
        ASSERT_FALSE(c7.has_value());
        EXPECT_EQ(c7.error().category, core::ErrorCategory::UnsupportedFeature);
    }

    // ScopedEpochPageTrap (> 64 KiB) with 4 concurrent CPU alias writers + frame deltas
    memory::MemoryBudgetTracker budget{memory::MemoryBudgetConfig::series_x_configurable()};
    memory::PhysicalMemoryManager phys{budget};
    memory::GuestVaConfig va_cfg{};
    va_cfg.aperture_size = memory::binary_mib(16);
    va_cfg.mode = memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va_res = memory::GuestVaManager::create(va_cfg, budget, phys);
    ASSERT_TRUE(va_res.has_value());
    auto va = std::move(*va_res);

    constexpr std::uint64_t kBytes = 128ULL * 1024ULL;
    auto backing = *phys.allocate(memory::PhysicalBackingDesc{
        .size = core::ByteSize{kBytes},
        .max_access = platform::vm::PageAccess::ReadWrite,
    });
    auto h1 = *va->reserve(memory::VaReserveParams{core::ByteSize{kBytes}, core::GuestVirtAddr{0}, 0});
    auto h2 = *va->reserve(memory::VaReserveParams{core::ByteSize{kBytes}, core::GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(h1, core::ByteSize{0}, core::ByteSize{kBytes}, backing, core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value());
    ASSERT_TRUE(va->map_physical(h2, core::ByteSize{0}, core::ByteSize{kBytes}, backing, core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value());
    void* view1 = va->query_allocation(h1)->host_base.as_ptr();
    void* view2 = va->query_allocation(h2)->host_base.as_ptr();

    auto id_res = coh.register_resource(CoherentResourceDesc{
        .size = core::ByteSize{kBytes},
        .coherency_class = GpuResourceCoherencyClass::ScopedEpochPageTrap,
        .external_cpu_view = view1,
        .backing_id = backing,
    });
    ASSERT_TRUE(id_res.has_value()) << id_res.error().message;
    const GpuResourceId id = *id_res;
    ASSERT_TRUE(coh.register_cpu_alias_view(id, view2, core::ByteSize{kBytes}).has_value());

    // Initial sync
    {
        const std::uint64_t ep = rt->copy_queue().last_submitted_epoch() + 1ULL;
        const memory::FenceDependency dep{rt->copy_queue().domain_id(), ep};
        auto lease = rt->command_pool().acquire_context(GpuQueueType::Copy);
        ASSERT_TRUE(lease.has_value());
        ASSERT_TRUE(coh.prepare_gpu_access(
            id, lease->recorder(), GpuQueueType::Copy, dep, GpuResourceState::CopySource, false).has_value());
        auto ticket = rt->command_pool().submit_and_recycle(std::move(*lease), rt->copy_queue());
        ASSERT_TRUE(ticket.has_value());
        ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ticket->epoch).has_value());
    }

    (void)coh.consume_frame_deltas();
    ASSERT_TRUE(coh.arm_page_trap_epoch(id).has_value());

    // 4 threads concurrently touch distinct pages across primary & alias views
    std::vector<std::thread> writers;
    for (std::uint32_t t = 0; t < 4; ++t) {
        writers.emplace_back([&, t]() {
            auto* dst = static_cast<std::byte*>((t % 2u == 0u) ? view1 : view2);
            dst[static_cast<std::size_t>(t) * 8192u] = static_cast<std::byte>(0xA0u + t);
        });
    }
    for (auto& w : writers) {
        w.join();
    }

    {
        const std::uint64_t ep = rt->copy_queue().last_submitted_epoch() + 1ULL;
        const memory::FenceDependency dep{rt->copy_queue().domain_id(), ep};
        auto lease = rt->command_pool().acquire_context(GpuQueueType::Copy);
        ASSERT_TRUE(lease.has_value());
        auto prep = coh.prepare_gpu_access(
            id, lease->recorder(), GpuQueueType::Copy, dep, GpuResourceState::CopySource, false);
        ASSERT_TRUE(prep.has_value());
        EXPECT_EQ(prep->upload_bytes_copied, 4ULL * 4096ULL);
        auto ticket = rt->command_pool().submit_and_recycle(std::move(*lease), rt->copy_queue());
        ASSERT_TRUE(ticket.has_value());
        ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ticket->epoch).has_value());

        const CoherencyFrameDeltas deltas = coh.consume_frame_deltas();
        EXPECT_GE(deltas.virtual_protect_calls, 2u);
        EXPECT_GE(deltas.page_trap_faults, 4u);
        EXPECT_EQ(deltas.uploaded_bytes, 4ULL * 4096ULL);

        const std::array<memory::FenceDependency, 1> deps{dep};
        ASSERT_TRUE(coh.retire_coherent_resource(id, deps).has_value());
    }

    EXPECT_TRUE(va->release(h2).has_value());
    EXPECT_TRUE(va->release(h1).has_value());
    EXPECT_TRUE(phys.release(backing).has_value());

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

}  // namespace
}  // namespace pz::graphics::tests
