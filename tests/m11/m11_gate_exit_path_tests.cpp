// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-G2, coordinator addendum A-C (ADR-061 item 5): the guest exit phase.
//
// m11_gate_exit_app.exe is an ordinary /MD console program whose atexit handlers fault, call
// ExitProcess, call exit again, or stop a worker that waits on a condition variable. Each mode is
// run natively and as a guest; the guest's recorded status must agree with the native exit code,
// and every terminal path must end run() promptly (well inside the configured timeout).

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "pz/abi/guest_process.hpp"
#include "pz/app/app_compat_gate.hpp"
#include "pz/app/app_gate_guest_run.hpp"

namespace {

using pz::abi::GuestExitReason;
using pz::abi::GuestExitStatus;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;
using Clock = std::chrono::steady_clock;

const std::filesystem::path kGateDir{PZ_M11_GATE_DIR};
constexpr const wchar_t* kExitExe = L"m11_gate_exit_app.exe";
// A path that never signals the exit would make run() wait for this timeout.
constexpr std::chrono::seconds kGuestTimeout{30};
constexpr std::chrono::seconds kPromptly{10};

struct Native {
    bool started{false};
    DWORD exit_code{0};
    std::string out{};
    Clock::duration elapsed{};
};

std::string strip_cr(const std::string& s) {
    std::string o;
    for (const char c : s) {
        if (c != '\r') {
            o.push_back(c);
        }
    }
    return o;
}

Native run_native(const std::filesystem::path& exe, const std::wstring& args) {
    // No WER dialog for the faulting modes (the error mode is inherited by the child).
    SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    Native r{};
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
    const auto t0 = Clock::now();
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
    if (WaitForSingleObject(pi.hProcess, 120000) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 0xDEAD);
        (void)WaitForSingleObject(pi.hProcess, 5000);
    }
    r.elapsed = Clock::now() - t0;
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    r.out = strip_cr(r.out);
    return r;
}

struct Guest {
    std::optional<GuestExitStatus> status{};
    pz::abi::GuestRunFacts facts{};
    Clock::duration elapsed{};
    std::string error{};
};

// Runs the exit guest in this host process through GuestProcess.
Guest run_guest(const std::wstring& mode) {
    Guest g{};
    GuestProcessConfig cfg{};
    cfg.host_package_root = kGateDir;
    cfg.exe_relative_path = kExitExe;
    cfg.arguments = {mode};
    cfg.timeout = kGuestTimeout;
    auto gp = GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        g.error = "create failed";
        return g;
    }
    auto loaded = (*gp)->load();
    if (!loaded.has_value()) {
        g.error = "load failed: " + loaded.error().module + "!" + loaded.error().symbol + " " + loaded.error().detail;
        return g;
    }
    const auto t0 = Clock::now();
    auto st = (*gp)->run();
    g.elapsed = Clock::now() - t0;
    g.facts = (*gp)->run_facts();
    (*gp)->teardown();
    if (!st.has_value()) {
        g.error = "run failed";
        return g;
    }
    g.status = *st;
    return g;
}

double seconds(Clock::duration d) {
    return std::chrono::duration<double>(d).count();
}

// ---- A: a fault during the exit phase replaces the recorded status ---------------------------------------

TEST(M11GateExitPath, AtexitFaultReplacesTheRecordedExitStatus) {
    const Native native = run_native(kGateDir / kExitExe, L"--mode=atexit-fault");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0xC0000005u) << native.out;
    EXPECT_NE(native.out.find("atexit handler about to fault"), std::string::npos) << native.out;

    const Guest guest = run_guest(L"--mode=atexit-fault");
    ASSERT_TRUE(guest.status.has_value()) << guest.error;
    EXPECT_EQ(guest.status->reason, GuestExitReason::UnhandledFault);
    EXPECT_EQ(guest.status->exit_code, native.exit_code);  // native and guest agree
    ASSERT_TRUE(guest.status->fault.has_value());
    EXPECT_EQ(guest.status->fault->code, 0xC0000005u);
    EXPECT_NE(guest.status->fault->address, 0u);
    EXPECT_NE(guest.status->fault->description.find("EXCEPTION_ACCESS_VIOLATION"), std::string::npos)
        << guest.status->fault->description;
    EXPECT_NE(guest.status->fault->description.find("m11_gate_exit_app.exe+0x"), std::string::npos)
        << guest.status->fault->description;
    EXPECT_FALSE(guest.facts.exited_normally);
    ASSERT_TRUE(guest.facts.fault.has_value());
    EXPECT_EQ(guest.facts.fault->address, guest.status->fault->address);
    EXPECT_LT(guest.elapsed, kPromptly) << seconds(guest.elapsed) << " s";
}

