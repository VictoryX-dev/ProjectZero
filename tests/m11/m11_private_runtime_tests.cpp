// SPDX-License-Identifier: GPL-3.0-or-later
// Private runtime instance (ADR-062), package R3: regression tests for the guest-private Microsoft
// C/C++ runtime (the only runtime mode), using the guest tests/exec/payloads/m11/console/m11_private_runtime_app.cpp
// and m11_e3_exit_app.cpp. Package L1 adds a loader test (TLS callback order).
//
// Guests never run inside the gtest process: this executable re-launches itself as the runner
// ("--pz-private-runner <inventory.tsv> <package dir> <exe> [args...]"), which runs one guest, attaches a
// provider that writes "HOST_EXIT_BEGIN" to standard output from
// AbiProvider::on_guest_exit_begin, writes the private runtime's inventory (its DllMain lifecycle
// counters) and prints:
//   RUNNER_DONE reason=<r> code=<c> stranded=<n>
//   RUNNER_LIFECYCLE thread_attach=<n> thread_detach=<n> process_detach=<delivered|skipped|not-reached>
//
// Every differential test states the native output it was written against (Windows 11, VS 2022 /MD),
// checks that the native run still produces it, and compares the guest run with it.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/guest_process.hpp"

namespace {

constexpr const char* kRunnerFlag = "--pz-private-runner";

// ---- Runner (child process) --------------------------------------------------------------------------

void host_line(const char* s) {
    DWORD written = 0;
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, static_cast<DWORD>(std::strlen(s)), &written, nullptr);
}

// Marks the exit begin in the shared standard output, so its position relative to the guest's own
// exit-phase output is exact (the guest's standard handles are duplicates of the runner's).
class ExitBeginProbe final : public pz::abi::AbiProvider {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "r3_exit_begin_probe"; }
    [[nodiscard]] pz::core::Status attach(const pz::abi::AbiProviderContext&) noexcept override { return {}; }
    void on_guest_process_exit() noexcept override {}
    void on_guest_exit_begin() noexcept override { host_line("HOST_EXIT_BEGIN\n"); }
};

std::string lifecycle_from_inventory(const std::filesystem::path& tsv) {
    std::ifstream in(tsv, std::ios::binary);
    std::string line;
    std::string attach = "?";
    std::string detach = "?";
    std::string process = "?";
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("lifecycle\t", 0) != 0) {
            continue;
        }
        const std::size_t a = line.find('\t', 10u);
        if (a == std::string::npos) {
            continue;
        }
        const std::string key = line.substr(10u, a - 10u);
        const std::string value = line.substr(a + 1u);
        if (key == "thread_attach") {
            attach = value;
        } else if (key == "thread_detach") {
            detach = value;
        } else if (key == "process_detach") {
            process = value;
        }
    }
    return "RUNNER_LIFECYCLE thread_attach=" + attach + " thread_detach=" + detach + " process_detach=" + process;
}

int run_as_runner(int argc, wchar_t** argv) {
    // argv: <self> --pz-private-runner <inventory.tsv> <package dir> <exe> [args...]
    if (argc < 5) {
        return 3;
    }
    const std::filesystem::path inventory{argv[2]};
    ExitBeginProbe probe;
    pz::abi::GuestProcessConfig cfg{};
    cfg.host_package_root = argv[3];
    cfg.exe_relative_path = argv[4];
    for (int i = 5; i < argc; ++i) {
        cfg.arguments.emplace_back(argv[i]);
    }
    cfg.private_runtime_inventory = inventory;
    cfg.providers.push_back(&probe);
    cfg.timeout = std::chrono::seconds{60};
    auto gp = pz::abi::GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        std::printf("RUNNER_CREATE_ERROR %s\n", std::string{gp.error().message}.c_str());
        std::fflush(stdout);
        return 2;
    }
    auto loaded = (*gp)->load();
    if (!loaded.has_value()) {
        std::printf("RUNNER_LOAD_ERROR module=%s symbol=%s detail=%s\n", loaded.error().module.c_str(),
                    loaded.error().symbol.c_str(), loaded.error().detail.c_str());
        std::fflush(stdout);
        return 2;
    }
    auto status = (*gp)->run();
    (*gp)->teardown();
    if (!status.has_value()) {
        std::printf("RUNNER_RUN_ERROR %s\n", std::string{status.error().message}.c_str());
        std::fflush(stdout);
        return 2;
    }
    std::printf("RUNNER_DONE reason=%s code=%u stranded=%zu\n", std::string{pz::abi::to_string(status->reason)}.c_str(),
                status->exit_code, status->stranded_threads);
    std::printf("%s\n", lifecycle_from_inventory(inventory).c_str());
    std::fflush(stdout);
    std::error_code ec;
    std::filesystem::remove(inventory, ec);
    return 0;
}

