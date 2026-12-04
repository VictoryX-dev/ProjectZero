// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <Psapi.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "buffer_hash_cs.hpp"

#include <pz/core/cpu_features.hpp>
#include <pz/core/platform_caps.hpp>
#include <pz/core/scope.hpp>
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/graphics/command_submission.hpp>
#include <pz/graphics/d3d12_device.hpp>
#include <pz/graphics/descriptors.hpp>
#include <pz/graphics/gpu_coherency.hpp>
#include <pz/graphics/gpu_memory.hpp>
#include <pz/graphics/gpu_queues.hpp>
#include <pz/graphics/graphics_runtime.hpp>
#include <pz/graphics/graphics_types.hpp>
#include <pz/memory/guest_va_manager.hpp>
#include <pz/memory/memory_budget.hpp>
#include <pz/memory/memory_units.hpp>
#include <pz/memory/os_memory_interface.hpp>
#include <pz/memory/physical_memory.hpp>
#include <pz/memory/retirement_manager.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using pz::core::ByteSize;
using pz::core::Duration;
using pz::core::GuestVirtAddr;
using pz::core::MonotonicClock;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::make_scope_exit;
using pz::core::platform_capabilities;
using pz::graphics::CoherentResourceDesc;
using pz::graphics::CommandContextPool;
using pz::graphics::CpuDescriptorHandle;
using pz::graphics::D3d12DeviceConfig;
using pz::graphics::DescriptorHeapKind;
using pz::graphics::DescriptorSystem;
using pz::graphics::GpuBufferDesc;
using pz::graphics::GpuCoherencyManager;
using pz::graphics::GpuHeapDomain;
using pz::graphics::GpuMemoryConfig;
using pz::graphics::GpuMemoryManager;
using pz::graphics::GpuQueueContext;
using pz::graphics::GpuQueueType;
using pz::graphics::GpuResourceCoherencyClass;
using pz::graphics::GpuResourceState;
using pz::graphics::GpuTimestampProfiler;
using pz::graphics::GraphicsRuntime;
using pz::graphics::GraphicsRuntimeConfig;
using pz::memory::AddressingMode;
using pz::memory::BackingDomain;
using pz::memory::FenceDependency;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::VaReserveParams;
using pz::memory::Win32OsMemoryProvider;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

volatile std::uint64_t g_dce_sink = 0;

inline void do_not_optimize(std::uint64_t v) noexcept {
#if defined(__clang__)
    asm volatile("" : : "r,m"(v) : "memory");
#else
    g_dce_sink = g_dce_sink ^ v;
#endif
}

struct ProcMem {
    std::uint64_t ws_mib{0};
    std::uint64_t commit_mib{0};
};

[[nodiscard]] ProcMem query_proc_mem() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(
            GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
            sizeof(pmc)) != 0) {
        return ProcMem{
            static_cast<std::uint64_t>(pmc.WorkingSetSize) / (1024ULL * 1024ULL),
            static_cast<std::uint64_t>(pmc.PrivateUsage) / (1024ULL * 1024ULL),
        };
    }
    return {};
}

[[nodiscard]] double pct(const std::vector<double>& sorted, double p) noexcept {
    if (sorted.empty()) {
        return 0.0;
    }
    const double idx = (p / 100.0) * static_cast<double>(sorted.size() - 1);
    const auto lo = static_cast<std::size_t>(std::floor(idx));
    const auto hi = static_cast<std::size_t>(std::ceil(idx));
    if (lo == hi) {
        return sorted[lo];
    }
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

void print_section(std::string_view title) {
    std::cout << "\n=== " << title << " ===\n";
    std::cout
        << std::left << std::setw(42) << "Workload"
        << std::right << std::setw(7) << "Smpl"
        << std::setw(10) << "P50(ns)"
        << std::setw(10) << "P95(ns)"
        << std::setw(10) << "P99(ns)"
        << std::setw(11) << "P99.9(ns)"
        << std::setw(13) << "Ops/sec"
        << "  Extra\n";
    std::cout << std::string(132, '-') << '\n';
}

void print_dist(
    std::string_view name,
    std::vector<double> samples,
    std::uint64_t total_ops,
    std::uint64_t wall_ns,
    std::string_view extra = {}) {
    std::sort(samples.begin(), samples.end());
    const double wall_s = static_cast<double>((std::max<std::uint64_t>)(wall_ns, 1ULL)) / 1e9;
    const double ops_s = static_cast<double>(total_ops) / wall_s;
    std::cout
        << std::left << std::setw(42) << name
        << std::right << std::setw(7) << samples.size()
        << std::fixed << std::setprecision(1)
        << std::setw(10) << pct(samples, 50.0)
        << std::setw(10) << pct(samples, 95.0)
        << std::setw(10) << pct(samples, 99.0)
        << std::setw(11) << pct(samples, 99.9)
        << std::setprecision(0)
        << std::setw(13) << ops_s;
    if (!extra.empty()) {
        std::cout << "  " << extra;
    }
    std::cout << '\n';
}

struct ComputePipelineBundle {
    ComPtr<ID3D12RootSignature> root_sig{};
    ComPtr<ID3D12PipelineState> pso{};
};

[[nodiscard]] ComputePipelineBundle create_hash_compute_pipeline(ID3D12Device* dev) {
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].RegisterSpace = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;

    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].RegisterSpace = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 2;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 2;
    rs_desc.pParameters = params;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> sig_blob;
    ComPtr<ID3DBlob> err_blob;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob))) {
        std::cerr << "D3D12SerializeRootSignature failed\n";
        std::abort();
    }

    ComputePipelineBundle b{};
    if (FAILED(dev->CreateRootSignature(
            0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), IID_PPV_ARGS(&b.root_sig)))) {
        std::cerr << "CreateRootSignature failed\n";
        std::abort();
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = b.root_sig.Get();
    pso_desc.CS.pShaderBytecode = kBufferHashCsDxil;
    pso_desc.CS.BytecodeLength = sizeof(kBufferHashCsDxil);
    if (FAILED(dev->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&b.pso)))) {
        std::cerr << "CreateComputePipelineState failed\n";
        std::abort();
    }
    return b;
}

