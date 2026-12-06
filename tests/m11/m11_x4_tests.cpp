// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X4: differential tests (native vs guest) for the verification-wave-3 leftovers of the private
// runtime (ADR-062):
//   - a thread that does not own the guest's exit, blocked inside its own thread-exit phase (an FLS callback, a
//     thread_local destructor run by the EXE's static-TLS DLL_THREAD_DETACH), ends once the exit began instead
//     of stranding (matrix case locale_worker_exit);
//   - the fast-fail fallback of the runtime code compiled into the EXE records its original condition (V3B-9),
//     while the crash-reporter pattern (probe PF_FASTFAIL_AVAILABLE, report through UnhandledExceptionFilter,
//     carry on) is not taken for one;
//   - an exit from the EXE's static-TLS DLL_PROCESS_ATTACH callback leaves the attach facts recorded.
// The harness follows tests/m11/m11_x3_tests.cpp; the guest is tests/exec/payloads/m11/x4/m11_x4_app.cpp.
// Guests run in a child process of this executable (the runner), never inside the gtest process. The guest
// statically imports the INIT_ONCE functions, which only the private runtime provides, so every guest runs on it.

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

constexpr const wchar_t* kExe = L"m11_x4_app.exe";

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

InProc run_inproc(const fs::path& dir, const std::vector<std::wstring>& args) {
    InProc g{};
    static unsigned seq = 0;
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x4_" + std::to_string(GetCurrentProcessId()) + "_" +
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
        cfg.timeout = std::chrono::seconds{60};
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
    char buf[768];
    (void)std::snprintf(
        buf, sizeof(buf),
        "GUEST_END %d loaded=%d reason=%s code=%u stranded=%zu quarantined=%d refusals=%llu ffcond=0x%08X "
        "tls_in_image=%u tls_attach_run=%u tls_attach_main=%d ms=%llu",
        n, g.loaded ? 1 : 0, std::string{pz::abi::to_string(g.status.reason)}.c_str(), g.status.exit_code,
        g.status.stranded_threads, g.status.quarantined ? 1 : 0,
        static_cast<unsigned long long>(g.facts.refusals_total), g.status.fast_fail_condition,
        g.facts.tls_callbacks_in_image, g.facts.tls_process_attach_callbacks_run,
        g.facts.tls_process_attach_host_thread_id != 0u &&
                g.facts.tls_process_attach_host_thread_id == g.facts.main_thread_host_id
            ? 1
            : 0,
        static_cast<unsigned long long>(g.ms));
    out_line(buf);
    if (!g.loaded) {
        out_line("GUEST_LOAD_ERROR " + g.load_error);
    }
    for (const auto& r : g.facts.refusals) {
        out_line("GUEST_REFUSAL " + r.module + " " + r.function + " " + r.detail);
    }
}

int runner_main(int argc, wchar_t** argv) {
    // argv: <self> --x4-runner <dir> [guest args...]; then a second guest ("ok") in the same host.
    if (argc < 3) {
        return 3;
    }
    const fs::path dir = argv[2];
    std::vector<std::wstring> args;
    for (int i = 3; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    report(1, run_inproc(dir, args));
    report(2, run_inproc(dir, {L"ok"}));
    return 0;
}

// ==== Test side ===============================================================================================

#if defined(PZ_M11_X4_DIR)

const fs::path kDir{PZ_M11_X4_DIR};

struct Proc {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    std::string out;
    ULONGLONG ms{0};
};

// Runs `exe args` with standard output and error on one pipe and standard input on NUL. The process is ended
// (timed_out) after limit_ms; with `settle` given, also `settle_ms` after its output first contained `settle`
// (a hang is only concluded once the process demonstrably got there, however slowly a loaded host started it).
Proc run_process(const std::wstring& exe, const std::wstring& args, const fs::path& cwd, DWORD limit_ms,
                 const std::string& settle = {}, DWORD settle_ms = 0) {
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
    ULONGLONG settled_at = 0;
    for (;;) {
        if (!settle.empty() && settled_at == 0 && r.out.find(settle) != std::string::npos) {
            settled_at = GetTickCount64();
        }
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
        if (GetTickCount64() - t0 > limit_ms || (settled_at != 0 && GetTickCount64() - settled_at > settle_ms)) {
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
    std::string diag;
};

RunnerResult run_runner(const std::string& guest_args) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(), L"--x4-runner \"" + kDir.wstring() + L"\" " + widen(guest_args), kDir, 180000);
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
    rr.diag = guest_args + ": runner exit=" + std::to_string(rr.proc.exit_code) + " output:\n" + rr.proc.out;
    return rr;
}

std::string field(const Guest& g, const char* k) {
    const auto it = g.end.find(k);
    return it != g.end.end() ? it->second : std::string{"<missing>"};
}

std::string hex8(std::uint32_t v) {
    char b[16];
    (void)std::snprintf(b, sizeof(b), "0x%08X", v);
    return b;
}

// The first guest loaded and nothing was stranded or quarantined; a second guest ran in the same host.
// Returns the first guest (empty on a runner failure, which is reported).
Guest expect_clean_runner(const RunnerResult& rr) {
    if (rr.guests.size() < 2u) {
        ADD_FAILURE() << rr.diag;
        return {};
    }
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "loaded"), "1") << g.load_error << "\n" << rr.diag;
    EXPECT_EQ(field(g, "stranded"), "0") << rr.diag;
    EXPECT_EQ(field(g, "quarantined"), "0") << rr.diag;
    EXPECT_EQ(field(rr.guests[1], "code"), "0") << rr.diag;
    EXPECT_EQ(rr.guests[1].out, "ok\n") << rr.diag;
    EXPECT_EQ(rr.proc.exit_code, 0u) << rr.diag;
    return g;
}

