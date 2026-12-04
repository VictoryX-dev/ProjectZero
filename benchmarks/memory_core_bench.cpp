// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <Psapi.h>
#include <immintrin.h>

#include <pz/core/cpu_features.hpp>
#include <pz/core/platform_caps.hpp>
#include <pz/core/scope.hpp>
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/memory/coherency_model.hpp>
#include <pz/memory/guest_va_manager.hpp>
#include <pz/memory/memory_budget.hpp>
#include <pz/memory/memory_units.hpp>
#include <pz/memory/os_memory_interface.hpp>
#include <pz/memory/persistent_arena.hpp>
#include <pz/memory/physical_memory.hpp>
#include <pz/platform/virtual_memory.hpp>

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
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using pz::core::ByteSize;
using pz::core::CapabilityState;
using pz::core::GuestVirtAddr;
using pz::core::MonotonicClock;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::make_scope_exit;
using pz::core::platform_capabilities;
using pz::memory::AddressingMode;
using pz::memory::ArenaConfig;
using pz::memory::ArenaMetrics;
using pz::memory::BackingDomain;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::LockContentionSnapshot;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::OsMemoryCallCounts;
using pz::memory::PersistentBackingArena;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::VaHandle;
using pz::memory::VaReserveParams;
using pz::memory::Win32OsMemoryProvider;
using pz::memory::binary_gib;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::memory::probe_host_write_tracking_capabilities;
using pz::platform::vm::PageAccess;
using pz::platform::vm::VirtualReservation;

constexpr std::size_t kMinSamples = 10000;
constexpr std::size_t kThreadCounts[] = {1, 2, 4, 8, 16, 32};

volatile std::uint64_t g_dce_sink = 0;

inline void do_not_optimize(std::uint64_t value) noexcept {
#if defined(__clang__)
    asm volatile("" : : "r,m"(value) : "memory");
#else
    g_dce_sink = g_dce_sink ^ value;
#endif
}

struct ProcessMemInfo {
    std::uint64_t working_set_bytes{0};
    std::uint64_t private_commit_bytes{0};
};

[[nodiscard]] ProcessMemInfo query_process_memory() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(
            GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
            sizeof(pmc)) != 0) {
        return ProcessMemInfo{
            static_cast<std::uint64_t>(pmc.WorkingSetSize),
            static_cast<std::uint64_t>(pmc.PrivateUsage),
        };
    }
    return {};
}

struct DistStats {
    std::string name;
    std::size_t threads{1};
    std::size_t sample_count{0};
    std::size_t ops_per_sample{1};
    std::uint64_t total_ops{0};
    double mean_ns{0.0};
    double p50_ns{0.0};
    double p95_ns{0.0};
    double p99_ns{0.0};
    double p999_ns{0.0};
    double agg_ops_per_sec{0.0};
    double mean_per_thread_ops_per_sec{0.0};
    double os_calls_per_op{0.0};
    std::uint64_t lock_acquisitions{0};
    std::uint64_t lock_contentions{0};
    ProcessMemInfo proc_mem{};
};

