// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <Psapi.h>

#include <pz/core/cpu_features.hpp>
#include <pz/core/platform_caps.hpp>
#include <pz/core/scope.hpp>
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/exec/execution_engine.hpp>
#include <pz/exec/host_imports.hpp>
#include <pz/exec/module_loader.hpp>
#include <pz/exec/unwind_registry.hpp>
#include <pz/kernel/async_io.hpp>
#include <pz/kernel/filesystem.hpp>
#include <pz/kernel/guest_thread.hpp>
#include <pz/kernel/handle_table.hpp>
#include <pz/kernel/kernel_object.hpp>
#include <pz/kernel/kernel_runtime.hpp>
#include <pz/kernel/sync_primitives.hpp>
#include <pz/kernel/timer_and_timeline.hpp>
#include <pz/memory/guest_va_manager.hpp>
#include <pz/memory/memory_budget.hpp>
#include <pz/memory/memory_units.hpp>
#include <pz/memory/os_memory_interface.hpp>
#include <pz/memory/physical_memory.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
using pz::core::Duration;
using pz::core::GuestVirtAddr;
using pz::core::MonotonicClock;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::make_scope_exit;
using pz::core::platform_capabilities;
using pz::exec::ExecutionEngine;
using pz::exec::HostImportRegistry;
using pz::exec::ModuleLoader;
using pz::exec::UnwindRegistry;
using pz::kernel::AsyncIoConfig;
using pz::kernel::AsyncIoEngine;
using pz::kernel::AsyncReadRequest;
using pz::kernel::EventType;
using pz::kernel::FileOpenOptions;
using pz::kernel::GuestHandle;
using pz::kernel::GuestHandleTable;
using pz::kernel::GuestThreadDesc;
using pz::kernel::GuestThreadManager;
using pz::kernel::HandleTableConfig;
using pz::kernel::IoPriority;
using pz::kernel::IoRequestId;
using pz::kernel::KernelEvent;
using pz::kernel::KernelMutex;
using pz::kernel::KernelObject;
using pz::kernel::KernelObjectRef;
using pz::kernel::KernelObjectType;
using pz::kernel::KernelRuntime;
using pz::kernel::KernelRuntimeConfig;
using pz::kernel::KernelTimer;
using pz::kernel::SandboxedFile;
using pz::kernel::SandboxedFileSystem;
using pz::kernel::TimerMode;
using pz::kernel::WaitService;
using pz::kernel::high_resolution_waitable_timer_supported;
using pz::kernel::kAccessAll;
using pz::kernel::kAccessModifyState;
using pz::kernel::kAccessRead;
using pz::kernel::kAccessSynchronize;
using pz::memory::AddressingMode;
using pz::memory::BackingDomain;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::LockContentionSnapshot;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::VaReserveParams;
using pz::memory::Win32OsMemoryProvider;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

constexpr std::size_t kMinSamples = 10000;
constexpr std::size_t kThreadCounts[] = {1, 2, 4, 8, 16, 32};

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

[[nodiscard]] LockContentionSnapshot diff_cont(
    LockContentionSnapshot after,
    LockContentionSnapshot before) noexcept {
    return LockContentionSnapshot{
        (after.acquisitions >= before.acquisitions) ? (after.acquisitions - before.acquisitions) : 0,
        (after.contentions >= before.contentions) ? (after.contentions - before.contentions) : 0,
    };
}

struct Row {
    std::string name;
    std::size_t threads{1};
    std::size_t samples{0};
    double p50_ns{0.0};
    double p95_ns{0.0};
    double p99_ns{0.0};
    double p999_ns{0.0};
    double agg_ops_s{0.0};
    double per_t_ops_s{0.0};
    double cont_pct{0.0};
    std::string notes{};
};

[[nodiscard]] Row finalize_row(
    std::string name,
    std::size_t threads,
    std::vector<double> samples_ns,
    std::size_t batch,
    std::uint64_t wall_ns,
    LockContentionSnapshot cont,
    std::string notes = {}) {
    Row r{};
    r.name = std::move(name);
    r.threads = threads;
    r.samples = samples_ns.size();
    r.notes = std::move(notes);

    if (!samples_ns.empty()) {
        std::sort(samples_ns.begin(), samples_ns.end());
        r.p50_ns = percentile_sorted(samples_ns, 50.0);
        r.p95_ns = percentile_sorted(samples_ns, 95.0);
        r.p99_ns = percentile_sorted(samples_ns, 99.0);
        r.p999_ns = percentile_sorted(samples_ns, 99.9);
    }

    const std::uint64_t total_ops = static_cast<std::uint64_t>(r.samples) * static_cast<std::uint64_t>(batch);
    const double wall_s = static_cast<double>((std::max<std::uint64_t>)(wall_ns, 1ULL)) / 1e9;
    r.agg_ops_s = static_cast<double>(total_ops) / wall_s;
    r.per_t_ops_s = r.agg_ops_s / static_cast<double>((std::max<std::size_t>)(threads, 1));
    r.cont_pct = (cont.acquisitions > 0)
                     ? (100.0 * static_cast<double>(cont.contentions) / static_cast<double>(cont.acquisitions))
                     : 0.0;
    return r;
}