// ---- Test side -------------------------------------------------------------------------------------------

#if defined(PZ_M11_CONSOLE_DIR)

const std::filesystem::path kConsoleDir{PZ_M11_CONSOLE_DIR};
constexpr const wchar_t* kApp = L"m11_private_runtime_app.exe";
constexpr const wchar_t* kExitApp = L"m11_e3_exit_app.exe";

struct ProcResult {
    bool started{false};
    DWORD exit_code{0};
    std::string out;
};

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
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, wd.c_str(), &si, &pi)) {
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
    (void)WaitForSingleObject(pi.hProcess, 180000);
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::string o;
    for (const char c : r.out) {
        if (c != '\r') {
            o.push_back(c);
        }
    }
    r.out = std::move(o);
    return r;
}

std::wstring widen(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

ProcResult run_native(const wchar_t* exe, const std::string& args) {
    return run_process((kConsoleDir / exe).wstring(), widen(args));
}

std::wstring self_path() {
    std::wstring p(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, p.data(), static_cast<DWORD>(p.size()));
    p.resize(n);
    return p;
}

std::string field(const std::string& line, const std::string& key) {
    const std::size_t pos = line.find(key + "=");
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t start = pos + key.size() + 1u;
    const std::size_t end = line.find(' ', start);
    return line.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

struct GuestRun {
    ProcResult proc;
    std::string guest_out;  // every line before RUNNER_DONE (HOST_EXIT_BEGIN included)
    std::string reason;
    std::optional<std::uint32_t> code;
    std::optional<std::size_t> stranded;
    std::string thread_attach;
    std::string thread_detach;
    std::string process_detach;
};

GuestRun run_guest(const wchar_t* exe, const std::string& args) {
    static std::atomic<unsigned> seq{0};
    const std::filesystem::path tsv =
        std::filesystem::temp_directory_path() /
        ("pz_r3_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(seq.fetch_add(1u)) + ".tsv");
    GuestRun g{};
    const std::wstring runner_args = widen(kRunnerFlag) + L" \"" +
                                     tsv.wstring() + L"\" \"" + kConsoleDir.wstring() + L"\" " + exe + L" " +
                                     widen(args);
    g.proc = run_process(self_path(), runner_args);
    std::error_code ec;
    std::filesystem::remove(tsv, ec);
    std::istringstream is(g.proc.out);
    std::string line;
    bool done = false;
    while (std::getline(is, line)) {
        if (line.rfind("RUNNER_DONE", 0) == 0) {
            done = true;
            g.reason = field(line, "reason");
            if (const std::string c = field(line, "code"); !c.empty()) {
                g.code = static_cast<std::uint32_t>(std::stoul(c));
            }
            if (const std::string s = field(line, "stranded"); !s.empty()) {
                g.stranded = static_cast<std::size_t>(std::stoul(s));
            }
        } else if (line.rfind("RUNNER_LIFECYCLE", 0) == 0) {
            g.thread_attach = field(line, "thread_attach");
            g.thread_detach = field(line, "thread_detach");
            g.process_detach = field(line, "process_detach");
        } else if (!done) {
            g.guest_out += line;
            g.guest_out += '\n';
        }
    }
    return g;
}

std::string without_exit_begin(const std::string& s) {
    std::istringstream is(s);
    std::string line;
    std::string o;
    while (std::getline(is, line)) {
        if (line != "HOST_EXIT_BEGIN") {
            o += line;
            o += '\n';
        }
    }
    return o;
}

// ---- Task 1: the exit begin precedes every exit callback, on every normal route, exactly once -----

TEST(M11PrivateRuntime, ExitBeginIsSignalledOnceBeforeAnyExitCallbackOnEveryNormalRoute) {
    struct Case {
        const char* route;
        const char* announce;  // the guest's last line before its exit begins
        const char* native_after;  // what natively follows that line
        DWORD code;
    };
    // Native: exit() and the return from main run the thread_local destructor, the atexit table and the
    // static destructors; quick_exit runs only the at_quick_exit table; _exit / _Exit / ExitProcess run
    // none of them, and the thread_local destructor then runs from DLL_PROCESS_DETACH.
    const Case kCases[] = {
        {"return", "main returns 9", "thread_local dtor main\natexit handler runs\nstatic dtor runs\n", 9u},
        {"exit", "calls exit(10)", "thread_local dtor main\natexit handler runs\nstatic dtor runs\n", 10u},
        {"quick_exit", "calls quick_exit(11)", "at_quick_exit handler runs\nthread_local dtor main\n", 11u},
        {"_exit", "calls _exit(12)", "thread_local dtor main\n", 12u},
        {"_Exit", "calls _Exit(13)", "thread_local dtor main\n", 13u},
        {"exitprocess", "calls ExitProcess(14)", "thread_local dtor main\n", 14u},
        {"exit_worker", "worker calls exit(15)", "thread_local dtor worker\natexit handler runs\nstatic dtor runs\n", 15u},
    };
    for (const Case& c : kCases) {
        const std::string args = std::string{"exit_route "} + c.route;
        SCOPED_TRACE(args);
        const std::string native_out = std::string{c.announce} + "\n" + c.native_after;
        const ProcResult native = run_native(kApp, args);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.out, native_out) << "native output changed";
        EXPECT_EQ(native.exit_code, c.code) << "native exit code changed";

        const GuestRun g = run_guest(kApp, args);
        ASSERT_TRUE(g.proc.started);
        EXPECT_EQ(g.proc.exit_code, 0u) << g.proc.out;
        // Exactly one exit begin, directly after the line that announces the end: before the
        // thread_local destructor, the atexit / at_quick_exit table and the static destructors.
        EXPECT_EQ(g.guest_out, std::string{c.announce} + "\nHOST_EXIT_BEGIN\n" + c.native_after) << g.proc.out;
        EXPECT_EQ(without_exit_begin(g.guest_out), native_out) << g.proc.out;
        EXPECT_EQ(g.reason, "ExitRequested") << g.proc.out;
        EXPECT_EQ(g.code.value_or(0xFFFFFFFFu), c.code) << g.proc.out;
        EXPECT_EQ(g.stranded.value_or(99u), 0u) << g.proc.out;
    }
}

// ---- Task 4: abort with fault reporting cleared ends as an abort -----------------------------------------

TEST(M11PrivateRuntime, AbortAndTerminateWithReportingClearedEndAsAbortWithCode3) {
    // Native (m11_e3_exit_app, _set_abort_behavior(0, _CALL_REPORTFAULT)): abort() raises SIGABRT and
    // ends the process with code 3 through _exit(3); std::terminate calls abort. The guest must be
    // classified as an abort, not as a requested exit, whatever the runtime's internal route to the
    // process exit is.
    for (const char* mode : {"abort noreport", "terminate noreport"}) {
        SCOPED_TRACE(mode);
        const ProcResult native = run_native(kExitApp, mode);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.exit_code, 3u) << "native exit code changed";
        const GuestRun g = run_guest(kExitApp, mode);
        ASSERT_TRUE(g.proc.started);
        EXPECT_EQ(g.proc.exit_code, 0u) << g.proc.out;
        EXPECT_EQ(without_exit_begin(g.guest_out), native.out) << g.proc.out;
        EXPECT_EQ(g.reason, "AbortOrTerminate") << g.proc.out;
        EXPECT_EQ(g.code.value_or(0xFFFFFFFFu), 3u) << g.proc.out;
        EXPECT_EQ(g.stranded.value_or(99u), 0u) << g.proc.out;
    }
}

// ---- Task 7: threads cancelled by another thread's process exit ----------------------------------------------

TEST(M11PrivateRuntime, ThreadsCancelledByTheProcessExitRunNoThreadLocalDestructorsAndGetNoThreadDetach) {
    struct Case {
        const char* how;
        const char* native_end;
        DWORD code;
        const char* attaches;  // guest threads other than main
    };
    // Native: the joined worker ends normally (its thread_local destructor runs and the EXE's TLS
    // callback gets its DLL_THREAD_DETACH). The three blocked workers are terminated by the process
    // exit: no thread_local destructor, no DLL_THREAD_DETACH, so the EXE's DLL_PROCESS_DETACH still
    // lists only the joined worker. The exiting thread runs its own exit callbacks, then receives
    // DLL_PROCESS_DETACH.
    const char* const kStart =
        "thread_local dtor joined\njoined worker ended, thread detaches: joined\nthree workers blocked\n";
    const Case kCases[] = {
        {"exit",
         "exiter calls exit(31)\natexit handler runs\nstatic dtor runs\n"
         "tls process detach on exiter, thread detaches: joined\n",
         31u, "5"},
        {"exitprocess", "exiter calls ExitProcess(32)\ntls process detach on exiter, thread detaches: joined\n", 32u,
         "5"},
        {"return",
         "main returns 33\nthread_local dtor main\natexit handler runs\nstatic dtor runs\n"
         "tls process detach on main, thread detaches: joined\n",
         33u, "4"},
    };
    for (const Case& c : kCases) {
        const std::string args = std::string{"cancel "} + c.how;
        SCOPED_TRACE(args);
        const std::string native_out = std::string{kStart} + c.native_end;
        const ProcResult native = run_native(kApp, args);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.out, native_out) << "native output changed";
        EXPECT_EQ(native.exit_code, c.code) << "native exit code changed";

        const GuestRun g = run_guest(kApp, args);
        ASSERT_TRUE(g.proc.started);
        EXPECT_EQ(g.proc.exit_code, 0u) << g.proc.out;
        EXPECT_EQ(without_exit_begin(g.guest_out), native_out) << g.proc.out;
        for (const char* cancelled : {"thread_local dtor blocked", "blocked worker woke"}) {
            EXPECT_EQ(g.guest_out.find(cancelled), std::string::npos) << cancelled << "\n" << g.proc.out;
        }
        EXPECT_EQ(g.reason, "ExitRequested") << g.proc.out;
        EXPECT_EQ(g.code.value_or(0xFFFFFFFFu), c.code) << g.proc.out;
        EXPECT_EQ(g.stranded.value_or(99u), 0u) << g.proc.out;
        // The private runtime modules: every worker got DLL_THREAD_ATTACH, only the joined worker got
        // DLL_THREAD_DETACH, and the exiting thread delivered DLL_PROCESS_DETACH.
        EXPECT_EQ(g.thread_attach, c.attaches) << g.proc.out;
        EXPECT_EQ(g.thread_detach, "1") << g.proc.out;
        EXPECT_EQ(g.process_detach, "delivered") << g.proc.out;
    }
}

