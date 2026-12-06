// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-G3 (W2B-6): a gate run whose guest leaves a thread that cancellation cannot end.
//
// The stranded thread spins in pure user code, so the cooperative drain cannot stop it and ADR-020
// forbids terminating it. The run must then leak its runtime and providers for the life of the host
// process, say so in the outcome and the report, and refuse every later gate run in this process.
// This executable is separate from pz_m11_gate_run_tests because it poisons its process on purpose.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <chrono>
#include <filesystem>
#include <string>

#include "pz/app/app_compat_gate.hpp"
#include "pz/app/app_gate_guest_run.hpp"

namespace {

using pz::app::GateId;
using pz::app::GateResult;
using pz::app::GateState;

const std::filesystem::path kGateDir{PZ_M11_GATE_DIR};
const std::filesystem::path kRunner{PZ_APP_GATE_RUNNER};

const GateResult& gate(const pz::app::AppGateReport& r, GateId id) {
    return r.gates[static_cast<std::size_t>(id)];
}

bool has_diag(const GateResult& g, const std::string& code) {
    for (const auto& d : g.diagnostics) {
        if (d.code == code) {
            return true;
        }
    }
    return false;
}

std::string describe(const pz::app::AppGateReport& r) {
    std::string s;
    for (const auto& g : r.gates) {
        s += std::string(pz::app::to_string(g.id)) + " " + std::string(pz::app::to_string(g.state)) + ": " + g.summary + "\n";
        for (const auto& d : g.diagnostics) {
            s += "    [" + d.code + "] " + d.message + "\n";
        }
    }
    return s;
}

pz::app::GuestGateRunOptions options_for(const std::filesystem::path& exe) {
    pz::app::GuestGateRunOptions o{};
    o.exe = exe;
    o.timeout = std::chrono::seconds{60};
    o.runtime_baseline_commit = "test";
    return o;
}

struct Captured {
    bool started{false};
    DWORD exit_code{0};
    std::string out{};
};

Captured run_captured(const std::filesystem::path& exe, const std::wstring& args, DWORD timeout_ms = 180000) {
    Captured r{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return r;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
    const std::wstring cwd = exe.parent_path().wstring();
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return r;
    }
    CloseHandle(wr);
    r.started = true;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got != 0) {
        r.out.append(buf, got);
    }
    CloseHandle(rd);
    if (WaitForSingleObject(pi.hProcess, timeout_ms) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 0xDEAD);
        (void)WaitForSingleObject(pi.hProcess, 5000);
    }
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return r;
}

// In process: the stranding run leaks and reports; the next run in the same process is refused.
TEST(M11GateStrandedThreads, ProvidersAreLeakedReportedAndLaterRunsAreRefused) {
    const auto exe = kGateDir / "m11_gate_strand_app.exe";
    ASSERT_TRUE(std::filesystem::exists(exe));
    ASSERT_FALSE(pz::app::gate_runs_refused_in_this_process());

    const pz::app::GuestGateRunOutcome first = pz::app::run_application_gates(options_for(exe));
    ASSERT_TRUE(first.error.empty()) << first.error;
    ASSERT_TRUE(first.guest_executed);
    ASSERT_TRUE(first.exit.has_value());
    EXPECT_EQ(first.exit->reason, pz::abi::GuestExitReason::ExitRequested);
    EXPECT_EQ(first.exit->exit_code, 0u);
    EXPECT_GE(first.exit->stranded_threads, 1u);
    EXPECT_GE(first.stranded_threads, 1u);
    EXPECT_TRUE(first.providers_leaked);

    const pz::app::AppGateReport& r = first.report;
    EXPECT_EQ(r.stranded_threads, first.stranded_threads);
    EXPECT_TRUE(r.providers_leaked);
    // A console guest: G3 and G4 pass and G5..G7 do not apply (W2B-12), so the incident is recorded
    // after the last applicable gate: report-level fields, no gate rewritten.
    EXPECT_TRUE(r.passed_through(GateId::G4)) << describe(r);
    EXPECT_EQ(r.stranded_threads_gate, "after_last_applicable_gate") << describe(r);
    const GateResult& g5 = gate(r, GateId::G5);
    EXPECT_EQ(g5.state, GateState::NotReached) << describe(r);
    EXPECT_FALSE(has_diag(g5, "GUEST_THREADS_STRANDED")) << describe(r);
    const std::string json = pz::app::report_to_json(r);
    EXPECT_NE(json.find("\"stranded_threads\": " + std::to_string(r.stranded_threads)), std::string::npos) << json;
    EXPECT_NE(json.find("\"providers_leaked\": true"), std::string::npos) << json;
    EXPECT_NE(json.find("\"stranded_threads_attributed_to\": \"after_last_applicable_gate\""), std::string::npos)
        << json;
    EXPECT_TRUE(pz::app::json::parse(json).has_value());

    // Any later gate run in this process is refused before anything is evaluated or created.
    EXPECT_TRUE(pz::app::gate_runs_refused_in_this_process());
    const pz::app::GuestGateRunOutcome second = pz::app::run_application_gates(options_for(exe));
    EXPECT_NE(second.error.find("gate run refused"), std::string::npos) << second.error;
    EXPECT_NE(second.error.find("stranded guest thread"), std::string::npos) << second.error;
    EXPECT_FALSE(second.guest_loaded);
    EXPECT_FALSE(second.guest_executed);
    EXPECT_FALSE(second.report.guest_executed);
    EXPECT_FALSE(second.imports.has_value());
    EXPECT_EQ(gate(second.report, GateId::G1).state, GateState::NotReached);
    EXPECT_EQ(second.report.count(GateState::Passed), 0u);
}

// Out of process through the real runner: the stranded run is reported and the runner process ends
// normally with the thread still spinning. No applicable gate failed (console guest), so the exit
// code is the gate verdict 0; the stranded threads are in the output and the report.
TEST(M11GateStrandedThreads, RunnerReportsStrandedThreads) {
    const auto exe = kGateDir / "m11_gate_strand_app.exe";
    const Captured runner = run_captured(kRunner, L"--exe \"" + exe.wstring() + L"\"");
    ASSERT_TRUE(runner.started);
    // Gate condition met (console guest, G1..G4 passed), but a stranded run is never a clean run.
    EXPECT_EQ(runner.exit_code, 5u) << runner.out;
    EXPECT_NE(runner.out.find("could not be stopped: exit code 5"), std::string::npos) << runner.out;
    EXPECT_NE(runner.out.find("stranded guest threads: "), std::string::npos) << runner.out;
    EXPECT_NE(runner.out.find("(after_last_applicable_gate); providers leaked: yes"), std::string::npos) << runner.out;
}

}  // namespace
