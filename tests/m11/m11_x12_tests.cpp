// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X12: tests of the host's end of a guest and of the guest-suspension table (V3B-25 / V3B-26 / V3B-28),
// compared with native runs where a native run ends. The guest is tests/exec/payloads/m11/x12/m11_x12_app.cpp. Guests
// run in a child process of this executable (the runner), never inside the gtest process; every runner runs a second
// guest ("ok") in the same host afterwards. Lines of the guest starting with "LATENCY " carry timings: reported, not
// compared. The runner prints the guest's debug log (read after teardown) as "GUEST_DEBUG " lines.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "pz/abi/guest_process.hpp"

namespace {

namespace fs = std::filesystem;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;

constexpr const wchar_t* kExe = L"m11_x12_app.exe";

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

void out_line(const std::string& s) {
    DWORD n = 0;
    const std::string l = s + "\n";
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), l.data(), static_cast<DWORD>(l.size()), &n, nullptr);
}

// ==== Runner (child process) =================================================================================

struct InProc {
    bool loaded{false};
    std::string load_error;
    pz::abi::GuestExitStatus status{};
    pz::abi::GuestRunFacts facts{};
    std::vector<std::string> debug;
    std::string out;
    ULONGLONG ms{0};
};

InProc run_inproc(const fs::path& dir, const std::vector<std::wstring>& args, unsigned timeout_s) {
    InProc g{};
    static unsigned seq = 0;
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x12_" + std::to_string(GetCurrentProcessId()) + "_" +
                                                           std::to_string(++seq) + ".txt");
    HANDLE cap = CreateFileW(cap_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    HANDLE cap_err = nullptr;
    (void)DuplicateHandle(GetCurrentProcess(), cap, GetCurrentProcess(), &cap_err, 0, FALSE, DUPLICATE_SAME_ACCESS);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    const HANDLE old_in = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE old_out = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE old_err = GetStdHandle(STD_ERROR_HANDLE);
    (void)SetStdHandle(STD_INPUT_HANDLE, nul);
    (void)SetStdHandle(STD_OUTPUT_HANDLE, cap);
    (void)SetStdHandle(STD_ERROR_HANDLE, cap_err);
    const ULONGLONG t0 = GetTickCount64();
    {
        GuestProcessConfig cfg{};
        cfg.host_package_root = dir;
        cfg.exe_relative_path = kExe;
        cfg.arguments = args;
        cfg.timeout = std::chrono::seconds{timeout_s};
        auto gp = GuestProcess::create(std::move(cfg));
        if (!gp.has_value()) {
            g.load_error = "create failed: " + std::string{gp.error().message};
        } else if (auto loaded = (*gp)->load(); !loaded.has_value()) {
            g.load_error = loaded.error().module + "!" + loaded.error().symbol + ": " + loaded.error().detail;
            (*gp)->teardown();
        } else {
            g.loaded = true;
            if (auto st = (*gp)->run(); st.has_value()) {
                g.status = *st;
            }
            g.ms = GetTickCount64() - t0;  // the host's end of the guest: run() returned
            g.facts = (*gp)->run_facts();
            (*gp)->teardown();
            g.debug = (*gp)->debug_output();  // the suspension notes are written at teardown
            if (const std::size_t q = GuestProcess::host_quarantine_stranded_threads(); q != 0u) {
                g.status.stranded_threads = std::max(g.status.stranded_threads, q);
                g.status.quarantined = true;
            }
        }
    }
    (void)SetStdHandle(STD_INPUT_HANDLE, old_in);
    (void)SetStdHandle(STD_OUTPUT_HANDLE, old_out);
    (void)SetStdHandle(STD_ERROR_HANDLE, old_err);
    CloseHandle(cap);
    if (cap_err != nullptr) {
        CloseHandle(cap_err);
    }
    if (nul != INVALID_HANDLE_VALUE) {
        CloseHandle(nul);
    }
    std::ifstream in(cap_path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    in.close();
    g.out = strip_cr(ss.str());
    std::error_code ec;
    fs::remove(cap_path, ec);
    return g;
}

void report(int n, const InProc& g) {
    out_line("GUEST_BEGIN " + std::to_string(n));
    std::string o = g.out;
    if (!o.empty() && o.back() == '\n') {
        o.pop_back();
    }
    if (!o.empty()) {
        out_line(o);
    }
    char buf[512];
    (void)std::snprintf(buf, sizeof(buf),
                        "GUEST_END %d loaded=%d reason=%s code=%u stranded=%zu quarantined=%d refusals=%llu ms=%llu", n,
                        g.loaded ? 1 : 0, std::string{pz::abi::to_string(g.status.reason)}.c_str(), g.status.exit_code,
                        g.status.stranded_threads, g.status.quarantined ? 1 : 0,
                        static_cast<unsigned long long>(g.facts.refusals_total), static_cast<unsigned long long>(g.ms));
    out_line(buf);
    if (!g.loaded) {
        out_line("GUEST_LOAD_ERROR " + g.load_error);
    }
    for (const auto& r : g.facts.refusals) {
        out_line("GUEST_REFUSAL " + r.module + " " + r.function + " " + r.detail);
    }
    for (const auto& d : g.debug) {
        out_line("GUEST_DEBUG " + d);
    }
}

int runner_main(int argc, wchar_t** argv) {
    // argv: <self> --x12-runner <timeout seconds> <dir> [guest args...]; then a second guest ("ok") in the same host.
    if (argc < 4) {
        return 3;
    }
    const unsigned timeout_s = static_cast<unsigned>(std::wcstoul(argv[2], nullptr, 10));
    const fs::path dir = argv[3];
    std::vector<std::wstring> args;
    for (int i = 4; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    report(1, run_inproc(dir, args, timeout_s));
    report(2, run_inproc(dir, {L"ok"}, 60u));
    return 0;
}

// ==== Test side ===============================================================================================

#if defined(PZ_M11_X12_DIR)

const fs::path kDir{PZ_M11_X12_DIR};

struct Proc {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    std::string out;
    ULONGLONG ms{0};
};

// Runs `exe args` with standard output and error on one pipe and standard input on NUL; ended after `limit_ms`.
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
    r.ms = GetTickCount64() - t0;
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

struct Guest {
    std::string out;
    std::map<std::string, std::string> end;
    std::string load_error;
    std::vector<std::string> refusals;
    std::vector<std::string> debug;
};

struct RunnerResult {
    Proc proc;
    std::vector<Guest> guests;
};

RunnerResult run_runner(const std::string& guest_args, unsigned timeout_s, DWORD limit_ms = 300000) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(),
                          L"--x12-runner " + std::to_wstring(timeout_s) + L" \"" + kDir.wstring() + L"\" " +
                              widen(guest_args),
                          kDir, limit_ms);
    std::istringstream is(rr.proc.out);
    std::string line;
    Guest* cur = nullptr;
    while (std::getline(is, line)) {
        if (line.rfind("GUEST_BEGIN", 0) == 0) {
            rr.guests.emplace_back();
            cur = &rr.guests.back();
        } else if (cur == nullptr) {
            continue;
        } else if (line.rfind("GUEST_END", 0) == 0) {
            cur->end = kv_line(line);
        } else if (line.rfind("GUEST_LOAD_ERROR", 0) == 0) {
            cur->load_error = line;
        } else if (line.rfind("GUEST_REFUSAL", 0) == 0) {
            cur->refusals.push_back(line);
        } else if (line.rfind("GUEST_DEBUG ", 0) == 0) {
            cur->debug.push_back(line.substr(12));
        } else if (cur->end.empty()) {
            cur->out += line + "\n";
        }
    }
    return rr;
}