void print_header(std::string_view title) {
    std::cout << "\n=== " << title << " ===\n";
    std::cout
        << std::left << std::setw(36) << "Benchmark"
        << std::right << std::setw(4) << "T"
        << std::setw(7) << "Smpl"
        << std::setw(10) << "P50(ns)"
        << std::setw(10) << "P95(ns)"
        << std::setw(10) << "P99(ns)"
        << std::setw(11) << "P99.9(ns)"
        << std::setw(13) << "Agg ops/s"
        << std::setw(13) << "Per-T ops/s"
        << std::setw(8) << "Cont%"
        << "  Notes\n";
    std::cout << std::string(134, '-') << '\n';
}

void print_row(const Row& r) {
    std::cout
        << std::left << std::setw(36) << r.name
        << std::right
        << std::setw(4) << r.threads
        << std::setw(7) << r.samples
        << std::fixed << std::setprecision(1)
        << std::setw(10) << r.p50_ns
        << std::setw(10) << r.p95_ns
        << std::setw(10) << r.p99_ns
        << std::setw(11) << r.p999_ns
        << std::setprecision(0)
        << std::setw(13) << r.agg_ops_s
        << std::setw(13) << r.per_t_ops_s
        << std::setprecision(2)
        << std::setw(7) << r.cont_pct << '%';
    if (!r.notes.empty()) {
        std::cout << "  " << r.notes;
    }
    std::cout << '\n';
}

template <typename WorkerFn>
[[nodiscard]] Row run_mt(
    std::string name,
    std::size_t threads,
    std::size_t min_samples,
    std::size_t batch,
    std::size_t warmup_per_t,
    auto&& cont_fn,
    WorkerFn&& worker_fn,
    std::string notes = {}) {
    const std::size_t per_t = (min_samples + threads - 1) / threads;
    std::vector<std::vector<double>> per_thread(threads);
    std::barrier gate(static_cast<std::ptrdiff_t>(threads));
    std::atomic<std::uint64_t> checksum{0};
    std::atomic<std::uint64_t> wall_start{UINT64_MAX};
    std::atomic<std::uint64_t> wall_end{0};

    const auto c0 = cont_fn();
    {
        std::vector<std::jthread> pool;
        pool.reserve(threads);
        for (std::size_t t = 0; t < threads; ++t) {
            per_thread[t].reserve(per_t);
            pool.emplace_back([&, t]() {
                std::uint64_t acc = 0;
                for (std::size_t w = 0; w < warmup_per_t; ++w) {
                    acc ^= worker_fn(t, w, batch);
                }
                gate.arrive_and_wait();

                const auto ts0 = MonotonicClock::now().nanoseconds;
                std::uint64_t prev_min = wall_start.load(std::memory_order_relaxed);
                while (ts0 < prev_min &&
                       !wall_start.compare_exchange_weak(prev_min, ts0, std::memory_order_relaxed)) {}

                for (std::size_t s = 0; s < per_t; ++s) {
                    const auto t0 = MonotonicClock::now();
                    acc ^= worker_fn(t, warmup_per_t + s, batch);
                    const auto t1 = MonotonicClock::now();
                    per_thread[t].push_back(
                        static_cast<double>(elapsed_between(t0, t1).nanoseconds) / static_cast<double>(batch));
                }

                const auto ts1 = MonotonicClock::now().nanoseconds;
                std::uint64_t prev_max = wall_end.load(std::memory_order_relaxed);
                while (ts1 > prev_max &&
                       !wall_end.compare_exchange_weak(prev_max, ts1, std::memory_order_relaxed)) {}

                checksum.fetch_add(acc, std::memory_order_relaxed);
            });
        }
    }
    do_not_optimize(checksum.load(std::memory_order_relaxed));
    const auto c1 = cont_fn();

    std::vector<double> merged;
    merged.reserve(threads * per_t);
    for (const auto& v : per_thread) {
        merged.insert(merged.end(), v.begin(), v.end());
    }
    const std::uint64_t wall_ns =
        (wall_end.load() > wall_start.load()) ? (wall_end.load() - wall_start.load()) : 1ULL;
    return finalize_row(
        std::move(name), threads, std::move(merged), batch, wall_ns, diff_cont(c1, c0), std::move(notes));
}

[[nodiscard]] std::vector<std::byte> read_file_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        std::cerr << "Failed to open payload: " << path.string() << '\n';
        std::abort();
    }
    const auto sz = ifs.tellg();
    std::vector<std::byte> buf(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), sz)) {
        std::abort();
    }
    return buf;
}