// -----------------------------------------------------------------------------
// 1. Resource Creation vs Placed Suballocation (Raw D3D12 vs pz_graphics)
// -----------------------------------------------------------------------------
void bench_resource_creation(GraphicsRuntime& rt) {
    print_section("1. Resource Creation vs Placed Suballocation (Raw D3D12 vs pz_graphics)");
    ID3D12Device* dev = rt.device().native_device();

    for (std::uint64_t sz : {65536ULL, 1024ULL * 1024ULL}) {
        const std::string tag = (sz == 65536ULL) ? "64KiB" : "1MiB";
        constexpr std::size_t kSamples = 1000;

        // 1A. Minimal Raw Native D3D12 CreateCommittedResource + Release
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = sz;
            rd.Height = 1;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            for (int w = 0; w < 20; ++w) {
                ComPtr<ID3D12Resource> tmp;
                (void)dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tmp));
            }
            std::vector<double> lat;
            lat.reserve(kSamples);
            std::uint64_t acc = 0;
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < kSamples; ++i) {
                const auto t0 = MonotonicClock::now();
                ComPtr<ID3D12Resource> res;
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res)))) {
                    std::abort();
                }
                acc ^= res->GetGPUVirtualAddress();
                res.Reset();
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            do_not_optimize(acc);
            print_dist("raw_d3d12/committed_buf (" + tag + ")", std::move(lat), kSamples, elapsed_between(w0, w1).nanoseconds);
        }

        // 1B. pz_graphics Committed Buffer (create + immediate retire/poll)
        {
            GpuBufferDesc desc{};
            desc.size = ByteSize{sz};
            desc.domain = GpuHeapDomain::DefaultDeviceLocal;
            desc.use_placed_suballocation = false;

            std::vector<double> lat;
            lat.reserve(kSamples);
            std::uint64_t acc = 0;
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < kSamples; ++i) {
                const auto t0 = MonotonicClock::now();
                auto id = rt.gpu_memory().create_buffer(desc);
                if (!id) {
                    std::abort();
                }
                acc ^= id->value();
                (void)rt.gpu_memory().retire_resource(*id, {});
                (void)rt.retirement().poll();
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            do_not_optimize(acc);
            print_dist("pz/committed_buf (" + tag + ")", std::move(lat), kSamples, elapsed_between(w0, w1).nanoseconds);
        }

        // 1C. pz_graphics Placed Suballocation in Persistent DEFAULT Heap
        {
            GpuBufferDesc desc{};
            desc.size = ByteSize{sz};
            desc.domain = GpuHeapDomain::DefaultDeviceLocal;
            desc.use_placed_suballocation = true;

            for (int w = 0; w < 20; ++w) {
                auto id = rt.gpu_memory().create_buffer(desc);
                (void)rt.gpu_memory().retire_resource(*id, {});
                (void)rt.retirement().poll();
            }

            std::vector<double> lat;
            lat.reserve(kSamples);
            std::uint64_t acc = 0;
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < kSamples; ++i) {
                const auto t0 = MonotonicClock::now();
                auto id = rt.gpu_memory().create_buffer(desc);
                if (!id) {
                    std::abort();
                }
                acc ^= id->value();
                (void)rt.gpu_memory().retire_resource(*id, {});
                (void)rt.retirement().poll();
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            do_not_optimize(acc);
            const auto m = rt.gpu_memory().metrics();
            std::string extra = "frag=" + std::to_string(m.fragmentation_ratio).substr(0, 5) +
                                " heap=" + std::to_string(m.persistent_heap_reserved_bytes / (1024 * 1024)) + "MiB";
            print_dist("pz/placed_suballoc (" + tag + ")", std::move(lat), kSamples, elapsed_between(w0, w1).nanoseconds, extra);
        }
    }
}

