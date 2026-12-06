// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X6: differential tests (native vs guest, private runtime) for guest threads at exit and the thread
// pool - a guest thread left suspended at exit (V3B-13), TrySubmitThreadpoolCallback (V3B-15) and
// WaitForThreadpoolWorkCallbacks(fCancelPendingCallbacks=TRUE) (V3A-11). The harness follows
// tests/m11/m11_x3_tests.cpp; the guest is tests/exec/payloads/m11/x6/m11_x6_app.cpp (it imports SuspendThread and
// the thread-pool functions statically, so it loads only with the private runtime). Guests run in a child process
// of this executable (the runner), never inside the gtest process.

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

constexpr const wchar_t* kExe = L"m11_x6_app.exe";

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
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x6_" + std::to_string(GetCurrentProcessId()) + "_" +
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
    // argv: <self> --x6-runner <timeout seconds> <dir> [guest args...]; then a second guest ("ok") in the same host.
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

#if defined(PZ_M11_X6_DIR)

const fs::path kDir{PZ_M11_X6_DIR};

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
                          L"--x6-runner " + std::to_wstring(timeout_s) + L" \"" + kDir.wstring() + L"\" " +
                              widen(guest_args),
                          kDir, 240000);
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

// The second guest of the runner ran normally: nothing of the first guest stayed behind.
void expect_second_guest_ok(const RunnerResult& rr) {
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "loaded"), "1") << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "code"), "0") << describe(rr);
    EXPECT_EQ(field(rr.guests[1], "stranded"), "0") << describe(rr);
    EXPECT_EQ(rr.guests[1].out, "ok\n") << describe(rr);
}

// The guest's output and exit code equal the native run's; nothing is stranded or quarantined; a second guest
// runs in the same host. Returns the first guest for further checks.
Guest expect_native(const std::string& args) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 60000);
    EXPECT_TRUE(native.started);
    EXPECT_FALSE(native.timed_out) << args;
    const RunnerResult rr = run_runner(args);
    const std::string d = describe(rr);
    if (rr.guests.size() < 2u) {
        ADD_FAILURE() << d;
        return {};
    }
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "loaded"), "1") << g.load_error;
    EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code)) << args << ": native exit " << native.exit_code << "\n" << d;
    EXPECT_EQ(field(g, "stranded"), "0") << d;
    EXPECT_EQ(field(g, "quarantined"), "0") << d;
    EXPECT_EQ(g.out, native.out) << args << " - native output:\n" << native.out << "\n" << d;
    expect_second_guest_ok(rr);
    EXPECT_EQ(rr.proc.exit_code, 0u) << d;
    return g;
}

std::size_t count_refusals(const Guest& g, const char* needle) {
    return static_cast<std::size_t>(std::count_if(g.refusals.begin(), g.refusals.end(), [&](const std::string& r) {
        return r.find(needle) != std::string::npos;
    }));
}

// ---- V3B-13: a guest thread left suspended at exit ---------------------------------------------------------------
// Natively (measured on this machine) the process ends at once with the exit status, whatever its other threads'
// suspend counts are. The guest's exit resumes every guest thread the guest suspended; it then ends at its next
// cancellation point like a running thread. Repeated: the suspension, the exit and the resume race.

TEST(M11X6, ASuspendedWorkerEndsWithTheProcess) {
    for (const char* c : {"susp_wait exit", "susp_wait exitprocess", "susp_wait ret", "susp_event", "susp_compute"}) {
        for (int i = 0; i < 3; ++i) {
            SCOPED_TRACE(std::string{c} + " #" + std::to_string(i));
            const Guest g = expect_native(c);
            EXPECT_TRUE(g.refusals.empty()) << g.out;
        }
    }
}

