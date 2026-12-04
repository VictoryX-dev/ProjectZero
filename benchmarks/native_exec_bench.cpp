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
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/exec/execution_context.hpp>
#include <pz/exec/execution_engine.hpp>
#include <pz/exec/host_imports.hpp>
#include <pz/exec/module_loader.hpp>
#include <pz/exec/pe_parser.hpp>
#include <pz/exec/security_policy.hpp>
#include <pz/exec/unwind_registry.hpp>
#include <pz/exec/win64_abi.hpp>
#include <pz/memory/guest_va_manager.hpp>
#include <pz/memory/memory_budget.hpp>
#include <pz/memory/memory_units.hpp>
#include <pz/memory/os_memory_interface.hpp>
#include <pz/memory/physical_memory.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
std::uint64_t pz_ref_a_add_u64(std::uint64_t a, std::uint64_t b);
}

namespace {

using pz::core::ByteSize;
using pz::core::CapabilityState;
using pz::core::GuestVirtAddr;
using pz::core::MonotonicClock;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::platform_capabilities;
using pz::exec::ExecutionEngine;
using pz::exec::HostImportRegistry;
using pz::exec::ModuleHandle;
using pz::exec::ModuleLoadOptions;
using pz::exec::ModuleLoader;
using pz::exec::ScopedExecutionFrame;
using pz::exec::UnwindRegistry;
using pz::exec::parse_pe_image;
using pz::exec::query_process_mitigations;
using pz::memory::AddressingMode;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalMemoryManager;
using pz::memory::Win32OsMemoryProvider;
using pz::memory::binary_mib;

volatile std::uint64_t g_dce_sink = 0;

inline void do_not_optimize(std::uint64_t v) noexcept {
#if defined(__clang__)
    asm volatile("" : : "r,m"(v) : "memory");
#else
    g_dce_sink = g_dce_sink ^ v;
#endif
}

[[nodiscard]] const char* cap_str(CapabilityState s) noexcept {
    switch (s) {
        case CapabilityState::Disabled: return "Disabled";
        case CapabilityState::Enabled: return "Enabled";
        case CapabilityState::Unknown: return "Unknown";
    }
    return "Unknown";
}

[[nodiscard]] std::vector<std::byte> read_file_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        std::cerr << "Failed to open payload: " << path.string() << '\n';
        std::abort();
    }
    const auto sz = ifs.tellg();
    if (sz <= 0) {
        std::cerr << "Empty payload: " << path.string() << '\n';
        std::abort();
    }
    std::vector<std::byte> buf(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), sz)) {
        std::cerr << "Failed to read payload: " << path.string() << '\n';
        std::abort();
    }
    return buf;
}

