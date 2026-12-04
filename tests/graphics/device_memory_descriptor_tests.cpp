// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d12.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/core/types.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/memory/memory_units.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::Duration;
using pz::core::ErrorCategory;
using pz::graphics::AdapterCapabilities;
using pz::graphics::CpuDescriptorHandle;
using pz::graphics::D3d12DeviceConfig;
using pz::graphics::D3d12DeviceContext;
using pz::graphics::DescriptorHeapKind;
using pz::graphics::DescriptorSystemConfig;
using pz::graphics::GpuBufferDesc;
using pz::graphics::GpuHeapDomain;
using pz::graphics::GpuQueueType;
using pz::graphics::GpuResourceId;
using pz::graphics::GpuResourceState;
using pz::graphics::GraphicsRuntime;
using pz::graphics::GraphicsRuntimeConfig;
using pz::memory::FenceDependency;

std::uint64_t fnv1a_64(const std::byte* data, std::size_t size) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0; i < size; ++i) {
        h ^= static_cast<std::uint64_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

// Workload A: Hardware DXGI/D3D12 init, capability detection, 3 queues + fences + MultiDomainTimelineHost
TEST(GraphicsDeviceTest, WorkloadA_AdapterEnumerationQueuesAndTimeline) {
    auto adapters_res = D3d12DeviceContext::enumerate_adapters();
    ASSERT_TRUE(adapters_res.has_value()) << adapters_res.error().message;
    ASSERT_FALSE(adapters_res->empty());

    GraphicsRuntimeConfig cfg;
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    cfg.device.enable_dred = true;
    auto rt_res = GraphicsRuntime::create(cfg);
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto& rt = *rt_res;

    const AdapterCapabilities& caps = rt->device().capabilities();
    EXPECT_FALSE(caps.adapter_name.empty());
    EXPECT_FALSE(caps.is_software_adapter);
    EXPECT_GT(caps.dedicated_vram_bytes, 0ULL);
    EXPECT_GE(caps.max_feature_level, 0xB000U);  // >= D3D_FEATURE_LEVEL_11_0

    // Verify 3 queues + monotonic epoch signaling synced into MultiDomainTimelineHost
    const auto e_dir = rt->direct_queue().signal_epoch();
    const auto e_cmp = rt->compute_queue().signal_epoch();
    const auto e_cpy = rt->copy_queue().signal_epoch();
    ASSERT_TRUE(e_dir.has_value());
    ASSERT_TRUE(e_cmp.has_value());
    ASSERT_TRUE(e_cpy.has_value());

    ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());
    EXPECT_GE(*rt->timelines().completed_epoch(rt->direct_queue().domain_id()), *e_dir);
    EXPECT_GE(*rt->timelines().completed_epoch(rt->compute_queue().domain_id()), *e_cmp);
    EXPECT_GE(*rt->timelines().completed_epoch(rt->copy_queue().domain_id()), *e_cpy);

    auto budget_res = rt->device().query_dxgi_memory_budget();
    ASSERT_TRUE(budget_res.has_value());
    EXPECT_GT(budget_res->local_budget_bytes, 0ULL);

    EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
    EXPECT_TRUE(rt->is_shutdown());
}