// The guest's output and exit code equal the native run's (see expect_clean_runner for the rest).
Guest expect_native(const std::string& args) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 60000);
    EXPECT_TRUE(native.started);
    EXPECT_FALSE(native.timed_out) << args;
    const RunnerResult rr = run_runner(args);
    const Guest g = expect_clean_runner(rr);
    EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code)) << args << ": native exit " << native.exit_code
                                                                   << "\n" << rr.diag;
    EXPECT_EQ(g.out, native.out) << args << " - native output:\n" << native.out << "\n" << rr.diag;
    return g;
}

// ---- Item 1: a non-owner thread blocked inside its own thread-exit phase -----------------------------------------

constexpr const char* kKinds[] = {"cs", "srw", "mutex", "cv", "sleep", "wait", "once"};

struct Route {
    const char* arg;
    unsigned code;
    const char* line;
};
constexpr Route kRoutes[] = {
    {"ret", 43u, "main returns 43"},
    {"exit", 42u, "main calls exit(42)"},
    {"exitprocess", 41u, "main calls ExitProcess(41)"},
};

// A worker blocks in its FLS callback (natively that runs before the loader's DLL_THREAD_DETACH and outside
// the loader lock) on a lock the main thread holds, in a wait nobody satisfies, or on an INIT_ONCE the main thread
// never completes; the main thread ends the process. Natively the process ends at once with the main thread's
// code. The guest does the same: the worker's callback ends at its cancellation point, the rest of its exit
// phase is skipped, nothing strands. Each case is repeated so a timing-dependent strand would show.
TEST(M11X4, WorkerBlockedInItsFlsCallbackAtExitEndsLikeNative) {
    for (int rep = 0; rep < 2; ++rep) {
        for (const char* kind : kKinds) {
            for (const Route& r : kRoutes) {
                const Guest g = expect_native(std::string{"exit_cb fls "} + kind + " " + r.arg);
                EXPECT_EQ(field(g, "code"), std::to_string(r.code)) << kind << " " << r.arg;
                EXPECT_EQ(field(g, "reason"), "ExitRequested") << kind << " " << r.arg;
            }
        }
    }
}

// The same with the worker blocked in the destructor of its thread_local object, which the EXE's static-TLS
// DLL_THREAD_DETACH callback runs. Measured natively (Windows 11, this payload): the process never ends - the
// worker blocks while it holds the loader lock and the exiting main thread waits for that lock (a deadlock; the
// test ends the native process 3 s after main announced its exit). The guest cannot reproduce a hang the host would have to
// kill; it ends promptly with the main thread's code and the native output, and nothing strands. When the
// native process does end (another Windows build), the guest must match it exactly instead.
TEST(M11X4, WorkerBlockedInItsThreadLocalDestructorAtExitEndsPromptly) {
    for (const char* kind : kKinds) {
        for (const Route& r : kRoutes) {
            const std::string args = std::string{"exit_cb tl "} + kind + " " + r.arg;
            // Natively ended 3 s after main announced its exit (or after 60 s without it).
            const Proc native =
                run_process((kDir / kExe).wstring(), widen(args), kDir, 60000, std::string{r.line} + "\n", 3000);
            ASSERT_TRUE(native.started);
            const RunnerResult rr = run_runner(args);
            const Guest g = expect_clean_runner(rr);
            EXPECT_EQ(field(g, "reason"), "ExitRequested") << rr.diag;
            EXPECT_EQ(field(g, "code"), std::to_string(r.code)) << rr.diag;
            EXPECT_EQ(g.out, native.out) << args << " - native output:\n" << native.out << "\n" << rr.diag;
            if (!native.timed_out) {
                EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code)) << rr.diag;
            } else {
                const std::string expected = std::string{"worker returns from its entry\n"} +
                                             "worker thread_local destructor blocks (" + kind + ")\n" + r.line + "\n";
                EXPECT_EQ(native.out, expected) << args;
            }
        }
    }
}