// The suspended worker holds the stdout lock (_lock_file) that the exit's stream flush needs. Natively the exit
// kills it and the process ends with the status (measured: 0x62 in about 30 ms). Resumed, the worker ends at its
// next cancellation point (it holds the lock); the exit owner's flush then abandons the orphaned lock (V3B-2).
TEST(M11X6, AWorkerSuspendedHoldingTheStdoutLockEndsWithTheProcess) {
    for (const char* c : {"susp_stdio exit", "susp_stdio exitprocess"}) {
        for (int i = 0; i < 3; ++i) {
            SCOPED_TRACE(std::string{c} + " #" + std::to_string(i));
            (void)expect_native(c);
        }
    }
}

// SuspendThread / ResumeThread act on the real thread before the exit: the previous suspend counts and the errors
// are the native ones (a process handle: -1 / 6; a thread that ended: SuspendThread -1 / 5, ResumeThread 0).
TEST(M11X6, SuspendCountsAndErrorsMatchNative) {
    (void)expect_native("susp_multi");
    (void)expect_native("susp_after");
}

// CREATE_SUSPENDED threads: a thread never resumed ends with the guest without running its entry (the line its
// entry would print appears in neither run); one suspended once more needs two resumes and then runs.
TEST(M11X6, CreateSuspendedThreadsMatchNative) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        const Guest g = expect_native("susp_created");
        EXPECT_EQ(g.out.find("NEVER RESUMED RAN"), std::string::npos) << g.out;
    }
}

// A worker suspends the main thread and ends the process itself (exit and ExitProcess).
TEST(M11X6, TheMainThreadSuspendedByAWorkerThatEndsTheProcess) {
    for (const char* c : {"susp_main exit", "susp_main exitprocess"}) {
        for (int i = 0; i < 3; ++i) {
            SCOPED_TRACE(std::string{c} + " #" + std::to_string(i));
            (void)expect_native(c);
        }
    }
}

// A thread suspends itself, is resumed by main (ResumeThread -> 1), suspends itself again and is left suspended.
TEST(M11X6, ASelfSuspendedThreadEndsWithTheProcess) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        (void)expect_native("susp_self");
    }
}

// Four threads suspend and resume eight sleeping threads, four threads suspend themselves in a loop while another
// resumes them, and main exits in the middle: suspensions (including self-suspensions on their way into the
// kernel) race the exit's resume.
TEST(M11X6, SuspensionRacingTheExitStrandsNothing) {
    for (int i = 0; i < 10; ++i) {
        SCOPED_TRACE(i);
        (void)expect_native("susp_race");
    }
}

// Calls from the exit's own callbacks. An atexit handler runs before the exit is signalled: the worker is alive
// and is suspended (0). The main thread's FLS callback runs after it (natively the worker was killed): SuspendThread
// -1 / ERROR_ACCESS_DENIED and ResumeThread 0, the native results for a thread that ended.
TEST(M11X6, SuspensionFromTheExitCallbacksMatchesNative) {
    for (const char* c : {"susp_atexit", "susp_fls"}) {
        for (int i = 0; i < 3; ++i) {
            SCOPED_TRACE(std::string{c} + " #" + std::to_string(i));
            (void)expect_native(c);
        }
    }
}

