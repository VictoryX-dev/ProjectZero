// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-E3 (verification wave 2, part A): regression tests for W2A-3 (stranded thread after
// teardown), W2A-6 (process TLS callbacks on the embedder thread), W2A-7 (nested exit), W2A-8 (abort
// exit codes) and W2A-9 (guest code after a fatal end), using the conformance guests
// tests/exec/payloads/m11/console/m11_e3_exit_app.cpp and m11_e3_tlscb_app.cpp.
//
// Every differential test states the native result it was written against (measured with the same
// EXE, Windows 11, VS 2022 /MD) next to the comparison, checks that the native run still produces
// it, and checks that the guest run through pz_m11_guest_runner produces the same output and exit
// code.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <eh.h>
#include <float.h>
#include <locale.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/guest_process.hpp"

// The test reads and restores the embedder thread's structured-exception translator; it never
// installs one of its own (C4535 would require /EHa for that).
#pragma warning(disable : 4535)

#if defined(PZ_M11_CONSOLE_DIR)

namespace {

using pz::abi::GuestExitReason;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;

const std::filesystem::path kConsoleDir{PZ_M11_CONSOLE_DIR};
constexpr const wchar_t* kExitExe = L"m11_e3_exit_app.exe";
constexpr const wchar_t* kTlsCbExe = L"m11_e3_tlscb_app.exe";

constexpr DWORD kFastFail = 0xC0000409u;        // STATUS_STACK_BUFFER_OVERRUN (__fastfail)
constexpr DWORD kAccessViolation = 0xC0000005u;
constexpr DWORD kHeapCorruption = 0xC0000374u;

struct ProcResult {
    bool started{false};
    DWORD exit_code{0};
    std::string out;
};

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

ProcResult run_process(const std::wstring& exe, const std::wstring& args) {
    ProcResult r{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return r;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE) {
        CloseHandle(rd);
        CloseHandle(wr);
        return r;
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    const std::wstring wd = kConsoleDir.wstring();
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, wd.c_str(), &si,
                        &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        CloseHandle(nul);
        return r;
    }
    CloseHandle(wr);
    CloseHandle(nul);
    r.started = true;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got != 0) {
        r.out.append(buf, got);
    }
    CloseHandle(rd);
    (void)WaitForSingleObject(pi.hProcess, 120000);
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    r.out = strip_cr(r.out);
    return r;
}

ProcResult run_native(const wchar_t* exe, const std::wstring& args) {
    return run_process((kConsoleDir / exe).wstring(), args);
}

// Environment variables for the runner, set for the lifetime of the object (inherited).
class ScopedEnv {
public:
    explicit ScopedEnv(std::vector<std::pair<const wchar_t*, std::wstring>> vars) : vars_(std::move(vars)) {
        for (const auto& [k, v] : vars_) {
            (void)SetEnvironmentVariableW(k, v.c_str());
        }
    }
    ~ScopedEnv() {
        for (const auto& [k, v] : vars_) {
            (void)SetEnvironmentVariableW(k, nullptr);
        }
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    std::vector<std::pair<const wchar_t*, std::wstring>> vars_;
};

struct GuestRun {
    ProcResult proc;
    std::string guest_out;  // lines before the RUNNER_DONE line
    std::string done_line;
    std::vector<std::string> after;  // lines after RUNNER_DONE, RUNNER_ATEXIT excluded
    int atexit_markers{0};
    bool atexit_marker_last{false};
    std::optional<std::uint32_t> code;
    std::string reason;
    std::optional<std::size_t> stranded;
};

std::string field(const std::string& line, const std::string& key) {
    const std::size_t pos = line.find(key + "=");
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t start = pos + key.size() + 1u;
    const std::size_t end = line.find(' ', start);
    return line.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

GuestRun run_guest(const wchar_t* exe, const std::wstring& args) {
    GuestRun g{};
    const std::wstring runner_args = L"\"" + kConsoleDir.wstring() + L"\" " + exe + L" " + args;
    g.proc = run_process(std::filesystem::path{PZ_M11_RUNNER}.wstring(), runner_args);
    std::istringstream is(g.proc.out);
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(is, line)) {
        lines.push_back(line);
    }
    bool seen_done = false;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string& l = lines[i];
        if (!seen_done && l.rfind("RUNNER_", 0) == 0) {
            seen_done = true;
            g.done_line = l;
            continue;
        }
        if (!seen_done) {
            g.guest_out += l;
            g.guest_out += '\n';
        } else if (l == "RUNNER_ATEXIT") {
            ++g.atexit_markers;
            g.atexit_marker_last = (i + 1u == lines.size());
        } else {
            g.after.push_back(l);
        }
    }
    if (g.done_line.rfind("RUNNER_DONE", 0) == 0) {
        g.reason = field(g.done_line, "reason");
        if (const std::string c = field(g.done_line, "code"); !c.empty()) {
            g.code = static_cast<std::uint32_t>(std::stoul(c));
        }
        if (const std::string s = field(g.done_line, "stranded"); !s.empty()) {
            g.stranded = static_cast<std::size_t>(std::stoul(s));
        }
    }
    return g;
}

