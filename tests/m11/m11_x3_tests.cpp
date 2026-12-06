// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X3: differential tests (native vs guest) for the V3-B findings on the synchronization surface -
// condition variables (V3B-1), locks orphaned at exit (V3B-2) - and the explicit refusal of executable guest
// allocations. The harness follows tests/m11/m11_x1_tests.cpp; the guest is
// tests/exec/payloads/m11/x3/m11_x3_app.cpp. Guests run in a child process of this executable (the runner),
// never inside the gtest process.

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

constexpr const wchar_t* kExe = L"m11_x3_app.exe";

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
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x3_" + std::to_string(GetCurrentProcessId()) + "_" +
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
    // argv: <self> --x3-runner <dir> [guest args...]; then a second guest ("ok") in the same host.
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

#if defined(PZ_M11_X3_DIR)

const fs::path kDir{PZ_M11_X3_DIR};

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

RunnerResult run_runner(const std::string& guest_args) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(), L"--x3-runner \"" + kDir.wstring() + L"\" " + widen(guest_args),
                          kDir, 180000);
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

// The guest's output and exit code equal the native run's; nothing is stranded or quarantined; a second guest
// runs in the same host. Returns the first guest for further checks.
Guest expect_native(const std::string& args) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 60000);
    EXPECT_TRUE(native.started);
    EXPECT_FALSE(native.timed_out) << args;
    const RunnerResult rr = run_runner(args);
    const std::string d = "runner exit=" + std::to_string(rr.proc.exit_code) + " output:\n" + rr.proc.out;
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
    EXPECT_EQ(field(rr.guests[1], "code"), "0") << d;
    EXPECT_EQ(rr.guests[1].out, "ok\n") << d;
    EXPECT_EQ(rr.proc.exit_code, 0u) << d;
    return g;
}

// ---- V3B-1: condition variables --------------------------------------------------------------------------------

TEST(M11X3, ConditionVariableStressMatchesNativePrivateRuntime) {
    for (const char* kind : {"srw", "srw_shared", "cs", "std"}) {
        SCOPED_TRACE(kind);
        (void)expect_native(std::string{"cv_stress "} + kind);
    }
}

TEST(M11X3, ConditionVariableResultsMatchNative) {
    (void)expect_native("cv_semantics");
}

// ---- V3B-2: a lock orphaned by a worker the exit killed ----------------------------------------------------------

// Natively the exit kills the worker; the main thread's FLS callback then waits for the orphaned lock and the
// process ends at once with the pending status. The guest ends alike: same status, nothing stranded, no
// quarantine, the host runs a second guest, and the event is a diagnostic (not a refusal).
TEST(M11X3, ExitOwnerBlockedOnAnOrphanedLockEndsTheGuest) {
    for (const char* lock : {"srw", "mutex", "cs"}) {
        for (const char* how : {"exit", "exitprocess", "ret"}) {
            SCOPED_TRACE(std::string{lock} + " " + how);
            const Guest g = expect_native(std::string{"held_fls "} + lock + " " + how);
            const auto ms = std::strtoull(field(g, "ms").c_str(), nullptr, 10);
            EXPECT_LT(ms, 2000u) << "the exit owner waited for the drain timeout";
            EXPECT_EQ(field(g, "refusals"), "0");
        }
    }
}

// ---- T4-1: thread-pool callbacks run on persistent workers ------------------------------------------------------

// Natively pool threads outlive their callbacks and are killed at exit: no thread_local destructor runs for them.
// A callback that blocks on a task it submitted itself (a chain of 13) completes: the pool grows.
TEST(M11X3, ThreadPoolWorkRunsOnPersistentWorkers) {
    for (int i = 0; i < 3; ++i) {
        (void)expect_native("tp_persist");
    }
}

// ---- Executable protections on guest allocations (ADR-014: dynamic code is a later milestone) -----------------

TEST(M11X3, ExecutableProtectionIsAnExplicitRefusal) {
    const RunnerResult rr = run_runner("vprot");
    ASSERT_GE(rr.guests.size(), 1u) << rr.proc.out;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "code"), "0") << rr.proc.out;
    // Natively (measured) every executable request but PAGE_EXECUTE_WRITECOPY succeeds; the guest gets
    // ERROR_ACCESS_DENIED and a recorded refusal. PAGE_EXECUTE_WRITECOPY is invalid natively (87) and stays so.
    const std::string expected =
        "alloc rw ok=1\n"
        "protect 0x10 r=0 err=5\n"
        "alloc 0x10 ok=0 err=5\n"
        "protect 0x20 r=0 err=5\n"
        "alloc 0x20 ok=0 err=5\n"
        "protect 0x40 r=0 err=5\n"
        "alloc 0x40 ok=0 err=5\n"
        "protect 0x80 r=0 err=87\n"
        "alloc 0x80 ok=0 err=87\n"
        "protect readonly r=1 old=0x04\n"
        "query protect=0x02\n";
    EXPECT_EQ(g.out, expected) << rr.proc.out;
    std::size_t refusals = 0;
    for (const auto& r : g.refusals) {
        if (r.find("PAGE_EXECUTE") != std::string::npos) {
            ++refusals;
        }
    }
    EXPECT_EQ(refusals, 6u) << rr.proc.out;
}

// ---- "name::$DATA": the file's default data stream --------------------------------------------------------------

void ensure_ads_files() {
    std::error_code ec;
    fs::create_directories(kDir / "x3_adsdir", ec);
    std::ofstream(kDir / "x3_ads.txt", std::ios::binary | std::ios::trunc) << "X3-ADS";
    std::ofstream(kDir / "x3_adsdir" / "x3_in.txt", std::ios::binary | std::ios::trunc) << "X3-IN";
}

// A native program opens and queries "name::$DATA" (any case, trailing dots and spaces after it) as the file
// itself; FindFirstFile rejects it (123), a directory's is denied (5) and a trailing dot or space before it is not
// found (2). The guest agrees; any other ':' in a name stays a recorded refusal.
TEST(M11X3, DefaultDataStreamSuffixMatchesNative) {
    ensure_ads_files();
    const Guest p = expect_native("ads");
    EXPECT_TRUE(p.refusals.empty()) << p.out;
}

#endif  // PZ_M11_X3_DIR
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x3-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