struct BenchRow {
    std::string name;
    std::size_t samples{0};
    std::size_t batch{1};
    double mean_ns{0.0};
    double p50_ns{0.0};
    double p95_ns{0.0};
    double p99_ns{0.0};
    double p999_ns{0.0};
    double ops_per_sec{0.0};
    double os_calls_per_op{0.0};
    double extra_metric{0.0};
    std::string extra_unit{};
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

template <typename Fn>
[[nodiscard]] BenchRow measure_samples(
    std::string name,
    std::size_t warmup_samples,
    std::size_t timed_samples,
    std::size_t batch_size,
    Win32OsMemoryProvider* os_prov,
    Fn&& fn) {
    std::uint64_t acc = 0;
    for (std::size_t w = 0; w < warmup_samples; ++w) {
        acc ^= fn(w, batch_size);
    }
    if (os_prov != nullptr) {
        os_prov->reset_call_counts();
    }

    std::vector<double> samples;
    samples.reserve(timed_samples);
    const auto wall_t0 = MonotonicClock::now();
    for (std::size_t s = 0; s < timed_samples; ++s) {
        const auto t0 = MonotonicClock::now();
        acc ^= fn(warmup_samples + s, batch_size);
        const auto t1 = MonotonicClock::now();
        const auto ns = static_cast<double>(elapsed_between(t0, t1).nanoseconds);
        samples.push_back(ns / static_cast<double>(batch_size));
    }
    const auto wall_t1 = MonotonicClock::now();
    do_not_optimize(acc);

    const std::uint64_t os_calls = (os_prov != nullptr) ? os_prov->call_counts().total() : 0ULL;
    const std::uint64_t total_ops = static_cast<std::uint64_t>(timed_samples) * static_cast<std::uint64_t>(batch_size);
    const double wall_sec = static_cast<double>(std::max<std::uint64_t>(elapsed_between(wall_t0, wall_t1).nanoseconds, 1ULL)) / 1e9;

    BenchRow r{};
    r.name = std::move(name);
    r.samples = timed_samples;
    r.batch = batch_size;
    r.mean_ns = std::accumulate(samples.begin(), samples.end(), 0.0) / static_cast<double>(samples.size());
    std::sort(samples.begin(), samples.end());
    r.p50_ns = percentile_sorted(samples, 50.0);
    r.p95_ns = percentile_sorted(samples, 95.0);
    r.p99_ns = percentile_sorted(samples, 99.0);
    r.p999_ns = percentile_sorted(samples, 99.9);
    r.ops_per_sec = static_cast<double>(total_ops) / wall_sec;
    r.os_calls_per_op = (total_ops > 0) ? (static_cast<double>(os_calls) / static_cast<double>(total_ops)) : 0.0;
    return r;
}

void print_table_header(std::string_view title) {
    std::cout << "\n=== " << title << " ===\n";
    std::cout
        << std::left << std::setw(40) << "Benchmark"
        << std::right << std::setw(7) << "Smpl"
        << std::setw(6) << "Batch"
        << std::setw(10) << "Mean(ns)"
        << std::setw(10) << "P50(ns)"
        << std::setw(10) << "P95(ns)"
        << std::setw(10) << "P99(ns)"
        << std::setw(11) << "P99.9(ns)"
        << std::setw(13) << "Ops/sec"
        << std::setw(8) << "OS/op"
        << '\n';
    std::cout << std::string(125, '-') << '\n';
}

void print_row(const BenchRow& r) {
    std::cout
        << std::left << std::setw(40) << r.name
        << std::right
        << std::setw(7) << r.samples
        << std::setw(6) << r.batch
        << std::fixed << std::setprecision(1)
        << std::setw(10) << r.mean_ns
        << std::setw(10) << r.p50_ns
        << std::setw(10) << r.p95_ns
        << std::setw(10) << r.p99_ns
        << std::setw(11) << r.p999_ns
        << std::setprecision(0)
        << std::setw(13) << r.ops_per_sec
        << std::setprecision(3)
        << std::setw(8) << r.os_calls_per_op;
    if (!r.extra_unit.empty()) {
        std::cout << "  (" << std::fixed << std::setprecision(1) << r.extra_metric << ' ' << r.extra_unit << ')';
    }
    std::cout << '\n';
}

// Synthetic host callback implementations for payload_f_imports.dll
struct ReentryBenchState {
    ExecutionEngine* engine{nullptr};
    ModuleHandle module{};
    GuestVirtAddr reentrant_fn{0};
    std::uint64_t step_sum{0};
};

ReentryBenchState g_reentry{};

std::int64_t bench_host_add_i64(std::int64_t a, std::int64_t b) noexcept {
    return a + b;
}

double bench_host_mix_f64(double a, double b) noexcept {
    return a * 1.5 + b * 0.5;
}

void bench_host_record_step(std::uint32_t step) noexcept {
    g_reentry.step_sum += step;
}

std::uint64_t bench_host_reenter_guest(std::uint64_t depth, std::uint64_t val) noexcept {
    auto res = g_reentry.engine->invoke<std::uint64_t, std::uint64_t, std::uint64_t>(
        g_reentry.module, g_reentry.reentrant_fn, depth, val);
    if (!res) {
        std::abort();
    }
    return *res;
}

void print_host_header() {
    const auto& cpu = cpu_features();
    const auto& caps = platform_capabilities();
    const auto mit = query_process_mitigations();

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    (void)K32GetProcessMemoryInfo(
        GetCurrentProcess(),
        reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
        sizeof(pmc));

    std::cout << "=== Project Zero — Milestone 3 Native Execution & ABI Benchmarks ===\n";
    std::cout << "CPU             : " << cpu.vendor << " | " << cpu.brand << '\n';
    std::cout << "Topology        : " << caps.physical_core_count << " physical / "
              << caps.logical_processor_count << " logical\n";
    std::cout << "Windows         : " << caps.windows_major << '.' << caps.windows_minor
              << " (Build " << caps.windows_build << "), QPC=" << MonotonicClock::frequency_hz() << " Hz (100 ns tick)\n";
    std::cout << "Mitigations     : ACG=" << cap_str(mit.dynamic_code_prohibited)
              << " CFG=" << cap_str(mit.cfg_enabled)
              << " CET=" << cap_str(mit.cet_user_shadow_stack)
              << " MSOnly=" << cap_str(mit.microsoft_signed_only)
              << " VBS=" << cap_str(mit.vbs_state) << '\n';
    std::cout << "Proc Memory     : WorkingSet=" << (pmc.WorkingSetSize / (1024ULL * 1024ULL))
              << " MiB, PrivateCommit=" << (pmc.PrivateUsage / (1024ULL * 1024ULL)) << " MiB\n";
}

}  // namespace