// -----------------------------------------------------------------------------
// 2. Descriptor Allocation & Shader-Visible Publication (10,000 samples)
// -----------------------------------------------------------------------------
void bench_descriptors(GraphicsRuntime& rt) {
    print_section("2. Descriptor Staging Allocation & Transient Publication (10,000 samples)");

    auto buf = rt.gpu_memory().create_buffer(GpuBufferDesc{ByteSize{4096}, GpuHeapDomain::DefaultDeviceLocal, true, true, "desc_bench"});
    if (!buf) {
        std::abort();
    }
    ID3D12Resource* res = rt.gpu_memory().native_resource(*buf);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.FirstElement = 0;
    srv.Buffer.NumElements = 1024;
    srv.Buffer.StructureByteStride = 4;

    // 2A. CPU Descriptor allocate + create_buffer_srv + free (batch=16)
    {
        constexpr std::size_t kSamples = 10000;
        constexpr std::size_t kBatch = 16;
        std::vector<double> lat;
        lat.reserve(kSamples);
        std::uint64_t acc = 0;
        const auto w0 = MonotonicClock::now();
        for (std::size_t s = 0; s < kSamples; ++s) {
            const auto t0 = MonotonicClock::now();
            for (std::size_t b = 0; b < kBatch; ++b) {
                auto h = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
                if (!h || !rt.descriptors().create_buffer_srv(*h, res, srv)) {
                    std::abort();
                }
                acc ^= h->value();
                if (!rt.descriptors().free_cpu_descriptor(*h)) {
                    std::abort();
                }
            }
            const auto t1 = MonotonicClock::now();
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds) / static_cast<double>(kBatch));
        }
        const auto w1 = MonotonicClock::now();
        do_not_optimize(acc);
        print_dist("desc/cpu_alloc+srv+free (batch=16)", std::move(lat), kSamples * kBatch, elapsed_between(w0, w1).nanoseconds);
    }

    // 2B. Shader-visible transient table publication (1, 4, 16 descriptors/table)
    std::vector<CpuDescriptorHandle> staged(16);
    for (std::size_t i = 0; i < 16; ++i) {
        auto h = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        if (!h || !rt.descriptors().create_buffer_srv(*h, res, srv)) {
            std::abort();
        }
        staged[i] = *h;
    }

    for (std::size_t tbl_sz : {std::size_t{1}, std::size_t{4}, std::size_t{16}}) {
        constexpr std::size_t kSamples = 10000;
        constexpr std::size_t kBatch = 8;
        std::vector<double> lat;
        lat.reserve(kSamples);
        std::uint64_t acc = 0;
        // Dep epoch 0 is already completed so ring reclaims deterministically without GPU stalls.
        const FenceDependency dep{rt.direct_queue().domain_id(), 0};
        const auto w0 = MonotonicClock::now();
        for (std::size_t s = 0; s < kSamples; ++s) {
            const auto t0 = MonotonicClock::now();
            for (std::size_t b = 0; b < kBatch; ++b) {
                auto tbl = rt.descriptors().publish_transient_table(
                    DescriptorHeapKind::CbvSrvUav,
                    std::span<const CpuDescriptorHandle>{staged.data(), tbl_sz},
                    std::span<const FenceDependency>{&dep, 1});
                if (!tbl) {
                    std::abort();
                }
                acc ^= tbl->gpu_handle_ptr;
            }
            const auto t1 = MonotonicClock::now();
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds) / static_cast<double>(kBatch));
        }
        const auto w1 = MonotonicClock::now();
        do_not_optimize(acc);
        print_dist(
            "desc/publish_transient (" + std::to_string(tbl_sz) + " descs)",
            std::move(lat),
            kSamples * kBatch,
            elapsed_between(w0, w1).nanoseconds);
    }

    for (auto h : staged) {
        (void)rt.descriptors().free_cpu_descriptor(h);
    }
    (void)rt.gpu_memory().retire_resource(*buf, {});
    (void)rt.retirement().poll();
}

// -----------------------------------------------------------------------------
// 3. Command Recording: Minimal Raw D3D12 vs DirectRecorder vs LinearCommandIR
//    (64, 256, 1024 commands/list; 1T & 4T parallel recording!)
// -----------------------------------------------------------------------------
void bench_command_recording(GraphicsRuntime& rt, const ComputePipelineBundle& pipe) {
    print_section("3. Command Recording: Raw D3D12 vs DirectRecorder vs LinearCommandIR (1T & 4T)");
    ID3D12Device* dev = rt.device().native_device();

    auto uav_buf = rt.gpu_memory().create_buffer(GpuBufferDesc{ByteSize{4096}, GpuHeapDomain::DefaultDeviceLocal, true, true, "rec_uav"});
    if (!uav_buf) {
        std::abort();
    }
    ID3D12Resource* res = rt.gpu_memory().native_resource(*uav_buf);
    ID3D12DescriptorHeap* heap = rt.descriptors().native_shader_visible_cbv_srv_uav_heap();
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu_h = heap->GetGPUDescriptorHandleForHeapStart();
    const std::uint32_t consts[2] = {64u, 12345u};

    for (std::uint32_t cmds : {64u, 256u, 1024u}) {
        constexpr std::size_t kSamples = 1000;

        // 3A. Minimal Raw Native D3D12 Recording
        {
            ComPtr<ID3D12CommandAllocator> alloc;
            ComPtr<ID3D12GraphicsCommandList> cmd;
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&alloc))) ||
                FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd)))) {
                std::abort();
            }
            (void)cmd->Close();

            std::vector<double> lat;
            lat.reserve(kSamples);
            const auto w0 = MonotonicClock::now();
            for (std::size_t s = 0; s < kSamples; ++s) {
                const auto t0 = MonotonicClock::now();
                (void)alloc->Reset();
                (void)cmd->Reset(alloc.Get(), pipe.pso.Get());
                cmd->SetComputeRootSignature(pipe.root_sig.Get());
                cmd->SetDescriptorHeaps(1, &heap);
                cmd->SetComputeRootDescriptorTable(1, gpu_h);
                D3D12_RESOURCE_BARRIER uav_b{};
                uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uav_b.UAV.pResource = res;
                for (std::uint32_t c = 0; c < cmds; ++c) {
                    cmd->SetComputeRoot32BitConstants(0, 2, consts, 0);
                    cmd->ResourceBarrier(1, &uav_b);
                    cmd->Dispatch(1, 1, 1);
                }
                (void)cmd->Close();
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            print_dist(
                "rec/raw_d3d12 (" + std::to_string(cmds) + " cmds, 1T)",
                std::move(lat),
                kSamples,
                elapsed_between(w0, w1).nanoseconds);
        }

        // 3B & 3C. pz_graphics DirectD3d12CommandRecorder vs LinearCommandIrRecorder (1T)
        for (bool use_ir : {false, true}) {
            std::vector<double> lat;
            lat.reserve(kSamples);
            const auto w0 = MonotonicClock::now();
            for (std::size_t s = 0; s < kSamples; ++s) {
                const auto t0 = MonotonicClock::now();
                auto lease = rt.command_pool().acquire_context(GpuQueueType::Compute, use_ir);
                if (!lease) {
                    std::abort();
                }
                auto& rec = lease->recorder();
                rec.set_compute_pipeline(pipe.root_sig.Get(), pipe.pso.Get());
                rec.set_descriptor_heaps(std::span<ID3D12DescriptorHeap* const>{&heap, 1});
                rec.set_compute_root_descriptor_table(1, gpu_h);
                for (std::uint32_t c = 0; c < cmds; ++c) {
                    rec.set_compute_root_32bit_constants(0, 2, consts, 0);
                    rec.uav_barrier(res);
                    rec.dispatch(1, 1, 1);
                }
                if (!rec.close()) {
                    std::abort();
                }
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            print_dist(
                std::string(use_ir ? "rec/pz_command_ir (" : "rec/pz_direct (") + std::to_string(cmds) + " cmds, 1T)",
                std::move(lat),
                kSamples,
                elapsed_between(w0, w1).nanoseconds);
        }
    }

    // 3D. Parallel 4-Thread Command Recording Scaling (256 cmds/list, Direct vs IR)
    for (bool use_ir : {false, true}) {
        constexpr std::size_t kThreads = 4;
        constexpr std::size_t kPerT = 250;
        std::vector<std::vector<double>> per_t(kThreads);
        std::barrier gate(static_cast<std::ptrdiff_t>(kThreads));
        std::atomic<std::uint64_t> wall_t0{UINT64_MAX};
        std::atomic<std::uint64_t> wall_t1{0};

        {
            std::vector<std::jthread> workers;
            for (std::size_t t = 0; t < kThreads; ++t) {
                per_t[t].reserve(kPerT);
                workers.emplace_back([&, t]() {
                    gate.arrive_and_wait();
                    const auto s0 = MonotonicClock::now().nanoseconds;
                    std::uint64_t prev = wall_t0.load(std::memory_order_relaxed);
                    while (s0 < prev && !wall_t0.compare_exchange_weak(prev, s0, std::memory_order_relaxed)) {}

                    for (std::size_t i = 0; i < kPerT; ++i) {
                        const auto t0 = MonotonicClock::now();
                        auto lease = rt.command_pool().acquire_context(GpuQueueType::Compute, use_ir);
                        if (!lease) {
                            std::abort();
                        }
                        auto& rec = lease->recorder();
                        rec.set_compute_pipeline(pipe.root_sig.Get(), pipe.pso.Get());
                        rec.set_descriptor_heaps(std::span<ID3D12DescriptorHeap* const>{&heap, 1});
                        rec.set_compute_root_descriptor_table(1, gpu_h);
                        for (std::uint32_t c = 0; c < 256u; ++c) {
                            rec.set_compute_root_32bit_constants(0, 2, consts, 0);
                            rec.uav_barrier(res);
                            rec.dispatch(1, 1, 1);
                        }
                        if (!rec.close()) {
                            std::abort();
                        }
                        const auto t1 = MonotonicClock::now();
                        per_t[t].push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                    }

                    const auto s1 = MonotonicClock::now().nanoseconds;
                    std::uint64_t prev_max = wall_t1.load(std::memory_order_relaxed);
                    while (s1 > prev_max && !wall_t1.compare_exchange_weak(prev_max, s1, std::memory_order_relaxed)) {}
                });
            }
        }
        std::vector<double> merged;
        for (const auto& v : per_t) {
            merged.insert(merged.end(), v.begin(), v.end());
        }
        const std::uint64_t wall_ns = (wall_t1.load() > wall_t0.load()) ? (wall_t1.load() - wall_t0.load()) : 1ULL;
        print_dist(
            std::string(use_ir ? "rec/pz_command_ir (256 cmds, 4T)" : "rec/pz_direct (256 cmds, 4T)"),
            std::move(merged),
            kThreads * kPerT,
            wall_ns);
    }

    (void)rt.gpu_memory().retire_resource(*uav_buf, {});
    (void)rt.retirement().poll();
}

