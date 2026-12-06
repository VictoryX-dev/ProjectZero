// SPDX-License-Identifier: GPL-3.0-or-later
// Production mode of pz_app_gate_runner: --play (run an application the user chose) and --inspect-json (describe a file
// without running anything), kept apart from the gate-testing workflow in the same executable.
//
// Header-only on purpose: the code belongs to no gate, it only maps what the one run path
// (run_application_gates with GuestGateRunOptions::pinned_sha256) and the shared file checks
// (AppCompatGate::evaluate_image_file / evaluate_g1_pinned) produce onto the documents of the two modes. Nothing here can
// start a guest: the only door is the execution permit inside run_application_gates.
//
// Error codes (a closed set, shared by both documents):
//   executable-unreadable, executable-too-large, executable-changed (sha256 differs from the expected one),
//   packaged-container, unsupported-executable, missing-functions, runtime-initialization-failed,
//   application-fault, threads-not-stopped, internal-error.
#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pz/app/app_compat_gate.hpp"
#include "pz/app/app_gate_guest_run.hpp"

namespace pz::app {

// ---- Shared: the file checks as problems with the closed error codes -----------------------------------------

struct PlayProblem {
    std::string code{};
    std::string message{};
};

inline constexpr std::size_t kPlayMaxDetails = 64;

// The G1-equivalent diagnostics of `g1` (evaluate_image_file or evaluate_g1_pinned) as problems, ordered: unreadable,
// too large, changed, packaged container, unsupported executable, anything else.
[[nodiscard]] inline std::vector<PlayProblem> validation_problems(const GateResult& g1) {
    struct Ranked {
        int rank;
        PlayProblem problem;
    };
    std::vector<Ranked> ranked;
    for (const GateDiagnostic& d : g1.diagnostics) {
        int rank = 5;
        std::string code = "internal-error";
        if (d.code == "G1_UNREADABLE") {
            rank = 0;
            code = "executable-unreadable";
        } else if (d.code == "G1_FILE_TOO_LARGE") {
            rank = 1;
            code = "executable-too-large";
        } else if (d.code == "G1_PINNED_DIGEST_MISMATCH") {
            rank = 2;
            code = "executable-changed";
        } else if (d.code == "G1_PACKAGED_CONTAINER") {
            rank = 3;
            code = "packaged-container";
        } else if (d.code == "G1_NOT_PE" || d.code == "G1_PE_PARSE" || d.code == "G1_CLR_IMAGE" ||
                   d.code == "G1_WX_SECTION" || d.code == "G1_NOT_EXECUTABLE") {
            rank = 4;
            code = "unsupported-executable";
        }
        ranked.push_back(Ranked{rank, PlayProblem{std::move(code), d.message}});
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) { return a.rank < b.rank; });
    std::vector<PlayProblem> out;
    out.reserve(ranked.size());
    for (Ranked& r : ranked) {
        out.push_back(std::move(r.problem));
    }
    return out;
}