// Workload B: Buffer upload + GPU readback (4 KiB, 64 KiB, 4 MiB) with exact FNV-1a64 verification
TEST(GraphicsMemoryTest, WorkloadB_UploadAndReadbackExactFnv1a) {
    GraphicsRuntimeConfig cfg;
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    auto rt_res = GraphicsRuntime::create(cfg);
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto& rt = *rt_res;

    for (std::uint64_t size_bytes : {4096ULL, 65536ULL, 4ULL * 1024ULL * 1024ULL}) {
        std::vector<std::byte> src(size_bytes);
        for (std::size_t i = 0; i < src.size(); ++i) {
            src[i] = static_cast<std::byte>((i * 37 + 11) & 0xFF);
        }
        const std::uint64_t expected_hash = fnv1a_64(src.data(), src.size());

        auto dev_buf = rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{size_bytes},
            .domain = GpuHeapDomain::DefaultDeviceLocal,
            .allow_uav = false,
            .use_placed_suballocation = true,
            .debug_name = "wb_default",
        });
        ASSERT_TRUE(dev_buf.has_value());

        auto rb_buf = rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{size_bytes},
            .domain = GpuHeapDomain::Readback,
            .allow_uav = false,
            .use_placed_suballocation = false,
            .debug_name = "wb_readback",
        });
        ASSERT_TRUE(rb_buf.has_value());

        auto slice = rt->gpu_memory().allocate_upload_slice(size_bytes, 256);
        ASSERT_TRUE(slice.has_value());
        std::memcpy(slice->mapped_cpu_ptr, src.data(), src.size());

        auto lease = rt->command_pool().acquire_context(GpuQueueType::Copy);
        ASSERT_TRUE(lease.has_value());
        auto& rec = lease->recorder();

        ID3D12Resource* dev_res = rt->gpu_memory().native_resource(*dev_buf);
        ID3D12Resource* rb_res = rt->gpu_memory().native_resource(*rb_buf);

        rec.copy_buffer_region(dev_res, 0, slice->upload_resource, slice->offset, size_bytes);
        rec.transition_resource(dev_res, GpuResourceState::CopyDest, GpuResourceState::CopySource);
        rec.flush_barriers();
        rec.copy_buffer_region(rb_res, 0, dev_res, 0, size_bytes);

        auto ticket = rt->command_pool().submit_and_recycle(std::move(*lease), rt->copy_queue());
        ASSERT_TRUE(ticket.has_value());

        const std::array<FenceDependency, 1> dep{{{rt->copy_queue().domain_id(), ticket->epoch}}};
        rt->gpu_memory().seal_upload_slice(slice->slice_token, dep);

        ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ticket->epoch).has_value());
        ASSERT_TRUE(rt->poll_and_reclaim().has_value());

        auto rb_info = rt->gpu_memory().query_resource(*rb_buf);
        ASSERT_TRUE(rb_info.has_value());
        ASSERT_NE(rb_info->mapped_cpu_ptr, nullptr);
        const std::uint64_t actual_hash = fnv1a_64(rb_info->mapped_cpu_ptr, size_bytes);
        EXPECT_EQ(actual_hash, expected_hash) << "size=" << size_bytes;

        ASSERT_TRUE(rt->gpu_memory().retire_resource(*dev_buf, dep).has_value());
        ASSERT_TRUE(rt->gpu_memory().retire_resource(*rb_buf, dep).has_value());
    }

    ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());
    EXPECT_EQ(rt->gpu_memory().active_resource_count(), 0U);
    EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
}