// -----------------------------------------------------------------------------
// 4. Queue Submission, Cross-Queue GPU Wait & GPU Timestamp Compute Execution
// -----------------------------------------------------------------------------
void bench_queues_and_compute(GraphicsRuntime& rt, const ComputePipelineBundle& pipe) {
    print_section("4. Queue Submission, Cross-Queue GPU Wait & RX 9070 XT Compute Timestamps");
    ID3D12Device* dev = rt.device().native_device();

    // 4A. Minimal Raw D3D12 Queue Submission (ExecuteCommandLists + Signal, 2 frames in flight)
    {
        ComPtr<ID3D12CommandAllocator> allocs[2];
        ComPtr<ID3D12GraphicsCommandList> cmds[2];
        for (int i = 0; i < 2; ++i) {
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[i]))) ||
                FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[i].Get(), nullptr, IID_PPV_ARGS(&cmds[i])))) {
                std::abort();
            }
            (void)cmds[i]->Close();
        }
        ComPtr<ID3D12Fence> fence;
        (void)dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        auto close_ev = make_scope_exit([ev]() noexcept { CloseHandle(ev); });
        ID3D12CommandQueue* q = rt.direct_queue().native_queue();

        constexpr std::size_t kSamples = 1000;
        std::vector<double> lat;
        lat.reserve(kSamples);
        std::uint64_t fval = 0;
        const auto w0 = MonotonicClock::now();
        for (std::size_t i = 0; i < kSamples; ++i) {
            const int slot = static_cast<int>(i & 1u);
            if (fval >= 2 && fence->GetCompletedValue() < fval - 1) {
                (void)fence->SetEventOnCompletion(fval - 1, ev);
                (void)WaitForSingleObject(ev, INFINITE);
            }
            const auto t0 = MonotonicClock::now();
            ID3D12CommandList* raw = cmds[slot].Get();
            q->ExecuteCommandLists(1, &raw);
            ++fval;
            (void)q->Signal(fence.Get(), fval);
            const auto t1 = MonotonicClock::now();
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        }
        const auto w1 = MonotonicClock::now();
        if (fence->GetCompletedValue() < fval) {
            (void)fence->SetEventOnCompletion(fval, ev);
            (void)WaitForSingleObject(ev, INFINITE);
        }
        print_dist("queue/raw_d3d12 submit+signal (2FiF)", std::move(lat), kSamples, elapsed_between(w0, w1).nanoseconds);
    }

    // 4B. pz_graphics GpuQueueContext submit_and_recycle (2 frames in flight)
    {
        constexpr std::size_t kSamples = 1000;
        std::vector<double> lat;
        lat.reserve(kSamples);
        std::uint64_t prev_ep[2] = {0, 0};
        const auto w0 = MonotonicClock::now();
        for (std::size_t i = 0; i < kSamples; ++i) {
            const std::size_t slot = i & 1u;
            if (prev_ep[slot] != 0) {
                (void)rt.direct_queue().wait_for_epoch_cpu(prev_ep[slot]);
                (void)rt.poll_and_reclaim();
            }
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct, false);
            if (!lease) {
                std::abort();
            }
            const auto t0 = MonotonicClock::now();
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            const auto t1 = MonotonicClock::now();
            if (!tk) {
                std::abort();
            }
            prev_ep[slot] = tk->epoch;
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        }
        const auto w1 = MonotonicClock::now();
        (void)rt.wait_for_gpu_idle();
        print_dist("queue/pz_submit_and_recycle (2FiF)", std::move(lat), kSamples, elapsed_between(w0, w1).nanoseconds);
    }

    // 4C. Cross-Queue Copy -> Compute -> Direct Pipeline + Hardware GPU Timestamp (65,536 uints)
    {
        constexpr std::uint32_t kElemCount = 65536u;
        constexpr std::uint64_t kBytes = static_cast<std::uint64_t>(kElemCount) * sizeof(std::uint32_t);
        auto in_buf = rt.gpu_memory().create_buffer(GpuBufferDesc{ByteSize{kBytes}, GpuHeapDomain::DefaultDeviceLocal, false, true, "xq_in"});
        auto out_buf = rt.gpu_memory().create_buffer(GpuBufferDesc{ByteSize{kBytes}, GpuHeapDomain::DefaultDeviceLocal, true, true, "xq_out"});
        auto profiler = GpuTimestampProfiler::create(rt.device(), rt.compute_queue(), 64);
        if (!in_buf || !out_buf || !profiler) {
            std::abort();
        }

        auto srv_h = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        auto uav_h = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_UNKNOWN;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = kElemCount;
        srv.Buffer.StructureByteStride = 4;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_UNKNOWN;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = kElemCount;
        uav.Buffer.StructureByteStride = 4;
        (void)rt.descriptors().create_buffer_srv(*srv_h, rt.gpu_memory().native_resource(*in_buf), srv);
        (void)rt.descriptors().create_buffer_uav(*uav_h, rt.gpu_memory().native_resource(*out_buf), uav);
        const CpuDescriptorHandle pair[2] = {*srv_h, *uav_h};

        constexpr std::size_t kRuns = 200;
        std::vector<double> cpu_lat;
        std::vector<double> gpu_ns;
        cpu_lat.reserve(kRuns);
        gpu_ns.reserve(kRuns);

        const auto w0 = MonotonicClock::now();
        for (std::size_t r = 0; r < kRuns; ++r) {
            const auto t0 = MonotonicClock::now();
            auto up = rt.gpu_memory().allocate_upload_slice(kBytes, 256, {});
            if (!up) {
                std::abort();
            }
            std::memset(up->mapped_cpu_ptr, static_cast<int>(r & 0xFFu), static_cast<std::size_t>(kBytes));

            // Copy queue uploads to DEFAULT VRAM
            auto copy_lease = rt.command_pool().acquire_context(GpuQueueType::Copy, false);
            copy_lease->recorder().copy_buffer_region(
                rt.gpu_memory().native_resource(*in_buf), 0, up->upload_resource, up->offset, kBytes);
            auto copy_tk = rt.command_pool().submit_and_recycle(std::move(*copy_lease), rt.copy_queue());
            const FenceDependency copy_dep{rt.copy_queue().domain_id(), copy_tk->epoch};
            rt.gpu_memory().seal_upload_slice(up->slice_token, std::span<const FenceDependency>{&copy_dep, 1});

            // Compute queue waits on Copy queue GPU-side (zero CPU stall!)
            (void)rt.compute_queue().insert_gpu_wait(rt.copy_queue(), copy_tk->epoch);

            const FenceDependency comp_dep{rt.compute_queue().domain_id(), rt.compute_queue().last_submitted_epoch() + 1};
            auto tbl = rt.descriptors().publish_transient_table(
                DescriptorHeapKind::CbvSrvUav, pair, std::span<const FenceDependency>{&comp_dep, 1});
            auto comp_lease = rt.command_pool().acquire_context(GpuQueueType::Compute, false);
            auto& rec = comp_lease->recorder();
            ID3D12DescriptorHeap* heap = rt.descriptors().native_shader_visible_cbv_srv_uav_heap();
            (void)(*profiler)->write_timestamp(rec.native_command_list(), 0);
            rec.set_compute_pipeline(pipe.root_sig.Get(), pipe.pso.Get());
            rec.set_descriptor_heaps(std::span<ID3D12DescriptorHeap* const>{&heap, 1});
            const std::uint32_t params[2] = {kElemCount, static_cast<std::uint32_t>(r + 1)};
            rec.set_compute_root_32bit_constants(0, 2, params, 0);
            rec.set_compute_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{tbl->gpu_handle_ptr});
            rec.dispatch(kElemCount / 64u, 1, 1);
            rec.uav_barrier(rt.gpu_memory().native_resource(*out_buf));
            (void)(*profiler)->write_timestamp(rec.native_command_list(), 1);
            (void)(*profiler)->resolve_queries(rec.native_command_list(), 0, 2);
            auto comp_tk = rt.command_pool().submit_and_recycle(std::move(*comp_lease), rt.compute_queue());
            (void)rt.compute_queue().wait_for_epoch_cpu(comp_tk->epoch);
            (void)rt.poll_and_reclaim();
            const auto t1 = MonotonicClock::now();

            cpu_lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            if (auto g = (*profiler)->read_elapsed_ns(0, 1); g.has_value()) {
                gpu_ns.push_back(*g);
            }
        }
        const auto w1 = MonotonicClock::now();
        std::sort(gpu_ns.begin(), gpu_ns.end());
        std::string extra = "GPU_P50=" + std::to_string(static_cast<std::uint64_t>(pct(gpu_ns, 50.0))) +
                            "ns GPU_P99=" + std::to_string(static_cast<std::uint64_t>(pct(gpu_ns, 99.0))) + "ns";
        print_dist("xqueue/Copy->Compute(64K hash)+TS", std::move(cpu_lat), kRuns, elapsed_between(w0, w1).nanoseconds, extra);

        (void)rt.descriptors().free_cpu_descriptor(*srv_h);
        (void)rt.descriptors().free_cpu_descriptor(*uav_h);
        (void)rt.gpu_memory().retire_resource(*in_buf, {});
        (void)rt.gpu_memory().retire_resource(*out_buf, {});
        (void)rt.wait_for_gpu_idle();
    }
}