[[nodiscard]] double percentile_sorted(const std::vector<double>& sorted, double p) noexcept {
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

[[nodiscard]] DistStats finalize_stats(
    std::string name,
    std::size_t threads,
    std::vector<double> ns_per_op_samples,
    std::size_t ops_per_sample,
    std::uint64_t wall_ns,
    std::uint64_t os_calls_delta,
    LockContentionSnapshot contention_delta) {
    DistStats s{};
    s.name = std::move(name);
    s.threads = threads;
    s.sample_count = ns_per_op_samples.size();
    s.ops_per_sample = ops_per_sample;
    s.total_ops = static_cast<std::uint64_t>(s.sample_count) * static_cast<std::uint64_t>(ops_per_sample);
    s.lock_acquisitions = contention_delta.acquisitions;
    s.lock_contentions = contention_delta.contentions;
    s.proc_mem = query_process_memory();

    if (!ns_per_op_samples.empty()) {
        const double sum = std::accumulate(ns_per_op_samples.begin(), ns_per_op_samples.end(), 0.0);
        s.mean_ns = sum / static_cast<double>(ns_per_op_samples.size());
        std::sort(ns_per_op_samples.begin(), ns_per_op_samples.end());
        s.p50_ns = percentile_sorted(ns_per_op_samples, 50.0);
        s.p95_ns = percentile_sorted(ns_per_op_samples, 95.0);
        s.p99_ns = percentile_sorted(ns_per_op_samples, 99.0);
        s.p999_ns = percentile_sorted(ns_per_op_samples, 99.9);
    }

    const double wall_sec = static_cast<double>(std::max<std::uint64_t>(wall_ns, 1ULL)) / 1e9;
    s.agg_ops_per_sec = static_cast<double>(s.total_ops) / wall_sec;
    s.mean_per_thread_ops_per_sec = s.agg_ops_per_sec / static_cast<double>(std::max<std::size_t>(threads, 1));
    s.os_calls_per_op = (s.total_ops > 0)
                            ? (static_cast<double>(os_calls_delta) / static_cast<double>(s.total_ops))
                            : 0.0;
    return s;
}

[[nodiscard]] LockContentionSnapshot diff_contention(
    LockContentionSnapshot after,
    LockContentionSnapshot before) noexcept {
    return LockContentionSnapshot{
        (after.acquisitions >= before.acquisitions) ? (after.acquisitions - before.acquisitions) : 0,
        (after.contentions >= before.contentions) ? (after.contentions - before.contentions) : 0,
    };
}

void print_section_header(std::string_view title) {
    std::cout << "\n=== " << title << " ===\n";
    std::cout
        << std::left << std::setw(34) << "Workload"
        << std::right << std::setw(4) << "T"
        << std::setw(7) << "Smpl"
        << std::setw(10) << "P50(ns)"
        << std::setw(10) << "P95(ns)"
        << std::setw(10) << "P99(ns)"
        << std::setw(11) << "P99.9(ns)"
        << std::setw(13) << "Agg ops/s"
        << std::setw(13) << "Per-T ops/s"
        << std::setw(8) << "OS/op"
        << std::setw(9) << "Cont%"
        << '\n';
    std::cout << std::string(129, '-') << '\n';
}

void print_row(const DistStats& s) {
    const double cont_pct = (s.lock_acquisitions > 0)
                                ? (100.0 * static_cast<double>(s.lock_contentions) /
                                   static_cast<double>(s.lock_acquisitions))
                                : 0.0;
    std::cout
        << std::left << std::setw(34) << s.name
        << std::right
        << std::setw(4) << s.threads
        << std::setw(7) << s.sample_count
        << std::fixed << std::setprecision(1)
        << std::setw(10) << s.p50_ns
        << std::setw(10) << s.p95_ns
        << std::setw(10) << s.p99_ns
        << std::setw(11) << s.p999_ns
        << std::setprecision(0)
        << std::setw(13) << s.agg_ops_per_sec
        << std::setw(13) << s.mean_per_thread_ops_per_sec
        << std::setprecision(3)
        << std::setw(8) << s.os_calls_per_op
        << std::setprecision(2)
        << std::setw(8) << cont_pct << '%'
        << '\n';
}

[[nodiscard]] const char* cap_state_str(CapabilityState state) noexcept {
    switch (state) {
        case CapabilityState::Disabled: return "Disabled";
        case CapabilityState::Enabled: return "Enabled";
        case CapabilityState::Unknown: return "Unknown";
    }
    return "Unknown";
}

void print_host_header() {
    const auto& cpu = cpu_features();
    const auto& caps = platform_capabilities();
    const auto mem = query_process_memory();

    std::cout << "=== Project Zero — Milestone 2 Memory Core Benchmarks ===\n";
    std::cout << "CPU               : " << cpu.vendor << " | " << cpu.brand << '\n';
    std::cout << "Topology          : " << caps.physical_core_count << " physical / "
              << caps.logical_processor_count << " logical / " << caps.numa_node_count << " NUMA\n";
    std::cout << "ISA               : AVX2=" << (cpu.can_use_avx2() ? "yes" : "no")
              << " AVX-512=" << (cpu.can_use_avx512() ? "yes" : "no")
              << " InvTSC=" << (cpu.invariant_tsc ? "yes" : "no") << '\n';
    std::cout << "OS                : Windows " << caps.windows_major << '.' << caps.windows_minor
              << " (Build " << caps.windows_build << "), VBS=" << cap_state_str(caps.vbs_state) << '\n';
    std::cout << "QPC Frequency     : " << MonotonicClock::frequency_hz() << " Hz (100 ns tick)\n";
    std::cout << "Initial Proc Mem  : WorkingSet=" << (mem.working_set_bytes / (1024ULL * 1024ULL))
              << " MiB, PrivateCommit=" << (mem.private_commit_bytes / (1024ULL * 1024ULL)) << " MiB\n";

    auto probe = probe_host_write_tracking_capabilities();
    if (probe) {
        std::cout << "Write-Track Probe : private_write_watch="
                  << (probe->private_write_watch_supported ? "yes" : "no")
                  << " section_write_watch="
                  << (probe->section_view_write_watch_supported ? "yes" : "no")
                  << " (os_err=" << probe->section_write_watch_os_error << ")"
                  << " veh_section_trap="
                  << (probe->veh_section_write_trap_verified ? "yes" : "no") << '\n';
    }
}

// Helper to run multi-threaded benchmark producing >= kMinSamples total timed samples.
template <typename WorkerFn>
[[nodiscard]] DistStats run_mt_samples(
    std::string name,
    std::size_t threads,
    std::size_t ops_per_sample,
    std::size_t warmup_samples_per_thread,
    Win32OsMemoryProvider* os_provider,
    auto&& read_contention_fn,
    WorkerFn&& worker_fn) {
    const std::size_t samples_per_thread = (kMinSamples + threads - 1) / threads;
    std::vector<std::vector<double>> per_thread(threads);
    std::barrier gate(static_cast<std::ptrdiff_t>(threads));
    std::atomic<std::uint64_t> checksum{0};
    std::atomic<std::uint64_t> wall_start{UINT64_MAX};
    std::atomic<std::uint64_t> wall_end{0};

    if (os_provider != nullptr) {
        os_provider->reset_call_counts();
    }
    const auto cont_before = read_contention_fn();

    {
        std::vector<std::jthread> pool;
        pool.reserve(threads);
        for (std::size_t t = 0; t < threads; ++t) {
            per_thread[t].reserve(samples_per_thread);
            pool.emplace_back([&, t]() {
                std::uint64_t local_acc = 0;
                for (std::size_t w = 0; w < warmup_samples_per_thread; ++w) {
                    local_acc ^= worker_fn(t, w, ops_per_sample);
                }

                gate.arrive_and_wait();

                const auto t0_wall = MonotonicClock::now().nanoseconds;
                std::uint64_t prev_min = wall_start.load(std::memory_order_relaxed);
                while (t0_wall < prev_min &&
                       !wall_start.compare_exchange_weak(prev_min, t0_wall, std::memory_order_relaxed)) {}

                for (std::size_t s = 0; s < samples_per_thread; ++s) {
                    const auto t0 = MonotonicClock::now();
                    local_acc ^= worker_fn(t, warmup_samples_per_thread + s, ops_per_sample);
                    const auto t1 = MonotonicClock::now();
                    const auto ns = static_cast<double>(elapsed_between(t0, t1).nanoseconds);
                    per_thread[t].push_back(ns / static_cast<double>(ops_per_sample));
                }

                const auto t1_wall = MonotonicClock::now().nanoseconds;
                std::uint64_t prev_max = wall_end.load(std::memory_order_relaxed);
                while (t1_wall > prev_max &&
                       !wall_end.compare_exchange_weak(prev_max, t1_wall, std::memory_order_relaxed)) {}

                checksum.fetch_add(local_acc, std::memory_order_relaxed);
            });
        }
    }

    do_not_optimize(checksum.load(std::memory_order_relaxed));

    const auto cont_after = read_contention_fn();
    const std::uint64_t os_calls_delta =
        (os_provider != nullptr) ? os_provider->call_counts().total() : 0ULL;

    std::vector<double> merged;
    merged.reserve(threads * samples_per_thread);
    for (const auto& v : per_thread) {
        merged.insert(merged.end(), v.begin(), v.end());
    }

    const std::uint64_t wall_ns =
        (wall_end.load() > wall_start.load()) ? (wall_end.load() - wall_start.load()) : 1ULL;

    return finalize_stats(
        std::move(name),
        threads,
        std::move(merged),
        ops_per_sample,
        wall_ns,
        os_calls_delta,
        diff_contention(cont_after, cont_before));
}

// -----------------------------------------------------------------------------
// 1. Guest VA Lookup Latency (partition_count = 1 vs 16 vs 32)
// -----------------------------------------------------------------------------
void bench_guest_va_lookups() {
    print_section_header("1. Guest VA Lookup Latency (10,000+ samples, batch=32 ops/sample)");
    const std::uint32_t part_counts[] = {1, 16, 32};

    for (std::uint32_t parts : part_counts) {
        auto os_prov = std::make_shared<Win32OsMemoryProvider>();
        MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
        PhysicalMemoryManager phys(budget, os_prov);

        GuestVaConfig cfg{};
        cfg.aperture_size = binary_mib(128);
        cfg.rebased_guest_base = GuestVirtAddr{binary_gib(4).value()};
        cfg.mode = AddressingMode::ApertureRebased;
        cfg.partition_count = parts;

        auto va_res = GuestVaManager::create(cfg, budget, phys, os_prov);
        if (!va_res) {
            std::cerr << "GuestVaManager::create failed\n";
            std::abort();
        }
        auto& va = **va_res;

        // Pre-populate 1024 allocations across the aperture.
        std::vector<GuestVirtAddr> addrs;
        addrs.reserve(1024);
        for (std::size_t i = 0; i < 1024; ++i) {
            VaReserveParams p{};
            p.size = binary_kib(64);
            p.alignment = 65536;
            auto h = va.reserve(p);
            if (!h) {
                std::abort();
            }
            auto info = va.query_allocation(*h);
            if (!info) {
                std::abort();
            }
            addrs.push_back(info->guest_base);
        }

        for (std::size_t tc : kThreadCounts) {
            auto stats = run_mt_samples(
                "va/lookup (parts=" + std::to_string(parts) + ")",
                tc,
                32,
                16,
                os_prov.get(),
                [&]() { return va.contention_stats(); },
                [&](std::size_t tid, std::size_t sample_idx, std::size_t ops) -> std::uint64_t {
                    std::uint64_t acc = 0;
                    const std::size_t base_idx = (tid * 31 + sample_idx * 7) & 1023U;
                    for (std::size_t i = 0; i < ops; ++i) {
                        const auto addr = addrs[(base_idx + i) & 1023U];
                        auto seg = va.lookup(addr);
                        if (!seg) {
                            std::abort();
                        }
                        acc ^= seg->host_base.value();
                    }
                    return acc;
                });
            print_row(stats);
        }
    }
}

// -----------------------------------------------------------------------------
// 2. Guest VA Metadata Reserve/Release Latency (strictly metadata-only VA ops)
// -----------------------------------------------------------------------------
void bench_guest_va_reserve_release() {
    print_section_header("2. Guest VA Metadata Reserve/Release (parts=16, metadata-only, batch=8)");
    auto os_prov = std::make_shared<Win32OsMemoryProvider>();
    MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
    PhysicalMemoryManager phys(budget, os_prov);

    GuestVaConfig cfg{};
    cfg.aperture_size = binary_mib(256);
    cfg.rebased_guest_base = GuestVirtAddr{binary_gib(4).value()};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 16;

    auto va_res = GuestVaManager::create(cfg, budget, phys, os_prov);
    if (!va_res) {
        std::abort();
    }
    auto& va = **va_res;

    for (std::size_t tc : kThreadCounts) {
        auto stats = run_mt_samples(
            "va/metadata_reserve_release",
            tc,
            8,
            16,
            os_prov.get(),
            [&]() { return va.contention_stats(); },
            [&](std::size_t /*tid*/, std::size_t /*sample_idx*/, std::size_t ops) -> std::uint64_t {
                std::uint64_t acc = 0;
                VaReserveParams p{};
                p.size = binary_kib(64);
                p.alignment = 65536;
                for (std::size_t i = 0; i < ops; ++i) {
                    auto h = va.reserve(p);
                    if (!h) {
                        std::abort();
                    }
                    acc ^= h->id;
                    if (!va.release(*h)) {
                        std::abort();
                    }
                }
                return acc;
            });
        print_row(stats);
    }
}

// -----------------------------------------------------------------------------
// 3. PersistentBackingArena (Cold, Warmed-up, Sustained Churn) vs Direct Win32
//    Strictly Apples-to-Apples: 4 KiB allocate + touch + deallocate!
// -----------------------------------------------------------------------------
void bench_arena_vs_direct_win32() {
    // 3A. Apples-to-apples Direct Windows VirtualAlloc + commit(4 KiB) + touch + VirtualFree
    print_section_header("3A. Baseline: Direct Win32 VirtualAlloc(64K)+Commit(4K)+Touch+Free (batch=1)");
    for (std::size_t tc : kThreadCounts) {
        const auto zero_cont = []() { return LockContentionSnapshot{}; };
        // Direct Win32 does 3 OS calls per op (reserve, commit, release).
        auto stats = run_mt_samples(
            "direct_win32/alloc_touch_free_4K",
            tc,
            1,
            8,
            nullptr,
            zero_cont,
            [&](std::size_t tid, std::size_t sample_idx, std::size_t ops) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < ops; ++i) {
                    auto res = VirtualReservation::reserve(binary_kib(64));
                    if (!res || !res->commit(ByteSize{0}, binary_kib(4), PageAccess::ReadWrite)) {
                        std::abort();
                    }
                    auto sp = res->as_span();
                    sp[0] = static_cast<std::byte>((tid + sample_idx + i) & 0xFFU);
                    acc += static_cast<std::uint64_t>(sp[0]);
                    if (!res->release()) {
                        std::abort();
                    }
                }
                return acc;
            });
        stats.os_calls_per_op = 3.0;
        print_row(stats);
    }

    // 3B. PersistentBackingArena Warmed-Up (4 KiB alloc + touch + dealloc)
    print_section_header("3B. PersistentBackingArena Warmed-Up (4 KiB + touch + free, batch=16)");
    for (std::size_t tc : kThreadCounts) {
        auto os_prov = std::make_shared<Win32OsMemoryProvider>();
        MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
        ArenaConfig cfg{};
        cfg.reserve_size = binary_mib(256);
        cfg.chunk_size = binary_mib(2);
        cfg.max_thread_cache_bytes = binary_mib(1);
        cfg.shard_count = 16;

        auto arena_res = PersistentBackingArena::create(cfg, budget, os_prov);
        if (!arena_res) {
            std::abort();
        }
        auto& arena = **arena_res;

        auto stats = run_mt_samples(
            "arena/warm_alloc_touch_free_4K",
            tc,
            16,
            32,
            os_prov.get(),
            [&]() { return arena.metrics().contention; },
            [&](std::size_t tid, std::size_t sample_idx, std::size_t ops) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < ops; ++i) {
                    auto blk = arena.allocate(binary_kib(4), 4096);
                    if (!blk) {
                        std::abort();
                    }
                    auto* p = blk->host_address.as_byte_ptr();
                    p[0] = static_cast<std::byte>((tid + sample_idx + i) & 0xFFU);
                    acc += static_cast<std::uint64_t>(p[0]);
                    if (!arena.deallocate(blk->handle)) {
                        std::abort();
                    }
                }
                return acc;
            });
        print_row(stats);
        if (tc == 16 || tc == 32) {
            const auto m = arena.metrics();
            std::cout << "  [Arena @" << tc << "T] reserved=" << (m.reserved_bytes / (1024 * 1024))
                      << " MiB, committed=" << (m.committed_bytes / (1024 * 1024))
                      << " MiB, int_frag=" << m.internal_fragmentation_bytes
                      << " B, ext_frag=" << std::fixed << std::setprecision(4)
                      << m.external_fragmentation_ratio
                      << ", proc_WS=" << (stats.proc_mem.working_set_bytes / (1024 * 1024))
                      << " MiB, proc_Commit=" << (stats.proc_mem.private_commit_bytes / (1024 * 1024))
                      << " MiB\n";
        }
    }

    // 3C. PersistentBackingArena Cold-Start (fresh commits, 10,000+ 4 KiB blocks + touch)
    print_section_header("3C. PersistentBackingArena Cold-Start (fresh 4 KiB commits + touch, batch=1)");
    for (std::size_t tc : kThreadCounts) {
        auto os_prov = std::make_shared<Win32OsMemoryProvider>();
        MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
        ArenaConfig cfg{};
        cfg.reserve_size = binary_mib(256);
        cfg.chunk_size = binary_mib(2);
        cfg.max_thread_cache_bytes = binary_kib(256);
        cfg.shard_count = 16;

        auto arena_res = PersistentBackingArena::create(cfg, budget, os_prov);
        if (!arena_res) {
            std::abort();
        }
        auto& arena = **arena_res;

        // Allocate fresh blocks without freeing until end so OS commit+first-touch is measured.
        const std::size_t per_t = (kMinSamples + tc - 1) / tc;
        std::vector<std::vector<VaHandle>> held(tc);
        for (auto& v : held) {
            v.reserve(per_t);
        }

        auto stats = run_mt_samples(
            "arena/cold_alloc_touch_4K",
            tc,
            1,
            0,  // zero warmup for genuine cold-start
            os_prov.get(),
            [&]() { return arena.metrics().contention; },
            [&](std::size_t tid, std::size_t sample_idx, std::size_t ops) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < ops; ++i) {
                    auto blk = arena.allocate(binary_kib(4), 4096);
                    if (!blk) {
                        std::abort();
                    }
                    auto* p = blk->host_address.as_byte_ptr();
                    p[0] = static_cast<std::byte>((tid + sample_idx + i) & 0xFFU);
                    acc += static_cast<std::uint64_t>(p[0]);
                    held[tid].push_back(blk->handle);
                }
                return acc;
            });
        print_row(stats);

        for (auto& v : held) {
            for (auto h : v) {
                (void)arena.deallocate(h);
            }
        }
    }

    // 3D. PersistentBackingArena Sustained Churn (burst=64x4K=256K > 128K TLC, forces central shard refill/spill)
    print_section_header("3D. PersistentBackingArena Sustained Churn (burst=64x4K=256K > 128K TLC, batch=64)");
    for (std::size_t tc : kThreadCounts) {
        auto os_prov = std::make_shared<Win32OsMemoryProvider>();
        MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
        ArenaConfig cfg{};
        cfg.reserve_size = binary_mib(512);
        cfg.chunk_size = binary_mib(2);
        cfg.max_thread_cache_bytes = binary_kib(128);  // 32 blocks of 4 KiB
        cfg.shard_count = 16;

        auto arena_res = PersistentBackingArena::create(cfg, budget, os_prov);
        if (!arena_res) {
            std::abort();
        }
        auto& arena = **arena_res;

        constexpr std::size_t kBurst = 64;  // 256 KiB burst > 128 KiB TLC cap -> forces central shard spill & refill
        std::vector<std::vector<VaHandle>> burst_bufs(tc, std::vector<VaHandle>(kBurst));

        auto stats = run_mt_samples(
            "arena/sustained_churn_4K",
            tc,
            kBurst,
            4,
            os_prov.get(),
            [&]() { return arena.metrics().contention; },
            [&](std::size_t tid, std::size_t sample_idx, std::size_t ops) -> std::uint64_t {
                std::uint64_t acc = 0;
                auto& buf = burst_bufs[tid];
                for (std::size_t i = 0; i < ops; ++i) {
                    auto blk = arena.allocate(binary_kib(4), 4096);
                    if (!blk) {
                        std::abort();
                    }
                    auto* p = blk->host_address.as_byte_ptr();
                    p[0] = static_cast<std::byte>((tid + sample_idx + i) & 0xFFU);
                    acc += static_cast<std::uint64_t>(p[0]);
                    buf[i] = blk->handle;
                }
                for (std::size_t i = 0; i < ops; ++i) {
                    if (!arena.deallocate(buf[i])) {
                        std::abort();
                    }
                    buf[i] = VaHandle{};
                }
                return acc;
            });
        print_row(stats);
    }
}