TEST(M11GateExitPath, AtexitFaultIsVisibleInTheGateReport) {
    pz::app::GuestGateRunOptions opt{};
    opt.exe = kGateDir / kExitExe;
    opt.guest_arguments = {L"--mode=atexit-fault"};
    opt.timeout = kGuestTimeout;
    opt.runtime_baseline_commit = "test";
    const pz::app::GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    ASSERT_TRUE(out.error.empty()) << out.error;
    ASSERT_TRUE(out.guest_executed);
    ASSERT_TRUE(out.exit.has_value());
    EXPECT_EQ(out.exit->reason, GuestExitReason::UnhandledFault);
    ASSERT_TRUE(out.report.guest_fault.has_value());
    EXPECT_EQ(out.report.guest_fault->fault_code, 0xC0000005u);
    EXPECT_NE(out.report.guest_fault->address, 0u);
    // G3 sees the fault and the replaced exit status.
    const auto& g3 = out.report.gates[static_cast<std::size_t>(pz::app::GateId::G3)];
    bool reason = false;
    bool address = false;
    for (const auto& [k, v] : g3.evidence) {
        reason = reason || (k == "exit.reason" && v == "UnhandledFault");
        address = address || (k == "fault.address" && v == std::format("0x{:016X}", out.report.guest_fault->address));
    }
    EXPECT_TRUE(reason);
    EXPECT_TRUE(address);
    // WP-G3 (W2B-12, corrected expectation): a console guest's G5..G7 do not apply, so the fault is
    // recorded after the last applicable gate (G4) instead of failing G5; never dropped: it stays in
    // report.guest_fault (checked above) and in the report-level verdict.
    EXPECT_EQ(out.report.guest_fault_gate, "after_last_applicable_gate");
    const auto& g5 = out.report.gates[static_cast<std::size_t>(pz::app::GateId::G5)];
    EXPECT_EQ(g5.state, pz::app::GateState::NotReached);
    bool guest_fault = false;
    for (const auto& d : g5.diagnostics) {
        guest_fault = guest_fault || d.code == "GUEST_FAULT";
    }
    EXPECT_FALSE(guest_fault);
    EXPECT_TRUE(out.report.guest_ended_by_fault);
    EXPECT_NE(pz::app::report_to_json(out.report).find("\"attributed_to\": \"after_last_applicable_gate\""),
              std::string::npos);
}

// ---- B: no thread is cancelled before the exiting thread's atexit handlers finished ----------------------

TEST(M11GateExitPath, ConditionVariableWorkerIsStoppedByTheAtexitHandlerNotCancelled) {
    const Native native = run_native(kGateDir / kExitExe, L"--mode=cvexit");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u) << native.out;
    EXPECT_NE(native.out.find("cleanup done"), std::string::npos) << native.out;

    const Guest guest = run_guest(L"--mode=cvexit");
    ASSERT_TRUE(guest.status.has_value()) << guest.error;
    EXPECT_EQ(guest.status->reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(guest.status->exit_code, native.exit_code);
    EXPECT_EQ(guest.status->stranded_threads, 0u);
    EXPECT_FALSE(guest.status->fault.has_value());
    EXPECT_LT(guest.elapsed, kPromptly) << seconds(guest.elapsed) << " s (native " << seconds(native.elapsed) << " s)";
}

#if defined(PZ_M11_RUNNER)
// Same probe out of process, so the guest's stdout ("cleanup done") can be compared with native.
TEST(M11GateExitPath, ConditionVariableCleanupOutputMatchesNative) {
    const Native native = run_native(kGateDir / kExitExe, L"--mode=cvexit");
    ASSERT_TRUE(native.started);
    const Native runner = run_native(std::filesystem::path{PZ_M11_RUNNER},
                                     L"\"" + kGateDir.wstring() + L"\" " + kExitExe + L" --mode=cvexit");
    ASSERT_TRUE(runner.started);
    EXPECT_EQ(runner.exit_code, 0u) << runner.out;
    EXPECT_NE(runner.out.find("RUNNER_DONE reason=ExitRequested code=0 stranded=0 rejections=0"), std::string::npos)
        << runner.out;
    std::string guest_out;
    std::istringstream is(runner.out);
    for (std::string line; std::getline(is, line);) {
        if (line.rfind("RUNNER_", 0) != 0) {
            guest_out += line + "\n";
        }
    }
    EXPECT_EQ(guest_out, native.out);
    EXPECT_LT(runner.elapsed, kPromptly) << seconds(runner.elapsed) << " s";
}
#endif

// ---- C: every terminal path of the exit phase signals the exit ----------------------------------------------

TEST(M11GateExitPath, ExitProcessFromAnAtexitHandlerEndsTheRunPromptly) {
    const Native native = run_native(kGateDir / kExitExe, L"--mode=atexit-exitprocess");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 7u) << native.out;

    const Guest guest = run_guest(L"--mode=atexit-exitprocess");
    ASSERT_TRUE(guest.status.has_value()) << guest.error;
    EXPECT_EQ(guest.status->reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(guest.status->exit_code, native.exit_code);
    EXPECT_EQ(guest.status->stranded_threads, 0u);
    EXPECT_LT(guest.elapsed, kPromptly) << seconds(guest.elapsed) << " s";
}

TEST(M11GateExitPath, ExitFromAnAtexitHandlerOnAWorkerThreadEndsTheRunPromptly) {
    const Native native = run_native(kGateDir / kExitExe, L"--mode=worker-atexit-exit");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 11u) << native.out;

    const Guest guest = run_guest(L"--mode=worker-atexit-exit");
    ASSERT_TRUE(guest.status.has_value()) << guest.error;
    EXPECT_EQ(guest.status->reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(guest.status->exit_code, native.exit_code);
    EXPECT_EQ(guest.status->stranded_threads, 0u);
    EXPECT_LT(guest.elapsed, kPromptly) << seconds(guest.elapsed) << " s";
}

TEST(M11GateExitPath, FaultInAnAtexitHandlerOnAWorkerThreadEndsTheRunPromptly) {
    const Native native = run_native(kGateDir / kExitExe, L"--mode=worker-atexit-fault");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0xC0000005u) << native.out;

    const Guest guest = run_guest(L"--mode=worker-atexit-fault");
    ASSERT_TRUE(guest.status.has_value()) << guest.error;
    EXPECT_EQ(guest.status->reason, GuestExitReason::UnhandledFault);
    EXPECT_EQ(guest.status->exit_code, native.exit_code);
    ASSERT_TRUE(guest.status->fault.has_value());
    EXPECT_NE(guest.status->fault->address, 0u);
    EXPECT_EQ(guest.status->stranded_threads, 0u);
    EXPECT_LT(guest.elapsed, kPromptly) << seconds(guest.elapsed) << " s";
}

}  // namespace