// -----------------------------------------------------------------------------
// 5. Upload & Readback Bandwidth (64 KiB, 1 MiB, 16 MiB)
// -----------------------------------------------------------------------------
void bench_upload_readback(GraphicsRuntime& rt) {
    print_section("5. PCIe Upload & Readback Bandwidth (Copy Queue, 64 KiB / 1 MiB / 16 MiB)");

    for (std::uint64_t sz : {65536ULL, 1024ULL * 1024ULL, 16ULL * 1024ULL * 1024ULL}) {
        const std::string tag = (sz == 65536ULL) ? "64KiB" : (sz == 1024ULL * 1024ULL ? "1MiB" : "16MiB");
        const std::size_t runs = (sz >= 16ULL * 1024ULL * 1024ULL) ? 100 : 300;

        auto dst_vram = rt.gpu_memory().create_buffer(GpuBufferDesc{ByteSize{sz}, GpuHeapDomain::DefaultDeviceLocal, false, false, "bw_vram"});
        auto rb_buf = rt.gpu_memory().create_buffer(GpuBufferDesc{ByteSize{sz}, GpuHeapDomain::Readback, false, false, "bw_rb"});
        if (!dst_vram || !rb_buf) {
            std::abort();
        }
        ID3D12Resource* vram_res = rt.gpu_memory().native_resource(*dst_vram);
        ID3D12Resource* rb_res = rt.gpu_memory().native_resource(*rb_buf);

        // Upload: CPU memcpy to UPLOAD ring + CopyQueue CopyBufferRegion -> DEFAULT VRAM
        {
            std::vector<std::byte> src_data(static_cast<std::size_t>(sz), std::byte{0x5A});
            std::vector<double> lat;
            lat.reserve(runs);
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < runs; ++i) {
                const auto t0 = MonotonicClock::now();
                auto sl = rt.gpu_memory().allocate_upload_slice(sz, 256, {});
                if (!sl) {
                    (void)rt.wait_for_gpu_idle();
                    sl = rt.gpu_memory().allocate_upload_slice(sz, 256, {});
                }
                std::memcpy(sl->mapped_cpu_ptr, src_data.data(), static_cast<std::size_t>(sz));
                auto lease = rt.command_pool().acquire_context(GpuQueueType::Copy, false);
                lease->recorder().copy_buffer_region(vram_res, 0, sl->upload_resource, sl->offset, sz);
                auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.copy_queue());
                const FenceDependency dep{rt.copy_queue().domain_id(), tk->epoch};
                rt.gpu_memory().seal_upload_slice(sl->slice_token, std::span<const FenceDependency>{&dep, 1});
                (void)rt.copy_queue().wait_for_epoch_cpu(tk->epoch);
                (void)rt.poll_and_reclaim();
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            const double wall_s = static_cast<double>(elapsed_between(w0, w1).nanoseconds) / 1e9;
            const double gib_s = (static_cast<double>(sz * runs) / (1024.0 * 1024.0 * 1024.0)) / wall_s;
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2) << gib_s << " GiB/s";
            print_dist("bw/upload_ring->VRAM (" + tag + ")", std::move(lat), runs, elapsed_between(w0, w1).nanoseconds, oss.str());
        }

        // Readback: CopyQueue DEFAULT VRAM -> READBACK + CPU sum
        {
            std::vector<double> lat;
            lat.reserve(runs);
            std::uint64_t acc = 0;
            const auto rb_info = rt.gpu_memory().query_resource(*rb_buf);
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < runs; ++i) {
                const auto t0 = MonotonicClock::now();
                auto lease = rt.command_pool().acquire_context(GpuQueueType::Copy, false);
                lease->recorder().copy_buffer_region(rb_res, 0, vram_res, 0, sz);
                auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.copy_queue());
                (void)rt.copy_queue().wait_for_epoch_cpu(tk->epoch);
                (void)rt.poll_and_reclaim();
                acc += static_cast<std::uint64_t>(rb_info->mapped_cpu_ptr[0]) +
                       static_cast<std::uint64_t>(rb_info->mapped_cpu_ptr[sz - 1]);
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            do_not_optimize(acc);
            const double wall_s = static_cast<double>(elapsed_between(w0, w1).nanoseconds) / 1e9;
            const double gib_s = (static_cast<double>(sz * runs) / (1024.0 * 1024.0 * 1024.0)) / wall_s;
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2) << gib_s << " GiB/s";
            print_dist("bw/VRAM->readback (" + tag + ")", std::move(lat), runs, elapsed_between(w0, w1).nanoseconds, oss.str());
        }

        (void)rt.gpu_memory().retire_resource(*dst_vram, {});
        (void)rt.gpu_memory().retire_resource(*rb_buf, {});
        (void)rt.wait_for_gpu_idle();
    }
}