// ---- Task 3: concurrent realloc never produces a false heap-corruption verdict -------------------------------

TEST(M11PrivateRuntime, ConcurrentReallocAndFreeNeverReportHeapCorruption) {
    // Natively: REALLOC_RACE bad=0, exit code 0. Before the fix a moved block's old address could be
    // handed to another thread and then dropped from the guest heap's live set, ending the guest with
    // a false 0xC0000374 on that thread's next free.
    const std::string args = "reallocrace 8 40000";
    const ProcResult native = run_native(kApp, args);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.out, "REALLOC_RACE bad=0\n") << "native output changed";
    EXPECT_EQ(native.exit_code, 0u) << "native exit code changed";
    for (int run = 0; run < 6; ++run) {
        SCOPED_TRACE(run);
        const GuestRun g = run_guest(kApp, args);
        ASSERT_TRUE(g.proc.started);
        EXPECT_EQ(g.proc.exit_code, 0u) << g.proc.out;
        EXPECT_EQ(without_exit_begin(g.guest_out), "REALLOC_RACE bad=0\n") << g.proc.out;
        EXPECT_EQ(g.reason, "ExitRequested") << g.proc.out;
        EXPECT_EQ(g.code.value_or(0xFFFFFFFFu), 0u) << g.proc.out;
        if (g.code.value_or(0u) != 0u) {
            break;
        }
    }
}

