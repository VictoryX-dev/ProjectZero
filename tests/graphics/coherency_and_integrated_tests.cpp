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
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "buffer_hash_cs.hpp"
#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/gpu_coherency.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/kernel/async_io.hpp"
#include "pz/kernel/guest_thread.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/kernel/kernel_object.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/kernel/sync_primitives.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace {

using Microsoft::WRL::ComPtr;
using pz::core::ByteSize;
using pz::core::Duration;
using pz::core::ErrorCategory;
using pz::core::GuestVirtAddr;
using pz::exec::ExecutionEngine;
using pz::exec::HostImportRegistry;
using pz::exec::ModuleLoader;
using pz::exec::UnwindRegistry;
using pz::graphics::CoherentResourceDesc;
using pz::graphics::CpuDescriptorHandle;
using pz::graphics::DescriptorHeapKind;
using pz::graphics::GpuBufferDesc;
using pz::graphics::GpuHeapDomain;
using pz::graphics::GpuQueueType;
using pz::graphics::GpuResourceCoherencyClass;
using pz::graphics::GpuResourceId;
using pz::graphics::GpuResourceState;
using pz::graphics::GraphicsRuntime;
using pz::graphics::GraphicsRuntimeConfig;
using pz::kernel::AsyncReadRequest;
using pz::kernel::EventType;
using pz::kernel::GuestHandle;
using pz::kernel::GuestThreadDesc;
using pz::kernel::KernelEvent;
using pz::kernel::KernelObjectRef;
using pz::kernel::KernelObjectType;
using pz::kernel::KernelRuntime;
using pz::kernel::KernelRuntimeConfig;
using pz::kernel::WaitService;
using pz::kernel::WaitStatus;
using pz::kernel::kAccessAll;
using pz::kernel::kAccessRead;
using pz::memory::AddressingMode;
using pz::memory::BackingDomain;
using pz::memory::FenceDependency;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::VaHandle;
using pz::memory::VaReserveParams;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