std::wstring widen(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

// The native run of `args` still produces `native_out` / `native_code`, and the guest run produces
// the same output and exit code, ending only the guest (the runner itself exits 0 after its own
// atexit handler).
void expect_like_native(const std::string& args, const std::string& native_out, DWORD native_code,
                        const char* reason) {
    SCOPED_TRACE(args);
    const ProcResult native = run_native(kExitExe, widen(args));
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.out, native_out) << "native output changed";
    EXPECT_EQ(native.exit_code, native_code) << "native exit code changed";

    const GuestRun guest = run_guest(kExitExe, widen(args));
    ASSERT_TRUE(guest.proc.started);
    EXPECT_EQ(guest.proc.exit_code, 0u) << guest.proc.out;
    EXPECT_EQ(guest.guest_out, native_out) << guest.proc.out;
    ASSERT_TRUE(guest.code.has_value()) << guest.proc.out;
    EXPECT_EQ(*guest.code, native_code) << guest.proc.out;
    EXPECT_EQ(guest.reason, reason) << guest.proc.out;
    EXPECT_EQ(guest.stranded.value_or(99u), 0u) << guest.proc.out;
    EXPECT_EQ(guest.atexit_markers, 1) << guest.proc.out;
    EXPECT_TRUE(guest.atexit_marker_last) << guest.proc.out;
}

// ---- W2A-7: exit() inside an atexit handler -----------------------------------------------------

TEST(M11E3Exit, W2A7_NestedExitContinuesTheAtexitTableLikeNative) {
    // Native: h3, h2 (calls exit(5)), h1, static destructor, exit code 5.
    expect_like_native("nested_exit",
                       "main returns 0\natexit h3\natexit h2 calls exit(5)\natexit h1\nstatic dtor\n", 5u,
                       "ExitRequested");
}

// ---- W2A-8: abort / terminate / uncaught exceptions --------------------------------------------------

TEST(M11E3Exit, W2A8_AbortTerminateAndUncaughtExceptionsEndWithTheNativeCode) {
    struct Case {
        const char* mode;
        const char* line;
        const char* fls_dtor;  // what the ending thread runs natively with _CALL_REPORTFAULT cleared
    };
    const Case kCases[] = {
        {"abort", "calls abort\n", "fls callback main\nthread_local dtor main\n"},
        {"terminate", "calls std::terminate\n", "fls callback main\nthread_local dtor main\n"},
        {"throw_main", "throws\n", "fls callback main\nthread_local dtor main\n"},
        {"throw_worker", "throws\n", "fls callback worker\nthread_local dtor worker\n"},
        {"abort_worker", "calls abort\n", "fls callback worker\nthread_local dtor worker\n"},
    };
    for (const auto& c : kCases) {
        // Native default (_CALL_REPORTFAULT set): __fastfail(FAST_FAIL_FATAL_APP_EXIT), 0xC0000409,
        // no guest code runs after the call (no FLS callback, thread_local destructor or atexit).
        expect_like_native(c.mode, c.line, kFastFail, "AbortOrTerminate");
        // Native with _set_abort_behavior(0, _CALL_REPORTFAULT): _exit(3); the ending thread gets
        // its FLS callbacks and DLL_PROCESS_DETACH (thread_local destructors), no atexit handler.
        expect_like_native(std::string{c.mode} + " noreport", std::string{c.line} + c.fls_dtor, 3u,
                           "AbortOrTerminate");
    }
}

// ---- W2A-9: no guest code after a fatal end ---------------------------------------------------------