std::string field(const Guest& g, const char* k) {
    const auto it = g.end.find(k);
    return it != g.end.end() ? it->second : std::string{"<missing>"};
}

std::string describe(const RunnerResult& rr) {
    return "runner exit=" + std::to_string(rr.proc.exit_code) + (rr.proc.timed_out ? " (HUNG: killed)" : "") +
           " output:\n" + rr.proc.out;
}

std::string without_timings(const std::string& out, std::vector<std::string>* timings) {
    std::istringstream is(out);
    std::string line;
    std::string rest;
    while (std::getline(is, line)) {
        if (line.rfind("LATENCY ", 0) == 0) {
            if (timings != nullptr) {
                timings->push_back(line);
            }
        } else {
            rest += line + "\n";
        }
    }
    return rest;
}

double latency_ms(const std::vector<std::string>& timings) {
    for (const std::string& t : timings) {
        if (const std::size_t p = t.find("ms="); p != std::string::npos) {
            return std::atof(t.c_str() + p + 3);
        }
    }
    return -1.0;
}

std::vector<std::string> suspend_lines(const Guest& g) {
    std::vector<std::string> v;
    for (const std::string& d : g.debug) {
        if (d.rfind("SuspendThread:", 0) == 0) {
            v.push_back(d);
        }
    }
    return v;
}

