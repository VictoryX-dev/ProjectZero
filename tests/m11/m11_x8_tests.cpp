// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X8: differential tests (native vs guest, private runtime) for
//   A - the contended lock wait: a guest thread blocked on a critical section or SRW lock waits in a host-side table
//       keyed by the lock's address and is woken by the release (it used to poll with Sleep(1) and could starve:
//       rtmatrix case locale_worker_exit timed out on msvc-asan);
//   B - an exit path taken inside the loader's DLL_THREAD_DETACH notifications (V3B-14: natively the loader's fast
//       fail, 0xC0000409);
//   C - (follow-up) the exit owner's static-TLS DLL_PROCESS_DETACH callbacks (and so a thread_local destructor of
//       main that they run) taking a lock a thread killed by the exit holds: an exit-owner phase like the FLS
//       callbacks (V3B-2), not a native block that stranded the owner and quarantined the host;
//   D - (X11) an exit path taken inside an exit-phase callback (V3B-21 and the exit owner's own callbacks), and a
//       guest ended by the host's time limit while its main thread was inside exit().
// The harness follows tests/m11/m11_x6_tests.cpp; the guest is tests/exec/payloads/m11/x8/m11_x8_app.cpp. Guests
// run in a child process of this executable (the runner), never inside the gtest process. After every guest's teardown the runner reports how many nodes the private runtime's host-process-wide
// wait tables hold (contended locks and condition variables): always 0.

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
#include "pz/abi/private_runtime_diagnostics.hpp"

namespace {

namespace fs = std::filesystem;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;

constexpr const wchar_t* kExe = L"m11_x8_app.exe";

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
    std::size_t lock_waiters{0};
    std::size_t cv_waiters{0};
    std::vector<std::string> debug;
};

InProc run_inproc(const fs::path& dir, const std::vector<std::wstring>& args, unsigned timeout_s) {
    InProc g{};
    static unsigned seq = 0;
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x8_" + std::to_string(GetCurrentProcessId()) + "_" +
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
            g.debug = (*gp)->debug_output();
            (*gp)->teardown();
            if (const std::size_t q = GuestProcess::host_quarantine_stranded_threads(); q != 0u) {
                g.status.stranded_threads = std::max(g.status.stranded_threads, q);
                g.status.quarantined = true;
            }
        }
    }
    // The guest is gone: no guest thread is inside a contended acquisition or a condition-variable wait.
    g.lock_waiters = pz::abi::private_lock_waiters_registered();
    g.cv_waiters = pz::abi::private_cv_waiters_queued();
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
    char buf[640];
    (void)std::snprintf(buf, sizeof(buf),
                        "GUEST_END %d loaded=%d reason=%s code=%u stranded=%zu quarantined=%d refusals=%llu ms=%llu "
                        "lockwaiters=%zu cvwaiters=%zu fastfail=0x%08X",
                        n, g.loaded ? 1 : 0, std::string{pz::abi::to_string(g.status.reason)}.c_str(),
                        g.status.exit_code, g.status.stranded_threads, g.status.quarantined ? 1 : 0,
                        static_cast<unsigned long long>(g.facts.refusals_total), static_cast<unsigned long long>(g.ms),
                        g.lock_waiters, g.cv_waiters, g.status.fast_fail_condition);
    out_line(buf);
    out_line("GUEST_FASTFAIL_SITE " + g.status.fast_fail_site);
    if (!g.loaded) {
        out_line("GUEST_LOAD_ERROR " + g.load_error);
    }
    for (const auto& r : g.facts.refusals) {
        out_line("GUEST_REFUSAL " + r.module + " " + r.function + " " + r.detail);
    }
    for (const std::string& d : g.debug) {
        out_line("GUEST_DEBUG " + d);
    }
}

