// SPDX-License-Identifier: GPL-3.0-or-later
// F1: gate G3 / G4 evidence in the guest-private runtime (ADR-062), measured against native runs.
//
// G3's criterion is "C/C++ initializers (_initterm_e / _initterm) completed" with the initializer
// counts as evidence. The guest EXE's own imports of those two functions are bound to counting loops
// (and recorded in the import ledger as gate G3 instrumentation); the private runtime modules' own
// imports of them bind to the private ucrtbase. G4's services.heap_calls counts allocations,
// reallocations and frees on the guest heap.
//
// The guest is tests/exec/payloads/m11/f1/m11_f1_init_app.cpp: its static initializers fault, throw,
// call exit(7) or return non-zero from a C initializer. Each guest runs through the application gates
// (run_application_gates) in a child process of this executable (the runner), followed by a second,
// normal guest in the same host process; the same EXE also runs natively.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "m11_gate_test_support.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/app/app_compat_gate.hpp"
#include "pz/app/app_gate_guest_run.hpp"

namespace {

namespace fs = std::filesystem;
using pz::app::AppCompatGate;
using pz::app::GateId;
using pz::app::GateResult;
using pz::app::GateState;

std::string strip_cr(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (const char c : s) {
        if (c != '\r') {
            o.push_back(c);
        }
    }
    return o;
}

std::wstring widen(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

// Unbuffered: the guest writes to the same standard handles between these lines.
void out_line(const std::string& s) {
    DWORD n = 0;
    const std::string l = s + "\n";
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), l.data(), static_cast<DWORD>(l.size()), &n, nullptr);
}

const GateResult& gate(const pz::app::AppGateReport& r, GateId id) {
    return r.gates[static_cast<std::size_t>(id)];
}

std::string evidence_or(const GateResult& g, const std::string& key) {
    const std::string* v = m11gate::find_evidence(g, key);
    return v != nullptr ? *v : std::string{"<absent>"};
}

// ==== Runner (child process) =================================================================================

void report_gate_run(int n, const fs::path& exe, const std::wstring& mode) {
    out_line("F1_BEGIN " + std::to_string(n));
    pz::app::GuestGateRunOptions o{};
    o.exe = exe;
    o.guest_arguments = {mode};
    o.timeout = std::chrono::seconds{60};
    o.runtime_baseline_commit = "test";
    const pz::app::GuestGateRunOutcome out = pz::app::run_application_gates(o);
    const GateResult& g3 = gate(out.report, GateId::G3);
    const GateResult& g4 = gate(out.report, GateId::G4);
    std::string diags;
    for (const auto& d : g3.diagnostics) {
        diags += (diags.empty() ? "" : ",") + d.code;
    }
    char buf[1024];
    (void)std::snprintf(
        buf, sizeof(buf),
        "F1_END %d executed=%d reason=%s code=%u stranded=%zu g3=%s g3diags=%s started=%s completed=%s entries=%s "
        "imports_initterm=%s heap=%s g4=%s error=%s",
        n, out.guest_executed ? 1 : 0,
        out.exit.has_value() ? std::string{pz::abi::to_string(out.exit->reason)}.c_str() : "none",
        out.exit.has_value() ? out.exit->exit_code : 0u, out.stranded_threads,
        std::string{pz::app::to_string(g3.state)}.c_str(), diags.empty() ? "none" : diags.c_str(),
        evidence_or(g3, "initializers.tables_started").c_str(), evidence_or(g3, "initializers.tables_completed").c_str(),
        evidence_or(g3, "initializers.entries_run").c_str(),
        evidence_or(g3, "initializers.image_imports_initterm").c_str(), evidence_or(g4, "services.heap_calls").c_str(),
        std::string{pz::app::to_string(g4.state)}.c_str(), out.error.empty() ? "none" : "set");
    out_line(buf);
}

// --f1-gates <exe> <mode>: the gate run of <exe> <mode>, then of <exe> ok, in this host process.
int runner_gates(const fs::path& exe, const std::wstring& mode) {
    report_gate_run(1, exe, mode);
    report_gate_run(2, exe, L"ok");
    return 0;
}

