// SPDX-License-Identifier: GPL-3.0-or-later
// pz_m11_endurance: repeated guest process create / load / run / destroy cycles inside ONE host
// process, with host process state sampled after every teardown and pass criteria evaluated by the
// tool itself (see m11_endurance_core.hpp and the usage text).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "m11_endurance_core.hpp"
#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/abi/window_provider.hpp"
#include "pz/app/app_gate_guest_run.hpp"

#ifndef PZ_GATE_BASELINE_COMMIT
#define PZ_GATE_BASELINE_COMMIT "unknown"
#endif

namespace {

using namespace pz::m11e;

const std::string* find_evidence(const pz::app::GateResult& g, const std::string& key) {
    for (const auto& kv : g.evidence) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

std::string narrow(const std::wstring& w) {
    return wide_to_utf8(w).value_or(std::string("<invalid UTF-16>"));
}

void print_summary(const Config& c, const Analysis& a, std::size_t cycles_run) {
    std::printf("\npz_m11_endurance summary: kind=%s cycles=%zu/%u warmup=%u guest=%s\n", std::string(kind_name(c.kind)).c_str(),
                cycles_run, c.cycles, c.warmup, narrow(c.guest).c_str());
    for (const auto& k : a.criteria) {
        std::printf("  [%s] %-36s limit: %s\n         observed: %s\n", k.passed ? "PASS" : "FAIL", k.name.c_str(), k.limit.c_str(),
                    k.observed.c_str());
    }
    if (a.cycle_time_us.has_value()) {
        const auto& t = *a.cycle_time_us;
        std::printf("  cycle time over cycles %u..%u (us, nearest-rank, no limit): n=%zu min=%lld p50=%lld p95=%lld p99=%lld p99.9=%lld max=%lld\n",
                    c.warmup + 1u, c.cycles, t.count, static_cast<long long>(t.min), static_cast<long long>(t.p50),
                    static_cast<long long>(t.p95), static_cast<long long>(t.p99), static_cast<long long>(t.p999),
                    static_cast<long long>(t.max));
    }
    std::printf("RESULT: %s\n", a.passed ? "PASSED (all criteria)" : "FAILED (at least one criterion)");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    const auto parsed = parse_arguments(args);
    if (!parsed.has_value()) {
        std::fprintf(stderr, "pz_m11_endurance: %s\n%s", parsed.error().c_str(), std::string(usage_text()).c_str());
        return 2;
    }
    const Config& config = *parsed;

    LARGE_INTEGER freq{};
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) {
        std::fprintf(stderr, "pz_m11_endurance: QueryPerformanceFrequency failed\n");
        return 3;
    }

    // Classify default-thread-pool workers by measurement (never by module name or a fixed offset).
    if (!measure_pool_worker_start_address()) {
        std::fprintf(stderr, "pz_m11_endurance: pool_worker_classification: unavailable (every thread is judged as 'other')\n");
    }

    pz::app::GuestGateRunOptions run{};
    run.exe = std::filesystem::path(config.guest);
    if (config.manifest.has_value()) {
        run.manifest = std::filesystem::path(*config.manifest);
    }
    run.guest_arguments = config.guest_args;
    run.timeout = std::chrono::milliseconds{static_cast<long long>(config.timeout_ms)};
    run.allow_software_adapter = config.allow_software_adapter;
    run.frames_to_capture = effective_frames_to_capture(config);
    run.runtime_baseline_commit = PZ_GATE_BASELINE_COMMIT;

    ReportInput report{};
    report.git_commit = PZ_GATE_BASELINE_COMMIT;
    report.config = config;
    if (config.kind == Kind::Console) {
        report.adapter.klass = "not_applicable";
    }

    std::printf("pz_m11_endurance: %u cycles (warm-up %u), kind %s, guest %s\n", config.cycles, config.warmup,
                std::string(kind_name(config.kind)).c_str(), narrow(config.guest).c_str());
    std::fflush(stdout);

    std::optional<ProcessInventory> previous_inventory;
    if (config.inventory) {
        ProcessInventory inv = sample_inventory();
        std::printf("before cycle 1:\n%s", format_inventory(inv).c_str());
        previous_inventory = std::move(inv);
    }

    for (std::uint32_t cycle = 1; cycle <= config.cycles; ++cycle) {
        LARGE_INTEGER t0{};
        LARGE_INTEGER t1{};
        QueryPerformanceCounter(&t0);
        const pz::app::GuestGateRunOutcome out = pz::app::run_application_gates(run);
        QueryPerformanceCounter(&t1);

        CycleSample s{};
        s.cycle = cycle;
        const auto us = ticks_to_microseconds(t1.QuadPart - t0.QuadPart, freq.QuadPart);
        if (!us.has_value()) {
            std::fprintf(stderr, "pz_m11_endurance: cycle %u: wall time out of range\n", cycle);
            return 3;
        }
        s.wall_us = *us;
        if (const auto highest = out.report.highest_passed_gate()) {
            s.highest_gate = static_cast<int>(*highest) + 1;
        }
        for (std::size_t g = 0; g < pz::app::kGateCount; ++g) {
            if (out.report.gates[g].state == pz::app::GateState::Failed) {
                s.failed_gates.push_back(static_cast<int>(g) + 1);
            }
        }
        if (out.exit.has_value()) {
            s.has_exit = true;
            s.exit_reason = std::string(pz::abi::to_string(out.exit->reason));
            s.exit_code = out.exit->exit_code;
            s.stranded_threads = out.exit->stranded_threads;
            s.exit_normal = (out.exit->reason == pz::abi::GuestExitReason::ReturnedFromEntry ||
                             out.exit->reason == pz::abi::GuestExitReason::ExitRequested) &&
                            !out.exit->fault.has_value();
            const pz::abi::HostObjectRetention& kept = out.exit->unreleased_host_objects;
            s.unreleased_evaluated = kept.evaluated;
            s.unreleased_host_objects = kept.total;
            for (const auto& k : kept.by_kind) {
                s.unreleased_by_kind += (s.unreleased_by_kind.empty() ? "" : " ") + k.kind + "=" + std::to_string(k.count);
            }
        }
        s.run_error = out.error;
        for (const auto& f : out.frames) {
            s.frames.push_back(FrameSample{f.present_index, f.width, f.height, f.fnv1a64});
        }
        if (report.adapter.klass == "not_reported") {
            const auto& g5 = out.report.gates[static_cast<std::size_t>(pz::app::GateId::G5)];
            if (const std::string* d = find_evidence(g5, "adapter.description")) {
                report.adapter.description = *d;
                const std::string* k = find_evidence(g5, "adapter.class");
                report.adapter.klass = k != nullptr ? *k : "not_reported";
            }
            if (const std::string* e = find_evidence(g5, "graphics.debug_layer_enabled")) {
                report.debug_layer_evidence = *e;
            }
        }

        // Host state after the guest process was torn down (run_application_gates released everything).
        s.window_provider_live = pz::abi::WindowProvider::live_state_objects();
        s.dxgi_bridge_live = pz::abi::DxgiBridge::live_state_objects();
        const auto state = sample_process_state();
        if (!state.has_value()) {
            std::fprintf(stderr, "pz_m11_endurance: cycle %u: %s\n", cycle, state.error().c_str());
            return 3;
        }
        s.process = *state;

        std::printf("cycle %4u: %8.1f ms gate %-4s exit %s/%u stranded %llu | handles %u user %u gdi %u threads %u modules %u private %.1f MiB%s%s%s%s\n",
                    cycle, static_cast<double>(s.wall_us) / 1000.0, gate_name(s.highest_gate).c_str(), s.exit_reason.c_str(),
                    s.exit_code, static_cast<unsigned long long>(s.stranded_threads), s.process.handles, s.process.user_objects,
                    s.process.gdi_objects, s.process.threads, s.process.modules,
                    static_cast<double>(s.process.private_bytes) / (1024.0 * 1024.0),
                    s.unreleased_host_objects != 0u ? " | unreleased host objects: " : "", s.unreleased_by_kind.c_str(),
                    s.run_error.empty() ? "" : " ERROR: ", s.run_error.c_str());
        std::fflush(stdout);
        if (config.inventory) {
            // Diagnostic only, taken after the judged sample above so that it cannot perturb it.
            ProcessInventory inv = sample_inventory();
            if (!previous_inventory.has_value()) {
                std::printf("%s", format_inventory(inv).c_str());
            } else {
                std::printf("%s", format_inventory_delta(*previous_inventory, inv).c_str());
            }
            if (cycle == config.warmup || cycle % 100u == 0u || cycle == config.cycles) {
                std::printf("%s", format_inventory(inv).c_str());  // absolute values in bytes, for attribution
            }
            std::fflush(stdout);
            previous_inventory = std::move(inv);
        }
        report.samples.push_back(std::move(s));
    }

    report.analysis = analyze(config, report.samples);
    print_summary(config, report.analysis, report.samples.size());

    // Structured diagnostics for a failed thread / USER-object criterion. Observation only: the judged values and the
    // pass/fail decision above are final and are not touched by anything below.
    report.failure_diagnostics = build_failure_diagnostics(config, report.analysis, report.samples);
    if (report.failure_diagnostics.has_value()) {
        FailureDiagnostics& fd = *report.failure_diagnostics;
        Sleep(kSettleDelayMs);
        if (const auto settled = sample_process_state(); settled.has_value()) {
            fd.settled = *settled;
            fd.has_settled = true;
        }
        const std::string text = format_failure_diagnostics(fd);
        std::fprintf(stderr, "%s", text.c_str());
        std::fflush(stderr);
    }

    const int exit_code = report.analysis.passed ? 0 : 1;
    if (config.out.has_value()) {
        const auto json = render_json(report);
        if (!json.has_value()) {
            std::fprintf(stderr, "pz_m11_endurance: cannot render JSON: %s\n", json.error().c_str());
            return 3;
        }
        if (const auto w = write_file_atomic(*config.out, *json); !w.has_value()) {
            std::fprintf(stderr, "pz_m11_endurance: cannot write %s: %s\n", narrow(*config.out).c_str(), w.error().c_str());
            return 3;
        }
        std::printf("telemetry written: %s\n", narrow(*config.out).c_str());
    }
    std::fflush(stdout);
    return exit_code;
}