int runner_main(int argc, wchar_t** argv) {
    // argv: <self> --x8-runner <timeout seconds> <repeat> <dir> [guest args...]: the guest `repeat` times in this
    // host (the same image, so the same lock addresses), then a last guest ("ok").
    if (argc < 5) {
        return 3;
    }
    const unsigned timeout_s = static_cast<unsigned>(std::wcstoul(argv[2], nullptr, 10));
    const int repeat = static_cast<int>(std::wcstoul(argv[3], nullptr, 10));
    const fs::path dir = argv[4];
    std::vector<std::wstring> args;
    for (int i = 5; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    int n = 0;
    for (int i = 0; i < repeat; ++i) {
        report(++n, run_inproc(dir, args, timeout_s));
    }
    report(++n, run_inproc(dir, {L"ok"}, 60u));
    return 0;
}

// ==== Test side ===============================================================================================

#if defined(PZ_M11_X8_DIR)

const fs::path kDir{PZ_M11_X8_DIR};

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
    // A fast-failing native run must not open the error-reporting dialog.
    const UINT old_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    const BOOL created = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        cwd.wstring().c_str(), &si, &pi);
    (void)SetErrorMode(old_mode);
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
    std::string fast_fail_site;
    std::string load_error;
    std::vector<std::string> refusals;
    std::vector<std::string> debug;
};

struct RunnerResult {
    Proc proc;
    std::vector<Guest> guests;
};

RunnerResult run_runner(const std::string& guest_args, int repeat = 1, unsigned timeout_s = 60u) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(),
                          L"--x8-runner " + std::to_wstring(timeout_s) + L" " + std::to_wstring(repeat) + L" \"" +
                              kDir.wstring() + L"\" " + widen(guest_args),
                          kDir, 600000);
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
        } else if (line.rfind("GUEST_FASTFAIL_SITE", 0) == 0) {
            cur->fast_fail_site = line.size() > 20u ? line.substr(20u) : std::string{};
        } else if (line.rfind("GUEST_LOAD_ERROR", 0) == 0) {
            cur->load_error = line;
        } else if (line.rfind("GUEST_REFUSAL", 0) == 0) {
            cur->refusals.push_back(line);
        } else if (line.rfind("GUEST_DEBUG ", 0) == 0) {
            cur->debug.push_back(line.substr(12u));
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

// Both host-process-wide wait tables of the private runtime are empty once a guest was torn down.
void expect_tables_empty(const RunnerResult& rr) {
    for (const Guest& g : rr.guests) {
        EXPECT_EQ(field(g, "lockwaiters"), "0") << describe(rr);
        EXPECT_EQ(field(g, "cvwaiters"), "0") << describe(rr);
    }
}

// The last guest of the runner ran normally: nothing of the earlier guests stayed behind.
void expect_last_guest_ok(const RunnerResult& rr) {
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests.back();
    EXPECT_EQ(field(g, "loaded"), "1") << describe(rr);
    EXPECT_EQ(field(g, "code"), "0") << describe(rr);
    EXPECT_EQ(field(g, "stranded"), "0") << describe(rr);
    EXPECT_EQ(g.out, "ok\n") << describe(rr);
}

std::string hex(DWORD v) {
    char b[16];
    (void)std::snprintf(b, sizeof(b), "0x%08X", static_cast<unsigned>(v));
    return b;
}

// The guest's output and exit code equal the native run's, `repeat` times in one host (the same lock addresses);
// nothing is stranded or quarantined; both wait tables are empty after every teardown; a last guest runs in the
// same host. Returns the first guest for further checks.
Guest expect_native(const std::string& args, int repeat = 1) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 60000);
    EXPECT_TRUE(native.started);
    EXPECT_FALSE(native.timed_out) << args;
    const RunnerResult rr = run_runner(args, repeat);
    const std::string d = describe(rr);
    if (rr.guests.size() < static_cast<std::size_t>(repeat) + 1u) {
        ADD_FAILURE() << d;
        return {};
    }
    for (int i = 0; i < repeat; ++i) {
        const Guest& g = rr.guests[static_cast<std::size_t>(i)];
        EXPECT_EQ(field(g, "loaded"), "1") << g.load_error;
        EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code))
            << args << ": native exit " << hex(native.exit_code) << "\n" << d;
        EXPECT_EQ(field(g, "stranded"), "0") << d;
        EXPECT_EQ(field(g, "quarantined"), "0") << d;
        EXPECT_EQ(g.out, native.out) << args << " - native output:\n" << native.out << "\n" << d;
    }
    expect_tables_empty(rr);
    expect_last_guest_ok(rr);
    EXPECT_EQ(rr.proc.exit_code, 0u) << d;
    return rr.guests[0];
}