// Workload F: Copy -> Compute -> Direct 3-queue GPU fence chain + RetirementManager + Placed Aliasing Barrier
TEST(GraphicsQueueTest, WorkloadF_ThreeQueueChainAndPlacedAliasingBarrier) {
    GraphicsRuntimeConfig cfg;
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    auto rt_res = GraphicsRuntime::create(cfg);
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto& rt = *rt_res;

    constexpr std::uint64_t kBytes = 65536;
    auto buf_a = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{kBytes},
        .domain = GpuHeapDomain::DefaultDeviceLocal,
        .allow_uav = true,
        .use_placed_suballocation = true,
        .debug_name = "wf_placed_a",
    });
    // Placed alias sharing exact [heap, offset] physical VRAM pages
    auto buf_b = *rt->gpu_memory().create_aliased_buffer_in_heap(
        buf_a, ByteSize{kBytes}, true, "wf_placed_alias_b");
    auto rb_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{kBytes},
        .domain = GpuHeapDomain::Readback,
        .allow_uav = false,
        .use_placed_suballocation = false,
        .debug_name = "wf_readback",
    });

    auto info_a = *rt->gpu_memory().query_resource(buf_a);
    auto info_b = *rt->gpu_memory().query_resource(buf_b);
    EXPECT_EQ(info_a.heap_id, info_b.heap_id);
    EXPECT_EQ(info_a.heap_offset, info_b.heap_offset);
    EXPECT_TRUE(info_b.is_aliased);

    std::vector<std::byte> pattern(kBytes);
    for (std::size_t i = 0; i < kBytes; ++i) {
        pattern[i] = static_cast<std::byte>((i ^ 0xA5) & 0xFF);
    }
    auto slice = *rt->gpu_memory().allocate_upload_slice(kBytes, 256);
    std::memcpy(slice.mapped_cpu_ptr, pattern.data(), kBytes);

    // 1. Copy queue: upload -> buf_a
    auto cpy_lease = *rt->command_pool().acquire_context(GpuQueueType::Copy);
    cpy_lease.recorder().copy_buffer_region(
        info_a.resource, 0, slice.upload_resource, slice.offset, kBytes);
    auto cpy_ticket = *rt->command_pool().submit_and_recycle(std::move(cpy_lease), rt->copy_queue());

    // 2. Compute queue: GPU-side Wait on Copy, aliasing barrier buf_a -> buf_b
    ASSERT_TRUE(rt->compute_queue().insert_gpu_wait(rt->copy_queue(), cpy_ticket.epoch).has_value());
    auto cmp_lease = *rt->command_pool().acquire_context(GpuQueueType::Compute);
    cmp_lease.recorder().aliasing_barrier(info_a.resource, info_b.resource);
    cmp_lease.recorder().flush_barriers();
    auto cmp_ticket = *rt->command_pool().submit_and_recycle(std::move(cmp_lease), rt->compute_queue());

    // 3. Direct queue: GPU-side Wait on Compute, transition buf_b -> CopySource, copy buf_b -> readback
    ASSERT_TRUE(rt->direct_queue().insert_gpu_wait(rt->compute_queue(), cmp_ticket.epoch).has_value());
    auto dir_lease = *rt->command_pool().acquire_context(GpuQueueType::Direct);
    dir_lease.recorder().transition_resource(
        info_b.resource, GpuResourceState::Common, GpuResourceState::CopySource);
    dir_lease.recorder().flush_barriers();
    dir_lease.recorder().copy_buffer_region(
        rt->gpu_memory().native_resource(rb_buf), 0, info_b.resource, 0, kBytes);
    auto dir_ticket = *rt->command_pool().submit_and_recycle(std::move(dir_lease), rt->direct_queue());

    const std::array<FenceDependency, 3> all_deps{{
        {rt->copy_queue().domain_id(), cpy_ticket.epoch},
        {rt->compute_queue().domain_id(), cmp_ticket.epoch},
        {rt->direct_queue().domain_id(), dir_ticket.epoch},
    }};
    rt->gpu_memory().seal_upload_slice(slice.slice_token, all_deps);

    ASSERT_TRUE(rt->gpu_memory().retire_resource(buf_a, all_deps).has_value());
    ASSERT_TRUE(rt->gpu_memory().retire_resource(buf_b, all_deps).has_value());

    ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(dir_ticket.epoch).has_value());
    ASSERT_TRUE(rt->poll_and_reclaim().has_value());

    auto rb_info = *rt->gpu_memory().query_resource(rb_buf);
    EXPECT_EQ(fnv1a_64(rb_info.mapped_cpu_ptr, kBytes), fnv1a_64(pattern.data(), kBytes));

    ASSERT_TRUE(rt->gpu_memory().retire_resource(rb_buf, all_deps).has_value());
    ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());
    EXPECT_EQ(rt->gpu_memory().active_resource_count(), 0U);
    EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
}