int main() {
    print_host_header();

    const std::filesystem::path payload_dir{PZ_PAYLOAD_DIR};
    const auto bytes_a = read_file_bytes(payload_dir / "payload_a_minimal.dll");
    const auto bytes_f = read_file_bytes(payload_dir / "payload_f_imports.dll");

    auto os_prov = std::make_shared<Win32OsMemoryProvider>();
    MemoryBudgetTracker budget(MemoryBudgetConfig::series_x_configurable());
    PhysicalMemoryManager phys(budget, os_prov);

    GuestVaConfig va_cfg{};
    va_cfg.aperture_size = binary_mib(128);
    va_cfg.mode = AddressingMode::DirectIdentity;
    va_cfg.partition_count = 16;

    auto va_res = GuestVaManager::create(va_cfg, budget, phys, os_prov);
    if (!va_res) {
        std::cerr << "GuestVaManager::create(DirectIdentity) failed\n";
        std::abort();
    }
    auto& va = **va_res;

    UnwindRegistry unwind_reg{};
    ModuleLoader loader(va, phys, unwind_reg);
    ExecutionEngine engine(loader, va);

    HostImportRegistry imports{};
    if (!imports.register_typed("pz_guest_imports.dll", "pz_host_add_i64", &bench_host_add_i64) ||
        !imports.register_typed("pz_guest_imports.dll", "pz_host_mix_f64", &bench_host_mix_f64) ||
        !imports.register_typed("pz_guest_imports.dll", "pz_host_record_step", &bench_host_record_step) ||
        !imports.register_typed("pz_guest_imports.dll", "pz_host_reenter_guest", &bench_host_reenter_guest)) {
        std::cerr << "Failed to register synthetic host imports\n";
        std::abort();
    }

    // -------------------------------------------------------------------------
    // Section 1: PE Parsing & Module Lifecycle (batch=1, OS calls tracked)
    // -------------------------------------------------------------------------
    print_table_header("1. PE Parsing & Module Lifecycle (OS calls tracked, batch=1)");

    {
        auto r_parse_a = measure_samples(
            "pe/parse_pe_image (payload_a)",
            100,
            10000,
            1,
            os_prov.get(),
            [&](std::size_t /*s*/, std::size_t /*b*/) -> std::uint64_t {
                auto p = parse_pe_image(bytes_a);
                if (!p) {
                    std::abort();
                }
                return p->sections.size() + p->exports.size();
            });
        r_parse_a.extra_metric = (r_parse_a.ops_per_sec * static_cast<double>(bytes_a.size())) / (1024.0 * 1024.0);
        r_parse_a.extra_unit = "MiB/s";
        print_row(r_parse_a);

        auto r_parse_f = measure_samples(
            "pe/parse_pe_image (payload_f)",
            100,
            10000,
            1,
            os_prov.get(),
            [&](std::size_t /*s*/, std::size_t /*b*/) -> std::uint64_t {
                auto p = parse_pe_image(bytes_f);
                if (!p) {
                    std::abort();
                }
                return p->imports.size() + p->exports.size();
            });
        r_parse_f.extra_metric = (r_parse_f.ops_per_sec * static_cast<double>(bytes_f.size())) / (1024.0 * 1024.0);
        r_parse_f.extra_unit = "MiB/s";
        print_row(r_parse_f);
    }

    // Load / Unload / Repeated Load->Exec->Unload (2,000 samples each)
    {
        constexpr std::size_t kLifecycleSamples = 2000;
        std::vector<double> load_ns;
        std::vector<double> unload_ns;
        std::vector<double> cycle_ns;
        load_ns.reserve(kLifecycleSamples);
        unload_ns.reserve(kLifecycleSamples);
        cycle_ns.reserve(kLifecycleSamples);

        // Warmup
        for (std::size_t w = 0; w < 20; ++w) {
            auto m = loader.load_module(bytes_a, imports);
            if (!m) {
                std::abort();
            }
            auto exp = loader.resolve_export(*m, "pz_a_add_u64");
            if (!exp) {
                std::abort();
            }
            auto r = engine.invoke<std::uint64_t, std::uint64_t, std::uint64_t>(*m, *exp, w, 7ULL);
            if (!r || !loader.unload_module(*m)) {
                std::abort();
            }
        }

        std::uint64_t os_load_total = 0;
        std::uint64_t os_unload_total = 0;
        std::uint64_t acc = 0;
        const auto wall_t0 = MonotonicClock::now();

        for (std::size_t s = 0; s < kLifecycleSamples; ++s) {
            os_prov->reset_call_counts();
            const auto t0 = MonotonicClock::now();
            auto m = loader.load_module(bytes_a, imports);
            const auto t1 = MonotonicClock::now();
            os_load_total += os_prov->call_counts().total();
            if (!m) {
                std::abort();
            }

            auto exp = loader.resolve_export(*m, "pz_a_add_u64");
            if (!exp) {
                std::abort();
            }
            auto r = engine.invoke<std::uint64_t, std::uint64_t, std::uint64_t>(*m, *exp, s, 11ULL);
            if (!r) {
                std::abort();
            }
            acc += *r;

            os_prov->reset_call_counts();
            const auto t2 = MonotonicClock::now();
            auto ust = loader.unload_module(*m);
            const auto t3 = MonotonicClock::now();
            os_unload_total += os_prov->call_counts().total();
            if (!ust) {
                std::abort();
            }

            load_ns.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            unload_ns.push_back(static_cast<double>(elapsed_between(t2, t3).nanoseconds));
            cycle_ns.push_back(static_cast<double>(elapsed_between(t0, t3).nanoseconds));
        }

        const auto wall_t1 = MonotonicClock::now();
        do_not_optimize(acc);

        auto build_row = [&](std::string name, std::vector<double>& v, std::uint64_t os_calls, double wall_s) {
            BenchRow row{};
            row.name = std::move(name);
            row.samples = v.size();
            row.batch = 1;
            row.mean_ns = std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
            std::sort(v.begin(), v.end());
            row.p50_ns = percentile_sorted(v, 50.0);
            row.p95_ns = percentile_sorted(v, 95.0);
            row.p99_ns = percentile_sorted(v, 99.0);
            row.p999_ns = percentile_sorted(v, 99.9);
            row.ops_per_sec = (wall_s > 0.0) ? (static_cast<double>(v.size()) / wall_s) : (1e9 / row.mean_ns);
            row.os_calls_per_op = static_cast<double>(os_calls) / static_cast<double>(v.size());
            return row;
        };

        const double total_wall_s = static_cast<double>(elapsed_between(wall_t0, wall_t1).nanoseconds) / 1e9;
        print_row(build_row("loader/load_module (payload_a)", load_ns, os_load_total, 0.0));
        print_row(build_row("loader/unload_module (payload_a)", unload_ns, os_unload_total, 0.0));
        print_row(build_row("loader/load_exec_unload cycle", cycle_ns, os_load_total + os_unload_total, total_wall_s));
    }

    // Load persistent modules A and F for call / callback / ABI benchmarks
    auto mod_a = loader.load_module(bytes_a, imports);
    auto mod_f = loader.load_module(bytes_f, imports);
    if (!mod_a || !mod_f) {
        std::abort();
    }
    auto fn_a_add = loader.resolve_export(*mod_a, "pz_a_add_u64");
    auto fn_f_imp = loader.resolve_export(*mod_f, "pz_f_call_imports");
    auto fn_f_reent = loader.resolve_export(*mod_f, "pz_f_reentrant");
    if (!fn_a_add || !fn_f_imp || !fn_f_reent) {
        std::abort();
    }

    g_reentry.engine = &engine;
    g_reentry.module = *mod_f;
    g_reentry.reentrant_fn = *fn_f_reent;

    using HostAddFn = std::uint64_t (*)(std::uint64_t, std::uint64_t);
    volatile HostAddFn direct_host_fn = &pz_ref_a_add_u64;

    // -------------------------------------------------------------------------
    // Section 2: Individual Invocation Latency (batch=1, 10,000 samples)
    //            NOTE: Quantized to 100 ns QPC tick resolution for sub-100ns ops.
    // -------------------------------------------------------------------------
    print_table_header("2. Individual Invocation Latency (batch=1, 10,000 samples; 100 ns QPC tick)");

    print_row(measure_samples(
        "call_1x/direct_host_c_fn",
        200,
        10000,
        1,
        os_prov.get(),
        [&](std::size_t s, std::size_t /*b*/) -> std::uint64_t {
            HostAddFn f = direct_host_fn;
            return f(static_cast<std::uint64_t>(s), 42ULL);
        }));

    print_row(measure_samples(
        "call_1x/ExecutionEngine::invoke",
        200,
        10000,
        1,
        os_prov.get(),
        [&](std::size_t s, std::size_t /*b*/) -> std::uint64_t {
            auto r = engine.invoke<std::uint64_t, std::uint64_t, std::uint64_t>(
                *mod_a, *fn_a_add, static_cast<std::uint64_t>(s), 42ULL);
            if (!r) {
                std::abort();
            }
            return *r;
        }));

    print_row(measure_samples(
        "call_1x/invoke_abi_verified (ml64)",
        200,
        10000,
        1,
        os_prov.get(),
        [&](std::size_t s, std::size_t /*b*/) -> std::uint64_t {
            const std::uint64_t args[2] = {static_cast<std::uint64_t>(s), 42ULL};
            auto r = engine.invoke_abi_verified(*mod_a, *fn_a_add, args);
            if (!r || !r->is_clean()) {
                std::abort();
            }
            return r->rax;
        }));

    print_row(measure_samples(
        "call_1x/guest_to_host_callbacks (3x)",
        200,
        10000,
        1,
        os_prov.get(),
        [&](std::size_t s, std::size_t /*b*/) -> std::uint64_t {
            auto r = engine.invoke<std::int64_t, std::int64_t, std::int64_t>(
                *mod_f, *fn_f_imp, static_cast<std::int64_t>(s), 19LL);
            if (!r) {
                std::abort();
            }
            return static_cast<std::uint64_t>(*r);
        }));

    print_row(measure_samples(
        "call_1x/reentrant H->G->H->G (d=1)",
        200,
        10000,
        1,
        os_prov.get(),
        [&](std::size_t s, std::size_t /*b*/) -> std::uint64_t {
            auto r = engine.invoke<std::uint64_t, std::uint64_t, std::uint64_t>(
                *mod_f, *fn_f_reent, 1ULL, static_cast<std::uint64_t>(s));
            if (!r) {
                std::abort();
            }
            return *r;
        }));

    // -------------------------------------------------------------------------
    // Section 3: Batched Amortized Throughput (batch=128, 10,000 samples -> sub-ns resolution)
    // -------------------------------------------------------------------------
    print_table_header("3. Batched Amortized Throughput & Sub-100ns Latency (batch=128, 10,000 samples)");

    print_row(measure_samples(
        "batch/direct_host_c_fn",
        50,
        10000,
        128,
        os_prov.get(),
        [&](std::size_t s, std::size_t b) -> std::uint64_t {
            std::uint64_t acc = 0;
            HostAddFn f = direct_host_fn;
            for (std::size_t i = 0; i < b; ++i) {
                acc += f(static_cast<std::uint64_t>(s + i), 42ULL);
            }
            return acc;
        }));

    print_row(measure_samples(
        "batch/ExecutionEngine::invoke",
        50,
        10000,
        128,
        os_prov.get(),
        [&](std::size_t s, std::size_t b) -> std::uint64_t {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < b; ++i) {
                auto r = engine.invoke<std::uint64_t, std::uint64_t, std::uint64_t>(
                    *mod_a, *fn_a_add, static_cast<std::uint64_t>(s + i), 42ULL);
                if (!r) {
                    std::abort();
                }
                acc += *r;
            }
            return acc;
        }));

    print_row(measure_samples(
        "batch/invoke_abi_verified (ml64)",
        50,
        10000,
        128,
        os_prov.get(),
        [&](std::size_t s, std::size_t b) -> std::uint64_t {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < b; ++i) {
                const std::uint64_t args[2] = {static_cast<std::uint64_t>(s + i), 42ULL};
                auto r = engine.invoke_abi_verified(*mod_a, *fn_a_add, args);
                if (!r || !r->is_clean()) {
                    std::abort();
                }
                acc += r->rax;
            }
            return acc;
        }));

    print_row(measure_samples(
        "batch/guest_to_host_callbacks (3x)",
        50,
        10000,
        128,
        os_prov.get(),
        [&](std::size_t s, std::size_t b) -> std::uint64_t {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < b; ++i) {
                auto r = engine.invoke<std::int64_t, std::int64_t, std::int64_t>(
                    *mod_f, *fn_f_imp, static_cast<std::int64_t>(s + i), 19LL);
                if (!r) {
                    std::abort();
                }
                acc += static_cast<std::uint64_t>(*r);
            }
            return acc;
        }));

    print_row(measure_samples(
        "batch/reentrant H->G->H->G (d=1)",
        50,
        10000,
        64,
        os_prov.get(),
        [&](std::size_t s, std::size_t b) -> std::uint64_t {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < b; ++i) {
                auto r = engine.invoke<std::uint64_t, std::uint64_t, std::uint64_t>(
                    *mod_f, *fn_f_reent, 1ULL, static_cast<std::uint64_t>(s + i));
                if (!r) {
                    std::abort();
                }
                acc += *r;
            }
            return acc;
        }));

    print_row(measure_samples(
        "batch/HostImportRegistry::resolve",
        50,
        10000,
        128,
        os_prov.get(),
        [&](std::size_t /*s*/, std::size_t b) -> std::uint64_t {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < b; ++i) {
                auto r = imports.resolve("pz_guest_imports.dll", "pz_host_add_i64");
                if (!r) {
                    std::abort();
                }
                acc ^= r->value();
            }
            return acc;
        }));

    print_row(measure_samples(
        "batch/ScopedExecutionFrame push+pop",
        50,
        10000,
        128,
        os_prov.get(),
        [&](std::size_t /*s*/, std::size_t b) -> std::uint64_t {
            std::uint64_t acc = 0;
            for (std::size_t i = 0; i < b; ++i) {
                ScopedExecutionFrame f{*mod_a, *fn_a_add};
                acc += f.depth();
            }
            return acc;
        }));

    (void)loader.unload_module(*mod_f);
    (void)loader.unload_module(*mod_a);

    const auto snap = budget.snapshot();
    std::cout << "\nPost-Run Budget : va_reserved=" << snap.guest_va_reserved_bytes
              << " B, phys_committed=" << snap.committed_physical_backing_bytes
              << " B, active_backings=" << phys.active_backing_count()
              << ", active_unwind_tables=" << unwind_reg.active_table_count() << '\n';
    std::cout << "DCE Checksum    : 0x" << std::hex << (g_dce_sink ^ g_reentry.step_sum) << std::dec << '\n';
    return 0;
}