// ---- A: the contended lock wait ------------------------------------------------------------------------------------
// Natively a thread blocked on a held lock is queued in it and woken by the release. The guest's waiter registers in
// the host-side table keyed by the lock's address and sleeps on its own word in 100 ms slices; the release wrappers
// wake it. Each case prints whether the first acquisition after the release came well inside one slice.

// One release wakes the waiters: a critical section, an SRW lock taken exclusively, and an SRW lock taken shared
// (every shared waiter is released by the one exclusive release and they hold the lock together).
TEST(M11X8, ContendedWaitersAreWokenByTheRelease) {
    for (const char* c : {"lk_wake cs", "lk_wake srwx", "lk_wake srws"}) {
        SCOPED_TRACE(c);
        (void)expect_native(c);
    }
}

// A thread re-takes a lock almost continuously (work inside it, then release and re-acquire at once - the pattern
// of std::locale's construction that starved the guest's exiting main thread in locale_worker_exit); a waiter still
// acquires it 20 times, each well under a second, as natively.
TEST(M11X8, AThreadThatReTakesALockAtOnceDoesNotStarveAWaiter) {
    for (const char* c : {"lk_starve cs", "lk_starve srwx"}) {
        for (int i = 0; i < 3; ++i) {
            SCOPED_TRACE(std::string{c} + " #" + std::to_string(i));
            (void)expect_native(c);
        }
    }
}

// Many waiters: 8 threads hammer one critical section (recursively entered) and one SRW lock (exclusive and
// shared); every acquisition is counted.
TEST(M11X8, ManyThreadsHammeringOneSectionAndOneSrwLockMatchNative) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        (void)expect_native("lk_many");
    }
}

// A recursively entered critical section: the leaves that do not release it wake nobody who can take it; the
// waiter acquires it after the last leave, promptly.
TEST(M11X8, AWaiterOfARecursiveSectionAcquiresItAfterTheLastLeave) {
    (void)expect_native("lk_recursive");
}

// SleepConditionVariableCS releases the section through the release wrapper: a thread blocked on the section is
// woken by it (not by its wait slice), takes it and wakes the condition variable.
TEST(M11X8, AConditionVariableWaitReleasingTheSectionWakesAContender) {
    (void)expect_native("lk_cv");
}

// Waiters registered in the table when the guest exits (exit and ExitProcess, main holding the lock) end with the
// guest and leave the table; the same guest runs again in the same host (the same lock addresses), then another.
TEST(M11X8, WaitersEndingAtExitLeaveTheTableAndTheSameLocksWorkInTheNextGuest) {
    for (const char* k : {"cs", "srwx", "srws"}) {
        for (const char* e : {"exit", "exitprocess"}) {
            const std::string c = std::string{"lk_exit "} + k + " " + e;
            SCOPED_TRACE(c);
            (void)expect_native(c, 2);
        }
    }
}

// A critical section deleted and re-initialised (InitializeCriticalSection, ...AndSpinCount, ...Ex) and an SRW
// lock re-initialised at the same address are contended again: nothing stale in the table keeps a waiter asleep.
TEST(M11X8, LocksReInitialisedAtTheSameAddressAreContendedAgain) {
    (void)expect_native("lk_reinit", 2);
}

// The exit owner's rule (V3B-2) still holds with the new wait: a worker holding a critical section or an SRW lock
// is killed by the exit (exit, ExitProcess); main's FLS callback (an anchored exit phase of the exit owner) takes
// the lock - it can never be granted, so the guest ends with the recorded status, as natively.
TEST(M11X8, TheExitOwnerStillAbandonsALockHeldByAThreadThatEnded) {
    for (const char* k : {"cs", "srwx"}) {
        for (const char* e : {"exit", "exitprocess"}) {
            const std::string c = std::string{"lk_abandon "} + k + " " + e;
            SCOPED_TRACE(c);
            (void)expect_native(c);
        }
    }
}

