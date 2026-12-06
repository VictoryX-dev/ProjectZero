// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X10: differential tests (native vs guest, private runtime) for SuspendThread of another guest thread
// (V3B-18 / V3B-20). The guest's SuspendThread stops the target only where it holds nothing of the host's (in guest
// code, or blocked in one of the runtime's own waits); the results the guest sees are the native ones. The harness
// follows tests/m11/m11_x6_tests.cpp; the guest is tests/exec/payloads/m11/x10/m11_x10_app.cpp. Guests run in a
// child process of this executable (the runner), never inside the gtest process. Lines of the guest starting with
// "LATENCY " carry timings: they are reported, not compared.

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

constexpr const wchar_t* kExe = L"m11_x10_app.exe";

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
    std::string out;
    ULONGLONG ms{0};
};

InProc run_inproc(const fs::path& dir, const std::vector<std::wstring>& args, unsigned timeout_s) {
    InProc g{};
    static unsigned seq = 0;
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x10_" + std::to_string(GetCurrentProcessId()) + "_" +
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
            g.facts = (*gp)->run_facts();
            (*gp)->teardown();
            if (const std::size_t q = GuestProcess::host_quarantine_stranded_threads(); q != 0u) {
                g.status.stranded_threads = std::max(g.status.stranded_threads, q);
                g.status.quarantined = true;
            }
        }
    }
    g.ms = GetTickCount64() - t0;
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
}

int runner_main(int argc, wchar_t** argv) {
    // argv: <self> --x10-runner <timeout seconds> <dir> [guest args...]; then a second guest ("ok") in the same host.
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

#if defined(PZ_M11_X10_DIR)

const fs::path kDir{PZ_M11_X10_DIR};

struct Proc {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    std::string out;
    ULONGLONG ms{0};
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
};

struct RunnerResult {
    Proc proc;
    std::vector<Guest> guests;
};

RunnerResult run_runner(const std::string& guest_args, unsigned timeout_s = 60u) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(),
                          L"--x10-runner " + std::to_wstring(timeout_s) + L" \"" + kDir.wstring() + L"\" " +
                              widen(guest_args),
                          kDir, 300000);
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
    return "runner exit=" + std::to_string(rr.proc.exit_code) + " output:\n" + rr.proc.out;
}

// Splits the timing lines ("LATENCY ...") off an output: returns the rest, appends the timings to `timings`.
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

// The second guest of the runner ran normally: nothing of the first guest stayed behind.
void expect_second_guest_ok(const RunnerResult& rr) {
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "loaded"), "1") << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "code"), "0") << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "stranded"), "0") << describe(rr);
    EXPECT_EQ(rr.guests[1].out, "ok\n") << describe(rr);
}

// The guest's output (timings aside) and exit code equal the native run's; nothing is stranded or quarantined; a
// second guest runs in the same host; no refusal. Prints the native and the guest timings.
Guest expect_native(const std::string& args, unsigned timeout_s = 60u) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 120000);
    EXPECT_TRUE(native.started);
    EXPECT_FALSE(native.timed_out) << args;
    const RunnerResult rr = run_runner(args, timeout_s);
    const std::string d = describe(rr);
    if (rr.guests.size() < 2u) {
        ADD_FAILURE() << d;
        return {};
    }
    const Guest& g = rr.guests[0];
    std::vector<std::string> native_t;
    std::vector<std::string> guest_t;
    const std::string native_out = without_timings(native.out, &native_t);
    const std::string guest_out = without_timings(g.out, &guest_t);
    EXPECT_EQ(field(g, "loaded"), "1") << g.load_error;
    EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code)) << args << ": native exit " << native.exit_code << "\n" << d;
    EXPECT_EQ(field(g, "stranded"), "0") << d;
    EXPECT_EQ(field(g, "quarantined"), "0") << d;
    EXPECT_EQ(guest_out, native_out) << args << " - native output:\n" << native.out << "\n" << d;
    EXPECT_TRUE(g.refusals.empty()) << d;
    expect_second_guest_ok(rr);
    EXPECT_EQ(rr.proc.exit_code, 0u) << d;
    for (const std::string& t : native_t) {
        std::printf("X10 native %-28s %s\n", args.c_str(), t.c_str());
    }
    for (const std::string& t : guest_t) {
        std::printf("X10 guest  %-28s %s\n", args.c_str(), t.c_str());
    }
    std::fflush(stdout);
    return g;
}