void expect_second_guest_ok(const RunnerResult& rr) {
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "loaded"), "1") << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "code"), "0") << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "stranded"), "0") << describe(rr);
    EXPECT_EQ(rr.guests[1].out, "ok\n") << describe(rr);
}

// ---- P1: the host's end of a guest ----------------------------------------------------------------------------------

constexpr unsigned kLimitS = 3u;
constexpr unsigned long long kDrainMs = 2000u;  // GuestProcessConfig::drain_timeout default

// Natively these guests never end (main blocks for ever): only the host's time limit ends them. The host's end must
// neither hang nor strand: run() returns Timeout within the limit plus the drain (plus a margin for a loaded
// machine), nothing is quarantined, a second guest runs in the same host.
void expect_host_ends_it(const std::string& args, const std::string& expected_out) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(args + " #" + std::to_string(i));
        const RunnerResult rr = run_runner(args, kLimitS, 120000);
        ASSERT_FALSE(rr.proc.timed_out) << describe(rr);
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        const Guest& g = rr.guests[0];
        EXPECT_EQ(field(g, "loaded"), "1") << describe(rr);
        EXPECT_EQ(field(g, "reason"), "Timeout") << describe(rr);
        EXPECT_EQ(g.out, expected_out) << describe(rr);
        EXPECT_EQ(field(g, "stranded"), "0") << describe(rr);
        EXPECT_EQ(field(g, "quarantined"), "0") << describe(rr);
        const unsigned long long ms = std::strtoull(field(g, "ms").c_str(), nullptr, 10);
        EXPECT_LE(ms, kLimitS * 1000ull + kDrainMs + 3000ull) << describe(rr);
        EXPECT_TRUE(g.refusals.empty()) << describe(rr);
        expect_second_guest_ok(rr);
        std::printf("X12 %-18s run() returned after %llu ms (limit %u s); debug lines: %zu\n", args.c_str(), ms,
                    kLimitS, g.debug.size());
        for (const std::string& d : g.debug) {
            std::printf("X12   %s\n", d.c_str());
        }
        std::fflush(stdout);
    }
}

// (a) A thread suspended while it loops over SetEnvironmentVariableW (8 MB values) - usually left stopped by the
// 1000 ms fallback inside the runtime's environment lock (GuestRuntime::mutex) - and another thread waiting for that
// lock. Before X12 the host's end waited for GuestRuntime::mutex (claim_exit) or for the debug log.
TEST(M11X12, HostEndsTheGuestWhileASuspendedThreadHoldsTheRuntimeMutex) {
    expect_host_ends_it("hostend envheld", "victim suspended: 1\nmain blocks\n");
}

// (b) A thread that keeps GuestRuntime::mutex busy (V3B-28): the host's end claims and signals without it, the thread
// ends at its next cancellation point.
TEST(M11X12, HostEndsTheGuestWhileAThreadKeepsTheRuntimeMutexBusy) {
    expect_host_ends_it("hostend envhog", "victim keeps the environment busy\nmain blocks\n");
}

// (c) A thread suspended while it loops over HeapReAlloc of 1-3 MB blocks - often inside the guest heap's locks -
// and another thread allocating.
TEST(M11X12, HostEndsTheGuestWhileASuspendedThreadHoldsAHeapLock) {
    expect_host_ends_it("hostend heapheld", "victim suspended: 1\nmain blocks\n");
}