// --f1-ledger <exe>: resolves the EXE's imports (no guest code runs) and prints the ledger entries and
// the import-inventory rows of _initterm / _initterm_e.
int runner_ledger(const fs::path& exe) {
    const fs::path inv = fs::temp_directory_path() / ("pz_f1_inv_" + std::to_string(GetCurrentProcessId()) + ".tsv");
    {
        pz::abi::GuestProcessConfig cfg{};
        cfg.host_package_root = exe.parent_path();
        cfg.exe_relative_path = exe.filename();
        cfg.private_runtime_inventory = inv;
        auto gp = pz::abi::GuestProcess::create(std::move(cfg));
        if (!gp.has_value()) {
            out_line("CREATE_FAILED");
            return 2;
        }
        const auto rep = (*gp)->resolve_imports();
        if (!rep.has_value()) {
            out_line("RESOLVE_FAILED " + rep.error().detail);
            return 2;
        }
        for (const auto& row : rep->rows) {
            if (row.symbol_name != "_initterm" && row.symbol_name != "_initterm_e") {
                continue;
            }
            const auto e = (*gp)->ledger().find(row.module_name, row.symbol_name);
            out_line("LEDGER|" + row.module_name + "|" + row.symbol_name + "|" +
                     (e.has_value() ? e->provider + "|" + std::string{pz::abi::to_string(e->disposition)} + "|" + e->reason
                                    : std::string{"<none>"}));
        }
        (*gp)->teardown();
    }
    std::ifstream in(inv, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        line = strip_cr(line);
        if (line.find("\t_initterm\t") != std::string::npos || line.find("\t_initterm_e\t") != std::string::npos) {
            out_line("INV|" + line);
        }
    }
    in.close();
    std::error_code ec;
    fs::remove(inv, ec);
    return 0;
}

// ==== Test side ===============================================================================================

#if defined(PZ_M11_F1_DIR) && defined(PZ_M11_CONSOLE_DIR)

const fs::path kDir{PZ_M11_F1_DIR};
const fs::path kExe = kDir / "m11_f1_init_app.exe";
const fs::path kConsoleExe = fs::path{PZ_M11_CONSOLE_DIR} / "m11_md_console_app.exe";

struct Proc {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    std::string out;
};

// Runs `exe args` with standard output and error on one pipe and standard input on NUL.
Proc run_process(const std::wstring& exe, const std::wstring& args, const fs::path& cwd, DWORD limit_ms) {
    Proc r{};
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return r;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = wr;
    si.hStdError = wr;
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    PROCESS_INFORMATION pi{};
    const ULONGLONG t0 = GetTickCount64();
    const BOOL created = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        cwd.wstring().c_str(), &si, &pi);
    CloseHandle(wr);
    CloseHandle(in);
    if (!created) {
        CloseHandle(rd);
        return r;
    }
    r.started = true;
    char buf[4096];
    for (;;) {
        DWORD avail = 0;
        const BOOL peek = PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr);
        if (peek && avail != 0) {
            DWORD got = 0;
            if (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got != 0) {
                r.out.append(buf, got);
            }
            continue;
        }
        if (!peek) {
            break;
        }
        if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
            DWORD got = 0;
            while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail != 0 &&
                   ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got != 0) {
                r.out.append(buf, got);
            }
            break;
        }
        if (GetTickCount64() - t0 > limit_ms) {
            r.timed_out = true;
            (void)TerminateProcess(pi.hProcess, 0xDEAD);
        }
    }
    (void)WaitForSingleObject(pi.hProcess, 30000);
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    r.out = strip_cr(r.out);
    return r;
}

std::wstring self_path() {
    std::wstring p(32768, L'\0');
    p.resize(GetModuleFileNameW(nullptr, p.data(), static_cast<DWORD>(p.size())));
    return p;
}