TEST(M11E3Exit, W2A9_NoGuestCodeRunsAfterAFatalEnd) {
    // Native: none of the armed FLS callbacks, thread_local destructors or atexit handlers runs.
    expect_like_native("fault_main", "faults\n", kAccessViolation, "UnhandledFault");
    expect_like_native("fault_worker", "faults\n", kAccessViolation, "UnhandledFault");
    expect_like_native("terminate_process", "calls TerminateProcess(self, 11)\n", 11u, "AbortOrTerminate");
    expect_like_native("heap_corrupt", "frees a pointer that is not a heap block\n", kHeapCorruption,
                       "UnhandledFault");
    // A thread_local destructor that faults during exit() runs once; the process dies of the fault.
    expect_like_native("tl_fault", "main returns 0\nthread_local dtor main\n", kAccessViolation, "UnhandledFault");
    // An FLS callback that faults at thread exit ends the process; the thread's DLL_THREAD_DETACH
    // (its thread_local destructor) never runs.
    expect_like_native("fls_fault_worker", "worker returns\nfls callback worker\n", kAccessViolation,
                       "UnhandledFault");
}

TEST(M11E3Exit, W2A9_ThreadsEndedByAnotherThreadsExitRunNoDestructors) {
    // Native: the worker that calls exit() runs its thread_local destructor (exit's TLS callback),
    // the atexit handler, the static destructor and - at ExitProcess - its FLS callback. The main
    // thread (blocked in Sleep / WaitForSingleObject / join) is killed: nothing runs for it.
    const std::string out =
        "worker calls exit\nthread_local dtor worker\natexit handler\nstatic dtor\nfls callback worker\n";
    expect_like_native("exit_worker_sleep", out, 23u, "ExitRequested");
    expect_like_native("exit_worker_wfso", out, 24u, "ExitRequested");
    expect_like_native("exit_worker_join", out, 25u, "ExitRequested");
}

TEST(M11E3Exit, W2A9_NonFatalEndsRunTheEndingThreadsCallbacksInNativeOrder) {
    // exit(): thread_local destructor, atexit table, static destructor, then (ExitProcess) the FLS
    // callback of the exiting thread.
    expect_like_native("tl_order", "main returns 0\nthread_local dtor main\natexit handler\nstatic dtor\nfls callback main\n",
                       0u, "ExitRequested");
    // ExitProcess / _exit / quick_exit: no atexit table; the calling thread's FLS callback, then
    // DLL_PROCESS_DETACH (__dyn_tls_dtor runs its thread_local destructor).
    expect_like_native("exitprocess", "calls ExitProcess(41)\nfls callback main\nthread_local dtor main\n", 41u,
                       "ExitRequested");
    expect_like_native("_exit", "calls _exit(7)\nfls callback main\nthread_local dtor main\n", 7u, "ExitRequested");
    expect_like_native("quick_exit",
                       "calls quick_exit(4)\nat_quick_exit handler\nfls callback main\nthread_local dtor main\n", 4u,
                       "ExitRequested");
}

TEST(M11E3Exit, W2A9_FaultInATlsDetachCallbackIsSwallowedLikeNative) {
    // Native: at thread exit the FLS callback runs first, then DLL_THREAD_DETACH; the fault in the
    // thread_local destructor (inside the TLS callback) is swallowed by the loader and the process
    // carries on and exits 0.
    expect_like_native("tl_fault_worker",
                       "worker returns\nfls callback worker\nthread_local dtor worker\nmain after join\nstatic dtor\n", 0u,
                       "ExitRequested");
}

// ---- W2A-3: a stranded guest thread after teardown ---------------------------------------------------