// ---- L1: an image's TLS callbacks run in table order for every notification -------------------------------

TEST(M11PrivateRuntime, TlsCallbacksRunInTableOrderForEveryReasonInBothModes) {
    // Native (measured, 20 runs per route, all identical): the three callbacks of the EXE's TLS
    // table run in table order 0, 1, 2 for DLL_PROCESS_ATTACH, DLL_THREAD_ATTACH, DLL_THREAD_DETACH
    // and DLL_PROCESS_DETACH, whether main returns, calls exit or calls ExitProcess.
    const auto three = [](const char* reason, const char* who) {
        std::string s;
        for (int i = 0; i < 3; ++i) {
            s += "tls" + std::to_string(i) + " " + reason + " " + who + "\n";
        }
        return s;
    };
    struct Case {
        const char* route;
        const char* end_line;
        DWORD code;
    };
    const Case kCases[] = {
        {"return", "main returns 0", 0u},
        {"exit", "main calls exit(3)", 3u},
        {"exitprocess", "main calls ExitProcess(4)", 4u},
    };
    for (const Case& c : kCases) {
        const std::string args = std::string{"tlsorder "} + c.route;
        SCOPED_TRACE(args);
        const std::string native_out = three("process_attach", "main") + "main runs\n" +
                                       three("thread_attach", "worker") + "worker runs\n" +
                                       three("thread_detach", "worker") + c.end_line + "\n" +
                                       three("process_detach", "main");
        const ProcResult native = run_native(kApp, args);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.out, native_out) << "native output changed";
        EXPECT_EQ(native.exit_code, c.code) << "native exit code changed";
        // (The name keeps "InBothModes" from when the forwarded runtime mode existed; the guest now has
        // only its private runtime.)
        const GuestRun g = run_guest(kApp, args);
        ASSERT_TRUE(g.proc.started);
        EXPECT_EQ(g.proc.exit_code, 0u) << g.proc.out;
        EXPECT_EQ(without_exit_begin(g.guest_out), native_out) << g.proc.out;
        EXPECT_EQ(g.code.value_or(0xFFFFFFFFu), c.code) << g.proc.out;
        EXPECT_EQ(g.stranded.value_or(99u), 0u) << g.proc.out;
    }
}

#endif  // PZ_M11_CONSOLE_DIR

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--pz-private-runner") == 0) {
        return run_as_runner(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