// ---- B: an exit path inside the loader's thread notifications (V3B-14) -----------------------------------------
// Measured natively on this machine (5 runs per row, and a debugger run): ExitProcess, exit, _exit and quick_exit
// taken by a worker inside a DLL_THREAD_DETACH notification - the EXE's static-TLS callback, a thread_local
// destructor (and a DLL's DllMain, not testable here: the private runtime refuses LoadLibrary of a guest DLL) - end
// the process with 0xC0000409 (the loader's fast fail, code 3); exit and quick_exit run their handlers first; no
// DLL_PROCESS_DETACH is delivered. TerminateProcess there ends the process with its code. In an FLS callback and in
// a DLL_THREAD_ATTACH notification every path ends the process normally.

TEST(M11X8, ExitPathsInsideThreadNotificationsMatchNative) {
    for (const char* kind : {"tlsdetach", "tldtor", "fls", "tlsattach"}) {
        for (const char* path : {"exitprocess", "exit", "_exit", "quick_exit", "terminate"}) {
            const std::string c = std::string{"dt "} + path + " " + kind;
            SCOPED_TRACE(c);
            const Guest g = expect_native(c);
            const bool detach = std::strcmp(kind, "tlsdetach") == 0 || std::strcmp(kind, "tldtor") == 0;
            if (detach && std::strcmp(path, "terminate") != 0) {
                // Recorded as the fast-fail emulation records a fast fail: the condition and where it was raised.
                EXPECT_EQ(field(g, "reason"), "AbortOrTerminate") << c;
                EXPECT_EQ(field(g, "fastfail"), "0xC0000409") << c;
                EXPECT_NE(g.fast_fail_site.find("via the loader (process exit inside DLL_THREAD_DETACH"),
                          std::string::npos)
                    << g.fast_fail_site;
            } else {
                EXPECT_EQ(field(g, "fastfail"), "0x00000000") << c;
            }
        }
    }
}

// ---- C: the exit owner's static-TLS detach callbacks (follow-up) ----------------------------------------------------
// A worker takes a lock and sleeps; main ends the process with 41 (return from main, exit, ExitProcess, quick_exit,
// _exit); the lock is then taken on main by the EXE's static-TLS callback with DLL_PROCESS_DETACH, or by a
// thread_local destructor of main (case `xo <lock> <path> <where>` of the payload). Measured natively on this machine
// (release /MD, 5 runs per cell, 4 s limit):
//  - static-TLS DLL_PROCESS_DETACH callback, every exit path: a critical section, an SRW lock (exclusive, and shared
//    while the dead worker held it exclusively) and std::mutex end the process at once with 41 (the callback never
//    returns, nothing after it runs); an untimed condition-variable wait and an INIT_ONCE the dead worker began hang
//    (5 of 5 runs each);
//  - thread_local destructor of main: ExitProcess, quick_exit and _exit do not run it on the way out of the guest's
//    code; the EXE's static-TLS DLL_PROCESS_DETACH callback runs it, with the same outcomes as above. Returning
//    from main and exit run it in exit() before the atexit handlers, while the worker is alive - natively a deadlock
//    (5 of 5 runs hang); not an exit-owner phase (no other thread was ended), not covered here.
// Here those callbacks run in an exit-owner phase: a lock that can never be granted ends the guest as natively (the
// recorded status 41, nothing further runs) with a debug-log line; a wait that natively hangs for ever ends the
// same way (a deterministic end replaces the hang). Nothing is stranded, the host is not quarantined, both wait
// tables are empty and the next guest runs.

constexpr const char* kStaticTlsPhase = "during the static-TLS detach callbacks of the exiting thread";

bool has_line_with(const std::vector<std::string>& lines, const char* text) {
    return std::any_of(lines.begin(), lines.end(),
                       [text](const std::string& l) { return l.find(text) != std::string::npos; });
}

void expect_static_tls_abandon(const Guest& g, const std::string& c) {
    EXPECT_EQ(field(g, "code"), "41") << c;
    EXPECT_EQ(field(g, "fastfail"), "0x00000000") << c;
    EXPECT_TRUE(has_line_with(g.debug, kStaticTlsPhase)) << c << ": no abandonment line in the debug log";
}

