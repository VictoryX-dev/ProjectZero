// SPDX-License-Identifier: GPL-3.0-or-later
// pz_app_gate_runner: measures how far an unmodified Windows x86-64 executable gets through the
// Milestone 11-A application gates.
//
//   G1  authorized executable validation (image + authorization manifest digest)
//   G2  import resolution from the real GuestProcess import ledger (nothing mapped or executed)
//       (also evaluated when G1 failed although the image parsed, so one run reports every failure; the guest
//       of an image whose G1 failed is never executed)
//   G3..G7  facts observed while the guest runs through GuestProcess + WindowProvider + DxgiBridge
//           with the D3D12 debug layer on. The guest is executed only if G1 and G2 passed.
//
//   pz_app_gate_runner --exe <path> [--manifest <path>] [--report <out.json>] [--audit-only]
//                      [--require-gate <G1..G10>] [--allow-software-adapter] [--timeout-ms <N>]
//                      [--frames-to-capture <i,j,...>] [--config <effective-config.json>]
//                      [--window] [--data-dir <directory>] [-- <guest arguments...>]
//
// --config: the effective configuration document the launcher writes for a run
// (schemas/pz-config.schema.json). Settings this runtime applies are taken from it; an option given
// on the command line wins over the document. A setting in the document that this runtime does not
// apply is named on stderr and has no effect. A document that cannot be read is a usage error.
//
// Separate from the gate workflow below (everything without --play / --inspect-json), and independent of it:
//
//   pz_app_gate_runner --inspect-json --exe <path>
//       Reads only the file; prints one JSON document (schema pz.inspect/1: path, size, sha256, runnable, problems, pe)
//       on stdout. Exit 0 whenever the document was printed, 2 usage error, 3 internal error.
//   pz_app_gate_runner --play --exe <path> --expect-sha256 <64 hex> [--result <out.json>] [--config <file>]
//                      [--data-dir <directory>] [--allow-software-adapter] [-- <arguments...>]
//       The production run. No authorization manifest is read or looked for; the executable must equal the pinned digest
//       (--expect-sha256 is required) and pass the file / image checks, and its imports must resolve, before any guest
//       code runs (the same execution permit as the gate run: one door). The window is shown, there is no wall-clock
//       limit, no frame is captured, no gate report or verdict is written. --result writes the pz.play_result/1 document
//       (see app_play.hpp; error codes are a closed set). --manifest, --report, --audit-only, --require-gate,
//       --frames-to-capture, --timeout-ms and --window are usage errors with --play; --expect-sha256 and --result are
//       usage errors without it.
//       Exit codes of --play: 0 the application ran and ended without a runtime error (its own exit code is
//       guest_exit.code in the result, never the process exit code), 2 usage error, 3 internal error (also a result that
//       cannot be written), 10 not started (error.code says why), 11 the application ended by a fault, 12 guest threads
//       could not be stopped.
//
// Console report: after the gate list, the diagnostics of every Failed gate, then "failed gate checks: <total>" with
// one "<gate>: <count>" line per Failed gate. The JSON report has the same counts as "failed_checks".
//
// Exit codes (every mode, including --audit-only):
//   0  the gate condition is met and the run was clean. The gate condition is:
//        without --require-gate: G1 passed and no evaluated gate Failed (gates that were
//                                NotReached do not count as failures);
//        with --require-gate <G>: every gate from G1 through <G> passed. Gates after <G> are
//                                deliberately not judged, whatever their state (a ratchet: "this
//                                application must get at least this far").
//   1  the gate condition is not met.
//   2  usage error.
//   3  internal error of the runner (report cannot be written, provider creation failed, or the
//      run was refused because an earlier run in the process stranded guest threads).
//   4  the gate condition is met, but the guest ended by an unhandled fault that no judged gate
//      expresses (report guest_ended_by_fault; e.g. a fault after the first valid frame, where
//      G1..G7 stay Passed). With --require-gate <G> a fault attributed to a gate after <G> is not
//      judged either.
//   5  the gate condition is met, but guest threads could not be stopped (report
//      stranded_threads): the run is never reported as clean, whichever gate it is attributed to.
//   6  the gate condition is met, but the run is a DIAGNOSTIC run: diagnostics.textureSwizzle was supplied
//      (report run_classification "diagnostic" and diagnostic_marker). The gates were judged as usual, and they
//      are what they measured, but the explicitly supplied parameters are not verified against console hardware:
//      the run is never a verified pass (exit 0) and never evidence of console compatibility. A diagnostic run in
//      which the gate condition is not met is still exit 1 (printed as FAILED, also diagnostic); a fault (4) or
//      stranded threads (5) outrank 6, so exit 0 is only ever a run without diagnostic parameters.