// -----------------------------------------------------------------------------
// 4. Physical MapViewOfFile3 Map/Unmap & Alias Creation Latency
// -----------------------------------------------------------------------------
void bench_physical_map_and_alias() {
    print_section_header("4. Physical MapViewOfFile3 Map/Unmap & Alias Creation (64 KiB, 10,000 samples)");

    auto os_prov = std::make_shared<Win32OsMemoryProvider>();
    MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
    PhysicalMemoryManager phys(budget, os_prov);

    GuestVaConfig cfg{};
    cfg.aperture_size = binary_mib(128);
    cfg.rebased_guest_base = GuestVirtAddr{binary_gib(4).value()};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 16;

    auto va_res = GuestVaManager::create(cfg, budget, phys, os_prov);
    if (!va_res) {
        std::abort();
    }
    auto& va = **va_res;

    PhysicalBackingDesc bdesc{};
    bdesc.size = binary_kib(64);
    bdesc.max_access = PageAccess::ReadWrite;
    bdesc.domain = BackingDomain::HostRamSection;
    auto backing = phys.allocate(bdesc);
    if (!backing) {
        std::abort();
    }

    VaReserveParams vp{};
    vp.size = binary_kib(64);
    vp.alignment = 65536;
    auto h_primary = va.reserve(vp);
    auto h_alias = va.reserve(vp);
    if (!h_primary || !h_alias) {
        std::abort();
    }

    // 4A. Primary MapViewOfFile3 map + unmap
    auto stats_map = run_mt_samples(
        "phys/map_unmap_64K",
        1,
        1,
        32,
        os_prov.get(),
        [&]() { return va.contention_stats(); },
        [&](std::size_t /*tid*/, std::size_t /*s*/, std::size_t ops) -> std::uint64_t {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < ops; ++i) {
                if (!va.map_physical(*h_primary, ByteSize{0}, binary_kib(64), *backing, ByteSize{0}, PageAccess::ReadWrite)) {
                    std::abort();
                }
                if (!va.unmap_range(*h_primary, ByteSize{0}, binary_kib(64))) {
                    std::abort();
                }
                acc += i;
            }
            return acc;
        });
    print_row(stats_map);

    // 4B. Alias creation + unmap while primary remains mapped
    if (!va.map_physical(*h_primary, ByteSize{0}, binary_kib(64), *backing, ByteSize{0}, PageAccess::ReadWrite)) {
        std::abort();
    }

    auto stats_alias = run_mt_samples(
        "phys/alias_create_unmap_64K",
        1,
        1,
        32,
        os_prov.get(),
        [&]() { return va.contention_stats(); },
        [&](std::size_t /*tid*/, std::size_t /*s*/, std::size_t ops) -> std::uint64_t {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < ops; ++i) {
                if (!va.map_physical(*h_alias, ByteSize{0}, binary_kib(64), *backing, ByteSize{0}, PageAccess::ReadOnly)) {
                    std::abort();
                }
                if (!va.unmap_range(*h_alias, ByteSize{0}, binary_kib(64))) {
                    std::abort();
                }
                acc += i;
            }
            return acc;
        });
    print_row(stats_alias);

    (void)va.unmap_range(*h_primary, ByteSize{0}, binary_kib(64));
    (void)va.release(*h_alias);
    (void)va.release(*h_primary);
    (void)phys.release(*backing);
}