std::map<std::string, std::string> kv_line(const std::string& line) {
    std::map<std::string, std::string> m;
    std::istringstream is(line);
    std::string tok;
    while (is >> tok) {
        if (const std::size_t eq = tok.find('='); eq != std::string::npos) {
            m[tok.substr(0, eq)] = tok.substr(eq + 1);
        }
    }
    return m;
}

struct GuestRun {
    std::string out;
    std::map<std::string, std::string> end;
};

struct GateRuns {
    Proc proc;
    std::vector<GuestRun> runs;
};

GateRuns run_gates(const std::string& mode) {
    GateRuns r{};
    r.proc = run_process(self_path(), L"--f1-gates \"" + kExe.wstring() + L"\" " + widen(mode), kDir, 300000);
    std::istringstream is(r.proc.out);
    std::string line;
    GuestRun* cur = nullptr;
    while (std::getline(is, line)) {
        if (line.rfind("F1_BEGIN", 0) == 0) {
            r.runs.emplace_back();
            cur = &r.runs.back();
        } else if (cur == nullptr) {
            continue;
        } else if (line.rfind("F1_END", 0) == 0) {
            cur->end = kv_line(line);
        } else if (cur->end.empty()) {
            cur->out += line + "\n";
        }
    }
    return r;
}

std::string field(const GuestRun& g, const char* k) {
    const auto it = g.end.find(k);
    return it != g.end.end() ? it->second : std::string{"<missing>"};
}

std::string describe(const GateRuns& r) {
    return "runner exit=" + std::to_string(r.proc.exit_code) + " output:\n" + r.proc.out;
}

// The second guest of the runner (mode "ok") ran normally after the first one: the host survived, G3
// passed with the EXE's two initializer tables started and completed, and G4 counted heap services.
void expect_second_guest_ok(const GateRuns& r) {
    ASSERT_EQ(r.runs.size(), 2u) << describe(r);
    const GuestRun& g = r.runs[1];
    EXPECT_EQ(g.out, "ok\n") << describe(r);
    EXPECT_EQ(field(g, "executed"), "1") << describe(r);
    EXPECT_EQ(field(g, "reason"), "ExitRequested") << describe(r);
    EXPECT_EQ(field(g, "code"), "0") << describe(r);
    EXPECT_EQ(field(g, "stranded"), "0") << describe(r);
    EXPECT_EQ(field(g, "g3"), "Passed") << describe(r);
    EXPECT_EQ(field(g, "started"), "2") << describe(r);
    EXPECT_EQ(field(g, "completed"), "2") << describe(r);
    EXPECT_NE(field(g, "heap"), "0") << describe(r);
    EXPECT_EQ(field(g, "error"), "none") << describe(r);
    EXPECT_EQ(r.proc.exit_code, 0u) << describe(r);
}

// Native run of `mode`, then the gate run: same exit status and output; G3 failed with
// G3_INITIALIZERS_INCOMPLETE (`started` tables entered, `completed` of them finished); a second
// guest runs in the same host.
void expect_initializer_end(const std::string& mode, DWORD native_code, const std::string& native_out,
                            const char* started, const char* completed) {
    const Proc native = run_process(kExe.wstring(), widen(mode), kDir, 60000);
    ASSERT_TRUE(native.started);
    ASSERT_FALSE(native.timed_out);
    // The native behaviour this test is written against (measured).
    EXPECT_EQ(native.exit_code, native_code) << mode;
    EXPECT_EQ(native.out, native_out) << mode;

    const GateRuns r = run_gates(mode);
    ASSERT_EQ(r.runs.size(), 2u) << describe(r);
    const GuestRun& g = r.runs[0];
    EXPECT_EQ(field(g, "executed"), "1") << describe(r);
    EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code)) << describe(r);
    EXPECT_EQ(g.out, native.out) << describe(r);
    EXPECT_EQ(field(g, "stranded"), "0") << describe(r);
    EXPECT_EQ(field(g, "g3"), "Failed") << describe(r);
    EXPECT_NE(field(g, "g3diags").find("G3_INITIALIZERS_INCOMPLETE"), std::string::npos) << describe(r);
    EXPECT_EQ(field(g, "started"), started) << describe(r);
    EXPECT_EQ(field(g, "completed"), completed) << describe(r);
    EXPECT_EQ(field(g, "imports_initterm"), "true") << describe(r);
    expect_second_guest_ok(r);
}