constexpr const char* kTargetKinds[] = {"spin", "sleep", "wait", "cs", "cv", "fls", "printf"};

// ---- Native results ------------------------------------------------------------------------------------------------

// 2000 SuspendThread+ResumeThread pairs on a worker that spins in guest code, sleeps, waits for an event, waits for a
// contended critical section, waits on a condition variable, loops over FlsGetValue, or loops over fprintf: every
// SuspendThread returns 0 and every ResumeThread 1 (as natively), a looping worker keeps making progress, and the
// worker ends normally afterwards. V3B-20: before X10 the FlsGetValue loop could be stopped inside a lock of the
// runtime, and the suspender's next call then waited for it for ever.
TEST(M11X10, SuspendResumePairsMatchNative) {
    for (const char* k : kTargetKinds) {
        SCOPED_TRACE(k);
        (void)expect_native(std::string{"lat "} + k + " 2000");
    }
}

// Nested suspensions (a target already suspended is not checked again), the MAXIMUM_SUSPEND_COUNT error
// (ERROR_SIGNAL_REFUSED after 127), the resumes back to zero and ResumeThread of a thread that is not suspended -
// for every kind of target.
TEST(M11X10, SuspendCountsAndErrorsMatchNative) {
    for (const char* k : kTargetKinds) {
        SCOPED_TRACE(k);
        (void)expect_native(std::string{"counts "} + k);
    }
}

// A worker is suspended in the middle of a loop over runtime services (FLS, TLS, stdio, or guest compute); main then
// uses the same services and ends the process with exit() or ExitProcess(). Natively nothing blocks main; before X10
// the worker could be left stopped inside a lock of the runtime that main's calls or the exit path need.
TEST(M11X10, ServicesStayUsableWhileAnotherThreadIsSuspended) {
    for (const char* k : {"spin", "fls", "tls", "printf"}) {
        for (const char* how : {"exit", "exitprocess"}) {
            for (int i = 0; i < 3; ++i) {
                SCOPED_TRACE(std::string{k} + " " + how + " #" + std::to_string(i));
                (void)expect_native(std::string{"held "} + k + " " + how);
            }
        }
    }
}

// ---- Sampler stress ------------------------------------------------------------------------------------------------

// A sampling profiler: SuspendThread / GetThreadContext / ResumeThread at about 1 kHz, round robin over 4 workers
// (guest compute; Sleep, WaitForSingleObject and condition-variable waits; stdio, the heap and a shared critical
// section; FLS / TLS and the same critical section), for 30 s. Every call has its native result, every worker keeps
// making progress, and nothing hangs.
TEST(M11X10, SamplerStressMatchesNative) {
    (void)expect_native("stress 30000 ret", 180u);
}

// The same while the guest ends: main calls exit(7), or faults (0xC0000005), in the middle of the sampling. The
// process ends with the native status; nothing is stranded, the host is not quarantined, a second guest runs.
TEST(M11X10, SamplerStressWhileTheGuestExitsOrFaults) {
    for (const char* end : {"exit", "fault"}) {
        for (int i = 0; i < 3; ++i) {
            SCOPED_TRACE(std::string{end} + " #" + std::to_string(i));
            (void)expect_native(std::string{"stress 2000 "} + end);
        }
    }
}

// Natively the process never ends (main blocks for ever while the sampling goes on); the host's timeout ends the
// guest. The host's end resumes every thread the guest suspended before it takes any lock of the runtime: the guest
// ends with the timeout, nothing is stranded or quarantined, a second guest runs.
TEST(M11X10, SamplerStressWhenTheHostTimeoutEndsTheGuest) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        const RunnerResult rr = run_runner("stress 1000 hang", 4u);
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        const Guest& g = rr.guests[0];
        EXPECT_EQ(field(g, "loaded"), "1") << describe(rr);
        EXPECT_EQ(field(g, "reason"), "Timeout") << describe(rr);
        EXPECT_EQ(g.out, "GetThreadContext available=1\nstress hang: sampling\nmain blocks\n") << describe(rr);
        EXPECT_EQ(field(g, "stranded"), "0") << describe(rr);
        EXPECT_EQ(field(g, "quarantined"), "0") << describe(rr);
        EXPECT_TRUE(g.refusals.empty()) << describe(rr);
        expect_second_guest_ok(rr);
    }
}

#endif  // PZ_M11_X10_DIR
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x10-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