[[nodiscard]] inline const std::string* play_evidence(const GateResult& g, std::string_view key) {
    for (const auto& kv : g.evidence) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

// ---- --inspect-json -------------------------------------------------------------------------------------------

// The document of --inspect-json: reads only the file, nothing is mapped, resolved or executed.
[[nodiscard]] inline std::string inspect_to_json(const std::filesystem::path& exe) {
    const G1Output checked = AppCompatGate::evaluate_image_file(exe);
    const std::vector<PlayProblem> problems = validation_problems(checked.result);
    std::uint64_t size = 0;
    if (const std::string* s = play_evidence(checked.result, "file.size_bytes")) {
        size = std::stoull(*s);  // the size of the bytes that were read (0: the file could not be read)
    }
    const std::string* digest = play_evidence(checked.result, "file.sha256");
    std::string o;
    o += "{\n  \"schema\": \"pz.inspect/1\",\n";
    o += "  \"path\": " + json::quote(path_to_utf8(exe)) + ",\n";
    o += std::format("  \"size_bytes\": {},\n", size);
    o += "  \"sha256\": " + (digest != nullptr ? json::quote(*digest) : std::string{"null"}) + ",\n";
    o += std::format("  \"runnable\": {},\n", problems.empty() ? "true" : "false");
    o += "  \"problems\": [";
    for (std::size_t i = 0; i < problems.size(); ++i) {
        o += std::format("{}\n    {{\"code\": {}, \"message\": {}}}", i == 0 ? "" : ",", json::quote(problems[i].code),
                         json::quote(problems[i].message));
    }
    o += problems.empty() ? "],\n" : "\n  ],\n";
    o += "  \"pe\": ";
    if (checked.image.has_value()) {
        const exec::ParsedPeImage& pe = checked.image->pe;
        o += std::format("{{\"subsystem\": {}, \"size_of_image\": {}, \"import_module_count\": {}}}", pe.subsystem,
                         pe.size_of_image, pe.imports.size());
    } else {
        o += "null";
    }
    o += "\n}\n";
    return o;
}

// ---- --play ---------------------------------------------------------------------------------------------------

struct PlayError {
    std::string code{};
    std::string message{};
    std::vector<std::string> details{};  // capped at kPlayMaxDetails
    std::uint64_t details_total{0};      // the true count
};

struct PlayResult {
    std::string runtime_baseline_commit{};
    std::string exe{};
    std::string sha256{};  // empty: the file could not be read
    bool started{false};   // guest code was executed
    std::string outcome{"not-started"};  // exited | not-started | faulted | stranded
    std::optional<PlayError> error{};
    std::optional<std::pair<std::string, std::uint32_t>> guest_exit{};  // reason, code
    std::optional<GuestFaultFacts> guest_fault{};
    bool diagnostic{false};
    std::uint64_t unsupported_total{0};
    std::vector<std::string> unsupported_listed{};
};

namespace play_detail {

[[nodiscard]] inline std::string module_symbol(const GateDiagnostic& d) {
    return d.module.empty() && d.symbol.empty() ? d.message : d.module + "!" + d.symbol;
}

inline void cap_details(PlayError& e, std::vector<std::string> all, std::uint64_t total) {
    e.details_total = (std::max)(total, static_cast<std::uint64_t>(all.size()));
    if (all.size() > kPlayMaxDetails) {
        all.resize(kPlayMaxDetails);
    }
    e.details = std::move(all);
}

}  // namespace play_detail

// Maps the outcome of a production run (run_application_gates with pinned_sha256) onto the play result. No gate verdict
// is carried over: only what happened (validation, imports, start, end).
[[nodiscard]] inline PlayResult make_play_result(const GuestGateRunOutcome& out) {
    const AppGateReport& report = out.report;
    PlayResult r{};
    r.runtime_baseline_commit = report.runtime_baseline_commit;
    r.exe = report.input_path;
    if (const std::string* d = play_evidence(report.gates[static_cast<std::size_t>(GateId::G1)], "file.sha256")) {
        r.sha256 = *d;
    }
    r.started = out.guest_executed;
    r.diagnostic = report.diagnostic_run();
    const GateResult& g1 = report.gates[static_cast<std::size_t>(GateId::G1)];
    const GateResult& g2 = report.gates[static_cast<std::size_t>(GateId::G2)];
    const GateResult& g3 = report.gates[static_cast<std::size_t>(GateId::G3)];

    if (out.guest_executed) {
        if (out.exit.has_value()) {
            r.guest_exit = std::make_pair(std::string{abi::to_string(out.exit->reason)}, out.exit->exit_code);
        }
        if (report.guest_fault.has_value()) {
            r.guest_fault = report.guest_fault;
        }
        const GateResult& g4 = report.gates[static_cast<std::size_t>(GateId::G4)];
        if (g4.state != GateState::NotReached) {
            for (const GateDiagnostic& d : g4.diagnostics) {
                if (d.code != "G4_SERVICE_REJECTED") {
                    continue;
                }
                r.unsupported_total += d.represents;
                if (r.unsupported_listed.size() < kPlayMaxDetails) {
                    r.unsupported_listed.push_back(d.module.empty() && d.symbol.empty()
                                                       ? d.message
                                                       : std::format("{}!{}: {}", d.module, d.symbol, d.message));
                }
            }
        }
    }

    PlayError e{};
    if (g1.state == GateState::Failed) {
        const std::vector<PlayProblem> problems = validation_problems(g1);
        e.code = problems.empty() ? "internal-error" : problems.front().code;
        e.message = problems.empty() ? g1.summary : problems.front().message;
        std::vector<std::string> rest;
        for (std::size_t i = 1; i < problems.size(); ++i) {
            rest.push_back(problems[i].message);
        }
        play_detail::cap_details(e, std::move(rest), problems.empty() ? 0u : problems.size() - 1u);
    } else if (g2.state == GateState::Failed) {
        e.code = "missing-functions";
        e.message = "the application needs functions this runtime does not provide";
        std::vector<std::string> all;
        for (const GateDiagnostic& d : g2.diagnostics) {
            all.push_back(play_detail::module_symbol(d));
        }
        play_detail::cap_details(e, std::move(all), g2.failed_checks());
    } else if (!out.guest_executed && !out.error.empty()) {
        e.code = "runtime-initialization-failed";
        e.message = out.error;
    } else if (!out.guest_executed && out.guest_loaded) {
        e.code = "runtime-initialization-failed";
        e.message = "the application could not be loaded";
        for (const GateDiagnostic& d : g3.diagnostics) {
            if (d.code == "G3_LOAD_FAILED") {
                e.message = d.message;
                if (!d.module.empty() || !d.symbol.empty()) {
                    e.details.push_back(play_detail::module_symbol(d));
                    e.details_total = 1;
                }
                break;
            }
        }
    } else if (!out.guest_executed) {
        e.code = "runtime-initialization-failed";
        e.message = "the application was not started";
    } else if (out.stranded_threads != 0u || report.stranded_threads != 0u) {
        r.outcome = "stranded";
        e.code = "threads-not-stopped";
        e.message = std::format("{} application thread(s) could not be stopped when the run ended",
                                (std::max)(out.stranded_threads, report.stranded_threads));
    } else if (report.guest_ended_by_fault) {
        r.outcome = "faulted";
        e.code = "application-fault";
        e.message = report.guest_fault.has_value()
                        ? std::format("the application ended by an unhandled fault 0x{:08X} at 0x{:016X}: {}",
                                      report.guest_fault->fault_code, report.guest_fault->address,
                                      report.guest_fault->description)
                        : "the application ended by an unhandled fault";
    } else if (!out.error.empty()) {
        r.outcome = "faulted";
        e.code = "internal-error";
        e.message = out.error;
    } else {
        r.outcome = "exited";
        return r;  // no error
    }
    r.error = std::move(e);
    return r;
}

// Process exit code of --play: 0 ran and ended without a runtime error, 3 internal error, 10 not started, 11 faulted,
// 12 stranded. (2, usage, is the argument parser's.)
[[nodiscard]] inline int play_exit_code(const PlayResult& r) noexcept {
    if (!r.error.has_value()) {
        return 0;
    }
    if (r.error->code == "internal-error") {
        return 3;
    }
    if (r.outcome == "stranded") {
        return 12;
    }
    if (r.outcome == "faulted") {
        return 11;
    }
    return 10;
}

[[nodiscard]] inline std::string play_result_to_json(const PlayResult& r) {
    std::string o;
    o += "{\n  \"schema\": \"pz.play_result/1\",\n";
    o += "  \"runtime_baseline_commit\": " + json::quote(r.runtime_baseline_commit) + ",\n";
    o += "  \"exe\": " + json::quote(r.exe) + ",\n";
    o += "  \"sha256\": " + (r.sha256.empty() ? std::string{"null"} : json::quote(r.sha256)) + ",\n";
    o += std::format("  \"started\": {},\n", r.started ? "true" : "false");
    o += "  \"outcome\": " + json::quote(r.outcome) + ",\n";
    o += "  \"error\": ";
    if (r.error.has_value()) {
        o += "{\"code\": " + json::quote(r.error->code) + ", \"message\": " + json::quote(r.error->message) +
             ", \"details\": [";
        for (std::size_t i = 0; i < r.error->details.size(); ++i) {
            o += (i == 0 ? "" : ", ") + json::quote(r.error->details[i]);
        }
        o += std::format("], \"details_total\": {}}}", r.error->details_total);
    } else {
        o += "null";
    }
    o += ",\n  \"guest_exit\": ";
    if (r.guest_exit.has_value()) {
        o += "{\"reason\": " + json::quote(r.guest_exit->first) + std::format(", \"code\": {}}}", r.guest_exit->second);
    } else {
        o += "null";
    }
    o += ",\n  \"guest_fault\": ";
    if (r.guest_fault.has_value()) {
        const GuestFaultFacts& f = *r.guest_fault;
        o += "{\"code\": " + json::quote(std::format("0x{:08X}", f.fault_code)) +
             ", \"address\": " + json::quote(std::format("0x{:016X}", f.address)) +
             ", \"description\": " + json::quote(f.description) + "}";
    } else {
        o += "null";
    }
    o += std::string{",\n  \"run_classification\": "} + (r.diagnostic ? "\"diagnostic\"" : "\"standard\"") + ",\n";
    o += std::format("  \"unsupported_operations\": {{\"total\": {}, \"listed\": [", r.unsupported_total);
    for (std::size_t i = 0; i < r.unsupported_listed.size(); ++i) {
        o += (i == 0 ? "" : ", ") + json::quote(r.unsupported_listed[i]);
    }
    o += "]}\n}\n";
    return o;
}

}  // namespace pz::app