// The normal case: the EXE's CRT startup runs its C table through _initterm_e and its C++ table
// through _initterm. Both are counted, each completes, and the entries run are exactly the non-null
// entries of the two tables, as the same EXE counts them natively (xi=3 xc=2 with this toolchain:
// the CRT startup's own initializers plus the payload's).
TEST(M11F1GateG3, NormalStartupCountsBothTablesAndEveryEntry) {
    const Proc native = run_process(kExe.wstring(), L"tables", kDir, 60000);
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u);
    unsigned xi = 0;
    unsigned xc = 0;
    ASSERT_EQ(sscanf_s(native.out.c_str(), "xi=%u xc=%u", &xi, &xc), 2) << native.out;
    ASSERT_NE(xi, 0u);
    ASSERT_NE(xc, 0u);

    const GateRuns r = run_gates("tables");
    ASSERT_EQ(r.runs.size(), 2u) << describe(r);
    const GuestRun& g = r.runs[0];
    EXPECT_EQ(g.out, native.out) << describe(r);
    EXPECT_EQ(field(g, "code"), "0") << describe(r);
    EXPECT_EQ(field(g, "g3"), "Passed") << describe(r);
    EXPECT_EQ(field(g, "g3diags"), "none") << describe(r);
    EXPECT_EQ(field(g, "started"), "2") << describe(r);
    EXPECT_EQ(field(g, "completed"), "2") << describe(r);
    EXPECT_EQ(field(g, "entries"), std::to_string(xi + xc)) << describe(r);
    EXPECT_EQ(field(g, "imports_initterm"), "true") << describe(r);
    EXPECT_NE(field(g, "heap"), "0") << describe(r);
    expect_second_guest_ok(r);
}

// A C++ dynamic initializer (run by _initterm, the second table) faults: natively the process ends
// with the access violation after the initializer's line.
TEST(M11F1GateG3, StaticInitializerThatFaults) {
    expect_initializer_end("fault", 0xC0000005u, "c++ initializer faults\n", "2", "1");
}

// A C++ dynamic initializer throws an exception that nothing catches: natively std::terminate ->
// abort, which the runtime reports as a fast-fail (0xC0000409).
TEST(M11F1GateG3, StaticInitializerThatThrowsUncaught) {
    expect_initializer_end("throw", 0xC0000409u, "c++ initializer throws\n", "2", "1");
}

// A C++ dynamic initializer calls exit(7): natively the process ends with 7; the table it ran in
// never completes.
TEST(M11F1GateG3, StaticInitializerThatCallsExit) {
    expect_initializer_end("exit7", 7u, "c++ initializer calls exit(7)\n", "2", "1");
}

// A C initializer (.CRT$XIU) returns non-zero: _initterm_e stops and returns it, the CRT startup
// returns 255 without running the C++ table or main.
TEST(M11F1GateG3, CInitializerThatReturnsNonZero) {
    expect_initializer_end("initterm_e", 255u, "c initializer returns 1\n", "1", "0");
}