#include <Windows.h>

#include <chrono>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pz/abi/console_input.hpp"
#include "pz/app/app_compat_gate.hpp"
#include "pz/app/app_gate_guest_run.hpp"
#include "pz/app/app_play.hpp"
#include "pz/app/runtime_config.hpp"

#ifndef PZ_GATE_BASELINE_COMMIT
#define PZ_GATE_BASELINE_COMMIT "unknown"
#endif

namespace {

struct Options {
    pz::app::GuestGateRunOptions run{};
    std::optional<std::filesystem::path> report{};
    std::optional<pz::app::GateId> require_gate{};
};

std::optional<pz::app::GateId> parse_gate_name(std::wstring_view name) {
    for (std::size_t i = 0; i < pz::app::kGateCount; ++i) {
        const auto id = static_cast<pz::app::GateId>(i);
        const std::string_view narrow = pz::app::to_string(id);
        if (std::wstring(narrow.begin(), narrow.end()) == name) {
            return id;
        }
    }
    return std::nullopt;
}

std::optional<std::uint64_t> parse_u64(std::wstring_view s) {
    if (s.empty() || s.size() > 19u) {
        return std::nullopt;
    }
    std::uint64_t v = 0;
    for (const wchar_t c : s) {
        if (c < L'0' || c > L'9') {
            return std::nullopt;
        }
        v = v * 10u + static_cast<std::uint64_t>(c - L'0');
    }
    return v;
}

std::optional<std::vector<std::uint64_t>> parse_index_list(std::wstring_view s) {
    std::vector<std::uint64_t> out;
    while (true) {
        const std::size_t comma = s.find(L',');
        const auto v = parse_u64(s.substr(0, comma));
        if (!v.has_value()) {
            return std::nullopt;
        }
        out.push_back(*v);
        if (comma == std::wstring_view::npos) {
            break;
        }
        s.remove_prefix(comma + 1u);
    }
    if (out.size() > 64u) {
        return std::nullopt;
    }
    return out;
}

// With --require-gate <G>, a guest fault that the report attributes to a gate after <G> belongs to
// the part of the run that is not judged. guest_fault_gate is "G<n>" when a gate holds the fault;
// any other value (after_last_gate, after_last_applicable_gate, unattributed) is always judged.
[[nodiscard]] bool fault_lies_after_required_gate(const pz::app::AppGateReport& report,
                                                  const std::optional<pz::app::GateId>& required) {
    if (!required.has_value()) {
        return false;
    }
    for (std::size_t i = static_cast<std::size_t>(*required) + 1u; i < pz::app::kGateCount; ++i) {
        if (report.guest_fault_gate == to_string(static_cast<pz::app::GateId>(i))) {
            return true;
        }
    }
    return false;
}

#ifndef PZ_RUNTIME_VERSION
#define PZ_RUNTIME_VERSION "0.0.0"
#endif

// The runtime's capability report (schemas/pz-capabilities.schema.json): what the launcher may offer.
// A setting key that is absent is unsupported. Only what this executable really honours is listed -
// the run options it takes on the command line, the presentation settings (graphics.vsync and
// graphics.fpsLimit, applied at the host Present of the DXGI bridge and of the console provider) and
// the in-game overlay settings (applied by the overlay present hook of the gate run). A new entry goes here in the same change
// that makes the runtime apply the setting, never before.
void print_capabilities_json() {
    std::printf(
        "{\"schemaVersion\":1,"
        "\"runtime\":{\"name\":\"Project Zero runtime (gate runner)\",\"version\":\"%s\",\"commit\":\"%s\"},"
        "\"capabilities\":{"
        "\"runtime.configFile\":{\"supported\":true},"
        "\"runtime.inspect\":{\"supported\":true},"
        "\"runtime.play\":{\"supported\":true},"
        "\"runtime.window\":{\"supported\":true},"
        "\"runtime.dataDir\":{\"supported\":true},"
        "\"advanced.allowSoftwareAdapter\":{\"supported\":true,\"requiresRestart\":true},"
        "\"advanced.timeoutMs\":{\"supported\":true,\"range\":{\"min\":0,\"max\":2147483647,\"step\":1},\"requiresRestart\":true},"
        "\"console.profile\":{\"supported\":true,\"values\":[\"series-x\",\"series-s\"],\"requiresRestart\":true},"
        "\"graphics.vsync\":{\"supported\":true,\"requiresRestart\":true},"
        "\"graphics.fpsLimit\":{\"supported\":true,\"range\":{\"min\":0,\"max\":1000,\"step\":1},\"requiresRestart\":true},"
        "\"input.source\":{\"supported\":true,\"values\":[\"xinput\"%s],\"requiresRestart\":true},"
        "\"input.keyboardMouse\":{\"supported\":true,\"requiresRestart\":true},"
        "\"input.keyboardBindings\":{\"supported\":true,\"requiresRestart\":true},"
        "\"input.vibrationStrength\":{\"supported\":true,\"range\":{\"min\":0,\"max\":100,\"step\":1},\"requiresRestart\":true},"
        "\"input.leftStickDeadzone\":{\"supported\":true,\"range\":{\"min\":0,\"max\":50,\"step\":1},\"requiresRestart\":true},"
        "\"input.rightStickDeadzone\":{\"supported\":true,\"range\":{\"min\":0,\"max\":50,\"step\":1},\"requiresRestart\":true},"
        "\"input.leftTriggerDeadzone\":{\"supported\":true,\"range\":{\"min\":0,\"max\":50,\"step\":1},\"requiresRestart\":true},"
        "\"input.rightTriggerDeadzone\":{\"supported\":true,\"range\":{\"min\":0,\"max\":50,\"step\":1},\"requiresRestart\":true},"
        "\"input.controllerBindings\":{\"supported\":true,\"requiresRestart\":true},"
        // A developer diagnostic (configuration file only; the launcher shows no control for it): the run's report
        // marks it DIAGNOSTIC, it is never a console's configuration.
        "\"diagnostics.textureSwizzle\":{\"supported\":true,\"requiresRestart\":true},"
        "\"overlay.enabled\":{\"supported\":true,\"requiresRestart\":true},"
        "\"overlay.mode\":{\"supported\":true,\"values\":[\"minimal\",\"detailed\",\"developer\"],\"requiresRestart\":true},"
        "\"overlay.shortcut\":{\"supported\":true,\"values\":[\"F1\",\"F2\",\"F3\",\"F4\",\"F5\",\"F6\",\"F7\",\"F8\",\"F9\",\"F10\",\"F11\",\"F12\"],\"requiresRestart\":true},"
        "\"overlay.refreshRateHz\":{\"supported\":true,\"values\":[1,2,4,10,30,60],\"requiresRestart\":true},"
        "\"overlay.position\":{\"supported\":true,\"values\":[\"top-left\",\"top-right\",\"bottom-left\",\"bottom-right\"],\"requiresRestart\":true},"
        "\"overlay.opacity\":{\"supported\":true,\"range\":{\"min\":20,\"max\":100,\"step\":1},\"requiresRestart\":true},"
        "\"overlay.textSize\":{\"supported\":true,\"range\":{\"min\":50,\"max\":250,\"step\":1},\"requiresRestart\":true}"
        "}}\n",
        PZ_RUNTIME_VERSION, PZ_GATE_BASELINE_COMMIT,
        // SDL3 is offered only by a build that has it (the runtime would fall back to XInput otherwise).
        pz::abi::ConsoleInputSource::sdl_available() ? ",\"sdl3\"" : "");
}

void print_usage() {
    std::fputs(
        "usage: pz_app_gate_runner --exe <path> [--manifest <path>] [--report <out.json>] [--audit-only]\n"
        "                          [--require-gate <G1..G10>] [--allow-software-adapter] [--timeout-ms <N>]\n"
        "                          [--frames-to-capture <i,j,...>] [--config <file>] [--window]\n"
        "                          [--data-dir <directory>] [-- <guest arguments...>]\n"
        "       pz_app_gate_runner --inspect-json --exe <path>   (describes a file as one JSON document; runs nothing)\n"
        "       pz_app_gate_runner --play --exe <path> --expect-sha256 <64 hex> [--result <out.json>] [--config <file>]\n"
        "                          [--data-dir <directory>] [--allow-software-adapter] [-- <guest arguments...>]\n"
        "       pz_app_gate_runner --capabilities-json   (prints the capability report for the launcher, exit 0)\n"
        "  --exe <path>               executable to evaluate (required)\n"
        "  --manifest <path>          authorization manifest (default: <exe without extension>.manifest.json)\n"
        "  --report <path>            write the JSON gate report (captured frames are written next to it)\n"
        "  --audit-only               G1 and G2 from the real import ledger only; never execute the guest\n"
        "  --window                   show the guest's window on the desktop (default: never shown)\n"
        "  --data-dir <directory>     where a console title's persistent data is kept, in a folder named by its\n"
        "                             title id (default: none - the title gets no persistent storage)\n"
        "  --require-gate <G>         judge only G1 through <G>: exit 0 only if every one of them passed\n"
        "  --allow-software-adapter   accept a D3D12 device on a software adapter (labelled in the report)\n"
        "  --timeout-ms <N>           wall-clock limit of the guest run (default 60000)\n"
        "  --config <file>            effective configuration document of the launcher; command-line\n"
        "                             options win; settings this runtime does not apply are named\n"
        "  --frames-to-capture <list> present indices captured at the presentation boundary (default 0)\n"
        "  -- <arguments>             everything after -- is passed to the guest as argv[1..]\n"
        "exit codes of the gate invocation (every gate mode):\n"
        "  0  gate condition met and clean run. Without --require-gate: G1 passed and no evaluated gate\n"
        "     failed (gates not reached do not count). With --require-gate <G>: G1 through <G> passed;\n"
        "     gates after <G> are not judged\n"
        "  1  gate condition not met\n"
        "  2  usage error\n"
        "  3  internal error (report not written, runner infrastructure failure, run refused)\n"
        "  4  gate condition met, but the guest ended by an unhandled fault that no judged gate expresses\n"
        "  5  gate condition met, but guest threads could not be stopped\n"
        "  (--play is a separate mode: 0 ran and ended without a runtime error, 2 usage error, 3 internal error,\n"
        "   10 not started (error.code in the result), 11 ended by a fault, 12 guest threads not stopped;\n"
        "   --inspect-json: 0 document printed, 2 usage error, 3 internal error)\n"
        "  6  gate condition met, but a DIAGNOSTIC run (diagnostics.textureSwizzle supplied: explicitly supplied\n"
        "     parameters, not verified against console hardware): never a verified pass, not evidence of\n"
        "     console compatibility; the report's run_classification is \"diagnostic\"\n",
        stderr);
}

void print_gate(const pz::app::GateResult& g) {
    std::printf("  %-3s %-10s %s\n", std::string(pz::app::to_string(g.id)).c_str(),
                std::string(pz::app::to_string(g.state)).c_str(), g.summary.c_str());
}

void print_ledger(const pz::app::GuestGateRunOutcome& out) {
    if (!out.imports.has_value()) {
        return;
    }
    std::printf("\nG2 import ledger per DLL (GuestProcess providers):\n");
    std::printf("  %-44s %10s %13s %8s %11s\n", "DLL", "Interposed", "HostForwarded", "Rejected", "Unrecorded");
    std::map<std::string, std::size_t> unrecorded;
    for (const auto& row : out.imports->rows) {
        if (!row.recorded) {
            ++unrecorded[row.module_name];
        }
    }
    for (const auto& [module, t] : out.imports->per_module) {
        std::printf("  %-44s %10zu %13zu %8zu %11zu\n", module.c_str(), t.interposed, t.host_forwarded, t.rejected,
                    unrecorded[module]);
    }
    std::printf("  %-44s %10zu %13zu %8zu %11zu\n", "TOTAL", out.imports->totals.interposed,
                out.imports->totals.host_forwarded, out.imports->totals.rejected, out.imports->unrecorded);
    std::printf("  disposition conflicts: %zu\n", out.disposition_conflicts);
}

// ---- --play (production run; see the header comment and app_play.hpp) ---------------------------------------------

// Option names and hexadecimal digits only (ASCII).
std::string narrow_ascii(std::wstring_view s) {
    std::string out;
    out.reserve(s.size());
    for (const wchar_t c : s) {
        out.push_back(static_cast<char>(c));
    }
    return out;
}

bool is_hex64_text(std::wstring_view s) {
    if (s.size() != 64u) {
        return false;
    }
    for (const wchar_t c : s) {
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F'))) {
            return false;
        }
    }
    return true;
}