// -----------------------------------------------------------------------------
// 5. Synthetic Host Write-Detection Overhead
//    (GetWriteWatch vs One-Shot VEH vs Word/AVX2 Dirty Scan, 64 KiB buffer)
// -----------------------------------------------------------------------------
struct ScopedVehTarget {
    std::uintptr_t base{0};
    std::uintptr_t end{0};
    std::atomic<std::uint64_t> fault_count{0};
};

ScopedVehTarget g_veh_target{};

LONG CALLBACK bench_veh_handler(PEXCEPTION_POINTERS info) {
    if (info != nullptr &&
        info->ExceptionRecord != nullptr &&
        info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        info->ExceptionRecord->NumberParameters >= 2 &&
        info->ExceptionRecord->ExceptionInformation[0] == 1u) {
        const auto fault_addr = static_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
        if (fault_addr >= g_veh_target.base && fault_addr < g_veh_target.end) {
            DWORD old_prot = 0;
            const auto page_addr = fault_addr & ~static_cast<std::uintptr_t>(4095U);
            if (VirtualProtect(reinterpret_cast<void*>(page_addr), 4096, PAGE_READWRITE, &old_prot) != 0) {
                g_veh_target.fault_count.fetch_add(1, std::memory_order_relaxed);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

[[nodiscard]] std::uint64_t scan_dirty_pages_u64(
    const std::uint64_t* a,
    const std::uint64_t* b,
    std::size_t num_pages) noexcept {
    constexpr std::size_t kWordsPerPage = 4096 / sizeof(std::uint64_t);
    std::uint64_t dirty_mask = 0;
    for (std::size_t p = 0; p < num_pages; ++p) {
        const std::uint64_t* pa = a + p * kWordsPerPage;
        const std::uint64_t* pb = b + p * kWordsPerPage;
        std::uint64_t diff = 0;
        for (std::size_t i = 0; i < kWordsPerPage; ++i) {
            diff |= (pa[i] ^ pb[i]);
        }
        if (diff != 0) {
            dirty_mask |= (1ULL << p);
        }
    }
    return dirty_mask;
}

#if defined(__clang__)
__attribute__((target("avx2")))
#endif
[[nodiscard]] std::uint64_t scan_dirty_pages_avx2(
    const std::byte* a,
    const std::byte* b,
    std::size_t num_pages) noexcept {
    std::uint64_t dirty_mask = 0;
    for (std::size_t p = 0; p < num_pages; ++p) {
        const std::byte* pa = a + p * 4096;
        const std::byte* pb = b + p * 4096;
        __m256i acc = _mm256_setzero_si256();
        for (std::size_t off = 0; off < 4096; off += 32) {
            const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pa + off));
            const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pb + off));
            acc = _mm256_or_si256(acc, _mm256_xor_si256(va, vb));
        }
        if (_mm256_testz_si256(acc, acc) == 0) {
            dirty_mask |= (1ULL << p);
        }
    }
    return dirty_mask;
}