// Workload H: All 6 supported ADR-012 coherency classes + rejection of Class 7
TEST(GraphicsCoherencyTest, WorkloadH_AllSixClassesSnapshotStabilityAliasesAndClass7Rejection) {
    GraphicsRuntimeConfig cfg;
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    auto rt_res = GraphicsRuntime::create(cfg);
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto& rt = *rt_res;
    auto& coh = rt->coherency();

    // Class 7: UnsynchronizedConcurrentCpuGpuAliased deterministically rejected
    {
        auto rej = coh.register_resource(CoherentResourceDesc{
            .size = ByteSize{4096},
            .coherency_class = GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased,
        });
        ASSERT_FALSE(rej.has_value());
        EXPECT_EQ(rej.error().category, ErrorCategory::UnsupportedFeature);
    }

    // Class 0: ImmutableGpu
    {
        auto id = *coh.register_resource(CoherentResourceDesc{
            .size = ByteSize{4096},
            .coherency_class = GpuResourceCoherencyClass::ImmutableGpu,
        });
        std::vector<std::byte> init_data(4096, std::byte{0x42});
        ASSERT_TRUE(coh.write_cpu_range(id, 0, init_data).has_value());

        const std::uint64_t next_ep = rt->copy_queue().last_submitted_epoch() + 1ULL;
        const FenceDependency dep{rt->copy_queue().domain_id(), next_ep};
        auto lease = *rt->command_pool().acquire_context(GpuQueueType::Copy);
        ASSERT_TRUE(coh.prepare_gpu_access(
            id, lease.recorder(), GpuQueueType::Copy, dep, GpuResourceState::CopySource).has_value());
        auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->copy_queue());
        ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ticket.epoch).has_value());

        // Subsequent CPU write to ImmutableGpu must be rejected with PermissionDenied
        auto post_write = coh.write_cpu_range(id, 0, init_data);
        ASSERT_FALSE(post_write.has_value());
        EXPECT_EQ(post_write.error().category, ErrorCategory::PermissionDenied);

        const std::array<FenceDependency, 1> deps{dep};
        ASSERT_TRUE(coh.retire_coherent_resource(id, deps).has_value());
    }

    // Class 1: ExplicitStagedUploadReadback + snapshot stability during pending GPU transfer
    {
        auto id = *coh.register_resource(CoherentResourceDesc{
            .size = ByteSize{4096},
            .coherency_class = GpuResourceCoherencyClass::ExplicitStagedUploadReadback,
            .allow_gpu_uav = true,
        });
        std::vector<std::byte> v1(4096, std::byte{0x11});
        std::vector<std::byte> v2(4096, std::byte{0x99});
        ASSERT_TRUE(coh.write_cpu_range(id, 0, v1).has_value());

        const std::uint64_t next_ep = rt->direct_queue().last_submitted_epoch() + 1ULL;
        const FenceDependency dep{rt->direct_queue().domain_id(), next_ep};
        auto lease = *rt->command_pool().acquire_context(GpuQueueType::Direct);
        ASSERT_TRUE(coh.prepare_gpu_access(
            id, lease.recorder(), GpuQueueType::Direct, dep, GpuResourceState::CopySource).has_value());

        // Mutate CPU range BEFORE GPU even executes the recorded copy -> snapshot v1 must stay intact!
        ASSERT_TRUE(coh.write_cpu_range(id, 0, v2).has_value());

        auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->direct_queue());
        ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(ticket.epoch).has_value());

        // Schedule readback of GPU state (must be v1 = 0x11, NOT v2 = 0x99!)
        ASSERT_TRUE(coh.record_gpu_write(id, GpuQueueType::Direct, dep, GpuResourceState::CopySource).has_value());
        // Reading before readback is scheduled/completed must fail
        std::vector<std::byte> out(4096);
        EXPECT_FALSE(coh.read_cpu_range(id, 0, out).has_value());

        const std::uint64_t rb_ep = rt->direct_queue().last_submitted_epoch() + 1ULL;
        const FenceDependency rb_dep{rt->direct_queue().domain_id(), rb_ep};
        auto rb_lease = *rt->command_pool().acquire_context(GpuQueueType::Direct);
        ASSERT_TRUE(coh.schedule_cpu_readback(
            id, 0, 4096, rb_lease.recorder(), GpuQueueType::Direct, rb_dep).has_value());
        auto rb_ticket = *rt->command_pool().submit_and_recycle(std::move(rb_lease), rt->direct_queue());
        ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(rb_ticket.epoch).has_value());
        ASSERT_TRUE(rt->poll_and_reclaim().has_value());

        ASSERT_TRUE(coh.read_cpu_range(id, 0, out).has_value());
        EXPECT_EQ(out[0], std::byte{0x11});
        EXPECT_EQ(out[4095], std::byte{0x11});

        const std::array<FenceDependency, 1> deps{rb_dep};
        ASSERT_TRUE(coh.retire_coherent_resource(id, deps).has_value());
    }

    // Class 2: PrivateWriteWatchCoherent (initial sync, then incremental GetWriteWatch on 1 page)
    {
        auto id = *coh.register_resource(CoherentResourceDesc{
            .size = ByteSize{16384},
            .coherency_class = GpuResourceCoherencyClass::PrivateWriteWatchCoherent,
        });
        auto* ptr = *coh.cpu_writable_ptr(id);
        ptr[0] = std::byte{0x01};
        ptr[4096] = std::byte{0x02};
        ptr[8192] = std::byte{0x03};
        ptr[12288] = std::byte{0x04};
        {
            const std::uint64_t ep0 = rt->copy_queue().last_submitted_epoch() + 1ULL;
            const FenceDependency dep0{rt->copy_queue().domain_id(), ep0};
            auto l0 = *rt->command_pool().acquire_context(GpuQueueType::Copy);
            ASSERT_TRUE(coh.prepare_gpu_access(
                id, l0.recorder(), GpuQueueType::Copy, dep0, GpuResourceState::CopySource).has_value());
            (void)rt->command_pool().submit_and_recycle(std::move(l0), rt->copy_queue());
            ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ep0).has_value());
        }

        ptr[4096] = std::byte{0x7A};  // Touch only page 1

        const std::uint64_t next_ep = rt->copy_queue().last_submitted_epoch() + 1ULL;
        const FenceDependency dep{rt->copy_queue().domain_id(), next_ep};
        auto lease = *rt->command_pool().acquire_context(GpuQueueType::Copy);
        auto prep = *coh.prepare_gpu_access(
            id, lease.recorder(), GpuQueueType::Copy, dep, GpuResourceState::CopySource);
        EXPECT_EQ(prep.upload_bytes_copied, 4096ULL)
            << "dirty_ranges_uploaded=" << prep.dirty_ranges_uploaded;
        auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->copy_queue());
        ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ticket.epoch).has_value());
        const std::array<FenceDependency, 1> deps{dep};
        ASSERT_TRUE(coh.retire_coherent_resource(id, deps).has_value());
    }

    // Classes 3 & 4: SmallBufferShadowDiff (<= 64 KiB) & ScopedEpochPageTrap (> 64 KiB) with MapViewOfFile3 aliases
    {
        MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
        PhysicalMemoryManager phys{budget};
        GuestVaConfig va_cfg;
        va_cfg.aperture_size = binary_mib(16);
        va_cfg.mode = AddressingMode::DirectIdentity;
        va_cfg.partition_count = 4;
        auto va = *GuestVaManager::create(va_cfg, budget, phys);

        // Class 3: SmallBufferShadowDiff (16 KiB) with MapViewOfFile3 alias
        auto b_small = *phys.allocate(PhysicalBackingDesc{.size = binary_kib(64), .max_access = PageAccess::ReadWrite});
        auto h_s1 = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
        auto h_s2 = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
        ASSERT_TRUE(va->map_physical(h_s1, ByteSize{0}, binary_kib(64), b_small, ByteSize{0}, PageAccess::ReadWrite).has_value());
        ASSERT_TRUE(va->map_physical(h_s2, ByteSize{0}, binary_kib(64), b_small, ByteSize{0}, PageAccess::ReadWrite).has_value());
        void* s1_ptr = va->query_allocation(h_s1)->host_base.as_ptr();
        void* s2_ptr = va->query_allocation(h_s2)->host_base.as_ptr();

        auto id3 = *coh.register_resource(CoherentResourceDesc{
            .size = ByteSize{16384},
            .coherency_class = GpuResourceCoherencyClass::SmallBufferShadowDiff,
            .external_cpu_view = s1_ptr,
            .backing_id = b_small,
        });
        ASSERT_TRUE(coh.register_cpu_alias_view(id3, s2_ptr, ByteSize{16384}).has_value());
        // Initial upload sync so second prepare exercises shadow_diff_scans
        {
            const std::uint64_t ep3_init = rt->copy_queue().last_submitted_epoch() + 1ULL;
            const FenceDependency dep3_init{rt->copy_queue().domain_id(), ep3_init};
            auto l3_init = *rt->command_pool().acquire_context(GpuQueueType::Copy);
            ASSERT_TRUE(coh.prepare_gpu_access(id3, l3_init.recorder(), GpuQueueType::Copy, dep3_init, GpuResourceState::CopySource).has_value());
            (void)rt->command_pool().submit_and_recycle(std::move(l3_init), rt->copy_queue());
            ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ep3_init).has_value());
        }
        // Write through alias s2_ptr -> SmallBufferShadowDiff must detect incremental dirty span!
        static_cast<std::byte*>(s2_ptr)[512] = std::byte{0xCD};

        const std::uint64_t ep3 = rt->copy_queue().last_submitted_epoch() + 1ULL;
        const FenceDependency dep3{rt->copy_queue().domain_id(), ep3};
        auto l3 = *rt->command_pool().acquire_context(GpuQueueType::Copy);
        auto prep3 = *coh.prepare_gpu_access(id3, l3.recorder(), GpuQueueType::Copy, dep3, GpuResourceState::CopySource);
        EXPECT_TRUE(prep3.upload_recorded);
        EXPECT_GT(prep3.upload_bytes_copied, 0ULL);
        EXPECT_LT(prep3.upload_bytes_copied, 16384ULL);
        EXPECT_GE(coh.query_stats(id3)->shadow_diff_scans, 1ULL);
        (void)rt->command_pool().submit_and_recycle(std::move(l3), rt->copy_queue());
        ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ep3).has_value());
        ASSERT_TRUE(coh.retire_coherent_resource(id3, std::array<FenceDependency, 1>{dep3}).has_value());

        // Class 4: ScopedEpochPageTrap (128 KiB) with MapViewOfFile3 alias
        auto b_trap = *phys.allocate(PhysicalBackingDesc{.size = binary_kib(128), .max_access = PageAccess::ReadWrite});
        auto h_t1 = *va->reserve(VaReserveParams{binary_kib(128), GuestVirtAddr{0}, 0});
        auto h_t2 = *va->reserve(VaReserveParams{binary_kib(128), GuestVirtAddr{0}, 0});
        ASSERT_TRUE(va->map_physical(h_t1, ByteSize{0}, binary_kib(128), b_trap, ByteSize{0}, PageAccess::ReadWrite).has_value());
        ASSERT_TRUE(va->map_physical(h_t2, ByteSize{0}, binary_kib(128), b_trap, ByteSize{0}, PageAccess::ReadWrite).has_value());
        void* t1_ptr = va->query_allocation(h_t1)->host_base.as_ptr();
        void* t2_ptr = va->query_allocation(h_t2)->host_base.as_ptr();

        auto id4 = *coh.register_resource(CoherentResourceDesc{
            .size = binary_kib(128),
            .coherency_class = GpuResourceCoherencyClass::ScopedEpochPageTrap,
            .external_cpu_view = t1_ptr,
            .page_trap_tile_size = 4096,
            .backing_id = b_trap,
        });
        ASSERT_TRUE(coh.register_cpu_alias_view(id4, t2_ptr, binary_kib(128)).has_value());
        // Initial upload sync with rearm=false so arm_page_trap_epoch is explicitly tested below
        {
            const std::uint64_t ep_init = rt->copy_queue().last_submitted_epoch() + 1ULL;
            const FenceDependency dep_init{rt->copy_queue().domain_id(), ep_init};
            auto l_init = *rt->command_pool().acquire_context(GpuQueueType::Copy);
            ASSERT_TRUE(coh.prepare_gpu_access(id4, l_init.recorder(), GpuQueueType::Copy, dep_init, GpuResourceState::CopySource, false).has_value());
            (void)rt->command_pool().submit_and_recycle(std::move(l_init), rt->copy_queue());
            ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ep_init).has_value());
        }
        ASSERT_TRUE(coh.arm_page_trap_epoch(id4).has_value());

        // First write through alias t2_ptr triggers 1 scoped VEH fault on that 4 KiB tile
        static_cast<volatile std::byte*>(t2_ptr)[4096 * 3 + 17] = std::byte{0xEF};
        // Second write on same tile must NOT fault again
        static_cast<volatile std::byte*>(t2_ptr)[4096 * 3 + 18] = std::byte{0xFE};

        const std::uint64_t ep4 = rt->copy_queue().last_submitted_epoch() + 1ULL;
        const FenceDependency dep4{rt->copy_queue().domain_id(), ep4};
        auto l4 = *rt->command_pool().acquire_context(GpuQueueType::Copy);
        auto prep4 = *coh.prepare_gpu_access(id4, l4.recorder(), GpuQueueType::Copy, dep4, GpuResourceState::CopySource);
        EXPECT_TRUE(prep4.upload_recorded);
        EXPECT_EQ(prep4.upload_bytes_copied, 4096ULL);
        EXPECT_EQ(coh.query_stats(id4)->page_trap_faults, 1ULL);
        (void)rt->command_pool().submit_and_recycle(std::move(l4), rt->copy_queue());
        ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ep4).has_value());
        ASSERT_TRUE(coh.retire_coherent_resource(id4, std::array<FenceDependency, 1>{dep4}).has_value());

        ASSERT_TRUE(va->release(h_s1).has_value());
        ASSERT_TRUE(va->release(h_s2).has_value());
        ASSERT_TRUE(va->release(h_t1).has_value());
        ASSERT_TRUE(va->release(h_t2).has_value());
        ASSERT_TRUE(phys.release(b_small).has_value());
        ASSERT_TRUE(phys.release(b_trap).has_value());
    }

    // Class 5: DirectGpuUploadHeap (if supported by hardware/OS)
    if (rt->device().capabilities().gpu_upload_heap_supported) {
        auto id5 = *coh.register_resource(CoherentResourceDesc{
            .size = ByteSize{4096},
            .coherency_class = GpuResourceCoherencyClass::DirectGpuUploadHeap,
        });
        auto* ptr5 = *coh.cpu_writable_ptr(id5);
        ptr5[0] = std::byte{0x55};
        const std::uint64_t ep5 = rt->copy_queue().last_submitted_epoch() + 1ULL;
        const FenceDependency dep5{rt->copy_queue().domain_id(), ep5};
        auto l5 = *rt->command_pool().acquire_context(GpuQueueType::Copy);
        ASSERT_TRUE(coh.prepare_gpu_access(id5, l5.recorder(), GpuQueueType::Copy, dep5).has_value());
        (void)rt->command_pool().submit_and_recycle(std::move(l5), rt->copy_queue());
        ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(ep5).has_value());
        ASSERT_TRUE(coh.retire_coherent_resource(id5, std::array<FenceDependency, 1>{dep5}).has_value());
    }

    ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());
    EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
}