// `late_line`: the line the stranded worker tries to print after the teardown. Natively it never
// appears (measured, release /MD: main's return ends the process 50 ms in, while the worker still
// spins; output "main returns 0 with a busy worker that prints later\nstatic dtor\n", exit 0), and
// the guest must not print it either: the worker's next runtime call after the guest process ended
// is a cancellation point that ends the worker, so nothing of the dead guest reaches the host's
// output.
void expect_quarantined_host_survives(const char* mode, const char* late_line) {
    SCOPED_TRACE(mode);
    // The worker spins for 3 s (no cancellation point); the drain window is 300 ms, so the worker is
    // stranded. The runner then sleeps 6 s after the teardown while the worker runs on to its print /
    // frees and ends, then uses its own streams and tries a second guest.
    ScopedEnv env({{L"PZ_M11_RUNNER_EPILOGUE", L"1"},
                   {L"PZ_M11_RUNNER_DRAIN_MS", L"300"},
                   {L"PZ_M11_RUNNER_SLEEP_AFTER", L"6000"},
                   {L"PZ_M11_RUNNER_SECOND", kExitExe},
                   {L"PZ_M11_RUNNER_SECOND_ARG", L"tl_order"}});
    const GuestRun g = run_guest(kExitExe, widen(std::string{mode} + " 3000"));
    ASSERT_TRUE(g.proc.started);
    // The host process survived (it did not die of 0xC0000409 or anything else).
    EXPECT_EQ(g.proc.exit_code, 0u) << g.proc.out;
    EXPECT_EQ(g.reason, "ExitRequested") << g.proc.out;
    EXPECT_EQ(g.code.value_or(99u), 0u) << g.proc.out;
    EXPECT_EQ(g.stranded.value_or(0u), 1u) << g.proc.out;
    // The guest process was quarantined (GuestExitStatus::quarantined, host-wide record).
    ASSERT_FALSE(g.after.empty()) << g.proc.out;
    EXPECT_EQ(g.after.front(), "RUNNER_QUARANTINED stranded=1 host=1") << g.proc.out;
    // The stranded thread ran on after the teardown and ended there: no guest thread is left once the
    // runner's 6 s sleep is over.
    bool after_sleep_seen = false;
    for (const auto& l : g.after) {
        if (l.rfind("RUNNER_AFTER_SLEEP ", 0) == 0) {
            after_sleep_seen = true;
            EXPECT_EQ(l, "RUNNER_AFTER_SLEEP active=0") << g.proc.out;
        }
    }
    EXPECT_TRUE(after_sleep_seen) << g.proc.out;
    // Its late print never reached any output, as natively.
    if (late_line != nullptr) {
        EXPECT_EQ(g.proc.out.find(late_line), std::string::npos) << g.proc.out;
    }
    // The host's own C and C++ streams still work...
    auto has = [&g](const std::string& s) {
        for (const auto& l : g.after) {
            if (l == s) {
                return true;
            }
        }
        return false;
    };
    EXPECT_TRUE(has("HOST_PRINTF after-teardown")) << g.proc.out;
    EXPECT_TRUE(has("HOST_STDERR after-teardown")) << g.proc.out;
    EXPECT_TRUE(has("HOST_STDOUT_MODE text")) << g.proc.out;
    EXPECT_TRUE(has("HOST_COUT 255 1234567 1.5")) << g.proc.out;
    // ...and a second guest process is refused with an explicit error naming the cause.
    bool second_refused = false;
    for (const auto& l : g.after) {
        if (l.rfind("HOST_SECOND create-failed ", 0) == 0) {
            second_refused = l.find("1 stranded thread") != std::string::npos;
        }
    }
    EXPECT_TRUE(second_refused) << g.proc.out;
    EXPECT_EQ(g.atexit_markers, 1) << g.proc.out;
    EXPECT_TRUE(g.atexit_marker_last) << g.proc.out;
}

TEST(M11E3Exit, W2A3_StrandedThreadThatPrintsAfterTeardownDoesNotCrashTheHost) {
    expect_quarantined_host_survives("late_print", "late worker prints after 3000 ms");
}

TEST(M11E3Exit, W2A3_StrandedThreadThatFreesAfterTeardownDoesNotCrashTheHost) {
    expect_quarantined_host_survives("late_free", nullptr);
}

// ---- W2A-6: process-attach TLS callbacks ------------------------------------------------------------

TEST(M11E3Exit, W2A6_TlsCallbacksMatchNative) {
    // Native: DLL_PROCESS_ATTACH on the main thread before main(), which sees the thread_local the
    // callback set, its per-thread locale mode and its translator (the startup code resets the
    // rounding mode); a worker gets THREAD_ATTACH / THREAD_DETACH; DLL_PROCESS_DETACH runs on the
    // main thread (it called exit()).
    const std::string head =
        "tls callback PROCESS_ATTACH on attach-thread\nattach calls=1 on_main=1\nthread_local set by callback=42\n"
        "rounding down=0\nper-thread locale=1\nse translator is ours=1\n";
    const std::string tail = "main returns 0\ntls callback PROCESS_DETACH on attach-thread\n";
    const std::pair<const wchar_t*, std::string> kCases[] = {
        {L"run", head + tail},
        {L"worker", head + "tls callback THREAD_ATTACH on other\nworker thread_local=0\ntls callback THREAD_DETACH on other\n" +
                        tail},
    };
    for (const auto& [args, expected] : kCases) {
        const ProcResult native = run_native(kTlsCbExe, args);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.out, expected) << "native output changed";
        EXPECT_EQ(native.exit_code, 0u);
        const GuestRun guest = run_guest(kTlsCbExe, args);
        EXPECT_EQ(guest.proc.exit_code, 0u) << guest.proc.out;
        EXPECT_EQ(guest.guest_out, expected) << guest.proc.out;
        EXPECT_EQ(guest.code.value_or(99u), 0u) << guest.proc.out;
    }
}

