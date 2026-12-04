// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/core/checked_math.hpp>
#include <pz/core/config.hpp>
#include <pz/core/cpu_features.hpp>
#include <pz/core/error.hpp>
#include <pz/core/log.hpp>
#include <pz/core/platform_caps.hpp>
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/platform/virtual_memory.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
using pz::core::DiagnosticsSystem;
using pz::core::LogLevel;
using pz::core::MemoryRingLogSink;
using pz::core::MonotonicClock;
using pz::core::align_up;
using pz::core::checked_add;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::platform_capabilities;
using pz::core::validate_subrange;
using pz::platform::vm::PageAccess;
using pz::platform::vm::VirtualReservation;

// Global volatile sink to prevent dead-code elimination across MSVC and Clang.
volatile std::uint64_t g_dce_sink = 0;

inline void do_not_optimize(std::uint64_t value) noexcept {
#if defined(__clang__)
    asm volatile("" : : "r,m"(value) : "memory");
#else
    g_dce_sink = g_dce_sink ^ value;
#endif
}

struct BenchStats {
    std::string name;
    std::size_t samples{0};
    std::size_t ops_per_sample{0};
    double mean_ns{0.0};
    double median_ns{0.0};
    double p95_ns{0.0};
    double p99_ns{0.0};
    double ops_per_sec{0.0};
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

[[nodiscard]] BenchStats compute_stats(
    std::string name,
    std::vector<double> ns_per_op_samples,
    std::size_t ops_per_sample) {
    BenchStats stats{};
    stats.name = std::move(name);
    stats.samples = ns_per_op_samples.size();
    stats.ops_per_sample = ops_per_sample;
    if (ns_per_op_samples.empty()) {
        return stats;
    }

    const double sum = std::accumulate(ns_per_op_samples.begin(), ns_per_op_samples.end(), 0.0);
    stats.mean_ns = sum / static_cast<double>(ns_per_op_samples.size());

    std::sort(ns_per_op_samples.begin(), ns_per_op_samples.end());
    stats.median_ns = percentile_sorted(ns_per_op_samples, 50.0);
    stats.p95_ns = percentile_sorted(ns_per_op_samples, 95.0);
    stats.p99_ns = percentile_sorted(ns_per_op_samples, 99.0);
    stats.ops_per_sec = (stats.mean_ns > 0.0) ? (1e9 / stats.mean_ns) : 0.0;
    return stats;
}

template <typename Fn>
[[nodiscard]] BenchStats run_benchmark(
    std::string name,
    std::size_t warmup_samples,
    std::size_t timed_samples,
    std::size_t ops_per_sample,
    Fn&& fn) {
    for (std::size_t w = 0; w < warmup_samples; ++w) {
        fn(ops_per_sample);
    }

    std::vector<double> samples;
    samples.reserve(timed_samples);
    for (std::size_t s = 0; s < timed_samples; ++s) {
        const auto t0 = MonotonicClock::now();
        fn(ops_per_sample);
        const auto t1 = MonotonicClock::now();
        const auto elapsed_ns = static_cast<double>(elapsed_between(t0, t1).nanoseconds);
        samples.push_back(elapsed_ns / static_cast<double>(ops_per_sample));
    }

    return compute_stats(std::move(name), std::move(samples), ops_per_sample);
}

void print_table_header() {
    std::cout
        << std::left << std::setw(46) << "Benchmark"
        << std::right << std::setw(12) << "Mean (ns)"
        << std::setw(12) << "Median (ns)"
        << std::setw(12) << "P95 (ns)"
        << std::setw(12) << "P99 (ns)"
        << std::setw(16) << "Ops/sec"
        << '\n';
    std::cout << std::string(110, '-') << '\n';
}

void print_stats_row(const BenchStats& s) {
    std::cout
        << std::left << std::setw(46) << s.name
        << std::right << std::fixed << std::setprecision(2)
        << std::setw(12) << s.mean_ns
        << std::setw(12) << s.median_ns
        << std::setw(12) << s.p95_ns
        << std::setw(12) << s.p99_ns
        << std::setprecision(1)
        << std::setw(16) << s.ops_per_sec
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

void print_host_info() {
    const auto& cpu = cpu_features();
    const auto& caps = platform_capabilities();

    std::cout << "=== Project Zero — Foundation Zero Hardware Benchmarks ===\n";
    std::cout << "CPU Vendor        : " << cpu.vendor << '\n';
    std::cout << "CPU Brand         : " << cpu.brand << '\n';
    std::cout << "Cache Line        : " << cpu.cache_line_bytes << " bytes\n";
    std::cout << "ISA Support       : SSE4.2=" << (cpu.sse4_2 ? "yes" : "no")
              << " AVX2=" << (cpu.can_use_avx2() ? "yes" : "no")
              << " AVX-512=" << (cpu.can_use_avx512() ? "yes" : "no")
              << " BMI2=" << (cpu.bmi2 ? "yes" : "no")
              << " InvTSC=" << (cpu.invariant_tsc ? "yes" : "no") << '\n';
    std::cout << "Windows Version   : " << caps.windows_major << '.' << caps.windows_minor
              << " (Build " << caps.windows_build << ")\n";
    std::cout << "CPU Topology      : " << caps.physical_core_count << " physical cores / "
              << caps.logical_processor_count << " logical threads / "
              << caps.numa_node_count << " NUMA node(s)\n";
    const double ram_gib = static_cast<double>(caps.total_physical_memory_bytes) /
                           (1024.0 * 1024.0 * 1024.0);
    std::cout << "Physical RAM      : " << std::fixed << std::setprecision(2) << ram_gib << " GiB\n";
    std::cout << "VM Granularity    : page=" << caps.page_size << " B, alloc_gran="
              << caps.allocation_granularity << " B, large_page_min="
              << caps.large_page_minimum << " B\n";
    std::cout << "VirtualAlloc2     : " << (caps.virtual_alloc2_available ? "Available" : "Unavailable") << '\n';
    std::cout << "VBS State         : " << cap_state_str(caps.vbs_state) << '\n';
    std::cout << "QPC Frequency     : " << MonotonicClock::frequency_hz() << " Hz\n\n";
}

// 1. Allocation & release: full reserve + commit + touch + release cycle.
[[nodiscard]] BenchStats bench_full_alloc_release(std::string name, ByteSize size, std::size_t samples) {
    const std::uint64_t page_size = pz::platform::vm::system_page_size();
    return run_benchmark(std::move(name), 20, samples, 1, [size, page_size](std::size_t ops) {
        std::uint64_t acc = 0;
        for (std::size_t i = 0; i < ops; ++i) {
            auto res = VirtualReservation::reserve(size);
            if (!res) {
                std::abort();
            }
            auto commit_status = res->commit(ByteSize{0}, size, PageAccess::ReadWrite);
            if (!commit_status) {
                std::abort();
            }
            auto span = res->as_span();
            for (std::uint64_t off = 0; off < size.value(); off += page_size) {
                span[static_cast<std::size_t>(off)] = static_cast<std::byte>((i + off) & 0xFFU);
                acc += static_cast<std::uint64_t>(span[static_cast<std::size_t>(off)]);
            }
            auto rel_status = res->release();
            if (!rel_status) {
                std::abort();
            }
        }
        do_not_optimize(acc);
    });
}

// 2. Virtual memory reservation: MEM_RESERVE + MEM_RELEASE across 64 KiB, 1 MiB, 16 MiB.
[[nodiscard]] BenchStats bench_vm_reserve_release(std::string name, ByteSize size, std::size_t samples) {
    return run_benchmark(std::move(name), 25, samples, 8, [size](std::size_t ops) {
        std::uint64_t acc = 0;
        for (std::size_t i = 0; i < ops; ++i) {
            auto res = VirtualReservation::reserve(size);
            if (!res) {
                std::abort();
            }
            acc ^= res->base().value();
            auto rel_status = res->release();
            if (!rel_status) {
                std::abort();
            }
        }
        do_not_optimize(acc);
    });
}

// 3. Commitment & decommitment on a pre-reserved region (with and without first-touch).
[[nodiscard]] BenchStats bench_commit_decommit(
    std::string name,
    ByteSize chunk_size,
    bool touch_pages,
    std::size_t samples) {
    auto reservation = VirtualReservation::reserve(ByteSize::mib(4));
    if (!reservation) {
        std::abort();
    }
    const std::uint64_t page_size = pz::platform::vm::system_page_size();
    auto span = reservation->as_span();

    return run_benchmark(
        std::move(name),
        25,
        samples,
        4,
        [&reservation, span, chunk_size, page_size, touch_pages](std::size_t ops) {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < ops; ++i) {
                auto st_c = reservation->commit(ByteSize{0}, chunk_size, PageAccess::ReadWrite);
                if (!st_c) {
                    std::abort();
                }
                if (touch_pages) {
                    for (std::uint64_t off = 0; off < chunk_size.value(); off += page_size) {
                        span[static_cast<std::size_t>(off)] = static_cast<std::byte>((i + off) & 0xFFU);
                        acc += static_cast<std::uint64_t>(span[static_cast<std::size_t>(off)]);
                    }
                }
                auto st_d = reservation->decommit(ByteSize{0}, chunk_size);
                if (!st_d) {
                    std::abort();
                }
            }
            do_not_optimize(acc);
        });
}

// 4. Address range & alignment operations.
[[nodiscard]] BenchStats bench_checked_add() {
    constexpr std::size_t kOpsPerSample = 16384;
    return run_benchmark("math/checked_add (u64)", 20, 200, kOpsPerSample, [](std::size_t ops) {
        std::uint64_t acc = 0x1000ULL;
        for (std::size_t i = 0; i < ops; ++i) {
            auto r = checked_add<std::uint64_t>(acc, static_cast<std::uint64_t>(i) + 17ULL);
            if (!r) {
                std::abort();
            }
            acc = *r;
        }
        do_not_optimize(acc);
    });
}

[[nodiscard]] BenchStats bench_align_up() {
    constexpr std::size_t kOpsPerSample = 16384;
    return run_benchmark("math/align_up (64 KiB)", 20, 200, kOpsPerSample, [](std::size_t ops) {
        std::uint64_t acc = 123ULL;
        for (std::size_t i = 0; i < ops; ++i) {
            auto r = align_up(acc + static_cast<std::uint64_t>(i), 65536ULL);
            if (!r) {
                std::abort();
            }
            acc = (*r & 0xFFFF'FFFFULL) + 7ULL;
        }
        do_not_optimize(acc);
    });
}

[[nodiscard]] BenchStats bench_validate_subrange() {
    constexpr std::size_t kOpsPerSample = 16384;
    return run_benchmark("math/validate_subrange", 20, 200, kOpsPerSample, [](std::size_t ops) {
        std::uint64_t ok_count = 0;
        constexpr std::uint64_t kContainer = 16ULL * 1024ULL * 1024ULL;
        for (std::size_t i = 0; i < ops; ++i) {
            const std::uint64_t offset = (static_cast<std::uint64_t>(i) * 4096ULL) & 0x7F'FFFFULL;
            const std::uint64_t sz = 4096ULL + ((static_cast<std::uint64_t>(i) & 15ULL) * 4096ULL);
            auto st = validate_subrange(kContainer, offset, sz);
            ok_count += st.has_value() ? 1ULL : 0ULL;
        }
        do_not_optimize(ok_count);
    });
}

// 5. Multi-threaded independent allocation scaling (1, 2, 4, 8, 16 std::jthreads).
struct MtScalingResult {
    std::size_t threads{0};
    BenchStats per_op_stats;
    double aggregate_ops_per_sec{0.0};
};

[[nodiscard]] MtScalingResult bench_mt_independent_alloc(std::size_t thread_count) {
    constexpr std::size_t kWarmupPerThread = 16;
    constexpr std::size_t kItersPerThread = 128;
    const ByteSize kReserveSize = ByteSize::kib(64);
    const ByteSize kCommitSize = ByteSize::kib(4);

    std::barrier start_gate(static_cast<std::ptrdiff_t>(thread_count));
    std::vector<std::vector<double>> per_thread_samples(thread_count);
    std::atomic<std::uint64_t> global_checksum{0};
    std::atomic<std::uint64_t> wall_start_ns{UINT64_MAX};
    std::atomic<std::uint64_t> wall_end_ns{0};

    {
        std::vector<std::jthread> workers;
        workers.reserve(thread_count);
        for (std::size_t t = 0; t < thread_count; ++t) {
            per_thread_samples[t].reserve(kItersPerThread);
            workers.emplace_back([&, t]() {
                std::uint64_t local_acc = 0;

                // Warmup
                for (std::size_t w = 0; w < kWarmupPerThread; ++w) {
                    auto res = VirtualReservation::reserve(kReserveSize);
                    if (!res || !res->commit(ByteSize{0}, kCommitSize, PageAccess::ReadWrite)) {
                        std::abort();
                    }
                    res->as_span()[0] = static_cast<std::byte>(w & 0xFFU);
                    local_acc += static_cast<std::uint64_t>(res->as_span()[0]);
                    if (!res->release()) {
                        std::abort();
                    }
                }

                start_gate.arrive_and_wait();

                const auto thread_t0 = MonotonicClock::now().nanoseconds;
                std::uint64_t prev_min = wall_start_ns.load(std::memory_order_relaxed);
                while (thread_t0 < prev_min &&
                       !wall_start_ns.compare_exchange_weak(prev_min, thread_t0, std::memory_order_relaxed)) {}

                for (std::size_t i = 0; i < kItersPerThread; ++i) {
                    const auto op_t0 = MonotonicClock::now();
                    auto res = VirtualReservation::reserve(kReserveSize);
                    if (!res || !res->commit(ByteSize{0}, kCommitSize, PageAccess::ReadWrite)) {
                        std::abort();
                    }
                    auto sp = res->as_span();
                    sp[0] = static_cast<std::byte>((t + i) & 0xFFU);
                    local_acc += static_cast<std::uint64_t>(sp[0]);
                    if (!res->release()) {
                        std::abort();
                    }
                    const auto op_t1 = MonotonicClock::now();
                    per_thread_samples[t].push_back(
                        static_cast<double>(elapsed_between(op_t0, op_t1).nanoseconds));
                }

                const auto thread_t1 = MonotonicClock::now().nanoseconds;
                std::uint64_t prev_max = wall_end_ns.load(std::memory_order_relaxed);
                while (thread_t1 > prev_max &&
                       !wall_end_ns.compare_exchange_weak(prev_max, thread_t1, std::memory_order_relaxed)) {}

                global_checksum.fetch_add(local_acc, std::memory_order_relaxed);
            });
        }
    }

    do_not_optimize(global_checksum.load(std::memory_order_relaxed));

    std::vector<double> merged;
    merged.reserve(thread_count * kItersPerThread);
    for (const auto& v : per_thread_samples) {
        merged.insert(merged.end(), v.begin(), v.end());
    }

    const std::uint64_t total_wall_ns =
        (wall_end_ns.load() > wall_start_ns.load()) ? (wall_end_ns.load() - wall_start_ns.load()) : 1ULL;
    const double total_ops = static_cast<double>(thread_count * kItersPerThread);

    MtScalingResult result{};
    result.threads = thread_count;
    result.per_op_stats = compute_stats(
        "mt/independent_alloc (" + std::to_string(thread_count) + " thread" +
            (thread_count == 1 ? ")" : "s)"),
        std::move(merged),
        1);
    result.aggregate_ops_per_sec = total_ops / (static_cast<double>(total_wall_ns) / 1e9);
    return result;
}

// 6. Diagnostic overhead: filtered-out fast path vs active MemoryRingLogSink.
[[nodiscard]] BenchStats bench_diag_filtered_out() {
    auto sink = std::make_shared<MemoryRingLogSink>(1024);
    auto init_st = DiagnosticsSystem::initialize(LogLevel::Warn, sink);
    if (!init_st) {
        std::abort();
    }

    constexpr std::size_t kOpsPerSample = 16384;
    auto stats = run_benchmark(
        "diag/log filtered-out (fast path)",
        20,
        200,
        kOpsPerSample,
        [](std::size_t ops) {
            for (std::size_t i = 0; i < ops; ++i) {
                DiagnosticsSystem::log(LogLevel::Debug, "bench", "suppressed diagnostic event");
            }
            do_not_optimize(static_cast<std::uint64_t>(ops));
        });

    DiagnosticsSystem::shutdown();
    return stats;
}

[[nodiscard]] BenchStats bench_diag_active_ring() {
    auto sink = std::make_shared<MemoryRingLogSink>(1024);
    auto init_st = DiagnosticsSystem::initialize(LogLevel::Info, sink);
    if (!init_st) {
        std::abort();
    }

    constexpr std::size_t kOpsPerSample = 2048;
    auto stats = run_benchmark(
        "diag/log active (MemoryRingLogSink)",
        20,
        200,
        kOpsPerSample,
        [&sink](std::size_t ops) {
            for (std::size_t i = 0; i < ops; ++i) {
                DiagnosticsSystem::log(LogLevel::Info, "bench", "active ring sink event");
            }
            do_not_optimize(static_cast<std::uint64_t>(sink->total_written()));
        });

    DiagnosticsSystem::shutdown();
    return stats;
}

}  // namespace

int main() {
    print_host_info();

    print_table_header();

    // 1. Allocation & release (full reserve + commit + touch + release)
    print_stats_row(bench_full_alloc_release("vm/alloc_commit_touch_release (64 KiB)", ByteSize::kib(64), 200));
    print_stats_row(bench_full_alloc_release("vm/alloc_commit_touch_release (1 MiB)", ByteSize::mib(1), 100));

    // 2. Virtual memory reservation (MEM_RESERVE + MEM_RELEASE)
    print_stats_row(bench_vm_reserve_release("vm/reserve_release (64 KiB)", ByteSize::kib(64), 200));
    print_stats_row(bench_vm_reserve_release("vm/reserve_release (1 MiB)", ByteSize::mib(1), 200));
    print_stats_row(bench_vm_reserve_release("vm/reserve_release (16 MiB)", ByteSize::mib(16), 200));

    // 3. Commitment & decommitment (4 KiB and 64 KiB, with and without first-touch)
    print_stats_row(bench_commit_decommit("vm/commit_decommit no-touch (4 KiB)", ByteSize::kib(4), false, 200));
    print_stats_row(bench_commit_decommit("vm/commit_decommit no-touch (64 KiB)", ByteSize::kib(64), false, 200));
    print_stats_row(bench_commit_decommit("vm/commit_touch_decommit (4 KiB)", ByteSize::kib(4), true, 200));
    print_stats_row(bench_commit_decommit("vm/commit_touch_decommit (64 KiB)", ByteSize::kib(64), true, 200));

    // 4. Address range & alignment operations
    print_stats_row(bench_checked_add());
    print_stats_row(bench_align_up());
    print_stats_row(bench_validate_subrange());

    // 6. Diagnostic overhead
    print_stats_row(bench_diag_filtered_out());
    print_stats_row(bench_diag_active_ring());

    // 5. Multi-threaded independent allocation scaling
    std::cout << "\n=== Multi-Threaded Independent Allocation Scaling (64 KiB reserve + 4 KiB commit/touch + release) ===\n";
    std::cout
        << std::left << std::setw(36) << "Threads"
        << std::right << std::setw(12) << "Mean (ns)"
        << std::setw(12) << "Median (ns)"
        << std::setw(12) << "P95 (ns)"
        << std::setw(12) << "P99 (ns)"
        << std::setw(16) << "Agg Ops/sec"
        << std::setw(10) << "Scale"
        << '\n';
    std::cout << std::string(110, '-') << '\n';

    const std::size_t thread_counts[] = {1, 2, 4, 8, 16};
    double baseline_agg_ops = 0.0;
    for (std::size_t tc : thread_counts) {
        const auto mt = bench_mt_independent_alloc(tc);
        if (tc == 1) {
            baseline_agg_ops = mt.aggregate_ops_per_sec;
        }
        const double scale = (baseline_agg_ops > 0.0) ? (mt.aggregate_ops_per_sec / baseline_agg_ops) : 0.0;
        std::cout
            << std::left << std::setw(36) << mt.per_op_stats.name
            << std::right << std::fixed << std::setprecision(2)
            << std::setw(12) << mt.per_op_stats.mean_ns
            << std::setw(12) << mt.per_op_stats.median_ns
            << std::setw(12) << mt.per_op_stats.p95_ns
            << std::setw(12) << mt.per_op_stats.p99_ns
            << std::setprecision(1)
            << std::setw(16) << mt.aggregate_ops_per_sec
            << std::setprecision(2)
            << std::setw(9) << scale << 'x'
            << '\n';
    }

    std::cout << "\nDCE Checksum: 0x" << std::hex << g_dce_sink << std::dec << '\n';
    return 0;
}