// Workload I: Full-stack payload_m5_graphics.dll via pz_exec + pz_kernel IOCP + D3D12 compute
struct M5Bridge {
    KernelRuntime* kernel_rt{nullptr};
    GraphicsRuntime* gfx_rt{nullptr};
    VaHandle shared_va{};
    void* guest_buf{nullptr};
    std::vector<std::byte> readback_copy{};
    std::uint64_t reported_hash{0};
    std::uint64_t reported_bytes{0};
};

M5Bridge& m5_bridge() {
    static M5Bridge b;
    return b;
}

extern "C" {

void* m5_get_shared_buffer(uint32_t) {
    return m5_bridge().guest_buf;
}

uint64_t m5_async_read_and_wait(uint64_t file_handle, uint64_t offset, uint64_t byte_count, void* dest_buf) {
    auto* krt = m5_bridge().kernel_rt;
    if (krt == nullptr) return 0ULL;
    auto ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
    auto ev_h = *krt->handles().insert(ev, kAccessAll);
    AsyncReadRequest req;
    req.file_handle = GuestHandle{file_handle};
    req.dest_va_handle = m5_bridge().shared_va;
    req.dest_guest_addr = GuestVirtAddr{reinterpret_cast<std::uintptr_t>(dest_buf)};
    req.byte_count = ByteSize{byte_count};
    req.file_offset = offset;
    req.completion_event = ev_h;
    auto id = *krt->async_io().submit_read(std::move(req));
    (void)WaitService::wait_single(*ev, 1ULL, Duration{5'000'000'000ULL});
    const auto comp = *krt->async_io().query_completion(id);
    (void)krt->async_io().acknowledge_and_reclaim(id);
    (void)krt->handles().close(ev_h);
    return comp.bytes_transferred;
}

uint64_t m5_run_compute_and_render(const void* input_data, uint32_t byte_count, uint32_t seed) {
    auto* grt = m5_bridge().gfx_rt;
    if (grt == nullptr || byte_count == 0) return 0ULL;
    ID3D12Device* dev = grt->device().native_device();

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 2;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {2, ranges};

    D3D12_ROOT_SIGNATURE_DESC rs_desc{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig;
    ComPtr<ID3DBlob> err;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return 0ULL;
    ComPtr<ID3D12RootSignature> root_sig;
    if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root_sig)))) return 0ULL;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root_sig.Get();
    pso_desc.CS = {kBufferHashCsDxil, sizeof(kBufferHashCsDxil)};
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(dev->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso)))) return 0ULL;

    const std::uint32_t count = byte_count / sizeof(std::uint32_t);
    auto in_buf = *grt->gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{byte_count}, .domain = GpuHeapDomain::DefaultDeviceLocal});
    auto out_buf = *grt->gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{byte_count}, .domain = GpuHeapDomain::DefaultDeviceLocal, .allow_uav = true});
    auto rb_buf = *grt->gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{byte_count}, .domain = GpuHeapDomain::Readback, .use_placed_suballocation = false});

    auto slice = *grt->gpu_memory().allocate_upload_slice(byte_count, 256);
    std::memcpy(slice.mapped_cpu_ptr, input_data, byte_count);

    auto c_srv = *grt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    auto c_uav = *grt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_d{};
    srv_d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv_d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_d.Buffer = {0, count, sizeof(std::uint32_t), D3D12_BUFFER_SRV_FLAG_NONE};
    (void)grt->descriptors().create_buffer_srv(c_srv, grt->gpu_memory().native_resource(in_buf), srv_d);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_d{};
    uav_d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav_d.Buffer = {0, count, sizeof(std::uint32_t), 0, D3D12_BUFFER_UAV_FLAG_NONE};
    (void)grt->descriptors().create_buffer_uav(c_uav, grt->gpu_memory().native_resource(out_buf), uav_d);

    const std::uint64_t next_ep = grt->compute_queue().last_submitted_epoch() + 1ULL;
    const std::array<FenceDependency, 1> dep{{{grt->compute_queue().domain_id(), next_ep}}};
    const std::array<CpuDescriptorHandle, 2> tbl_arr{c_srv, c_uav};
    auto gpu_tbl = *grt->descriptors().publish_transient_table(DescriptorHeapKind::CbvSrvUav, tbl_arr, dep);

    auto lease = *grt->command_pool().acquire_context(GpuQueueType::Compute);
    auto& rec = lease.recorder();
    ID3D12Resource* in_r = grt->gpu_memory().native_resource(in_buf);
    ID3D12Resource* out_r = grt->gpu_memory().native_resource(out_buf);
    ID3D12Resource* rb_r = grt->gpu_memory().native_resource(rb_buf);

    rec.copy_buffer_region(in_r, 0, slice.upload_resource, slice.offset, byte_count);
    rec.transition_resource(in_r, GpuResourceState::CopyDest, GpuResourceState::NonPixelShaderResource);
    rec.transition_resource(out_r, GpuResourceState::Common, GpuResourceState::UnorderedAccess);
    rec.flush_barriers();
    ID3D12DescriptorHeap* heaps[1]{grt->descriptors().native_shader_visible_cbv_srv_uav_heap()};
    rec.set_descriptor_heaps(heaps);
    rec.set_compute_pipeline(root_sig.Get(), pso.Get());
    const std::uint32_t cvals[2]{count, seed};
    rec.set_compute_root_32bit_constants(0, 2, cvals);
    rec.set_compute_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{gpu_tbl.gpu_handle_ptr});
    rec.dispatch((count + 63U) / 64U, 1, 1);
    rec.uav_barrier(out_r);
    rec.transition_resource(out_r, GpuResourceState::UnorderedAccess, GpuResourceState::CopySource);
    rec.flush_barriers();
    rec.copy_buffer_region(rb_r, 0, out_r, 0, byte_count);

    auto ticket = *grt->command_pool().submit_and_recycle(std::move(lease), grt->compute_queue());
    grt->gpu_memory().seal_upload_slice(slice.slice_token, dep);
    (void)grt->compute_queue().wait_for_epoch_cpu(ticket.epoch);

    const auto* mapped = grt->gpu_memory().query_resource(rb_buf)->mapped_cpu_ptr;
    m5_bridge().readback_copy.assign(mapped, mapped + byte_count);

    (void)grt->descriptors().free_cpu_descriptor(c_srv);
    (void)grt->descriptors().free_cpu_descriptor(c_uav);
    (void)grt->gpu_memory().retire_resource(in_buf, dep);
    (void)grt->gpu_memory().retire_resource(out_buf, dep);
    (void)grt->gpu_memory().retire_resource(rb_buf, dep);
    (void)grt->wait_for_gpu_idle();
    return byte_count;
}