// The worker loops malloc/free (a block outside the low-fragmentation heap takes the heap lock) and is suspended;
// main calls exit(99). Natively the process deadlocks when the worker was suspended inside the heap lock (measured:
// 8 of 10 native runs never ended - exit() frees memory before ExitProcess kills the worker; 2 ended with 99, and
// every run printed both lines). The guest either ends with 99 or, deadlocked like the native process, is ended by
// the host's timeout; then the exit resumes the worker, which leaves the heap lock and ends at its next heap entry:
// nothing is stranded and the host runs a second guest. Unlike natively, main may also block while printing its
// line: every guest allocation, small ones included, passes the runtime's block-tracking lock (private_heap.cpp),
// which the suspended worker may hold.
TEST(M11X6, AWorkerSuspendedInsideTheHeapDoesNotStrandTheHost) {
    const Proc native = run_process((kDir / kExe).wstring(), L"susp_heap", kDir, 5000);
    ASSERT_TRUE(native.started);
    std::printf("X6 susp_heap native: timed_out=%d exit=%lu\n", native.timed_out ? 1 : 0, native.exit_code);
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        const RunnerResult rr = run_runner("susp_heap", 3u);
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        const Guest& g = rr.guests[0];
        EXPECT_EQ(field(g, "loaded"), "1") << describe(rr);
        const bool ended = field(g, "code") == "99" && field(g, "reason") != "Timeout";
        const bool timed_out = field(g, "reason") == "Timeout";
        EXPECT_TRUE(ended || timed_out) << describe(rr);
        if (ended) {
            EXPECT_EQ(g.out, "SuspendThread -> 0\nmain calls exit(99)\n") << describe(rr);
        } else {
            // Deadlocked before or after main printed its line (it allocates to print it).
            EXPECT_TRUE(g.out == "SuspendThread -> 0\n" || g.out == "SuspendThread -> 0\nmain calls exit(99)\n")
                << describe(rr);
        }
        EXPECT_EQ(field(g, "stranded"), "0") << describe(rr);
        EXPECT_EQ(field(g, "quarantined"), "0") << describe(rr);
        expect_second_guest_ok(rr);
    }
}

// Not hidden: a thread that, once resumed, never reaches a cancellation point (a pure compute loop) cannot be ended
// and is stranded - the host is quarantined - exactly as a spinning thread that was never suspended. The exit status
// and output still match native.
TEST(M11X6, AResumedThreadThatNeverReachesACancellationPointIsStrandedLikeAnySpinningThread) {
    const Proc native = run_process((kDir / kExe).wstring(), L"susp_spin", kDir, 60000);
    ASSERT_TRUE(native.started);
    ASSERT_FALSE(native.timed_out);
    const RunnerResult rr = run_runner("susp_spin");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code)) << describe(rr);
    EXPECT_EQ(g.out, native.out) << describe(rr);
    EXPECT_EQ(field(g, "stranded"), "1") << describe(rr);
    EXPECT_EQ(field(g, "quarantined"), "1") << describe(rr);
}

// ---- V3B-15: TrySubmitThreadpoolCallback ---------------------------------------------------------------------------

// A static import (the EXE loads), 128 submissions - half with a callback environment, half submitting another
// callback from inside the pool - every callback runs with its own context.
TEST(M11X6, TrySubmitThreadpoolCallbackMatchesNative) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        const Guest g = expect_native("tp_try");
        // The environment is ignored, as for the other pool functions: one refusal per submission that passed one.
        EXPECT_EQ(count_refusals(g, "TrySubmitThreadpoolCallback callback environment ignored"), 32u) << g.out;
    }
}

// Natively (measured) a NULL callback raises STATUS_INVALID_PARAMETER in the caller: the process ends with
// 0xC000000D before printing. The guest ends alike, with the refusal recorded.
TEST(M11X6, TrySubmitThreadpoolCallbackWithANullCallbackMatchesNative) {
    const Guest g = expect_native("tp_try_null");
    EXPECT_EQ(count_refusals(g, "TrySubmitThreadpoolCallback NULL callback"), 1u) << g.out;
}

// ---- V3A-11: WaitForThreadpoolWorkCallbacks(fCancelPendingCallbacks=TRUE) --------------------------------------------

// Callbacks that have not started are cancelled and none runs after the wait returns (600 blocking and 20 x 200
// quick callbacks); the work object is reused afterwards and every one of 20 new callbacks runs; then 32 callbacks
// that finish only when all 32 run at the same time complete (the pool's idle accounting stayed consistent).
TEST(M11X6, CancellingPendingWorkCallbacksMatchesNative) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        (void)expect_native("tp_cancel");
    }
}

#endif  // PZ_M11_X6_DIR
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x6-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