struct ThreadCrtState {
    unsigned int control_word{0};
    int locale_mode{0};
    _se_translator_function translator{nullptr};
    bool operator==(const ThreadCrtState&) const = default;
};

ThreadCrtState capture_thread_crt_state() {
    ThreadCrtState s{};
    (void)_controlfp_s(&s.control_word, 0, 0);
    s.locale_mode = _configthreadlocale(0);
    s.translator = _set_se_translator(nullptr);
    (void)_set_se_translator(s.translator);
    return s;
}

void restore_thread_crt_state(const ThreadCrtState& s) {
    unsigned int cw = 0;
    (void)_controlfp_s(&cw, s.control_word, _MCW_RC | _MCW_DN | _MCW_EM);
    (void)_configthreadlocale(s.locale_mode == _ENABLE_PER_THREAD_LOCALE ? _ENABLE_PER_THREAD_LOCALE
                                                                         : _DISABLE_PER_THREAD_LOCALE);
    (void)_set_se_translator(s.translator);
}

TEST(M11E3Exit, W2A6_TlsCallbacksLeaveTheEmbedderThreadUntouched) {
    const ThreadCrtState before = capture_thread_crt_state();
    {
        GuestProcessConfig cfg{};
        cfg.host_package_root = kConsoleDir;
        cfg.exe_relative_path = kTlsCbExe;
        cfg.arguments = {L"worker"};
        auto gp = GuestProcess::create(std::move(cfg));
        ASSERT_TRUE(gp.has_value()) << gp.error().message;
        ASSERT_TRUE((*gp)->load().has_value());
        EXPECT_EQ(capture_thread_crt_state(), before) << "load() changed the embedder thread's CRT state";
        auto st = (*gp)->run();
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st->reason, GuestExitReason::ExitRequested);
        EXPECT_EQ(st->exit_code, 0u);
        EXPECT_FALSE(st->quarantined);
        // G3 evidence: DLL_PROCESS_ATTACH ran on the guest main thread, DLL_PROCESS_DETACH on the
        // thread that ended the process (main: it returned from main(), the CRT called exit()).
        const pz::abi::GuestRunFacts f = (*gp)->run_facts();
        EXPECT_TRUE(f.tls_callbacks_observable);
        EXPECT_GE(f.tls_callbacks_in_image, 1u);
        EXPECT_EQ(f.tls_process_attach_callbacks_run, f.tls_callbacks_in_image);
        EXPECT_EQ(f.tls_process_attach_host_thread_id, f.main_thread_host_id);
        EXPECT_NE(f.tls_process_attach_host_thread_id, f.embedder_thread_host_id);
        EXPECT_NE(f.tls_process_attach_host_thread_id, 0u);
        EXPECT_EQ(f.tls_process_detach_callbacks_run, f.tls_callbacks_in_image);
        EXPECT_EQ(f.tls_process_detach_host_thread_id, f.main_thread_host_id);
        EXPECT_EQ(f.tls_detach_callback_faults, 0u);
        EXPECT_FALSE(f.quarantined);
        (*gp)->teardown();
        EXPECT_EQ(capture_thread_crt_state(), before) << "teardown() changed the embedder thread's CRT state";
    }
    const ThreadCrtState after = capture_thread_crt_state();
    EXPECT_EQ(after.control_word, before.control_word);
    EXPECT_EQ(after.locale_mode, before.locale_mode);
    EXPECT_EQ(after.translator, before.translator);
    restore_thread_crt_state(before);  // keep later tests on this thread independent of a failure
}

}  // namespace

#endif  // PZ_M11_CONSOLE_DIR