// -----------------------------------------------------------------------------
// 6. All Supported ADR-012 / ADR-024 Coherency Classes & Retirement Overhead
// -----------------------------------------------------------------------------
void bench_coherency_and_retirement(GraphicsRuntime& rt) {
    print_section("6. ADR-012 / ADR-024 Coherency Classes & Multi-Domain Retirement");

    // Verify Class 7 is deterministically rejected!
    {
        CoherentResourceDesc bad{};
        bad.size = ByteSize{4096};
        bad.coherency_class = GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased;
        auto r = rt.coherency().register_resource(bad);
        if (r.has_value() || r.error().category != pz::core::ErrorCategory::UnsupportedFeature) {
            std::cerr << "ERROR: Class 7 UnsynchronizedConcurrentCpuGpuAliased was not rejected!\n";
            std::abort();
        }
    }

    // 6A. RetirementManager multi-domain retire + poll (10,000 samples, batch=16)
    {
        constexpr std::size_t kSamples = 10000;
        constexpr std::size_t kBatch = 16;
        std::vector<double> lat;
        lat.reserve(kSamples);
        std::uint64_t reclaimed = 0;
        std::uint64_t key = 0x5000000000000000ULL;
        const FenceDependency deps[3] = {
            {rt.direct_queue().domain_id(), 0},
            {rt.compute_queue().domain_id(), 0},
            {rt.copy_queue().domain_id(), 0},
        };
        const auto w0 = MonotonicClock::now();
        for (std::size_t s = 0; s < kSamples; ++s) {
            const auto t0 = MonotonicClock::now();
            for (std::size_t b = 0; b < kBatch; ++b) {
                (void)rt.retirement().retire(key++, deps, [&reclaimed]() noexcept { ++reclaimed; });
            }
            (void)rt.retirement().poll();
            const auto t1 = MonotonicClock::now();
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds) / static_cast<double>(kBatch));
        }
        const auto w1 = MonotonicClock::now();
        do_not_optimize(reclaimed);
        print_dist("retire/multi_domain retire+poll", std::move(lat), kSamples * kBatch, elapsed_between(w0, w1).nanoseconds);
    }

    // Set up a MapViewOfFile3 section alias via GuestVaManager for Classes 4 & 5!
    auto os_prov = std::make_shared<Win32OsMemoryProvider>();
    MemoryBudgetTracker va_budget(MemoryBudgetConfig::series_x_configurable());
    PhysicalMemoryManager phys(va_budget, os_prov);
    GuestVaConfig va_cfg{};
    va_cfg.aperture_size = binary_mib(32);
    va_cfg.mode = AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va_res = GuestVaManager::create(va_cfg, va_budget, phys, os_prov);
    if (!va_res) {
        std::abort();
    }
    auto& va = **va_res;

    constexpr std::size_t kCoherencyRuns = 500;

    auto bench_class = [&](
        std::string label,
        GpuResourceCoherencyClass cls,
        std::uint64_t size_bytes,
        bool use_section_view,
        std::uint64_t dirty_write_bytes) {
        pz::memory::PhysicalAllocationId backing{};
        pz::memory::VaHandle va_h{};
        void* ext_view = nullptr;

        if (use_section_view) {
            auto b = phys.allocate(PhysicalBackingDesc{ByteSize{size_bytes}, PageAccess::ReadWrite, BackingDomain::HostRamSection, true});
            auto vh = va.reserve(VaReserveParams{ByteSize{size_bytes}, GuestVirtAddr{0}, 65536});
            if (!b || !vh || !va.map_physical(*vh, ByteSize{0}, ByteSize{size_bytes}, *b, ByteSize{0}, PageAccess::ReadWrite)) {
                std::abort();
            }
            backing = *b;
            va_h = *vh;
            auto info = va.query_allocation(va_h);
            ext_view = info->host_base.as_ptr();
        }

        CoherentResourceDesc desc{};
        desc.size = ByteSize{size_bytes};
        desc.coherency_class = cls;
        desc.external_cpu_view = ext_view;
        desc.backing_id = backing;
        desc.page_trap_tile_size = 4096;
        desc.debug_name = label;

        auto rid = rt.coherency().register_resource(desc);
        if (!rid) {
            std::cerr << "register_resource failed for " << label << ": " << rid.error().message << '\n';
            std::abort();
        }

        if (cls == GpuResourceCoherencyClass::ScopedEpochPageTrap) {
            (void)rt.coherency().arm_page_trap_epoch(*rid);
        }

        std::vector<std::byte> payload(static_cast<std::size_t>(dirty_write_bytes), std::byte{0x3C});
        std::vector<double> lat;
        lat.reserve(kCoherencyRuns);

        const auto w0 = MonotonicClock::now();
        for (std::size_t i = 0; i < kCoherencyRuns; ++i) {
            payload[0] = static_cast<std::byte>((i + 1) & 0xFFu);
            const auto t0 = MonotonicClock::now();

            if (cls == GpuResourceCoherencyClass::ExplicitStagedUploadReadback) {
                if (!rt.coherency().write_cpu_range(*rid, 0, payload)) {
                    std::abort();
                }
            } else {
                auto ptr = rt.coherency().cpu_writable_ptr(*rid);
                if (!ptr || *ptr == nullptr) {
                    std::abort();
                }
                std::memcpy(*ptr, payload.data(), static_cast<std::size_t>(dirty_write_bytes));
            }

            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct, false);
            const FenceDependency dep{rt.direct_queue().domain_id(), rt.direct_queue().last_submitted_epoch() + 1};
            auto prep = rt.coherency().prepare_gpu_access(
                *rid, lease->recorder(), GpuQueueType::Direct, dep, GpuResourceState::AllShaderResource, true);
            if (!prep) {
                std::abort();
            }
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk) {
                std::abort();
            }
            if ((i & 7u) == 7u) {
                (void)rt.direct_queue().wait_for_epoch_cpu(tk->epoch);
                (void)rt.poll_and_reclaim();
            }
            const auto t1 = MonotonicClock::now();
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        }
        (void)rt.wait_for_gpu_idle();
        const auto w1 = MonotonicClock::now();

        const auto st = rt.coherency().query_stats(*rid);
        std::ostringstream oss;
        oss << "up=" << (st->upload_bytes_copied / 1024ULL) << "KiB VP=" << st->virtual_protect_calls
            << " faults=" << st->page_trap_faults
            << (st->avx2_diff_used ? " AVX2" : "");
        print_dist(label, std::move(lat), kCoherencyRuns, elapsed_between(w0, w1).nanoseconds, oss.str());

        (void)rt.coherency().retire_coherent_resource(*rid, {});
        (void)rt.wait_for_gpu_idle();

        if (use_section_view) {
            (void)va.unmap_range(va_h, ByteSize{0}, ByteSize{size_bytes});
            (void)va.release(va_h);
            (void)phys.release(backing);
        }
    };

    bench_class("coh/ExplicitStaged (64KiB, 4K dirty)", GpuResourceCoherencyClass::ExplicitStagedUploadReadback, 65536, false, 4096);
    bench_class("coh/PrivateWriteWatch (64KiB, 4K dirty)", GpuResourceCoherencyClass::PrivateWriteWatchCoherent, 65536, false, 4096);
    bench_class("coh/ShadowDiff AVX2 (4KiB section)", GpuResourceCoherencyClass::SmallBufferShadowDiff, 4096, true, 4096);
    bench_class("coh/ShadowDiff AVX2 (64KiB section)", GpuResourceCoherencyClass::SmallBufferShadowDiff, 65536, true, 4096);
    bench_class("coh/ScopedPageTrap (64KiB section, 4K)", GpuResourceCoherencyClass::ScopedEpochPageTrap, 65536, true, 4096);
    bench_class("coh/ScopedPageTrap (1MiB section, 4K)", GpuResourceCoherencyClass::ScopedEpochPageTrap, 1048576, true, 4096);

    if (rt.device().capabilities().gpu_upload_heap_supported) {
        bench_class("coh/DirectGpuUpload (64KiB, 4K write)", GpuResourceCoherencyClass::DirectGpuUploadHeap, 65536, false, 4096);
    } else {
        std::cout << "coh/DirectGpuUpload                       SKIPPED (gpu_upload_heap_supported=false on host OS/runtime)\n";
    }
}

}  // namespace