// The ledger records the EXE's two imports as the gate G3 instrumentation (Interposed, with its
// reason); the import inventory shows the EXE's imports bound to the instrumentation and the
// private modules' own imports of the same functions bound to the private ucrtbase.
TEST(M11F1GateG3, OnlyTheExecutablesImportsAreInstrumented) {
    const Proc p = run_process(self_path(), L"--f1-ledger \"" + kConsoleExe.wstring() + L"\"", kDir, 120000);
    ASSERT_EQ(p.exit_code, 0u) << p.out;
    const std::string kReason = "gate G3 instrumentation: counts initializer tables; no runtime state";
    EXPECT_NE(p.out.find("LEDGER|api-ms-win-crt-runtime-l1-1-0.dll|_initterm|pz_gate_g3_instrumentation|Interposed|" +
                         kReason + "\n"),
              std::string::npos)
        << p.out;
    EXPECT_NE(p.out.find("LEDGER|api-ms-win-crt-runtime-l1-1-0.dll|_initterm_e|pz_gate_g3_instrumentation|Interposed|" +
                         kReason + "\n"),
              std::string::npos)
        << p.out;
    const std::string exe_label = "<exe>m11_md_console_app.exe";
    for (const char* sym : {"_initterm", "_initterm_e"}) {
        SCOPED_TRACE(sym);
        EXPECT_NE(p.out.find("INV|static\t" + exe_label + "\tapi-ms-win-crt-runtime-l1-1-0.dll\t" + sym +
                             "\tinterposed:pz_gate_g3_instrumentation\n"),
                  std::string::npos)
            << p.out;
        // msvcp140 imports both (its own DLL startup): bound to the private ucrtbase.
        EXPECT_NE(p.out.find(std::string{"INV|static\tmsvcp140.dll\tapi-ms-win-crt-runtime-l1-1-0.dll\t"} + sym +
                             "\tprivate-module:ucrtbase.dll\n"),
                  std::string::npos)
            << p.out;
    }
    // No private module's import is bound to the instrumentation.
    std::istringstream is(p.out);
    std::string line;
    while (std::getline(is, line)) {
        if (line.rfind("INV|", 0) == 0 && line.find(exe_label) == std::string::npos) {
            EXPECT_EQ(line.find("pz_gate_g3_instrumentation"), std::string::npos) << line;
        }
    }
}

#endif  // PZ_M11_F1_DIR && PZ_M11_CONSOLE_DIR

// G3 cannot pass trivially (0 == 0): an image that imports _initterm / _initterm_e whose entry point
// ran without starting an initializer table fails with its own diagnostic; an image that does not
// import them is judged as before.
TEST(M11F1GateG3, EvaluatorRejectsAnEntryThatStartedNoInitializerTable) {
    pz::app::EntryFacts f{};
    f.entry_invoked = true;
    f.on_guest_main_thread = true;
    f.guest_thread_id = 7;
    f.first_service_event_reached = true;
    f.exited_normally = true;
    f.image_imports_initializers = true;
    {
        const GateResult r = AppCompatGate::evaluate_g3(f);
        EXPECT_EQ(r.state, GateState::Failed) << r.summary;
        EXPECT_TRUE(m11gate::has_diag(r, "G3_INITIALIZERS_NOT_STARTED"));
        EXPECT_FALSE(m11gate::has_diag(r, "G3_INITIALIZERS_INCOMPLETE"));
        EXPECT_EQ(evidence_or(r, "initializers.image_imports_initterm"), "true");
    }
    {
        auto g = f;
        g.initializer_tables_started = 2;
        g.initializer_tables_completed = 2;
        g.initializer_entries_run = 5;
        EXPECT_EQ(AppCompatGate::evaluate_g3(g).state, GateState::Passed);
    }
    {
        auto g = f;
        g.image_imports_initializers = false;  // e.g. a static-runtime image: nothing to count
        const GateResult r = AppCompatGate::evaluate_g3(g);
        EXPECT_EQ(r.state, GateState::Passed) << r.summary;
        EXPECT_EQ(evidence_or(r, "initializers.image_imports_initterm"), "false");
    }
    {
        auto g = f;
        g.entry_invoked = false;  // judged by G3_ENTRY_NOT_INVOKED, not twice
        EXPECT_FALSE(m11gate::has_diag(AppCompatGate::evaluate_g3(g), "G3_INITIALIZERS_NOT_STARTED"));
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 4 && std::wcscmp(argv[1], L"--f1-gates") == 0) {
        return runner_gates(fs::path{argv[2]}, argv[3]);
    }
    if (argc >= 3 && std::wcscmp(argv[1], L"--f1-ledger") == 0) {
        return runner_ledger(fs::path{argv[2]});
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