// ---- P2: the suspension table's capacity ----------------------------------------------------------------------------

// 4100 threads waiting on an event are each suspended and resumed once: natively every call succeeds. The runtime
// remembers every thread the guest suspended (to resume it at exit) in a fixed table of 4096 entries: the 4097th live
// thread is refused - SuspendThread returns -1 with ERROR_NOT_ENOUGH_MEMORY and the refusal is recorded - and is not
// suspended. Once the remembered threads ended there is room again. Nothing hangs; the guest returns normally.
TEST(M11X12, SuspendTableFullRefusesAndRecordsAndRecoversOnceThreadsEnd) {
    const std::string args = "table 4100";
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 120000);
    ASSERT_TRUE(native.started);
    EXPECT_FALSE(native.timed_out);
    EXPECT_EQ(native.out,
              "table: created=1 first_refused=-1 error=0 refused=0 bad_resume=0\nafter: suspend=0 resume=1\n");
    const RunnerResult rr = run_runner(args, 120u);
    ASSERT_FALSE(rr.proc.timed_out) << describe(rr);
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "loaded"), "1") << describe(rr);
    EXPECT_EQ(field(g, "code"), "0") << describe(rr);
    EXPECT_EQ(g.out, "table: created=1 first_refused=4096 error=8 refused=4 bad_resume=0\nafter: suspend=0 resume=1\n")
        << describe(rr);
    EXPECT_EQ(field(g, "stranded"), "0") << describe(rr);
    bool recorded = false;
    for (const std::string& r : g.refusals) {
        recorded = recorded || (r.find("SuspendThread") != std::string::npos && r.find("4096") != std::string::npos);
    }
    EXPECT_TRUE(recorded) << describe(rr);
    expect_second_guest_ok(rr);
}

// ---- P3: threads suspending each other -------------------------------------------------------------------------------

// Two threads suspending each other, a ring of three, and a storm of four (each suspending a different other thread
// every round), all at once: the output equals the native run's, no suspension falls back (no "SuspendThread:"
// debug line) and the time stays within 10 times the native time plus 500 ms.
void expect_mutual(const std::string& args) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(args + " #" + std::to_string(i));
        const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 120000);
        ASSERT_TRUE(native.started);
        EXPECT_FALSE(native.timed_out);
        const RunnerResult rr = run_runner(args, 120u);
        ASSERT_FALSE(rr.proc.timed_out) << describe(rr);
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        const Guest& g = rr.guests[0];
        std::vector<std::string> nt;
        std::vector<std::string> gt;
        EXPECT_EQ(without_timings(g.out, &gt), without_timings(native.out, &nt)) << describe(rr);
        EXPECT_EQ(field(g, "code"), "0") << describe(rr);
        EXPECT_EQ(field(g, "stranded"), "0") << describe(rr);
        EXPECT_TRUE(g.refusals.empty()) << describe(rr);
        const std::vector<std::string> fallbacks = suspend_lines(g);
        EXPECT_TRUE(fallbacks.empty()) << describe(rr);
        const double n_ms = latency_ms(nt);
        const double p_ms = latency_ms(gt);
        EXPECT_GE(p_ms, 0.0) << describe(rr);
        EXPECT_LE(p_ms, 10.0 * n_ms + 500.0) << describe(rr);
        expect_second_guest_ok(rr);
        std::printf("X12 %-14s native %s | guest %s | fallback lines %zu\n", args.c_str(),
                    nt.empty() ? "?" : nt[0].c_str(), gt.empty() ? "?" : gt[0].c_str(), fallbacks.size());
        std::fflush(stdout);
    }
}

TEST(M11X12, TwoThreadsSuspendingEachOtherNeverFallBack) {
    expect_mutual("ring 2 2000");
}

TEST(M11X12, ARingOfThreeThreadsNeverFallsBack) {
    expect_mutual("ring 3 2000");
}

TEST(M11X12, AStormOfMutualSuspensionsNeverFallsBack) {
    expect_mutual("storm 4 1000");
}

#endif  // PZ_M11_X12_DIR
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x12-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