void* m5_get_readback_buffer() {
    return m5_bridge().readback_copy.data();
}

void m5_report_checksum(uint32_t, uint64_t fnv1a, uint64_t out_bytes) {
    m5_bridge().reported_hash = fnv1a;
    m5_bridge().reported_bytes = out_bytes;
}

}  // extern "C"

TEST(GraphicsIntegratedTest, WorkloadI_FullStackGuestThreadIocpAndD3d12Compute) {
    const auto temp_root = std::filesystem::temp_directory_path() /
                           ("pz_m5_integ_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(temp_root);

    constexpr std::uint32_t kCount = 128;
    constexpr std::uint32_t kBytes = kCount * sizeof(std::uint32_t);
    constexpr std::uint32_t kSeed = 0xCAFEBABEU;
    std::vector<std::uint32_t> input_words(kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        input_words[i] = i * 31U + 5U;
    }
    {
        std::ofstream f(temp_root / "gpu_in.bin", std::ios::binary);
        f.write(reinterpret_cast<const char*>(input_words.data()), kBytes);
    }

    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig va_cfg;
    va_cfg.aperture_size = binary_mib(16);
    va_cfg.mode = AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *GuestVaManager::create(va_cfg, budget, phys);
    UnwindRegistry unwind;
    ModuleLoader loader{*va, phys, unwind};
    ExecutionEngine engine{loader, *va};

    KernelRuntimeConfig kcfg;
    kcfg.sandbox_root = temp_root;
    auto krt = *KernelRuntime::create(kcfg, *va, loader, engine);
    GraphicsRuntimeConfig gcfg;
    gcfg.device.enable_debug_layer = true;
    gcfg.device.enable_gpu_based_validation = true;
    auto grt = *GraphicsRuntime::create(gcfg);

    m5_bridge().readback_copy.clear();
    m5_bridge().reported_hash = 0;
    m5_bridge().reported_bytes = 0;
    m5_bridge().kernel_rt = krt.get();
    m5_bridge().gfx_rt = grt.get();

    HostImportRegistry imports;
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_get_shared_buffer", &m5_get_shared_buffer).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_async_read_and_wait", &m5_async_read_and_wait).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_g_run_compute_and_render", &m5_run_compute_and_render).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_g_get_readback_buffer", &m5_get_readback_buffer).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_report_checksum", &m5_report_checksum).has_value());

    const auto mod_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m5_graphics.dll";
    std::ifstream mfile(mod_path, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(mfile.is_open());
    std::vector<std::byte> mod_bytes(static_cast<std::size_t>(mfile.tellg()));
    mfile.seekg(0, std::ios::beg);
    mfile.read(reinterpret_cast<char*>(mod_bytes.data()), static_cast<std::streamsize>(mod_bytes.size()));

    auto mod = *loader.load_module(mod_bytes, imports);
    auto entry_fn = *loader.resolve_export(mod, "pz_m5_graphics_entry");

    auto backing = *phys.allocate(PhysicalBackingDesc{.size = binary_kib(64), .max_access = PageAccess::ReadWrite});
    auto va_h = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(va_h, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());
    const GuestVirtAddr base = va->query_allocation(va_h)->guest_base;

    m5_bridge().shared_va = va_h;
    m5_bridge().guest_buf = va->translate(base, ByteSize{kBytes}, PageAccess::ReadWrite)->as_ptr();

    auto file = *krt->filesystem()->open_file_read_only("gpu_in.bin");
    auto file_h = *krt->handles().insert(file, kAccessRead);

    struct GuestArgs {
        std::uint64_t file_handle;
        std::uint32_t byte_count;
        std::uint32_t seed;
    };
    auto* args_ptr = reinterpret_cast<GuestArgs*>(
        va->translate(GuestVirtAddr{base.value() + 4096ULL}, ByteSize{sizeof(GuestArgs)}, PageAccess::ReadWrite)->as_ptr());
    *args_ptr = GuestArgs{file_h.value(), kBytes, kSeed};

    GuestThreadDesc td;
    td.module = mod;
    td.entry_point = entry_fn;
    td.arg0 = reinterpret_cast<std::uintptr_t>(args_ptr);
    auto thr = *krt->threads().create_thread(td);
    ASSERT_EQ(krt->threads().join_thread(thr.first, Duration{5'000'000'000ULL})->status, WaitStatus::Signaled);

    auto thr_obj = *krt->handles().resolve_as<pz::kernel::GuestThread>(
        thr.first, KernelObjectType::Thread, kAccessAll);
    EXPECT_EQ(thr_obj->info().exit_code, 0ULL);
    EXPECT_EQ(m5_bridge().reported_bytes, kBytes);

    // Verify FNV-1a64 of GPU-computed output matches CPU reference
    std::vector<std::uint32_t> expected_words(kCount);
    for (std::uint32_t i = 0; i < kCount; ++i) {
        std::uint32_t x = input_words[i] ^ kSeed ^ i;
        x = (x ^ 2166136261u) * 16777619u;
        x ^= (x >> 16);
        x *= 0x85ebca6bu;
        x ^= (x >> 13);
        x *= 0xc2b2ae35u;
        x ^= (x >> 16);
        expected_words[i] = x;
    }
    const auto* expected_bytes = reinterpret_cast<const std::uint8_t*>(expected_words.data());
    std::uint64_t expected_hash = 14695981039346656037ULL;
    for (std::uint32_t i = 0; i < kBytes; ++i) {
        expected_hash ^= static_cast<std::uint64_t>(expected_bytes[i]);
        expected_hash *= 1099511628211ULL;
    }
    EXPECT_EQ(m5_bridge().reported_hash, expected_hash);

    EXPECT_EQ(grt->device().info_queue_error_count(), 0ULL);
    ASSERT_TRUE(grt->shutdown().has_value());
    EXPECT_EQ(grt->device().report_live_device_objects_summary(), 0ULL);
    ASSERT_TRUE(krt->shutdown().has_value());
    ASSERT_TRUE(va->release(va_h).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
    ASSERT_TRUE(loader.unload_module(mod).has_value());
    m5_bridge().kernel_rt = nullptr;
    m5_bridge().gfx_rt = nullptr;

    std::error_code ec;
    std::filesystem::remove_all(temp_root, ec);
}

}  // namespace
