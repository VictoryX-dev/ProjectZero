// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X13: differential tests (native vs private-runtime guest) of FLS slot operations inside FLS callbacks:
// FlsGetValue / FlsFree / FlsSetValue on the callback's own slot and on another slot, and ExitThread, in the callback
// of a thread that ends normally, of the exit owner at process exit, and of FlsFree outside any callback (V3B-23,
// V3B-24). The guest is tests/exec/payloads/m11/x13/m11_x13_app.cpp. Guests run in a child process of this executable
// (the runner), never inside the gtest process; after every guest's teardown the runner reports how many nodes the
// private runtime's host-process-wide wait tables hold (always 0).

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

constexpr const wchar_t* kExe = L"m11_x13_app.exe";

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
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x13_" + std::to_string(GetCurrentProcessId()) + "_" +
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
        cfg.arguments = args;  // the private runtime is the only runtime (F1)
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
                        "lockwaiters=%zu cvwaiters=%zu",
                        n, g.loaded ? 1 : 0, std::string{pz::abi::to_string(g.status.reason)}.c_str(),
                        g.status.exit_code, g.status.stranded_threads, g.status.quarantined ? 1 : 0,
                        static_cast<unsigned long long>(g.facts.refusals_total), static_cast<unsigned long long>(g.ms),
                        g.lock_waiters, g.cv_waiters);
    out_line(buf);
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
    // argv: <self> --x13-runner <timeout seconds> <dir> [guest args...]: the guest, then a last guest ("ok").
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

#if defined(PZ_M11_X13_DIR)

const fs::path kDir{PZ_M11_X13_DIR};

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
        if (!r.timed_out && GetTickCount64() - t0 > limit_ms) {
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

RunnerResult run_runner(const std::string& guest_args, unsigned timeout_s) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(),
                          L"--x13-runner " + std::to_wstring(timeout_s) + L" \"" + kDir.wstring() + L"\" " +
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

std::string hex(DWORD v) {
    char b[16];
    (void)std::snprintf(b, sizeof(b), "0x%08X", static_cast<unsigned>(v));
    return b;
}

// The host survived the guest: nothing stranded or quarantined, both wait tables empty, the next guest ran.
void expect_host_survived(const RunnerResult& rr) {
    const std::string d = describe(rr);
    ASSERT_EQ(rr.guests.size(), 2u) << d;
    for (const Guest& g : rr.guests) {
        EXPECT_EQ(field(g, "stranded"), "0") << d;
        EXPECT_EQ(field(g, "quarantined"), "0") << d;
        EXPECT_EQ(field(g, "lockwaiters"), "0") << d;
        EXPECT_EQ(field(g, "cvwaiters"), "0") << d;
    }
    const Guest& last = rr.guests.back();
    EXPECT_EQ(field(last, "loaded"), "1") << d;
    EXPECT_EQ(field(last, "code"), "0") << d;
    EXPECT_EQ(last.out, "ok\n") << d;
    EXPECT_EQ(rr.proc.exit_code, 0u) << d;
}

// The guest's output and exit code equal a native run's; the host survived.
void expect_native(const std::string& args) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 30000);
    ASSERT_TRUE(native.started) << args;
    ASSERT_FALSE(native.timed_out) << args << ": the native run did not end";
    const RunnerResult rr = run_runner(args, 60u);
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "loaded"), "1") << g.load_error;
    EXPECT_EQ(field(g, "code"), std::to_string(native.exit_code)) << args << ": native exit " << hex(native.exit_code)
                                                                  << "\n" << d;
    EXPECT_EQ(g.out, native.out) << args << " - native output:\n" << native.out << "\n" << d;
    expect_host_survived(rr);
}

// Calls per FLS value ("<slot> <value>" -> the highest "#n" printed for it).
std::map<std::string, int> callback_calls(const std::string& out) {
    std::map<std::string, int> m;
    std::istringstream is(out);
    std::string line;
    while (std::getline(is, line)) {
        if (line.size() < 2u || (line[0] != 'A' && line[0] != 'B') || line[1] != ' ') {
            continue;
        }
        const std::size_t hash = line.find(" #");
        if (hash == std::string::npos) {
            continue;
        }
        const int n = std::atoi(line.c_str() + hash + 2u);
        int& v = m[line.substr(0, hash)];
        v = std::max(v, n);
    }
    return m;
}

// Every cell: `ff <site> <op>` (m11_x13_app.cpp).
const char* const kSites[] = {"join", "owner", "freeself", "freeother"};
const char* const kOps[] = {"none",      "get",          "free",        "setown",     "setnull",
                            "freeother", "setother",     "freeotherrev", "setotherrev", "exitthread"};