// -----------------------------------------------------------------------------
// 1. Sharded Handle Table Scaling (1-32T) vs Native Win32 Handle Create/Close
// -----------------------------------------------------------------------------
void bench_handle_table() {
    print_header("1. Sharded GuestHandleTable (32 shards) vs Native Win32 (1-32T, >=10K samples)");
    const auto zero_cont = []() { return LockContentionSnapshot{}; };

    // 1A. Uniform insert + resolve + close (batch=16)
    {
        GuestHandleTable table(HandleTableConfig{65536, GuestHandleTable::kMaxGeneration40});
        for (std::size_t tc : kThreadCounts) {
            auto r = run_mt(
                "handle/insert_resolve_close (unif)",
                tc,
                kMinSamples,
                16,
                16,
                [&]() { return table.contention_stats(); },
                [&](std::size_t /*tid*/, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                    std::uint64_t acc = 0;
                    auto ev = KernelObjectRef<KernelEvent>::adopt(new KernelEvent(EventType::ManualReset, false));
                    for (std::size_t i = 0; i < b; ++i) {
                        auto h = table.insert(ev, kAccessAll);
                        if (!h) {
                            std::abort();
                        }
                        auto resolved = table.resolve_as<KernelEvent>(*h, KernelObjectType::Event, kAccessSynchronize);
                        if (!resolved) {
                            std::abort();
                        }
                        acc ^= (*resolved)->object_id();
                        if (!table.close(*h)) {
                            std::abort();
                        }
                    }
                    return acc;
                });
            print_row(r);
        }
    }

    // 1B. Hot-handle contended resolve (all threads resolve same GuestHandle, batch=32)
    {
        GuestHandleTable table(HandleTableConfig{65536, GuestHandleTable::kMaxGeneration40});
        auto hot_ev = KernelObjectRef<KernelEvent>::adopt(new KernelEvent(EventType::ManualReset, true));
        auto hot_h = table.insert(hot_ev, kAccessAll);
        if (!hot_h) {
            std::abort();
        }
        for (std::size_t tc : kThreadCounts) {
            auto r = run_mt(
                "handle/resolve_hot_single (cont)",
                tc,
                kMinSamples,
                32,
                16,
                [&]() { return table.contention_stats(); },
                [&](std::size_t /*tid*/, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                    std::uint64_t acc = 0;
                    for (std::size_t i = 0; i < b; ++i) {
                        auto resolved = table.resolve_as<KernelEvent>(*hot_h, KernelObjectType::Event, kAccessSynchronize);
                        if (!resolved) {
                            std::abort();
                        }
                        acc ^= (*resolved)->object_id();
                    }
                    return acc;
                });
            print_row(r);
        }
        (void)table.close(*hot_h);
    }

    // 1C. Native Win32 CreateEventW + CloseHandle baseline (1T & 16T, batch=4)
    for (std::size_t tc : {std::size_t{1}, std::size_t{16}}) {
        auto r = run_mt(
            "win32/CreateEventW+CloseHandle",
            tc,
            kMinSamples,
            4,
            8,
            zero_cont,
            [&](std::size_t /*tid*/, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < b; ++i) {
                    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    if (h == nullptr) {
                        std::abort();
                    }
                    acc ^= reinterpret_cast<std::uintptr_t>(h);
                    CloseHandle(h);
                }
                return acc;
            },
            "2 OS calls/op");
        print_row(r);
    }
}