// Every lock kind that natively ends the process, every exit path, the static-TLS callback itself.
TEST(M11X8, TheExitOwnersStaticTlsProcessDetachEndsTheGuestOnALockHeldByAThreadThatEnded) {
    for (const char* lock : {"cs", "srwx", "srws", "mutex"}) {
        for (const char* path : {"ret", "exit", "exitprocess", "quick_exit", "_exit"}) {
            const std::string c = std::string{"xo "} + lock + " " + path + " tls";
            SCOPED_TRACE(c);
            expect_static_tls_abandon(expect_native(c), c);
        }
    }
}

// A thread_local destructor of main run by that callback (the exit paths that do not run it earlier).
TEST(M11X8, AThreadLocalDestructorOfTheExitOwnerEndsTheGuestOnALockHeldByAThreadThatEnded) {
    for (const char* lock : {"cs", "srwx", "srws", "mutex"}) {
        for (const char* path : {"exitprocess", "quick_exit", "_exit"}) {
            const std::string c = std::string{"xo "} + lock + " " + path + " tldtor";
            SCOPED_TRACE(c);
            expect_static_tls_abandon(expect_native(c), c);
        }
    }
}

// The waits that natively hang for ever (an untimed condition-variable wait nobody can wake, an INIT_ONCE the dead
// worker began): the guest's output equals the native output up to the hang, and the guest ends with its recorded
// status instead of hanging.
TEST(M11X8, AWaitThatNativelyHangsInTheExitOwnersStaticTlsDetachEndsTheGuest) {
    struct Cell {
        const char* lock;
        const char* path;
        const char* where;
    };
    const Cell cells[] = {{"cv", "ret", "tls"},          {"cv", "exitprocess", "tls"},  {"cv", "_exit", "tls"},
                          {"cv", "quick_exit", "tldtor"}, {"once", "exit", "tls"},       {"once", "quick_exit", "tls"},
                          {"once", "exitprocess", "tldtor"}};
    for (const Cell& cell : cells) {
        const std::string c = std::string{"xo "} + cell.lock + " " + cell.path + " " + cell.where;
        SCOPED_TRACE(c);
        const Proc native = run_process((kDir / kExe).wstring(), widen(c), kDir, 3000);
        EXPECT_TRUE(native.timed_out) << c << ": natively the process ended with " << hex(native.exit_code);
        const RunnerResult rr = run_runner(c);
        const std::string d = describe(rr);
        ASSERT_EQ(rr.guests.size(), 2u) << d;
        const Guest& g = rr.guests[0];
        EXPECT_EQ(field(g, "loaded"), "1") << g.load_error;
        EXPECT_EQ(field(g, "stranded"), "0") << d;
        EXPECT_EQ(field(g, "quarantined"), "0") << d;
        EXPECT_EQ(g.out, native.out) << c << " - native output:\n" << native.out << "\n" << d;
        expect_static_tls_abandon(g, c);
        // The line must not claim native agreement here: natively this wait never ends.
        EXPECT_TRUE(has_line_with(g.debug, "a native process waits for ever here")) << d;
        EXPECT_FALSE(has_line_with(g.debug, "(as natively)")) << d;
        expect_tables_empty(rr);
        expect_last_guest_ok(rr);
        EXPECT_EQ(rr.proc.exit_code, 0u) << d;
    }
}

// ---- D: an exit path inside an exit-phase callback (X11) -------------------------------------------------------------
// Payload case `xe <where> <path>`. Measured natively on this machine (release /MD, 5 runs per cell, all equal):
//  - flsjoin (a worker's FLS callback A, run because the worker returns, takes the path with 43): exit, _exit,
//    quick_exit and ExitProcess end the process with 43, but first the worker - now the exiting thread - runs its FLS
//    callback A again at process exit (the slot still holds its value), which takes the path again and ends the
//    process at once: callback B never runs, no static-TLS DLL_PROCESS_DETACH is delivered (V3B-21). exit and
//    quick_exit run their handlers in the first call only. TerminateProcess ends at once with 43.
//  - flsowner (main ended the process with exit(41); its FLS callback A takes the path with 44) and pdetach (the
//    EXE's static-TLS DLL_PROCESS_DETACH callback does): exit, _exit, quick_exit and ExitProcess end the process at
//    once with 41 (no further FLS or TLS callback, no at_quick_exit handler); TerminateProcess ends it with 44.
// Before X11 the guest ran callback B and DLL_PROCESS_DETACH after the first flsjoin call, ended every flsowner
// cell as an unhandled fault of an FLS callback (0xE0505A45, the unanchored-exit exception), and kept 41 for TerminateProcess in pdetach.