void bench_write_detection() {
    print_section_header("5. Synthetic Host Write-Detection Overhead (64 KiB = 16 pages, 10,000 samples)");
    const auto zero_cont = []() { return LockContentionSnapshot{}; };

    // 5A. GetWriteWatch (private MEM_WRITE_WATCH memory, 1 dirty page harvested + reset)
    {
        constexpr std::size_t kBufBytes = 65536;
        void* ww_mem = VirtualAlloc(nullptr, kBufBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (ww_mem == nullptr) {
            std::abort();
        }
        auto free_ww = make_scope_exit([ww_mem]() noexcept { VirtualFree(ww_mem, 0, MEM_RELEASE); });
        std::memset(ww_mem, 0, kBufBytes);
        ResetWriteWatch(ww_mem, kBufBytes);

        void* addresses[32]{};
        auto stats = run_mt_samples(
            "detect/GetWriteWatch (1 dirty pg)",
            1,
            1,
            64,
            nullptr,
            zero_cont,
            [&](std::size_t /*t*/, std::size_t s, std::size_t ops) -> std::uint64_t {
                std::uint64_t acc = 0;
                auto* bytes = static_cast<volatile std::uint8_t*>(ww_mem);
                for (std::size_t i = 0; i < ops; ++i) {
                    bytes[(s & 15U) * 4096U] = static_cast<std::uint8_t>((s + i) & 0xFFU);
                    ULONG_PTR count = 32;
                    ULONG gran = 0;
                    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, ww_mem, kBufBytes, addresses, &count, &gran) != 0) {
                        std::abort();
                    }
                    acc += static_cast<std::uint64_t>(count);
                }
                return acc;
            });
        stats.os_calls_per_op = 1.0;
        print_row(stats);
    }

    // 5B. One-shot VEH + VirtualProtect(PAGE_READONLY -> PAGE_READWRITE) on a section view
    {
        constexpr std::size_t kBufBytes = 65536;
        HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kBufBytes, nullptr);
        if (sec == nullptr) {
            std::abort();
        }
        auto close_sec = make_scope_exit([sec]() noexcept { CloseHandle(sec); });
        void* view = MapViewOfFile(sec, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kBufBytes);
        if (view == nullptr) {
            std::abort();
        }
        auto unmap_view = make_scope_exit([view]() noexcept { UnmapViewOfFile(view); });

        g_veh_target.base = reinterpret_cast<std::uintptr_t>(view);
        g_veh_target.end = g_veh_target.base + kBufBytes;
        g_veh_target.fault_count.store(0, std::memory_order_relaxed);

        void* veh = AddVectoredExceptionHandler(1, bench_veh_handler);
        if (veh == nullptr) {
            std::abort();
        }
        auto rm_veh = make_scope_exit([veh]() noexcept {
            RemoveVectoredExceptionHandler(veh);
            g_veh_target.base = 0;
            g_veh_target.end = 0;
        });

        auto stats = run_mt_samples(
            "detect/VEH_oneshot (1 dirty pg)",
            1,
            1,
            32,
            nullptr,
            zero_cont,
            [&](std::size_t /*t*/, std::size_t s, std::size_t ops) -> std::uint64_t {
                std::uint64_t acc = 0;
                auto* bytes = static_cast<volatile std::uint8_t*>(view);
                for (std::size_t i = 0; i < ops; ++i) {
                    const std::size_t pg_off = (s & 15U) * 4096U;
                    DWORD old_prot = 0;
                    if (VirtualProtect(static_cast<std::byte*>(view) + pg_off, 4096, PAGE_READONLY, &old_prot) == 0) {
                        std::abort();
                    }
                    // Triggers one-shot VEH trap -> flips page to PAGE_READWRITE and resumes.
                    bytes[pg_off] = static_cast<std::uint8_t>((s + i) & 0xFFU);
                    acc += bytes[pg_off];
                }
                return acc;
            });
        // 2 VirtualProtect calls (arm + handler disarm) + 1 kernel exception roundtrip.
        stats.os_calls_per_op = 2.0;
        print_row(stats);
    }

    // 5C. Word (uint64_t) dirty-page scan across 64 KiB (16 pages)
    {
        std::vector<std::uint64_t> cur(65536 / sizeof(std::uint64_t), 0x1122334455667788ULL);
        std::vector<std::uint64_t> shadow = cur;
        cur[512] ^= 1ULL;  // 1 dirty page

        auto stats_u64 = run_mt_samples(
            "detect/dirty_scan_u64 (64 KiB)",
            1,
            4,
            64,
            nullptr,
            zero_cont,
            [&](std::size_t /*t*/, std::size_t s, std::size_t ops) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < ops; ++i) {
                    cur[(s + i) & 8191U] ^= 1ULL;
                    acc ^= scan_dirty_pages_u64(cur.data(), shadow.data(), 16);
                }
                return acc;
            });
        print_row(stats_u64);

        // 5D. AVX2 dirty-page scan across 64 KiB (16 pages)
        if (cpu_features().can_use_avx2()) {
            auto stats_avx2 = run_mt_samples(
                "detect/dirty_scan_avx2 (64 KiB)",
                1,
                8,
                64,
                nullptr,
                zero_cont,
                [&](std::size_t /*t*/, std::size_t s, std::size_t ops) -> std::uint64_t {
                    std::uint64_t acc = 0;
                    const auto* pa = reinterpret_cast<const std::byte*>(cur.data());
                    const auto* pb = reinterpret_cast<const std::byte*>(shadow.data());
                    for (std::size_t i = 0; i < ops; ++i) {
                        cur[(s + i) & 8191U] ^= 1ULL;
                        acc ^= scan_dirty_pages_avx2(pa, pb, 16);
                    }
                    return acc;
                });
            print_row(stats_avx2);
        }
    }
}

}  // namespace

int main() {
    print_host_header();

    bench_guest_va_lookups();
    bench_guest_va_reserve_release();
    bench_arena_vs_direct_win32();
    bench_physical_map_and_alias();
    bench_write_detection();

    const auto final_mem = query_process_memory();
    std::cout << "\nFinal Proc Mem    : WorkingSet=" << (final_mem.working_set_bytes / (1024ULL * 1024ULL))
              << " MiB, PrivateCommit=" << (final_mem.private_commit_bytes / (1024ULL * 1024ULL)) << " MiB\n";
    std::cout << "DCE Checksum      : 0x" << std::hex << g_dce_sink << std::dec << '\n';
    return 0;
}