std::vector<std::string> all_cells() {
    std::vector<std::string> v;
    for (const char* s : kSites) {
        for (const char* o : kOps) {
            v.push_back(std::string{"ff "} + s + " " + o);
        }
    }
    return v;
}

std::string param_name(const ::testing::TestParamInfo<std::string>& i) {
    std::string n = i.param.substr(3u);
    std::replace(n.begin(), n.end(), ' ', '_');
    return n;
}

// ---- Cells that end like native ----------------------------------------------------------------------------

// Measured natively (release /MD, 5 runs per cell, all equal): these cells end, and the guest ends the same way -
// output (every callback call with its count per value, DLL_THREAD_DETACH / DLL_PROCESS_DETACH, GetExitCodeThread)
// and exit code. V3B-23 is `ff join exitthread` (the worker's exit starts over: "A joined #2", DLL_THREAD_DETACH,
// code 61); V3B-24 is `ff owner free` (the process ends inside the callback with main's code, the callback runs once).
class M11X13Native : public ::testing::TestWithParam<std::string> {};

TEST_P(M11X13Native, EndsLikeNative) {
    expect_native(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    Cells, M11X13Native,
    ::testing::Values("ff join none", "ff join get", "ff join setown", "ff join setnull", "ff join freeother",
                      "ff join setother", "ff join freeotherrev", "ff join setotherrev", "ff join exitthread",
                      "ff owner none", "ff owner get", "ff owner free", "ff owner setown", "ff owner setnull",
                      "ff owner freeother", "ff owner setother", "ff owner freeotherrev", "ff owner setotherrev",
                      "ff owner exitthread", "ff freeself none", "ff freeself get", "ff freeself setown",
                      "ff freeself setnull", "ff freeself freeother", "ff freeself setother",
                      "ff freeself freeotherrev", "ff freeself setotherrev"),
    param_name);

// ---- FlsFree of the slot inside its own callback where a native thread hangs -------------------------------

// Natively (5 runs each) FlsFree of the slot whose callback runs never returns on a thread's exit (`ff join free`)
// or under an outer FlsFree of the slot (`ff freeself free`): the thread hangs. The guest prints the same up to that
// point; there FlsFree frees the slot and returns TRUE without calling the callback again (it never runs twice for
// one value), and the guest goes on to a normal end. Recorded difference: a native process hangs.
void expect_free_in_own_callback(const std::string& args, const std::string& after_hang) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 4000);
    ASSERT_TRUE(native.started) << args;
    EXPECT_TRUE(native.timed_out) << args << ": the native run ended (exit " << hex(native.exit_code) << "):\n"
                                  << native.out;
    const RunnerResult rr = run_runner(args, 60u);
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "loaded"), "1") << g.load_error;
    EXPECT_EQ(field(g, "reason"), "ExitRequested") << d;
    EXPECT_EQ(field(g, "code"), "7") << d;
    EXPECT_EQ(g.out, native.out + after_hang) << args << " - native output up to the hang:\n" << native.out << "\n" << d;
    expect_host_survived(rr);
}

TEST(M11X13, FlsFreeOfItsOwnSlotInAJoinedWorkersCallbackRunsTheCallbackOnce) {
    expect_free_in_own_callback("ff join free",
                                "FlsFree(A) in callback: 1 err=0\nB joinedB #1 (worker)\ntls thread_detach worker\n"
                                "worker ended code=5\nmain returns 7\ntls process_detach main\n");
}

TEST(M11X13, FlsFreeOfItsOwnSlotInACallbackRunByFlsFreeRunsTheCallbackOnce) {
    expect_free_in_own_callback("ff freeself free",
                                "FlsFree(A) in callback: 1 err=0\nFlsFree(A) from main returned 1\nmain returns 7\n"
                                "B mainB #1 (main)\ntls process_detach main\n");
}

// ---- Every cell: no callback runs more often than natively ----------------------------------------------

// For every cell (those above and the remaining differences: `ff freeself exitthread` - ExitThread on the guest's
// main thread is a process exit, DLL_PROCESS_DETACH instead of DLL_THREAD_DETACH; the `ff freeother` cells - FlsFree
// runs the callback for the calling thread's value only, natively for every thread's), no FLS callback is called
// more often for one value than in a native run (up to the hang for a cell that hangs natively), and the host
// survives.
class M11X13Calls : public ::testing::TestWithParam<std::string> {};