// ---- Item 2: the fast-fail fallback of the runtime code compiled into the EXE (V3B-9) ----------------------------

// The guest's output equals the native run's except the answer to the PF_FASTFAIL_AVAILABLE probe: the private
// runtime reports the feature absent (a fast-fail cannot be intercepted in-process), natively it is present.
std::string with_probe_answer(std::string out, int answer) {
    const std::string key = "probe PF_FASTFAIL_AVAILABLE=";
    if (const std::size_t p = out.find(key); p != std::string::npos && p + key.size() < out.size()) {
        out[p + key.size()] = static_cast<char>('0' + answer);
    }
    return out;
}

// The crash-reporter pattern is not a fast-fail: the EXE probes PF_FASTFAIL_AVAILABLE itself, then reports an
// exception from its own __except filter through UnhandledExceptionFilter - an access violation, a raised
// non-continuable STATUS_STACK_BUFFER_OVERRUN record with one parameter, and the same after it took its own
// top-level filter away again - and carries on. Natively it carries on and returns 0; so must the guest, with no
// fast-fail condition recorded.
TEST(M11X4, CrashReporterPatternIsNotTakenForAFastFail) {
    for (const char* how : {"av", "raise", "raise_nofilter"}) {
        const std::string args = std::string{"ff_reporter "} + how;
        const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 60000);
        ASSERT_TRUE(native.started);
        ASSERT_FALSE(native.timed_out) << args;
        EXPECT_EQ(native.exit_code, 0u) << args << "\n" << native.out;
        EXPECT_NE(native.out.find("probe PF_FASTFAIL_AVAILABLE=1\n"), std::string::npos) << native.out;
        const RunnerResult rr = run_runner(args);
        const Guest g = expect_clean_runner(rr);
        EXPECT_EQ(field(g, "code"), "0") << rr.diag;
        EXPECT_EQ(field(g, "reason"), "ExitRequested") << rr.diag;
        EXPECT_EQ(field(g, "ffcond"), hex8(0u)) << rr.diag;
        EXPECT_EQ(g.out, with_probe_answer(native.out, 0)) << args << " - native output:\n" << native.out << "\n"
                                                           << rr.diag;
    }
}

// The runtime code compiled into the EXE fast-fails (/GS cookie check, range check, __scrt_fastfail). Natively
// the process ends with STATUS_STACK_BUFFER_OVERRUN; the guest ends AbortOrTerminate with that status and keeps
// the condition the fallback reported (0xC0000409 for /GS and the range check, STATUS_FATAL_APP_EXIT for
// __scrt_fastfail).
TEST(M11X4, ExeRuntimeFastFailRecordsTheOriginalCondition) {
    struct Case {
        const char* how;
        std::uint32_t condition;
    };
    for (const Case& c : {Case{"gs", 0xC0000409u}, Case{"range", 0xC0000409u}, Case{"scrt", 0x40000015u}}) {
        const std::string args = std::string{"ff_exe "} + c.how;
        const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 60000);
        ASSERT_TRUE(native.started);
        ASSERT_FALSE(native.timed_out) << args;
        EXPECT_EQ(native.exit_code, 0xC0000409u) << args << "\n" << native.out;
        const RunnerResult rr = run_runner(args);
        const Guest g = expect_clean_runner(rr);
        EXPECT_EQ(field(g, "reason"), "AbortOrTerminate") << rr.diag;
        EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code)) << rr.diag;
        EXPECT_EQ(field(g, "ffcond"), hex8(c.condition)) << rr.diag;
        EXPECT_EQ(g.out, native.out) << args << " - native output:\n" << native.out << "\n" << rr.diag;
    }
}

// ---- Item 4: an exit from the EXE's static-TLS DLL_PROCESS_ATTACH callback ---------------------------------------

// The EXE's last static-TLS callback calls ExitProcess(6) while it receives DLL_PROCESS_ATTACH. Natively the
// process ends with 6 and the callback still receives DLL_PROCESS_DETACH. The guest matches, and the attach facts
// say that every callback of the image ran its DLL_PROCESS_ATTACH on the guest main thread.
TEST(M11X4, ExitFromTheTlsProcessAttachCallbackRecordsTheAttachFacts) {
    for (int rep = 0; rep < 3; ++rep) {
        const Guest g = expect_native("tls_attach_exit");
        EXPECT_EQ(field(g, "code"), "6");
        EXPECT_NE(field(g, "tls_in_image"), "0");
        EXPECT_EQ(field(g, "tls_attach_run"), field(g, "tls_in_image"));
        EXPECT_EQ(field(g, "tls_attach_main"), "1");
    }
}

#endif  // PZ_M11_X4_DIR

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x4-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