// Runs the application of `opt.run` as the production run: pinned digest instead of a manifest, window shown, no
// wall-clock limit (milliseconds::max() is "no limit" for GuestProcess), nothing captured, no gate report written. The
// one run path and its one execution permit are the gate run's.
int run_play_mode(pz::app::GuestGateRunOptions run, const std::string& expected_sha256,
                  const std::optional<std::filesystem::path>& result_path) {
    using namespace pz::app;
    run.pinned_sha256 = expected_sha256;
    run.show_window = true;
    run.activate_window = true;
    run.timeout = std::chrono::milliseconds::max();
    run.frames_to_capture.clear();
    run.audit_only = false;
    run.manifest.reset();
    run.report_path.clear();
    std::fflush(stdout);
    const GuestGateRunOutcome out = run_application_gates(run);
    const PlayResult result = make_play_result(out);
    std::fflush(stdout);

    std::printf("\napplication: %s\n", result.exe.c_str());
    std::printf("outcome: %s%s\n", result.outcome.c_str(), result.diagnostic ? " (diagnostic run)" : "");
    if (result.guest_exit.has_value()) {
        std::printf("application exit: %s code=%u\n", result.guest_exit->first.c_str(), result.guest_exit->second);
    }
    if (result.error.has_value()) {
        std::printf("error: [%s] %s\n", result.error->code.c_str(), result.error->message.c_str());
        for (const std::string& d : result.error->details) {
            std::printf("  %s\n", d.c_str());
        }
        if (result.error->details_total > result.error->details.size()) {
            std::printf("  (%llu more not listed)\n",
                        static_cast<unsigned long long>(result.error->details_total - result.error->details.size()));
        }
    }
    if (result.unsupported_total != 0u) {
        std::printf("unsupported operations the application asked for: %llu\n",
                    static_cast<unsigned long long>(result.unsupported_total));
    }
    if (result_path.has_value()) {
        std::error_code ec;
        if (result_path->has_parent_path()) {
            std::filesystem::create_directories(result_path->parent_path(), ec);
        }
        const std::string text = play_result_to_json(result);
        std::ofstream f(*result_path, std::ios::binary | std::ios::trunc);
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        f.flush();
        if (!f) {
            std::fprintf(stderr, "pz_app_gate_runner: internal-error: cannot write the result file %s\n",
                         path_to_utf8(*result_path).c_str());
            return 3;
        }
    }
    std::fflush(stdout);
    return play_exit_code(result);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    Options opt;
    opt.run.runtime_baseline_commit = PZ_GATE_BASELINE_COMMIT;
    bool have_exe = false;
    std::optional<std::filesystem::path> config_file;
    bool software_adapter_on_command_line = false;
    bool timeout_on_command_line = false;
    // --play / --inspect-json (separate modes) and the options that only belong to one side.
    bool play = false;
    bool inspect = false;
    std::optional<std::wstring> expect_sha256;
    std::optional<std::filesystem::path> result_path;
    std::vector<std::string> gate_only_options;  // given on the command line; forbidden with --play
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        const auto value = [&]() -> std::optional<std::wstring_view> {
            if (i + 1 >= argc) {
                return std::nullopt;
            }
            return std::wstring_view(argv[++i]);
        };
        if (arg == L"--") {
            for (++i; i < argc; ++i) {
                opt.run.guest_arguments.emplace_back(argv[i]);
            }
            break;
        }
        for (const std::wstring_view gate_only : {L"--manifest", L"--report", L"--audit-only", L"--require-gate",
                                                  L"--frames-to-capture", L"--timeout-ms", L"--window"}) {
            if (arg == gate_only) {
                gate_only_options.push_back(narrow_ascii(gate_only));
            }
        }
        if (arg == L"--play") {
            play = true;
        } else if (arg == L"--inspect-json") {
            inspect = true;
        } else if (arg == L"--expect-sha256") {
            const auto v = value();
            if (!v) {
                print_usage();
                return 2;
            }
            expect_sha256 = std::wstring(*v);
        } else if (arg == L"--result") {
            const auto v = value();
            if (!v || v->empty()) {
                print_usage();
                return 2;
            }
            result_path = std::filesystem::path(std::wstring(*v));
        } else if (arg == L"--exe") {
            const auto v = value();
            if (!v) {
                print_usage();
                return 2;
            }
            opt.run.exe = std::filesystem::path(std::wstring(*v));
            have_exe = true;
        } else if (arg == L"--manifest") {
            const auto v = value();
            if (!v) {
                print_usage();
                return 2;
            }
            opt.run.manifest = std::filesystem::path(std::wstring(*v));
        } else if (arg == L"--report") {
            const auto v = value();
            if (!v) {
                print_usage();
                return 2;
            }
            opt.report = std::filesystem::path(std::wstring(*v));
            opt.run.report_path = *opt.report;
        } else if (arg == L"--capabilities-json") {
            print_capabilities_json();
            return 0;
        } else if (arg == L"--audit-only") {
            opt.run.audit_only = true;
        } else if (arg == L"--window") {
            opt.run.show_window = true;
        } else if (arg == L"--data-dir") {
            const auto v = value();
            if (!v || v->empty()) {
                print_usage();
                return 2;
            }
            std::error_code ec;
            const std::filesystem::path given{std::wstring(*v)};
            const std::filesystem::path absolute = std::filesystem::absolute(given, ec);
            opt.run.data_root = ec ? given : absolute;
        } else if (arg == L"--config") {
            const auto v = value();
            if (!v) {
                print_usage();
                return 2;
            }
            config_file = std::filesystem::path(std::wstring(*v));
        } else if (arg == L"--allow-software-adapter") {
            opt.run.allow_software_adapter = true;
            software_adapter_on_command_line = true;
        } else if (arg == L"--timeout-ms") {
            const auto v = value();
            const auto n = v ? parse_u64(*v) : std::nullopt;
            if (!n || *n == 0u || *n > 0x7FFFFFFFu) {
                std::fprintf(stderr, "pz_app_gate_runner: --timeout-ms needs a positive number of milliseconds\n");
                print_usage();
                return 2;
            }
            opt.run.timeout = std::chrono::milliseconds{static_cast<long long>(*n)};
            timeout_on_command_line = true;
        } else if (arg == L"--frames-to-capture") {
            const auto v = value();
            const auto list = v ? parse_index_list(*v) : std::nullopt;
            if (!list) {
                std::fprintf(stderr, "pz_app_gate_runner: --frames-to-capture needs a comma-separated list of "
                                     "at most 64 present indices\n");
                print_usage();
                return 2;
            }
            opt.run.frames_to_capture = *list;
        } else if (arg == L"--require-gate") {
            const auto v = value();
            const auto gate = v ? parse_gate_name(*v) : std::nullopt;
            if (!gate.has_value()) {
                std::fprintf(stderr, "pz_app_gate_runner: invalid gate name for --require-gate (expected G1..G10)\n");
                print_usage();
                return 2;
            }
            opt.require_gate = gate;
        } else {
            print_usage();
            return 2;
        }
    }
    if (!have_exe) {
        print_usage();
        return 2;
    }
    if (inspect) {
        // --inspect-json --exe <path> and nothing else.
        if (play || argc != 4) {
            std::fprintf(stderr, "pz_app_gate_runner: --inspect-json takes --exe <path> and no other option\n");
            print_usage();
            return 2;
        }
        try {
            const std::string document = pz::app::inspect_to_json(opt.run.exe);
            std::fwrite(document.data(), 1, document.size(), stdout);
            std::fflush(stdout);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "pz_app_gate_runner: internal-error: %s\n", e.what());
            return 3;
        }
        return 0;
    }
    if (play) {
        if (!gate_only_options.empty()) {
            std::fprintf(stderr, "pz_app_gate_runner: %s cannot be used with --play (a gate-testing option)\n",
                         gate_only_options.front().c_str());
            return 2;
        }
        if (!expect_sha256.has_value() || !is_hex64_text(*expect_sha256)) {
            std::fprintf(stderr, "pz_app_gate_runner: --play needs --expect-sha256 <64 hexadecimal digits>\n");
            return 2;
        }
    } else if (expect_sha256.has_value() || result_path.has_value()) {
        std::fprintf(stderr, "pz_app_gate_runner: --expect-sha256 and --result belong to --play\n");
        return 2;
    }
    if (config_file.has_value()) {
        const auto cfg = pz::app::load_runtime_config(*config_file);
        if (!cfg.has_value()) {
            std::fprintf(stderr, "pz_app_gate_runner: --config %s: %s\n", config_file->string().c_str(),
                         cfg.error().c_str());
            return 2;
        }
        if (cfg->allow_software_adapter.has_value() && !software_adapter_on_command_line) {
            opt.run.allow_software_adapter = *cfg->allow_software_adapter;
        }
        if (cfg->timeout_ms.has_value() && !timeout_on_command_line) {
            opt.run.timeout = std::chrono::milliseconds{static_cast<long long>(*cfg->timeout_ms)};
        }
        if (cfg->console_profile.has_value()) {
            opt.run.console_profile = *cfg->console_profile;
        }
        opt.run.vsync = cfg->vsync;
        if (cfg->fps_limit.has_value()) {
            opt.run.fps_limit = *cfg->fps_limit;
        }
        if (cfg->overlay_enabled.has_value()) {
            opt.run.overlay.enabled = *cfg->overlay_enabled;
        }
        if (cfg->overlay_mode.has_value()) {
            opt.run.overlay.mode = *cfg->overlay_mode;
        }
        if (cfg->overlay_shortcut.has_value()) {
            opt.run.overlay.shortcut = *cfg->overlay_shortcut;
        }
        if (cfg->overlay_refresh_rate_hz.has_value()) {
            opt.run.overlay.refresh_rate_hz = *cfg->overlay_refresh_rate_hz;
        }
        if (cfg->overlay_position.has_value()) {
            opt.run.overlay.position = *cfg->overlay_position;
        }
        if (cfg->overlay_opacity.has_value()) {
            opt.run.overlay.opacity_percent = *cfg->overlay_opacity;
        }
        if (cfg->overlay_text_size.has_value()) {
            opt.run.overlay.text_size_percent = *cfg->overlay_text_size;
        }
        if (cfg->input_source.has_value()) {
            opt.run.input_backend = *cfg->input_source;
        }
        if (cfg->keyboard_mouse.has_value()) {
            opt.run.keyboard_mouse = *cfg->keyboard_mouse;
        }
        opt.run.keyboard_bindings = cfg->keyboard_bindings;
        if (cfg->vibration_strength.has_value()) {
            opt.run.vibration_strength = *cfg->vibration_strength;
        }
        if (cfg->left_stick_deadzone.has_value()) {
            opt.run.left_stick_deadzone = *cfg->left_stick_deadzone;
        }
        if (cfg->right_stick_deadzone.has_value()) {
            opt.run.right_stick_deadzone = *cfg->right_stick_deadzone;
        }
        if (cfg->left_trigger_deadzone.has_value()) {
            opt.run.left_trigger_deadzone = *cfg->left_trigger_deadzone;
        }
        if (cfg->right_trigger_deadzone.has_value()) {
            opt.run.right_trigger_deadzone = *cfg->right_trigger_deadzone;
        }
        opt.run.controller_bindings = cfg->controller_bindings;
        if (cfg->diagnostic_texture_swizzle.has_value()) {
            const auto& d = *cfg->diagnostic_texture_swizzle;
            opt.run.diagnostic_swizzle = pz::abi::ConsoleDiagnosticSwizzle{
                .pipes_log2 = d.pipes_log2, .packers_log2 = d.packers_log2, .pipe_bank_xor = d.pipe_bank_xor};
            std::fprintf(stderr,
                         "pz_app_gate_runner: DIAGNOSTIC diagnostics.textureSwizzle (pipes log2 %u, packers log2 %u, base "
                         "pipe / bank XOR 0x%x): console textures in the pipe / bank XOR swizzle modes are addressed with "
                         "these explicitly supplied parameters, which are not verified against console hardware; this run "
                         "is not evidence of console compatibility\n",
                         d.pipes_log2, d.packers_log2, d.pipe_bank_xor);
        }
        for (const std::string& key : cfg->not_applied) {
            std::fprintf(stderr, "pz_app_gate_runner: setting %s is not applied by this runtime\n", key.c_str());
        }
    }

    if (play) {
        return run_play_mode(opt.run, narrow_ascii(*expect_sha256), result_path);
    }
    using namespace pz::app;
    std::fflush(stdout);
    const GuestGateRunOutcome out = run_application_gates(opt.run);
    const AppGateReport& report = out.report;
    std::fflush(stdout);

    std::printf("\nProject Zero application gate report (baseline %s)\n", report.runtime_baseline_commit.c_str());
    std::printf("input: %s\n", report.input_path.c_str());
    std::printf("mode: %s\n", opt.run.audit_only ? "audit only (G1, G2; guest not executed)" : "guest run");
    std::printf("guest executed: %s\n", out.guest_executed ? "yes" : "no");
    if (out.title_manifest.has_value()) {
        std::printf("title manifest: MicrosoftGame.config, title id %08X%s\n", out.title_manifest->title_id,
                    out.title_manifest->title_id == 0u ? " (none stated: the runtime's neutral id is reported)" : "");
    }
    if (out.exit.has_value()) {
        std::printf("guest exit: %s code=%u stranded=%zu\n", std::string(pz::abi::to_string(out.exit->reason)).c_str(),
                    out.exit->exit_code, out.exit->stranded_threads);
        // V3B-17: host objects the ended guest still keeps alive in this process (natively the OS frees them).
        const pz::abi::HostObjectRetention& kept = out.exit->unreleased_host_objects;
        if (kept.evaluated) {
            std::printf("unreleased host objects: %llu%s", static_cast<unsigned long long>(kept.total),
                        kept.d3d12_children_complete ? "" : " (D3D12 device children not counted: no debug-layer observation)");
            for (const auto& k : kept.by_kind) {
                std::printf(" %s=%u", k.kind.c_str(), k.count);
            }
            std::printf("\n");
        }
    }
    for (const auto& gate : report.gates) {
        print_gate(gate);
    }
    for (const auto& gate : report.gates) {
        if (gate.state == GateState::Failed) {
            std::printf("\n%s diagnostics:\n", std::string(to_string(gate.id)).c_str());
            for (const auto& d : gate.diagnostics) {
                if (d.module.empty() && d.symbol.empty()) {
                    std::printf("  [%s] %s\n", d.code.c_str(), d.message.c_str());
                } else {
                    std::printf("  [%s] %s!%s: %s\n", d.code.c_str(), d.module.c_str(), d.symbol.c_str(),
                                d.message.c_str());
                }
            }
        }
    }
    // Every failed check of the run, in one block: the lists above are complete (a list the run had to cut says
    // so next to itself), and these totals count what the gates failed, including checks a list only summarises.
    std::printf("\nfailed gate checks: %llu\n", static_cast<unsigned long long>(report.failed_check_total()));
    for (const auto& [id, n] : report.failed_check_counts()) {
        std::printf("  %s: %llu\n", std::string(to_string(id)).c_str(), static_cast<unsigned long long>(n));
    }
    print_ledger(out);
    if (out.overlay.has_value()) {
        const auto& ov = *out.overlay;
        std::printf("overlay: %llu frame(s) drawn of %llu present(s), %llu skipped%s%s, %llu unsupported-format refusal(s)%s%s\n",
                    static_cast<unsigned long long>(ov.frames_drawn), static_cast<unsigned long long>(ov.presents_seen),
                    static_cast<unsigned long long>(ov.presents_skipped), ov.last_skip_reason.empty() ? "" : " (last: ",
                    ov.last_skip_reason.empty() ? "" : (ov.last_skip_reason + ")").c_str(),
                    static_cast<unsigned long long>(ov.unsupported_format_refusals),
                    ov.unsupported_format_reason.empty() ? "" : ": ", ov.unsupported_format_reason.c_str());
    }
    for (const auto& f : out.frames) {
        std::printf("frame %llu: %ux%u fnv1a64=0x%016llX present_hr=0x%08X completed=%s%s%s\n",
                    static_cast<unsigned long long>(f.present_index), f.width, f.height,
                    static_cast<unsigned long long>(f.fnv1a64), static_cast<unsigned>(f.present_hresult),
                    f.present_completed ? "yes" : "no", f.png_path.empty() ? "" : " png=", f.png_path.c_str());
    }
    if (report.guest_fault.has_value()) {
        std::printf("guest fault: 0x%08X at 0x%016llX (%s): %s\n", report.guest_fault->fault_code,
                    static_cast<unsigned long long>(report.guest_fault->address), report.guest_fault_gate.c_str(),
                    report.guest_fault->description.c_str());
    }
    if (report.stranded_threads != 0u) {
        std::printf("stranded guest threads: %zu (%s); providers leaked: %s\n", report.stranded_threads,
                    report.stranded_threads_gate.c_str(), report.providers_leaked ? "yes" : "no");
    }
    if (report.software_rasterized) {
        std::printf("software rasterized: yes (--allow-software-adapter)\n");
    }
    if (const auto highest = report.highest_passed_gate()) {
        std::printf("\nhighest consecutively passed gate: %s\n", std::string(to_string(*highest)).c_str());
    } else {
        std::printf("\nhighest consecutively passed gate: none (G1 did not pass)\n");
    }
    if (opt.require_gate.has_value()) {
        std::printf("required gate: %s (%s)\n", std::string(to_string(*opt.require_gate)).c_str(),
                    report.passed_through(*opt.require_gate) ? "met" : "NOT met");
    }
    if (report.diagnostic_run()) {
        std::printf("run classification: DIAGNOSTIC\n%s\n", report.diagnostic_marker.c_str());
    }

    if (opt.report.has_value()) {
        if (const auto st = write_report_json(*opt.report, report); !st) {
            std::fprintf(stderr, "pz_app_gate_runner: cannot write report: %s\n", std::string(st.error().message).c_str());
            return 3;
        }
        std::printf("\nreport written: %s\n", path_to_utf8(*opt.report).c_str());
    }
    std::fflush(stdout);
    if (!out.error.empty()) {
        std::fprintf(stderr, "pz_app_gate_runner: %s\n", out.error.c_str());
        return 3;
    }
    const bool gate_condition_met = opt.require_gate.has_value() ? report.passed_through(*opt.require_gate)
                                                                 : report.all_evaluated_gates_passed();
    if (!gate_condition_met) {
        if (report.diagnostic_run()) {
            std::printf("overall: FAILED (gate condition not met; also a DIAGNOSTIC run): exit code 1\n");
            std::fflush(stdout);
        }
        return 1;
    }
    // The gate condition is met. Gate states stay as measured, but the run was not clean if guest
    // threads were stranded (the process is quarantined) or the guest ended by an unhandled fault
    // (W2B-13). Stranding is reported first: it is the condition the host cannot recover from.
    if (report.stranded_threads != 0u) {
        std::printf("gate condition met, but %zu guest thread(s) could not be stopped: exit code 5\n",
                    report.stranded_threads);
        std::fflush(stdout);
        return 5;
    }
    if (report.guest_ended_by_fault && !fault_lies_after_required_gate(report, opt.require_gate)) {
        std::printf("gate condition met, but the guest ended by an unhandled fault: exit code 4\n");
        std::fflush(stdout);
        return 4;
    }
    if (report.diagnostic_run()) {
        std::printf("overall: DIAGNOSTIC (gate condition met; diagnostic texture swizzle parameters supplied, not "
                    "verified against console hardware: not a verified pass, not evidence of console compatibility): "
                    "exit code 6\n");
        std::fflush(stdout);
        return 6;
    }
    return 0;
}