TEST_P(M11X13Calls, NoCallbackRunsMoreOftenThanNatively) {
    const std::string args = GetParam();
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 4000);
    ASSERT_TRUE(native.started) << args;
    const RunnerResult rr = run_runner(args, 60u);
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const std::map<std::string, int> nat = callback_calls(native.out);
    for (const auto& [value, n] : callback_calls(rr.guests[0].out)) {
        const auto it = nat.find(value);
        const int native_n = it != nat.end() ? it->second : 0;
        if (!native.timed_out || native_n != 0) {
            EXPECT_LE(n, native_n) << args << ": '" << value << "' called " << n << " times, natively " << native_n
                                   << " (native output" << (native.timed_out ? " up to the hang" : "") << "):\n"
                                   << native.out << "\n" << d;
        } else {
            // A value the native run never reached before it hung: called at most once.
            EXPECT_LE(n, 1) << args << ": '" << value << "'\n" << d;
        }
    }
    expect_host_survived(rr);
}

INSTANTIATE_TEST_SUITE_P(Cells, M11X13Calls, ::testing::ValuesIn(all_cells()), param_name);

// ---- A callback that calls ExitThread every time -------------------------------------------------------------

TEST(M11X13, ExitThreadInEveryCallOfAWorkersCallbackEndsLikeNativeWithAStackOverflow) {
    // Natively (5 runs) each restart of the worker's exit is nested in the previous ExitThread: after 2215-2219 calls
    // the process ends with 0xC00000FD (output: #1, #2, #3, #1000, #2000). The guest restarts on one frame, up to
    // that depth, then ends the same way.
    expect_native("ff join exitthreadall");
}

// ---- A slot freed and allocated again while another thread holds a value in it -------------------------------

// Natively (5 runs each) FlsFree takes the worker's value out of the slot (calling the callback for it on main):
// the slot allocated again at the same index reads NULL on both threads, and at the worker's exit the new callback
// runs only for a value the worker set in the new slot (`set`). The guest the same, except the documented M11-A
// limitation: FlsFree does not run the freed slot's callback for another thread's value ("A w #1 (main)" is
// missing) - the only difference.
void expect_reuse_like_native(const std::string& args) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 30000);
    ASSERT_TRUE(native.started);
    ASSERT_FALSE(native.timed_out) << native.out;
    EXPECT_EQ(native.exit_code, 7u);
    const std::string other_thread_call = "A w #1 (main)\n";
    std::string expected = native.out;
    const std::size_t at = expected.find(other_thread_call);
    ASSERT_NE(at, std::string::npos) << native.out;
    expected.erase(at, other_thread_call.size());
    const RunnerResult rr = run_runner(args, 60u);
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    EXPECT_EQ(field(rr.guests[0], "code"), "7") << d;
    EXPECT_EQ(rr.guests[0].out, expected) << args << " - native output:\n" << native.out << "\n" << d;
    expect_host_survived(rr);
}

TEST(M11X13, ASlotFreedAndAllocatedAgainReadsNullOnAThreadThatHeldAValue) {
    expect_reuse_like_native("reuse read");
}

TEST(M11X13, ASlotFreedAndAllocatedAgainCallsItsCallbackOnlyForANewValue) {
    expect_reuse_like_native("reuse set");
}

// ---- Remaining differences, pinned -------------------------------------------------------------------------

TEST(M11X13, ExitThreadOnTheMainThreadInsideACallbackRunByFlsFreeIsAProcessExit) {
    // Natively (5 runs): "A main #1", ExitThread(61), then main's thread exit - "B mainB #1", DLL_THREAD_DETACH - and
    // the process ends with 61 once its last thread ended. The guest: the same callbacks and code, but ExitThread on
    // the guest's main thread is its process exit (documented M11-A deviation): DLL_PROCESS_DETACH.
    const std::string args = "ff freeself exitthread";
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 30000);
    ASSERT_TRUE(native.started);
    ASSERT_FALSE(native.timed_out);
    EXPECT_EQ(native.exit_code, 61u);
    const std::string head = "main calls FlsFree(A)\nA main #1 (main)\nExitThread(61) in callback\nB mainB #1 (main)\n";
    EXPECT_EQ(native.out, head + "tls thread_detach main\n");
    const RunnerResult rr = run_runner(args, 60u);
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    EXPECT_EQ(field(rr.guests[0], "code"), "61") << d;
    EXPECT_EQ(rr.guests[0].out, head + "tls process_detach main\n") << d;
    expect_host_survived(rr);
}

#endif  // PZ_M11_X13_DIR
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x13-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