int main() {
    const auto& cpu = cpu_features();
    const auto& pcaps = platform_capabilities();
    const auto mem0 = query_proc_mem();

    // Release production config: Debug Layer OFF, GBV OFF!
    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.enable_dred = false;
    cfg.memory.default_placed_heap_size_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.memory.upload_ring_capacity_bytes = 64ULL * 1024ULL * 1024ULL;

    auto rt_res = GraphicsRuntime::create(cfg);
    if (!rt_res) {
        std::cerr << "GraphicsRuntime::create failed: " << rt_res.error().message
                  << " (os_code=0x" << std::hex << rt_res.error().os_code << std::dec << ")\n";
        return 1;
    }
    auto& rt = **rt_res;
    const auto& ac = rt.device().capabilities();
    const auto dxgi0 = rt.device().query_dxgi_memory_budget();

    std::cout << "=== Project Zero — Milestone 5 Direct3D 12 Graphics Benchmarks (Release, DebugLayer=OFF) ===\n";
    std::cout << "CPU               : " << cpu.vendor << " | " << cpu.brand << " ("
              << pcaps.physical_core_count << "C/" << pcaps.logical_processor_count << "T)\n";
    std::cout << "OS                : Windows " << pcaps.windows_major << '.' << pcaps.windows_minor
              << " (Build " << pcaps.windows_build << "), QPC=" << MonotonicClock::frequency_hz() << " Hz\n";
    std::cout << "GPU Adapter       : " << ac.adapter_name << " (Vendor=0x" << std::hex << ac.vendor_id
              << " Device=0x" << ac.device_id << std::dec
              << ", VRAM=" << (ac.dedicated_vram_bytes / (1024ULL * 1024ULL * 1024ULL)) << " GiB"
              << ", Software=" << (ac.is_software_adapter ? "yes" : "no") << ")\n";
    std::cout << "D3D12 Features    : FL=0x" << std::hex << ac.max_feature_level
              << " SM=0x" << ac.max_shader_model << std::dec
              << " GPU_UPLOAD=" << (ac.gpu_upload_heap_supported ? "yes" : "no")
              << " ReBAR_L1=" << (ac.rebar_custom_l1_cpu_visible ? "yes" : "no")
              << " EnhancedBarriers=" << (ac.enhanced_barriers_supported ? "yes" : "no") << '\n';
    if (dxgi0) {
        std::cout << "DXGI Local Budget : Budget=" << (dxgi0->local_budget_bytes / (1024ULL * 1024ULL))
                  << " MiB, Usage=" << (dxgi0->local_current_usage_bytes / (1024ULL * 1024ULL)) << " MiB\n";
    }
    std::cout << "Initial Proc Mem  : WorkingSet=" << mem0.ws_mib << " MiB, PrivateCommit=" << mem0.commit_mib << " MiB\n";

    auto pipe = create_hash_compute_pipeline(rt.device().native_device());

    bench_resource_creation(rt);
    bench_descriptors(rt);
    bench_command_recording(rt, pipe);
    bench_queues_and_compute(rt, pipe);
    bench_upload_readback(rt);
    bench_coherency_and_retirement(rt);

    pipe.pso.Reset();
    pipe.root_sig.Reset();

    (void)rt.shutdown();

    const auto mem1 = query_proc_mem();
    std::cout << "\nFinal Proc Mem    : WorkingSet=" << mem1.ws_mib << " MiB, PrivateCommit=" << mem1.commit_mib << " MiB\n";
    std::cout << "DCE Checksum      : 0x" << std::hex << g_dce_sink << std::dec << '\n';
    return 0;
}