// -----------------------------------------------------------------------------
// 2. Sync Primitives (Uncontended, Contended 2-32T, Ping-Pong Wakeup) vs Win32
// -----------------------------------------------------------------------------
void bench_sync_primitives() {
    print_header("2. Synchronization Primitives & Event Wakeup Latency vs Native Win32");
    const auto zero_cont = []() { return LockContentionSnapshot{}; };

    // 2A. Uncontended KernelMutex lock+unlock vs Win32 Mutex & CRITICAL_SECTION
    {
        auto mtx = KernelObjectRef<KernelMutex>::adopt(new KernelMutex(false, 0));
        auto r = run_mt(
            "sync/KernelMutex uncontended",
            1,
            kMinSamples,
            32,
            16,
            [&]() { return mtx->state_mutex().snapshot(); },
            [&](std::size_t /*tid*/, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < b; ++i) {
                    auto wr = WaitService::wait_single(*mtx, 1001ULL, Duration{0});
                    if (!wr) {
                        std::abort();
                    }
                    acc += static_cast<std::uint64_t>(wr->status);
                    if (!mtx->release_mutex(1001ULL)) {
                        std::abort();
                    }
                }
                return acc;
            });
        print_row(r);
    }

    {
        HANDLE hmtx = CreateMutexW(nullptr, FALSE, nullptr);
        auto close_m = make_scope_exit([hmtx]() noexcept { CloseHandle(hmtx); });
        auto r = run_mt(
            "win32/Mutex Wait+Release (1T)",
            1,
            kMinSamples,
            8,
            16,
            zero_cont,
            [&](std::size_t /*tid*/, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < b; ++i) {
                    if (WaitForSingleObject(hmtx, INFINITE) != WAIT_OBJECT_0) {
                        std::abort();
                    }
                    acc += i;
                    ReleaseMutex(hmtx);
                }
                return acc;
            },
            "2 OS calls/op");
        print_row(r);
    }

    {
        CRITICAL_SECTION cs{};
        InitializeCriticalSection(&cs);
        auto del_cs = make_scope_exit([&cs]() noexcept { DeleteCriticalSection(&cs); });
        auto r = run_mt(
            "win32/CRITICAL_SECTION (1T)",
            1,
            kMinSamples,
            64,
            16,
            zero_cont,
            [&](std::size_t /*tid*/, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < b; ++i) {
                    EnterCriticalSection(&cs);
                    acc += i;
                    LeaveCriticalSection(&cs);
                }
                return acc;
            },
            "0 OS calls/op");
        print_row(r);
    }

    // 2B. Contended KernelMutex across 2, 4, 8, 16, 32 threads
    for (std::size_t tc : {std::size_t{2}, std::size_t{4}, std::size_t{8}, std::size_t{16}, std::size_t{32}}) {
        auto mtx = KernelObjectRef<KernelMutex>::adopt(new KernelMutex(false, 0));
        auto r = run_mt(
            "sync/KernelMutex contended",
            tc,
            kMinSamples,
            1,
            8,
            [&]() { return mtx->state_mutex().snapshot(); },
            [&](std::size_t tid, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                const std::uint64_t key = 2000ULL + static_cast<std::uint64_t>(tid);
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < b; ++i) {
                    auto wr = WaitService::wait_single(*mtx, key, Duration{5'000'000'000ULL});
                    if (!wr) {
                        std::abort();
                    }
                    acc += i;
                    if (!mtx->release_mutex(key)) {
                        std::abort();
                    }
                }
                return acc;
            });
        print_row(r);
    }

    // 2C. Kernel service dispatch overhead (handle-resolved wait_handle vs direct object wait)
    {
        GuestHandleTable table(HandleTableConfig{1024, GuestHandleTable::kMaxGeneration40});
        auto ev = KernelObjectRef<KernelEvent>::adopt(new KernelEvent(EventType::ManualReset, true));
        auto h = table.insert(ev, kAccessAll);
        if (!h) {
            std::abort();
        }
        auto r_direct = run_mt(
            "dispatch/direct wait_single (ev)",
            1,
            kMinSamples,
            32,
            16,
            [&]() { return ev->state_mutex().snapshot(); },
            [&](std::size_t /*t*/, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < b; ++i) {
                    auto wr = WaitService::wait_single(*ev, 1ULL, Duration{0});
                    acc += static_cast<std::uint64_t>(wr->status);
                }
                return acc;
            });
        print_row(r_direct);

        auto r_handle = run_mt(
            "dispatch/handle wait_handle (ev)",
            1,
            kMinSamples,
            32,
            16,
            [&]() { return table.contention_stats(); },
            [&](std::size_t /*t*/, std::size_t /*s*/, std::size_t b) -> std::uint64_t {
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < b; ++i) {
                    auto wr = WaitService::wait_handle(table, *h, 1ULL, Duration{0});
                    acc += static_cast<std::uint64_t>(wr->status);
                }
                return acc;
            },
            "includes handle resolve+ref");
        print_row(r_handle);
        (void)table.close(*h);
    }

    // 2D. Cross-thread Event Wakeup Latency (ping-pong, 10,000 samples): KernelEvent vs Win32 Event
    {
        auto ping = KernelObjectRef<KernelEvent>::adopt(new KernelEvent(EventType::AutoReset, false));
        auto pong = KernelObjectRef<KernelEvent>::adopt(new KernelEvent(EventType::AutoReset, false));
        constexpr std::size_t kWarm = 100;
        constexpr std::size_t kRuns = kMinSamples;
        std::atomic<bool> stop{false};

        std::thread responder([&]() noexcept {
            for (std::size_t i = 0; i < kWarm + kRuns; ++i) {
                (void)WaitService::wait_single(*ping, 9001ULL, Duration{5'000'000'000ULL});
                pong->set();
            }
            stop.store(true, std::memory_order_release);
        });

        for (std::size_t w = 0; w < kWarm; ++w) {
            ping->set();
            (void)WaitService::wait_single(*pong, 9002ULL, Duration{5'000'000'000ULL});
        }
        std::vector<double> samples;
        samples.reserve(kRuns);
        const auto w0 = MonotonicClock::now();
        for (std::size_t s = 0; s < kRuns; ++s) {
            const auto t0 = MonotonicClock::now();
            ping->set();
            (void)WaitService::wait_single(*pong, 9002ULL, Duration{5'000'000'000ULL});
            const auto t1 = MonotonicClock::now();
            // Round-trip / 2 = one-way wakeup latency
            samples.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds) * 0.5);
        }
        const auto w1 = MonotonicClock::now();
        responder.join();
        print_row(finalize_row(
            "wakeup/KernelEvent 1-way (2T)",
            2,
            std::move(samples),
            2,
            elapsed_between(w0, w1).nanoseconds,
            ping->state_mutex().snapshot(),
            "half-RTT WaitOnAddress"));
    }

    {
        HANDLE ping = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE pong = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        auto cleanup = make_scope_exit([ping, pong]() noexcept {
            CloseHandle(ping);
            CloseHandle(pong);
        });
        constexpr std::size_t kWarm = 100;
        constexpr std::size_t kRuns = kMinSamples;

        std::thread responder([&]() noexcept {
            for (std::size_t i = 0; i < kWarm + kRuns; ++i) {
                (void)WaitForSingleObject(ping, 5000);
                SetEvent(pong);
            }
        });

        for (std::size_t w = 0; w < kWarm; ++w) {
            SetEvent(ping);
            (void)WaitForSingleObject(pong, 5000);
        }
        std::vector<double> samples;
        samples.reserve(kRuns);
        const auto w0 = MonotonicClock::now();
        for (std::size_t s = 0; s < kRuns; ++s) {
            const auto t0 = MonotonicClock::now();
            SetEvent(ping);
            (void)WaitForSingleObject(pong, 5000);
            const auto t1 = MonotonicClock::now();
            samples.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds) * 0.5);
        }
        const auto w1 = MonotonicClock::now();
        responder.join();
        print_row(finalize_row(
            "wakeup/Win32 Event 1-way (2T)",
            2,
            std::move(samples),
            2,
            elapsed_between(w0, w1).nanoseconds,
            LockContentionSnapshot{},
            "half-RTT kernel Event"));
    }
}

// -----------------------------------------------------------------------------
// 3. Guest Thread Create/Join vs Native std::thread & Timer Accuracy/Overshoot
// -----------------------------------------------------------------------------
void bench_threads_and_timers(
    const std::filesystem::path& payload_dir) {
    print_header("3. Guest Thread Create+Join vs std::thread & High-Res KernelTimer Accuracy");

    // 3A. Native std::thread create + join (500 samples)
    {
        constexpr std::size_t kSamples = 500;
        std::vector<double> samples;
        samples.reserve(kSamples);
        std::atomic<std::uint64_t> acc{0};
        for (std::size_t w = 0; w < 10; ++w) {
            std::thread th([&]() noexcept { acc.fetch_add(1, std::memory_order_relaxed); });
            th.join();
        }
        const auto w0 = MonotonicClock::now();
        for (std::size_t s = 0; s < kSamples; ++s) {
            const auto t0 = MonotonicClock::now();
            std::thread th([&, s]() noexcept { acc.fetch_add(s + 1, std::memory_order_relaxed); });
            th.join();
            const auto t1 = MonotonicClock::now();
            samples.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        }
        const auto w1 = MonotonicClock::now();
        do_not_optimize(acc.load(std::memory_order_relaxed));
        print_row(finalize_row(
            "thread/native std::thread join",
            1,
            std::move(samples),
            1,
            elapsed_between(w0, w1).nanoseconds,
            LockContentionSnapshot{},
            "OS thread create+join"));
    }

    // 3B. GuestThreadManager create + SEH guest execution + join (500 samples)
    {
        auto os_prov = std::make_shared<Win32OsMemoryProvider>();
        MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
        PhysicalMemoryManager phys(budget, os_prov);
        GuestVaConfig va_cfg{};
        va_cfg.aperture_size = binary_mib(64);
        va_cfg.mode = AddressingMode::DirectIdentity;
        va_cfg.partition_count = 16;
        auto va_res = GuestVaManager::create(va_cfg, budget, phys, os_prov);
        if (!va_res) {
            std::abort();
        }
        auto& va = **va_res;

        UnwindRegistry unwind_reg{};
        ModuleLoader loader(va, phys, unwind_reg);
        ExecutionEngine engine(loader, va);
        GuestHandleTable handles{};
        GuestThreadManager tm(loader, engine, handles);

        HostImportRegistry imports{};
        const auto bytes_a = read_file_bytes(payload_dir / "payload_a_minimal.dll");
        auto mod = loader.load_module(bytes_a, imports);
        if (!mod) {
            std::abort();
        }
        auto entry = loader.resolve_export(*mod, "pz_a_add_u64");
        if (!entry) {
            std::abort();
        }

        constexpr std::size_t kSamples = 500;
        std::vector<double> samples;
        samples.reserve(kSamples);

        for (std::size_t w = 0; w < 10; ++w) {
            GuestThreadDesc desc{*mod, *entry, w, 5ULL, "warm"};
            auto cr = tm.create_thread(desc);
            if (!cr || !tm.join_thread(cr->first) || !handles.close(cr->first)) {
                std::abort();
            }
        }
        const auto w0 = MonotonicClock::now();
        for (std::size_t s = 0; s < kSamples; ++s) {
            const auto t0 = MonotonicClock::now();
            GuestThreadDesc desc{*mod, *entry, s, 9ULL, "bench"};
            auto cr = tm.create_thread(desc);
            if (!cr) {
                std::abort();
            }
            auto jr = tm.join_thread(cr->first);
            if (!jr) {
                std::abort();
            }
            if (!handles.close(cr->first)) {
                std::abort();
            }
            const auto t1 = MonotonicClock::now();
            samples.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        }
        const auto w1 = MonotonicClock::now();
        (void)tm.shutdown_and_drain(Duration{5'000'000'000ULL});
        (void)loader.unload_module(*mod);

        print_row(finalize_row(
            "thread/GuestThread create+join",
            1,
            std::move(samples),
            1,
            elapsed_between(w0, w1).nanoseconds,
            handles.contention_stats(),
            "1:1 OS thread+lease+SEH"));
    }

    // 3C. High-resolution KernelTimer overshoot accuracy (target = 1.0 ms, 200 samples)
    {
        auto timer = KernelObjectRef<KernelTimer>::adopt(new KernelTimer(TimerMode::AutoReset));
        constexpr std::uint64_t kTargetNs = 1'000'000ULL;  // 1.0 ms
        constexpr std::size_t kSamples = 200;
        std::vector<double> overshoots;
        overshoots.reserve(kSamples);

        for (std::size_t w = 0; w < 5; ++w) {
            (void)timer->set_relative(Duration{kTargetNs});
            (void)WaitService::wait_single(*timer, 1ULL, Duration{500'000'000ULL});
        }

        const auto w0 = MonotonicClock::now();
        for (std::size_t s = 0; s < kSamples; ++s) {
            const auto t0 = MonotonicClock::now();
            if (!timer->set_relative(Duration{kTargetNs})) {
                std::abort();
            }
            auto wr = WaitService::wait_single(*timer, 1ULL, Duration{500'000'000ULL});
            const auto t1 = MonotonicClock::now();
            if (!wr || wr->status != pz::kernel::WaitStatus::Signaled) {
                std::abort();
            }
            const std::uint64_t actual_ns = elapsed_between(t0, t1).nanoseconds;
            const double overshoot_ns = (actual_ns >= kTargetNs)
                                            ? static_cast<double>(actual_ns - kTargetNs)
                                            : -static_cast<double>(kTargetNs - actual_ns);
            overshoots.push_back(overshoot_ns);
        }
        const auto w1 = MonotonicClock::now();
        print_row(finalize_row(
            "timer/1ms overshoot (ns)",
            1,
            std::move(overshoots),
            1,
            elapsed_between(w0, w1).nanoseconds,
            timer->state_mutex().snapshot(),
            std::string("high_res=") + (timer->using_high_resolution_timer() ? "yes" : "no")));
    }
}

// -----------------------------------------------------------------------------
// 4. IOCP Async I/O: OS-Cached vs FILE_FLAG_NO_BUFFERING Unbuffered Throughput
//    & Cancel/Drain Overhead
// -----------------------------------------------------------------------------
void bench_async_io(const std::filesystem::path& scratch_root) {
    std::error_code ec;
    std::filesystem::create_directories(scratch_root, ec);
    const auto bench_file = scratch_root / "io_bench_64mib.bin";
    constexpr std::uint64_t kFileSizeBytes = 64ULL * 1024ULL * 1024ULL;  // 64 MiB

    // Create deterministic 64 MiB test file
    {
        std::ofstream ofs(bench_file, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            std::cerr << "Failed to create benchmark file: " << bench_file.string() << '\n';
            std::abort();
        }
        std::vector<std::uint64_t> block(1024ULL * 1024ULL / sizeof(std::uint64_t));
        for (std::uint64_t m = 0; m < 64ULL; ++m) {
            for (std::size_t i = 0; i < block.size(); ++i) {
                block[i] = (m << 32u) ^ (static_cast<std::uint64_t>(i) * 0x9E3779B97F4A7C15ULL);
            }
            ofs.write(reinterpret_cast<const char*>(block.data()), static_cast<std::streamsize>(block.size() * 8));
        }
        ofs.flush();
    }
    auto cleanup_files = make_scope_exit([&]() noexcept {
        std::error_code rm_ec;
        std::filesystem::remove_all(scratch_root, rm_ec);
    });

    // Query volume info for benchmark metadata transparency
    std::wstring vol_root = bench_file.root_name().wstring() + L"\\";
    wchar_t fs_name[64]{};
    DWORD serial = 0;
    DWORD max_comp = 0;
    DWORD fs_flags = 0;
    (void)GetVolumeInformationW(vol_root.c_str(), nullptr, 0, &serial, &max_comp, &fs_flags, fs_name, 64);

    auto os_prov = std::make_shared<Win32OsMemoryProvider>();
    MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
    PhysicalMemoryManager phys(budget, os_prov);
    GuestVaConfig va_cfg{};
    va_cfg.aperture_size = binary_mib(128);
    va_cfg.mode = AddressingMode::DirectIdentity;
    va_cfg.partition_count = 16;
    auto va_res = GuestVaManager::create(va_cfg, budget, phys, os_prov);
    if (!va_res) {
        std::abort();
    }
    auto& va = **va_res;

    auto fs_res = SandboxedFileSystem::create(scratch_root);
    if (!fs_res) {
        std::abort();
    }
    auto& fs = **fs_res;

    std::string fs_narrow;
    for (wchar_t ch : std::wstring_view(fs_name)) {
        fs_narrow.push_back(static_cast<char>(ch & 0x7Fu));
    }
    std::cout << "\n=== 4. IOCP Async I/O: OS-Cached vs FILE_FLAG_NO_BUFFERING Storage Benchmarks ===\n";
    std::cout << "Storage Meta      : File=64 MiB, Volume=" << bench_file.root_name().string()
              << " (" << fs_narrow << "), SectorAlign=" << fs.volume_sector_alignment()
              << " B, Workers=4\n";
    std::cout
        << std::left << std::setw(38) << "Workload"
        << std::right << std::setw(5) << "QD"
        << std::setw(7) << "Smpl"
        << std::setw(10) << "P50(ns)"
        << std::setw(10) << "P95(ns)"
        << std::setw(10) << "P99(ns)"
        << std::setw(11) << "P99.9(ns)"
        << std::setw(11) << "Ops/sec"
        << std::setw(11) << "MiB/s"
        << std::setw(8) << "PeakQ"
        << std::setw(8) << "Cont%"
        << '\n';
    std::cout << std::string(129, '-') << '\n';

    // Allocate 32 MiB guest destination buffer (64 KiB aligned -> sector aligned!)
    PhysicalBackingDesc bdesc{};
    bdesc.size = binary_mib(32);
    bdesc.max_access = PageAccess::ReadWrite;
    bdesc.domain = BackingDomain::HostRamSection;
    auto backing = phys.allocate(bdesc);
    if (!backing) {
        std::abort();
    }
    auto va_h = va.reserve(VaReserveParams{binary_mib(32), GuestVirtAddr{0}, 65536});
    if (!va_h || !va.map_physical(*va_h, ByteSize{0}, binary_mib(32), *backing, ByteSize{0}, PageAccess::ReadWrite)) {
        std::abort();
    }
    auto alloc_info = va.query_allocation(*va_h);
    if (!alloc_info) {
        std::abort();
    }
    const GuestVirtAddr buf_base = alloc_info->guest_base;

    auto run_io_case = [&](std::string label, bool unbuffered, std::uint64_t req_bytes, std::uint32_t qd, std::size_t ops_count) {
        GuestHandleTable handles{};
        auto io_res = AsyncIoEngine::create(AsyncIoConfig{1024, 4}, handles, va, nullptr);
        if (!io_res) {
            std::abort();
        }
        auto& io = **io_res;

        auto f_res = fs.open_file_read_only("io_bench_64mib.bin", FileOpenOptions{unbuffered});
        if (!f_res) {
            std::cerr << "open_file_read_only failed for " << label << "\n";
            std::abort();
        }
        auto fh = handles.insert(*f_res, kAccessRead);
        if (!fh) {
            std::abort();
        }

        // Warmup 16 reads
        for (std::uint32_t w = 0; w < 16; ++w) {
            AsyncReadRequest req{};
            req.file_handle = *fh;
            req.dest_va_handle = *va_h;
            req.dest_guest_addr = GuestVirtAddr{buf_base.value() + static_cast<std::uint64_t>(w % 16) * req_bytes};
            req.byte_count = ByteSize{req_bytes};
            req.file_offset = (static_cast<std::uint64_t>(w) * req_bytes) % (kFileSizeBytes - req_bytes);
            req.auto_reclaim = true;
            if (!io.submit_read(std::move(req))) {
                std::abort();
            }
        }
        (void)io.drain_all(Duration{5'000'000'000ULL});

        const auto m0 = io.metrics();
        std::vector<double> lat_ns;
        lat_ns.reserve(ops_count);
        std::atomic<std::uint64_t> bytes_sum{0};

        const auto w0 = MonotonicClock::now();
        if (qd == 1) {
            auto ev = KernelObjectRef<KernelEvent>::adopt(new KernelEvent(EventType::AutoReset, false));
            auto eh = handles.insert(ev, kAccessAll);
            for (std::size_t i = 0; i < ops_count; ++i) {
                const auto t0 = MonotonicClock::now();
                AsyncReadRequest req{};
                req.file_handle = *fh;
                req.dest_va_handle = *va_h;
                req.dest_guest_addr = buf_base;
                req.byte_count = ByteSize{req_bytes};
                req.file_offset = (static_cast<std::uint64_t>(i) * req_bytes) % (kFileSizeBytes - req_bytes);
                req.completion_event = *eh;
                req.auto_reclaim = true;
                auto id = io.submit_read(std::move(req));
                if (!id) {
                    std::abort();
                }
                (void)WaitService::wait_single(*ev, 1ULL, Duration{5'000'000'000ULL});
                const auto t1 = MonotonicClock::now();
                lat_ns.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                bytes_sum.fetch_add(req_bytes, std::memory_order_relaxed);
            }
            (void)handles.close(*eh);
        } else {
            // Pipelined batches of size qd
            const std::size_t batches = (ops_count + qd - 1) / qd;
            std::vector<std::uint64_t> submit_ts(qd, 0);
            std::mutex lat_mtx;
            for (std::size_t b = 0; b < batches; ++b) {
                for (std::uint32_t slot = 0; slot < qd; ++slot) {
                    const std::size_t op_idx = b * qd + slot;
                    submit_ts[slot] = MonotonicClock::now().nanoseconds;
                    AsyncReadRequest req{};
                    req.file_handle = *fh;
                    req.dest_va_handle = *va_h;
                    req.dest_guest_addr = GuestVirtAddr{buf_base.value() + static_cast<std::uint64_t>(slot) * req_bytes};
                    req.byte_count = ByteSize{req_bytes};
                    req.file_offset = (static_cast<std::uint64_t>(op_idx) * req_bytes) % (kFileSizeBytes - req_bytes);
                    req.auto_reclaim = true;
                    req.completion_callback = [&, slot](const pz::kernel::IoCompletionResult& res) noexcept {
                        const auto done_ns = MonotonicClock::now().nanoseconds;
                        const double dt = static_cast<double>((done_ns > submit_ts[slot]) ? (done_ns - submit_ts[slot]) : 0ULL);
                        bytes_sum.fetch_add(res.bytes_transferred, std::memory_order_relaxed);
                        std::lock_guard lk(lat_mtx);
                        lat_ns.push_back(dt);
                    };
                    if (!io.submit_read(std::move(req))) {
                        std::abort();
                    }
                }
                if (!io.drain_all(Duration{10'000'000'000ULL})) {
                    std::abort();
                }
            }
        }
        const auto w1 = MonotonicClock::now();
        const auto m1 = io.metrics();

        do_not_optimize(bytes_sum.load(std::memory_order_relaxed));
        std::sort(lat_ns.begin(), lat_ns.end());
        const double wall_s = static_cast<double>((std::max<std::uint64_t>)(elapsed_between(w0, w1).nanoseconds, 1ULL)) / 1e9;
        const double ops_s = static_cast<double>(lat_ns.size()) / wall_s;
        const double mib_s = (static_cast<double>(bytes_sum.load()) / (1024.0 * 1024.0)) / wall_s;
        const auto cdelta = diff_cont(m1.contention, m0.contention);
        const double cont_pct = (cdelta.acquisitions > 0)
                                    ? (100.0 * static_cast<double>(cdelta.contentions) / static_cast<double>(cdelta.acquisitions))
                                    : 0.0;

        std::cout
            << std::left << std::setw(38) << label
            << std::right << std::setw(5) << qd
            << std::setw(7) << lat_ns.size()
            << std::fixed << std::setprecision(1)
            << std::setw(10) << percentile_sorted(lat_ns, 50.0)
            << std::setw(10) << percentile_sorted(lat_ns, 95.0)
            << std::setw(10) << percentile_sorted(lat_ns, 99.0)
            << std::setw(11) << percentile_sorted(lat_ns, 99.9)
            << std::setprecision(0)
            << std::setw(11) << ops_s
            << std::setprecision(1)
            << std::setw(11) << mib_s
            << std::setw(8) << m1.peak_in_flight
            << std::setprecision(2)
            << std::setw(7) << cont_pct << '%'
            << '\n';

        (void)io.shutdown(Duration{5'000'000'000ULL});
        (void)handles.close(*fh);
    };

    // OS-cached IOCP reads
    run_io_case("iocp/cached_read_4KiB", false, 4096ULL, 1, 10000);
    run_io_case("iocp/cached_read_64KiB", false, 65536ULL, 1, 10000);
    run_io_case("iocp/cached_read_64KiB", false, 65536ULL, 16, 10000);
    run_io_case("iocp/cached_read_64KiB", false, 65536ULL, 64, 10048);

    // FILE_FLAG_NO_BUFFERING unbuffered NVMe/storage reads
    run_io_case("iocp/unbuffered_read_64KiB", true, 65536ULL, 1, 2000);
    run_io_case("iocp/unbuffered_read_64KiB", true, 65536ULL, 16, 4096);
    run_io_case("iocp/unbuffered_read_256KiB", true, 262144ULL, 16, 2048);
    run_io_case("iocp/unbuffered_read_256KiB", true, 262144ULL, 64, 2048);

    // Cancel + drain overhead
    {
        GuestHandleTable handles{};
        auto io_res = AsyncIoEngine::create(AsyncIoConfig{1024, 2}, handles, va, nullptr);
        auto& io = **io_res;
        auto f_res = fs.open_file_read_only("io_bench_64mib.bin", FileOpenOptions{true});
        auto fh = handles.insert(*f_res, kAccessRead);
        constexpr std::size_t kCancelSamples = 500;
        std::vector<double> lat_ns;
        lat_ns.reserve(kCancelSamples);
        const auto w0 = MonotonicClock::now();
        for (std::size_t i = 0; i < kCancelSamples; ++i) {
            const auto t0 = MonotonicClock::now();
            AsyncReadRequest req{};
            req.file_handle = *fh;
            req.dest_va_handle = *va_h;
            req.dest_guest_addr = buf_base;
            req.byte_count = ByteSize{262144ULL};
            req.file_offset = (static_cast<std::uint64_t>(i) * 262144ULL) % (kFileSizeBytes - 262144ULL);
            req.auto_reclaim = false;
            auto id = io.submit_read(std::move(req));
            if (!id) {
                std::abort();
            }
            (void)io.cancel_request(*id);
            (void)io.drain_all(Duration{5'000'000'000ULL});
            (void)io.acknowledge_and_reclaim(*id);
            const auto t1 = MonotonicClock::now();
            lat_ns.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        }
        const auto w1 = MonotonicClock::now();
        const auto m = io.metrics();
        std::sort(lat_ns.begin(), lat_ns.end());
        const double wall_s = static_cast<double>((std::max<std::uint64_t>)(elapsed_between(w0, w1).nanoseconds, 1ULL)) / 1e9;
        std::cout
            << std::left << std::setw(38) << "iocp/submit+cancel+drain+reclaim"
            << std::right << std::setw(5) << 1
            << std::setw(7) << lat_ns.size()
            << std::fixed << std::setprecision(1)
            << std::setw(10) << percentile_sorted(lat_ns, 50.0)
            << std::setw(10) << percentile_sorted(lat_ns, 95.0)
            << std::setw(10) << percentile_sorted(lat_ns, 99.0)
            << std::setw(11) << percentile_sorted(lat_ns, 99.9)
            << std::setprecision(0)
            << std::setw(11) << (static_cast<double>(lat_ns.size()) / wall_s)
            << std::setw(11) << "-"
            << std::setw(8) << m.peak_in_flight
            << "  cancels=" << m.os_cancel_calls << '\n';
        (void)io.shutdown(Duration{5'000'000'000ULL});
        (void)handles.close(*fh);
    }

    (void)va.unmap_range(*va_h, ByteSize{0}, binary_mib(32));
    (void)va.release(*va_h);
    (void)phys.release(*backing);
}

}  // namespace

int main() {
    const auto& cpu = cpu_features();
    const auto& caps = platform_capabilities();
    const auto mem0 = query_proc_mem();

    std::cout << "=== Project Zero — Milestone 4 Kernel Compatibility & Async I/O Benchmarks ===\n";
    std::cout << "CPU               : " << cpu.vendor << " | " << cpu.brand << '\n';
    std::cout << "Topology          : " << caps.physical_core_count << " physical / "
              << caps.logical_processor_count << " logical\n";
    std::cout << "Windows           : " << caps.windows_major << '.' << caps.windows_minor
              << " (Build " << caps.windows_build << "), QPC=" << MonotonicClock::frequency_hz() << " Hz\n";
    std::cout << "High-Res Timer    : " << (high_resolution_waitable_timer_supported() ? "Supported" : "Unsupported") << '\n';
    std::cout << "Initial Proc Mem  : WorkingSet=" << mem0.ws_mib << " MiB, PrivateCommit=" << mem0.commit_mib << " MiB\n";

    const std::filesystem::path payload_dir{PZ_PAYLOAD_DIR};
    const std::filesystem::path scratch_io = payload_dir.parent_path() / "bench_io_sandbox";

    bench_handle_table();
    bench_sync_primitives();
    bench_threads_and_timers(payload_dir);
    bench_async_io(scratch_io);

    const auto mem1 = query_proc_mem();
    std::cout << "\nFinal Proc Mem    : WorkingSet=" << mem1.ws_mib << " MiB, PrivateCommit=" << mem1.commit_mib << " MiB\n";
    std::cout << "DCE Checksum      : 0x" << std::hex << g_dce_sink << std::dec << '\n';
    return 0;
}