constexpr const char* kEndedAtOnce = "ends the guest process at once";

TEST(M11X8, ExitPathsInsideExitPhaseCallbacksMatchNative) {
    for (const char* where : {"flsjoin", "flsowner", "pdetach"}) {
        for (const char* path : {"exit", "_exit", "quick_exit", "exitprocess", "terminate"}) {
            const std::string c = std::string{"xe "} + where + " " + path;
            SCOPED_TRACE(c);
            const Guest g = expect_native(c);
            EXPECT_EQ(field(g, "fastfail"), "0x00000000") << c;
            // The exit path ended an exit-owner phase - except TerminateProcess in a worker's own FLS callback,
            // which is the exit (fatal) itself and runs nothing further.
            const bool phase_end = std::strcmp(where, "flsjoin") != 0 || std::strcmp(path, "terminate") != 0;
            EXPECT_EQ(has_line_with(g.debug, kEndedAtOnce), phase_end) << c;
        }
    }
}

// ---- D: a guest ended by the host's time limit while main is inside exit() (X11) ---------------------------------
// Payload case `xt <late> <what>`: main's thread_local destructor (run by exit()) waits for a critical section a live
// worker holds; natively the process never ends (5 of 5 runs hang, 4 s limit). The host's time limit ends the guest:
// GuestProcess cancels it (guest_process.hpp) and a cancelled thread receives no FLS callback, TLS callback or DLL
// notification (spec section 9.3). Before X11 main - the thread that had claimed the exit - went on as the exit owner
// after that decision: its FLS callback, the EXE's static-TLS DLL_PROCESS_DETACH callback (which ran main's
// thread_local destructor a second time) and DllMain(DLL_PROCESS_DETACH) of the private modules ran, and one that
// waited, slept or spun stranded main and quarantined the host (about 7 s with a 3 s limit). Now none of them runs.
TEST(M11X8, AGuestEndedByTheHostTimeLimitInsideExitRunsNoLateCallback) {
    for (const char* late : {"fls", "pdetach"}) {
        for (const char* what : {"print", "wait", "sleep", "spin", "lock"}) {
            const std::string c = std::string{"xt "} + late + " " + what;
            SCOPED_TRACE(c);
            const Proc native = run_process((kDir / kExe).wstring(), widen(c), kDir, 3000);
            EXPECT_TRUE(native.timed_out) << c << ": natively the process ended with " << hex(native.exit_code);
            const RunnerResult rr = run_runner(c, 1, 3u);
            const std::string d = describe(rr);
            ASSERT_EQ(rr.guests.size(), 2u) << d;
            const Guest& g = rr.guests[0];
            EXPECT_EQ(field(g, "loaded"), "1") << g.load_error;
            EXPECT_EQ(field(g, "reason"), "Timeout") << d;
            EXPECT_EQ(field(g, "stranded"), "0") << d;
            EXPECT_EQ(field(g, "quarantined"), "0") << d;
            EXPECT_EQ(g.out, native.out) << c << " - native output:\n" << native.out << "\n" << d;
            EXPECT_EQ(g.out.find("late "), std::string::npos) << d;
            // The time limit (3 s) plus well under one drain window (2 s): no callback after the host's end.
            EXPECT_LT(std::stoull(field(g, "ms")), 5000ull) << d;
            expect_tables_empty(rr);
            expect_last_guest_ok(rr);
            EXPECT_EQ(rr.proc.exit_code, 0u) << d;
        }
    }
}

#endif  // PZ_M11_X8_DIR
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x8-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