// Workload G: Multi-threaded descriptor allocation, ring wraparound, exhaustion OutOfMemory, stale generation
TEST(GraphicsDescriptorTest, WorkloadG_MultiThreadRingWraparoundExhaustionAndStaleHandles) {
    GraphicsRuntimeConfig cfg;
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    cfg.descriptors.cpu_cbv_srv_uav_capacity = 256;
    cfg.descriptors.gpu_cbv_srv_uav_persistent_capacity = 64;
    cfg.descriptors.gpu_cbv_srv_uav_ring_capacity = 32;  // Small ring to test wraparound & exhaustion

    auto rt_res = GraphicsRuntime::create(cfg);
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto& rt = *rt_res;
    auto& desc = rt->descriptors();

    // Stale CPU descriptor handle detection
    auto h1 = *desc.allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    ASSERT_TRUE(desc.resolve_cpu_handle(h1).has_value());
    ASSERT_TRUE(desc.free_cpu_descriptor(h1).has_value());
    EXPECT_FALSE(desc.resolve_cpu_handle(h1).has_value());
    EXPECT_FALSE(desc.free_cpu_descriptor(h1).has_value());

    // Multi-threaded CPU descriptor allocation/free
    constexpr int kThreads = 8;
    std::atomic<int> failures{0};
    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&desc, &failures]() {
            for (int i = 0; i < 32; ++i) {
                auto h = desc.allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
                if (!h.has_value() || !desc.free_cpu_descriptor(*h).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    threads.clear();
    EXPECT_EQ(failures.load(), 0);

    // Ring exhaustion (OutOfMemory) while pinned on an uncompleted GPU epoch, then wraparound reclaim
    auto dummy_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{256},
        .domain = GpuHeapDomain::DefaultDeviceLocal,
        .use_placed_suballocation = true,
    });
    auto src_cpu = *desc.allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_d{};
    srv_d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv_d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_d.Buffer.NumElements = 64;
    srv_d.Buffer.StructureByteStride = 4;
    ASSERT_TRUE(desc.create_buffer_srv(src_cpu, rt->gpu_memory().native_resource(dummy_buf), srv_d).has_value());
    const std::array<CpuDescriptorHandle, 4> batch{src_cpu, src_cpu, src_cpu, src_cpu};

    const std::uint64_t next_epoch = rt->direct_queue().last_submitted_epoch() + 1ULL;
    const std::array<FenceDependency, 1> future_dep{{{rt->direct_queue().domain_id(), next_epoch}}};

    // 32 / 4 = 8 tables fill the ring completely
    for (int i = 0; i < 8; ++i) {
        auto tbl = desc.publish_transient_table(DescriptorHeapKind::CbvSrvUav, batch, future_dep);
        ASSERT_TRUE(tbl.has_value()) << "i=" << i;
    }
    // 9th must fail with OutOfMemory (never overwrite live GPU descriptors!)
    auto overflow = desc.publish_transient_table(DescriptorHeapKind::CbvSrvUav, batch, future_dep);
    ASSERT_FALSE(overflow.has_value());
    EXPECT_EQ(overflow.error().category, ErrorCategory::OutOfMemory);

    // Signal & wait epoch -> reclaim -> ring wraps around cleanly
    const auto signaled = *rt->direct_queue().signal_epoch();
    ASSERT_EQ(signaled, next_epoch);
    ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(signaled).has_value());
    ASSERT_TRUE(rt->poll_and_reclaim().has_value());

    auto after_reclaim = desc.publish_transient_table(DescriptorHeapKind::CbvSrvUav, batch, {});
    ASSERT_TRUE(after_reclaim.has_value());

    ASSERT_TRUE(desc.free_cpu_descriptor(src_cpu).has_value());
    ASSERT_TRUE(rt->gpu_memory().retire_resource(dummy_buf, {}).has_value());
    ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());
    EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
}

// Workload J: Repeated init/shutdown cycles + D3D12 Debug Layer + GPU-Based Validation (GBV)
TEST(GraphicsDeviceTest, WorkloadJ_RepeatedInitShutdownAndDebugLayerGbvClean) {
    for (int cycle = 0; cycle < 3; ++cycle) {
        GraphicsRuntimeConfig cfg;
        cfg.device.enable_debug_layer = true;
        cfg.device.enable_gpu_based_validation = true;
        cfg.device.enable_dred = true;

        auto rt_res = GraphicsRuntime::create(cfg);
        ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
        auto& rt = *rt_res;

        EXPECT_TRUE(rt->device().debug_layer_active());
        EXPECT_TRUE(rt->device().gbv_active());

        // Exercise buffer upload + copy under GBV
        auto dev_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{4096},
            .domain = GpuHeapDomain::DefaultDeviceLocal,
            .allow_uav = false,
            .use_placed_suballocation = true,
        });
        auto slice = *rt->gpu_memory().allocate_upload_slice(4096, 256);
        std::memset(slice.mapped_cpu_ptr, 0x3C, 4096);

        auto lease = *rt->command_pool().acquire_context(GpuQueueType::Direct);
        lease.recorder().copy_buffer_region(
            rt->gpu_memory().native_resource(dev_buf), 0, slice.upload_resource, slice.offset, 4096);
        auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->direct_queue());
        const std::array<FenceDependency, 1> dep{{{rt->direct_queue().domain_id(), ticket.epoch}}};
        rt->gpu_memory().seal_upload_slice(slice.slice_token, dep);
        ASSERT_TRUE(rt->gpu_memory().retire_resource(dev_buf, dep).has_value());
        ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());

        EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL);

        ASSERT_TRUE(rt->shutdown().has_value());
        EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
    }
}

}  // namespace
