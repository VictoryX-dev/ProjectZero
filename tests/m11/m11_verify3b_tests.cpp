// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-B: independent verification of ADR-062 (guest-private C/C++ runtime) - runtime lifecycle, heap,
// locks as cancellation points, exit paths and state between guests.
//
// Every test runs a case of tests/exec/payloads/m11/verify3b/m11_v3b_app.cpp (or m11_v3b_ppl_app.cpp)
//   (a) natively, as an ordinary Windows process with a time limit, and
//   (b) as a private-runtime guest in a child process (pz_m11_verify3b_host), which afterwards checks its own
//       state and runs a second guest of another case in the same host process,
// and compares the two. Guests never run inside the gtest process.
//
// A test that demonstrates a defect fails and states the native reference in its message.
// Diagnostics: set PZ_V3B_KEEP=1 to keep the scratch directories.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if defined(PZ_M11_V3B_APP) && defined(PZ_M11_V3B_PPL) && defined(PZ_M11_V3B_HOST)

namespace {

namespace fs = std::filesystem;

// ---- child processes ------------------------------------------------------------------------------------------

struct ChildResult {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    double seconds{0.0};
    std::string out;
    std::string err;
};

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

HANDLE open_inheritable(const fs::path& p, DWORD access, DWORD disposition) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return CreateFileW(p.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, disposition, FILE_ATTRIBUTE_NORMAL,
                       nullptr);
}

// Runs a command line with standard output and error in files. Standard input is NUL, or (stdin_pipe) the read
// end of a pipe nobody writes to, so a read from it blocks. Everything the child starts dies with its job.
ChildResult run_child(const std::wstring& command_line, const fs::path& cwd, const fs::path& out_file,
                      const fs::path& err_file, DWORD timeout_ms, bool stdin_pipe = false) {
    ChildResult r{};
    HANDLE out = open_inheritable(out_file, GENERIC_WRITE, CREATE_ALWAYS);
    HANDLE err = open_inheritable(err_file, GENERIC_WRITE, CREATE_ALWAYS);
    HANDLE in = INVALID_HANDLE_VALUE;
    HANDLE in_writer = nullptr;
    if (stdin_pipe) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE rd = nullptr;
        if (CreatePipe(&rd, &in_writer, &sa, 0)) {
            (void)SetHandleInformation(in_writer, HANDLE_FLAG_INHERIT, 0);
            in = rd;
        }
    } else {
        in = open_inheritable(L"NUL", GENERIC_READ, OPEN_EXISTING);
    }
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (out == INVALID_HANDLE_VALUE || err == INVALID_HANDLE_VALUE || in == INVALID_HANDLE_VALUE || job == nullptr) {
        for (HANDLE h : {out, err, in}) {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        if (in_writer != nullptr) CloseHandle(in_writer);
        if (job != nullptr) CloseHandle(job);
        return r;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    (void)SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    SIZE_T attr_bytes = 0;
    (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_bytes);
    std::vector<unsigned char> attr_storage(attr_bytes);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
    HANDLE inherited[3] = {in, out, err};
    const bool have_attrs = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_bytes) != FALSE &&
                            UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                      sizeof(inherited), nullptr, nullptr) != FALSE;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = command_line;
    const ULONGLONG t0 = GetTickCount64();
    const BOOL created = have_attrs && CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                                      CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                                                      nullptr, cwd.c_str(), &si.StartupInfo, &pi);
    if (have_attrs) DeleteProcThreadAttributeList(attrs);
    CloseHandle(out);
    CloseHandle(err);
    CloseHandle(in);
    if (!created) {
        if (in_writer != nullptr) CloseHandle(in_writer);
        CloseHandle(job);
        return r;
    }
    r.started = true;
    (void)AssignProcessToJobObject(job, pi.hProcess);
    (void)ResumeThread(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) {
        r.timed_out = true;
        (void)TerminateJobObject(job, 0xDEAD0001u);
        (void)WaitForSingleObject(pi.hProcess, 10000);
    }
    r.seconds = static_cast<double>(GetTickCount64() - t0) / 1000.0;
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    if (in_writer != nullptr) CloseHandle(in_writer);
    r.out = read_file(out_file);
    r.err = read_file(err_file);
    return r;
}

std::wstring quoted(const fs::path& p) { return L"\"" + p.wstring() + L"\""; }
std::wstring widen(std::string_view s) { return std::wstring(s.begin(), s.end()); }

std::string normalize(std::string s) {
    static const std::regex cr{"\r\n"};
    static const std::regex ptr{R"(\b[0-9A-F]{16}\b)"};
    s = std::regex_replace(s, cr, "\n");
    s = std::regex_replace(s, ptr, "<ADDR>");
    return s;
}

std::string hex(std::uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

std::string clip(const std::string& s, std::size_t n = 2000) {
    return s.size() <= n ? s : s.substr(0, n) + "...[" + std::to_string(s.size() - n) + " more bytes]";
}

// ---- host records -----------------------------------------------------------------------------------------------

std::optional<std::string> field(const std::string& line, const std::string& key) {
    const std::string pat = " " + key + "=";
    const auto at = line.find(pat);
    if (at == std::string::npos) return std::nullopt;
    const auto from = at + pat.size();
    const auto to = line.find(' ', from);
    return line.substr(from, to == std::string::npos ? std::string::npos : to - from);
}

struct GuestRecord {
    bool present{false};
    std::string reason;
    std::uint32_t code{0};
    std::size_t stranded{0};
    bool quarantined{false};
    std::string fault;
};

GuestRecord parse_record(const std::string& line) {
    GuestRecord g{};
    const auto reason = field(line, "reason");
    const auto code = field(line, "code");
    const auto stranded = field(line, "stranded");
    if (reason && code && stranded) {
        g.present = true;
        g.reason = *reason;
        g.code = static_cast<std::uint32_t>(std::strtoul(code->c_str(), nullptr, 10));
        g.stranded = static_cast<std::size_t>(std::strtoull(stranded->c_str(), nullptr, 10));
        g.quarantined = field(line, "quarantined").value_or("0") == "1";
        g.fault = field(line, "fault").value_or("");
    }
    return g;
}

struct HostRun {
    ChildResult proc;
    GuestRecord first;
    GuestRecord second;
    std::string second_failure;
    std::string load_error;
    std::string host_line;
    std::string lifecycle;
    std::string fastfail;
    std::string facts;
    std::vector<std::string> refusals;
    std::string tables;   // pass 3: the private runtime's waiter tables after the first guest ("locks=0 cvs=0")
    std::string tables2;  // ... and after the second guest
    std::string second_out;  // between PZV_BEFORE and PZV_AFTER
    bool order_ok{false};    // PZV_BEFORE ... second output ... PZV_AFTER, nothing of the second guest outside
    bool end{false};
    std::string guest_out;
    std::string guest_err;
};

HostRun parse_host(ChildResult proc) {
    HostRun h{};
    h.proc = std::move(proc);
    std::istringstream in(normalize(h.proc.out));
    std::string line;
    bool inside = false;
    bool before_seen = false;
    bool after_seen = false;
    while (std::getline(in, line)) {
        if (line == "PZV_BEFORE") { inside = true; before_seen = true; continue; }
        if (line == "PZV_AFTER") { inside = false; after_seen = true; continue; }
        if (inside) { h.second_out += line + "\n"; continue; }
        if (line.rfind("PZV_RESULT ", 0) == 0) h.first = parse_record(line);
        else if (line.rfind("PZV_SECOND failed ", 0) == 0) h.second_failure = line.substr(18);
        else if (line.rfind("PZV_SECOND ", 0) == 0) h.second = parse_record(line);
        else if (line.rfind("PZV_LOAD_ERROR ", 0) == 0) h.load_error = line.substr(15);
        else if (line.rfind("PZV_HOST ", 0) == 0) h.host_line = line;
        else if (line.rfind("PZV_LIFECYCLE ", 0) == 0) h.lifecycle = line.substr(14);
        else if (line.rfind("PZV_FASTFAIL ", 0) == 0) h.fastfail = line.substr(13);
        else if (line.rfind("PZV_FACTS ", 0) == 0) h.facts = line.substr(10);
        else if (line.rfind("PZV_REFUSAL ", 0) == 0) h.refusals.push_back(line.substr(12));
        else if (line.rfind("PZV_TABLES ", 0) == 0) h.tables = line.substr(11);
        else if (line.rfind("PZV_TABLES2 ", 0) == 0) h.tables2 = line.substr(12);
        else if (line == "PZV_END") h.end = true;
    }
    h.order_ok = before_seen && after_seen;
    return h;
}

// ---- scratch directory with copies of the guests ----------------------------------------------------------------

struct Scratch {
    fs::path dir;
    bool keep{false};
    explicit Scratch(const std::string& name) {
        static std::atomic<unsigned> seq{0};
        std::error_code ec;
        dir = fs::temp_directory_path(ec) /
              ("pz_v3b_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(seq.fetch_add(1)) + "_" + name);
        fs::remove_all(dir, ec);
        fs::create_directories(dir / "native", ec);
        fs::create_directories(dir / "guest", ec);
        for (const char* d : {"native", "guest"}) {
            fs::copy_file(PZ_M11_V3B_APP, dir / d / "m11_v3b_app.exe", fs::copy_options::overwrite_existing, ec);
            fs::copy_file(PZ_M11_V3B_PPL, dir / d / "m11_v3b_ppl_app.exe", fs::copy_options::overwrite_existing, ec);
#if defined(PZ_M11_V3B_GSDLL) && defined(PZ_M11_V3B_GSEXE)
            fs::copy_file(PZ_M11_V3B_GSDLL, dir / d / "m11_v3b_gsdll.dll", fs::copy_options::overwrite_existing, ec);
            fs::copy_file(PZ_M11_V3B_GSEXE, dir / d / "m11_v3b_gsexe.exe", fs::copy_options::overwrite_existing, ec);
#endif
#if defined(PZ_M11_V3B_P4)
            fs::copy_file(PZ_M11_V3B_P4, dir / d / "m11_v3b_p4.exe", fs::copy_options::overwrite_existing, ec);
#endif
        }
        keep = GetEnvironmentVariableW(L"PZ_V3B_KEEP", nullptr, 0) != 0;
    }
    ~Scratch() {
        if (!keep) {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
};

constexpr const char* kApp = "m11_v3b_app.exe";
constexpr const char* kPpl = "m11_v3b_ppl_app.exe";

ChildResult run_native(const Scratch& s, const char* exe, const std::string& c, DWORD timeout_ms = 20000,
                       bool stdin_pipe = false) {
    return run_child(quoted(s.dir / "native" / exe) + L" " + widen(c), s.dir / "native", s.dir / ("n_" + c + ".out"),
                     s.dir / ("n_" + c + ".err"), timeout_ms, stdin_pipe);
}

HostRun run_private(const Scratch& s, const char* exe, const std::string& c, const std::string& second = "ok",
                    DWORD guest_timeout_ms = 15000, bool stdin_pipe = false) {
    const fs::path gout = s.dir / ("g_" + c + ".out");
    const fs::path gerr = s.dir / ("g_" + c + ".err");
    const fs::path inv = s.dir / ("g_" + c + ".tsv");
    HostRun h = parse_host(run_child(quoted(PZ_M11_V3B_HOST) + L" run " + quoted(s.dir / "guest" / exe) + L" " + widen(c) +
                                         L" " + quoted(gout) + L" " + quoted(gerr) + L" " + quoted(inv) + L" " +
                                         std::to_wstring(guest_timeout_ms) + L" " + widen(second),
                                     s.dir / "guest", s.dir / ("h_" + c + ".out"), s.dir / ("h_" + c + ".err"),
                                     guest_timeout_ms + 60000, stdin_pipe));
    h.guest_out = normalize(read_file(gout));
    h.guest_err = normalize(read_file(gerr));
    return h;
}

std::string describe(const ChildResult& n, const HostRun& h) {
    return "\n  native : exit " + (n.timed_out ? std::string{"(timed out)"} : hex(n.exit_code)) + " in " + std::to_string(n.seconds) +
           " s\n  private: exit " + hex(h.first.code) + " reason " + h.first.reason + " stranded " + std::to_string(h.first.stranded) +
           " quarantined " + std::to_string(h.first.quarantined ? 1 : 0) + " fault " + h.first.fault + "; host child " +
           (h.proc.timed_out ? "TIMED OUT" : "exit " + hex(h.proc.exit_code)) + " in " + std::to_string(h.proc.seconds) +
           " s\n  lifecycle: " + h.lifecycle + "\n  fastfail: " + h.fastfail + "\n  " + h.host_line +
           "\n  second guest: " +
           (h.second.present ? "exit " + hex(h.second.code) + " stranded " + std::to_string(h.second.stranded) : "not run (" + h.second_failure + ")") +
           "\n  native stdout:  [" + clip(normalize(n.out)) + "]\n  private stdout: [" + clip(h.guest_out) +
           "]\n  native stderr:  [" + clip(normalize(n.err)) + "]\n  private stderr: [" + clip(h.guest_err) + "]";
}

// Full comparison: exit status, both streams, nothing stranded, host state intact, a second guest of another
// case runs and prints exactly what it prints natively, between the host's markers.
void expect_matches_native(const Scratch& s, const char* exe, const std::string& /*c*/, const ChildResult& native, const HostRun& h,
                           const std::string& second = "ok") {
    const std::string d = describe(native, h);
    ASSERT_FALSE(h.proc.timed_out) << "the host child hung" << d;
    ASSERT_TRUE(h.first.present) << "no guest result; load error: " << h.load_error << "\nhost output:\n" << clip(h.proc.out) << d;
    EXPECT_FALSE(native.timed_out) << "native run timed out" << d;
    EXPECT_EQ(h.first.code, native.exit_code) << "guest exit status differs from native" << d;
    EXPECT_EQ(h.guest_out, normalize(native.out)) << "standard output differs from native" << d;
    EXPECT_EQ(h.guest_err, normalize(native.err)) << "standard error differs from native" << d;
    EXPECT_EQ(h.first.stranded, 0u) << "guest threads were stranded (host quarantined)" << d;
    EXPECT_EQ(h.host_line,
              "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean")
        << "host state changed by the guest" << d;
    const ChildResult second_native = run_native(s, exe, second);
    EXPECT_TRUE(h.second.present && h.second.code == second_native.exit_code && h.second.stranded == 0u)
        << "the second guest (" << second << ") did not run like natively" << d;
    EXPECT_TRUE(h.order_ok) << "host markers around the second guest missing" << d;
    // A native child inherits its parent's error mode; a guest starts with its own (0). Not compared.
    const std::regex errmode{R"(SetErrorMode prev=0x[0-9A-F]+\n)"};
    EXPECT_EQ(std::regex_replace(h.second_out, errmode, ""), std::regex_replace(normalize(second_native.out), errmode, ""))
        << "second guest (" << second << ") output differs from native" << d;
    EXPECT_TRUE(h.end && h.proc.exit_code == 0u) << "host child did not reach its end" << d;
    // Pass 3 (X8 lock table, pass-3 brief): both waiter tables are empty after every teardown.
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << "waiter nodes left in the host after the first guest" << d;
    EXPECT_EQ(h.tables2, "locks=0 cvs=0") << "waiter nodes left in the host after the second guest" << d;
}

// ---- 1. every way a guest can end -------------------------------------------------------------------------------

class V3bExitRoute : public ::testing::TestWithParam<const char*> {};

TEST_P(V3bExitRoute, EndsLikeNativeAndTheHostRunsASecondGuest) {
    const std::string c = GetParam();
    Scratch s(c);
    const ChildResult native = run_native(s, kApp, c);
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kApp, c, "probe_state");
    expect_matches_native(s, kApp, c, native, h, "probe_state");
}

INSTANTIATE_TEST_SUITE_P(
    Routes, V3bExitRoute,
    ::testing::Values("x_ret", "x_exit", "x_quick_exit", "x__exit", "x__Exit", "x_exitprocess", "x_exit_worker",
                      "x_quick_exit_worker", "x__exit_worker", "x_exitprocess_worker", "x_exit_in_atexit",
                      "x_exitprocess_in_atexit", "x_quick_exit_in_atexit", "x_exit_in_sdtor", "x__exit_in_sdtor",
                      "x_abort", "x_terminate", "x_throw_main", "x_throw_worker", "x_purecall", "x_ipp_default",
                      "x_gs_overrun", "x_av_main", "x_av_atexit", "x_av_sdtor", "x_av_fls_worker", "x_av_fls_main",
                      "x_av_tl_worker", "x_av_tl_main", "x_stackoverflow_main", "x_stackoverflow_worker",
                      "x_sigabrt_exit", "x_fp_detach", "x_tls_exitprocess", "x_tls_exit", "x_tls_thread_exitprocess",
                      // pass 2: exit(26) from a DLL_THREAD_ATTACH TLS callback; ExitProcess(27) from a
                      // DLL_THREAD_DETACH TLS callback (V3B-14: natively 0xC0000409; fixed by X8, 3bf61c1)
                      "x_tls_thread_exit", "x_tls_thdetach_exitprocess",
                      // pass 3, the edges of the V3B-14 rule: exit / TerminateProcess / abort / a fault inside
                      // DLL_THREAD_DETACH; a nested exit (exit there, its atexit handler calls _exit); exit from a
                      // worker's thread_local destructor and from main's at process exit; exit from an FLS callback
                      // (natively the normal code; V3B-21: natively the exiting thread's FLS callback runs again at
                      // shutdown and DLL_PROCESS_DETACH is not delivered, private mode does the reverse); a worker
                      // the exit ends gets no DLL_THREAD_DETACH (its callback would call ExitProcess(46)) and no
                      // thread_local destructor. (Main ending with ExitThread: V3bPass3Known below.)
                      "x_tls_thdetach_exit", "x_tls_thdetach_terminate", "x_tls_thdetach_abort", "x_tls_thdetach_av",
                      "x_tls_thdetach_nested", "x_tl_dtor_exit", "x_tl_dtor_main_exit", "x_fls_exit",
                      "x_thdetach_cancelled"),
    [](const ::testing::TestParamInfo<const char*>& i) { return std::string{i.param}; });

// Pass 3, item 4 re-check (the defect X8 is fixing; not re-reported): the exit owner waits for a critical section
// an ended thread still holds, inside the EXE's static-TLS DLL_PROCESS_DETACH callback or in main's thread_local
// destructor at process exit. Natively the process-detach form ends with its code (48); the thread_local form
// natively never ends and is V3bPass3Item4 below.
INSTANTIATE_TEST_SUITE_P(Item4Recheck, V3bExitRoute, ::testing::Values("x_pdetach_orphan_cs"),
                         [](const ::testing::TestParamInfo<const char*>& i) { return std::string{i.param}; });

// ---- 3. workers blocked in a lock (or holding one) when the guest ends -------------------------------------------

// Pass 3 re-judgement (ruling item 3: blk_cv_cs flaked on msvc-asan). The guest's blk_* cases (and
// held_stdin_exit) gave the worker a fixed Sleep(150) before main exited; on a loaded sanitizer build the worker
// had sometimes not printed its line yet, so stdout differed from native.
//   Was:  main slept 150 ms, then exited.
//   Now:  the worker announces itself right before its blocking call (after its output); main waits for that
//         (20 s bound), then until the worker's cycle count stops moving (2 s bound), then exits (m11_v3b_app.cpp,
//         main_exits_when_blocked). Nothing else changed: the same comparison with native.
//   Why:  the test is about the end of a blocked worker, not about whether it was scheduled within 150 ms.
class V3bBlockedAtExit : public ::testing::TestWithParam<const char*> {};

TEST_P(V3bBlockedAtExit, BlockedWorkerEndsWithTheGuestAndNothingIsStranded) {
    const std::string c = GetParam();
    Scratch s(c);
    const bool stdin_pipe = c == "held_stdin_exit";
    const ChildResult native = run_native(s, kApp, c, 20000, stdin_pipe);
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kApp, c, "ok", 15000, stdin_pipe);
    expect_matches_native(s, kApp, c, native, h);
}

INSTANTIATE_TEST_SUITE_P(
    Locks, V3bBlockedAtExit,
    ::testing::Values("blk_cs", "blk_srw_x", "blk_srw_s", "blk_cv_srw", "blk_cv_cs", "blk_mutex", "blk_shmutex",
                      "blk_stdcv", "blk_callonce", "blk_future", "blk_lockfile", "blk_magic_static", "blk_join",
                      "held_lockfile_exit", "held_lockfile_exitprocess", "held_lockfile_ret", "held_locale_exit",
                      "held_locale_exitprocess", "held_mutex_exitprocess", "held_stdin_exit", "loop_cs_worker",
                      "loop_mutex_worker", "loop_printf_worker", "lock_semantics", "lostwake_stdcv", "lostwake_srw"),
    [](const ::testing::TestParamInfo<const char*>& i) { return std::string{i.param}; });

// ---- 4. heap ----------------------------------------------------------------------------------------------------

class V3bHeap : public ::testing::TestWithParam<const char*> {};

// Pass 2 re-judgement (V3B-7, ruling: limitation of the sanitizer preset). In an AddressSanitizer build a guest's
// heap blocks come from the host's sanitizer allocator, whose default for an impossible request (2^50 bytes) is to
// report and end the whole host process (exit 1, "requested allocation size ... exceeds maximum supported size")
// instead of returning NULL as the Windows heap does.
//   Was:  the full native comparison under default sanitizer options (failed: host child exit 1, no result).
//   Now:  in an ASan build the host child of "huge" runs with allocator_may_return_null=1 and two measured
//         allocator artifacts are masked (HeapAlloc's last error, the sanitizer's warnings on stderr); every other
//         line, the exit status, stranding, host state and the second guest are still compared with native.
//   Why:  what the default options show is the sanitizer's policy, accepted as a property of the preset; with it
//         neutralised the runtime's own handling of impossible requests is tested in this preset as well.
TEST_P(V3bHeap, HeapMisuseEndsOnlyTheGuestLikeNative) {
    const std::string c = GetParam();
    Scratch s(c);
    ChildResult native = run_native(s, kApp, c);
    ASSERT_TRUE(native.started);
#if defined(__SANITIZE_ADDRESS__)
    std::optional<std::wstring> saved;
    if (c == "huge") {
        wchar_t buf[1024]{};
        const DWORD n = GetEnvironmentVariableW(L"ASAN_OPTIONS", buf, 1024);
        if (n > 0 && n < 1024) saved = std::wstring(buf, n);
        const std::wstring opts = (saved ? *saved + L":" : std::wstring{}) + L"allocator_may_return_null=1";
        SetEnvironmentVariableW(L"ASAN_OPTIONS", opts.c_str());
    }
#endif
    HostRun h = run_private(s, kApp, c);
#if defined(__SANITIZE_ADDRESS__)
    if (c == "huge") {
        SetEnvironmentVariableW(L"ASAN_OPTIONS", saved ? saved->c_str() : nullptr);
        // Two properties of the sanitizer allocator, not of the runtime (measured): a failed HeapAlloc leaves
        // the last error 0 (natively ERROR_NOT_ENOUGH_MEMORY, 8), and each refusal prints a warning to the
        // process's standard error. Both are masked; every other line is still compared with native.
        const std::regex lasterr{R"(HeapAlloc\(2\^50\)=null lasterr=\d+)"};
        const std::regex warning{R"(==\d+==WARNING: AddressSanitizer failed to allocate 0x[0-9a-fA-F]+ bytes\n)"};
        native.out = std::regex_replace(native.out, lasterr, "HeapAlloc(2^50)=null lasterr=<asan>");
        h.guest_out = std::regex_replace(h.guest_out, lasterr, "HeapAlloc(2^50)=null lasterr=<asan>");
        h.guest_err = std::regex_replace(h.guest_err, warning, "");
    }
#endif
    expect_matches_native(s, kApp, c, native, h);
}

INSTANTIATE_TEST_SUITE_P(Heap, V3bHeap,
                         ::testing::Values("hf_malloc", "free_aligned", "msize_interior", "heapsize_stack",
                                           "heapfree_stack", "realloc_freed", "huge", "realloc_stress"),
                         [](const ::testing::TestParamInfo<const char*>& i) { return std::string{i.param}; });

TEST(V3bHeapApis, TheHostProcessHeapIsNeverReachable) {
    // Native: every heap API is present, GetProcessHeaps lists the process heap. Private mode: HeapCreate,
    // HeapDestroy, GetProcessHeaps, HeapLock, HeapUnlock, HeapSetInformation and HeapSummary are not served (a
    // static import fails the load; GetProcAddress returns NULL), so no host heap handle can reach the guest.
    Scratch s("heap_apis");
    const HostRun h = run_private(s, kApp, "heap_apis");
    ASSERT_TRUE(h.first.present) << h.load_error;
    EXPECT_EQ(h.guest_out,
              "GetProcAddress(HeapCreate)=null\nGetProcAddress(HeapDestroy)=null\nGetProcAddress(GetProcessHeaps)=null\n"
              "GetProcAddress(HeapLock)=null\nGetProcAddress(HeapUnlock)=null\nGetProcAddress(HeapSetInformation)=null\n"
              "GetProcAddress(HeapSummary)=null\nHeapWalk(GetProcessHeap()) entries>0:1\nHeapQueryInformation(compat)=1\n");
    EXPECT_EQ(h.first.code, 0u);
}

// ---- 2. DllMain / TLS / FLS lifecycle ---------------------------------------------------------------------------

TEST(V3bLifecycle, ThreadAttachAndDetachBalanceOver2000ShortThreads) {
    Scratch s("churn");
    const ChildResult native = run_native(s, kApp, "churn");
    const HostRun h = run_private(s, kApp, "churn");
    expect_matches_native(s, kApp, "churn", native, h);
    EXPECT_EQ(h.lifecycle, "thread_attach=2000 thread_detach=2000 process_detach=delivered") << describe(native, h);
}

TEST(V3bLifecycle, ThreadAttachAndDetachBalanceWithParallelChurn) {
    Scratch s("churn_parallel");
    const ChildResult native = run_native(s, kApp, "churn_parallel");
    const HostRun h = run_private(s, kApp, "churn_parallel");
    expect_matches_native(s, kApp, "churn_parallel", native, h);
    EXPECT_EQ(h.lifecycle, "thread_attach=2000 thread_detach=2000 process_detach=delivered") << describe(native, h);
}

TEST(V3bLifecycle, ThreadsStartingAndEndingWhileMainExitsLeaveTheHostIntact) {
    // Natively this case's status is not stable (the spawner's std::thread constructor may fail while the
    // process ends, which terminates); only the host's side is checked: exit(43), nothing stranded, host intact,
    // second guest runs, and every DLL_THREAD_DETACH had a DLL_THREAD_ATTACH.
    Scratch s("churn_exit");
    const HostRun h = run_private(s, kApp, "churn_exit");
    ASSERT_TRUE(h.first.present) << h.load_error;
    EXPECT_EQ(h.first.code, 43u) << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean");
    EXPECT_TRUE(h.second.present && h.second.code == 0u) << h.proc.out;
    unsigned a = 0, d = 0;
    ASSERT_EQ(sscanf_s(h.lifecycle.c_str(), "thread_attach=%u thread_detach=%u", &a, &d), 2) << h.lifecycle;
    EXPECT_LE(d, a) << h.lifecycle;
}

TEST(V3bLifecycle, ProcessDetachIsDeliveredOnNormalRoutesAndNotAfterAFatalEnd) {
    struct Case {
        const char* name;
        const char* process_detach;
    };
    const Case kCases[] = {
        {"x_ret", "delivered"},  {"x_exit", "delivered"},   {"x_exitprocess", "delivered"}, {"x_exit_worker", "delivered"},
        {"x_abort", "not-reached"}, {"x_av_main", "not-reached"}, {"x_av_sdtor", "not-reached"},
    };
    for (const Case& k : kCases) {
        SCOPED_TRACE(k.name);
        Scratch s(k.name);
        const HostRun h = run_private(s, kApp, k.name);
        ASSERT_TRUE(h.first.present) << h.load_error;
        EXPECT_NE(h.lifecycle.find(std::string{"process_detach="} + k.process_detach), std::string::npos) << h.lifecycle;
    }
}

// ---- 1/5. what a quarantined guest leaves registered in the host --------------------------------------------------

std::string line_with(const std::string& text, const std::string& prefix) {
    std::istringstream in(normalize(text));
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind(prefix, 0) == 0) return line;
    }
    return {};
}

TEST(V3bQuarantine, AStrandedGuestsConsoleControlHandlerDoesNotStayInTheHost) {
    // The host registers its own console control handler, runs the guest, then raises CTRL_BREAK in its own
    // console. Natively a guest's handlers end with its process. ctrl_exit (handler, nothing stranded) is the
    // control: teardown removes the guest's handler and the host's handler gets the event. ctrl_strand (the same
    // handler, one stranded worker) quarantines the host. Pass 1 (V3B-5): the quarantine path returned before the
    // handlers were removed, so the host's own CTRL_BREAK ran guest code.
    // Pass 2 re-judgement: ctrl_strand stranded its worker in call_once; call_once waiters are now cancellation
    // points (V3B-6 fix), so the old case no longer stranded anything and this test no longer covered quarantine
    // (measured: code 82, stranded 0). The worker now spins without a cancellation point, and the test asserts
    // that the host really was quarantined, so it cannot pass vacuously again.
    Scratch s("ctrl");
    SetEnvironmentVariableW(L"PZ_V3B_CTRL", L"1");
    const HostRun control = run_private(s, kApp, "ctrl_exit");
    const HostRun h = run_private(s, kApp, "ctrl_strand");
    SetEnvironmentVariableW(L"PZ_V3B_CTRL", nullptr);
    ASSERT_TRUE(control.first.present && h.first.present) << control.proc.out << h.proc.out;
    EXPECT_TRUE(h.first.quarantined && h.first.stranded >= 1u) << "ctrl_strand must quarantine the host\n" << h.proc.out;
    EXPECT_EQ(line_with(control.proc.out, "PZV_CTRL "), "PZV_CTRL raised=1 host_handler=1") << control.proc.out;
    EXPECT_EQ(line_with(h.proc.out, "PZV_CTRL "), "PZV_CTRL raised=1 host_handler=1")
        << "after the quarantined guest ended, the host's own CTRL_BREAK went to the guest's handler (guest code "
           "ran in the host, the host's handler never saw the event); natively the guest's handler ended with it\n"
        << h.proc.out << "\nguest stdout:\n" << h.guest_out;
    EXPECT_EQ(h.guest_out.find("guest ctrl handler ran"), std::string::npos) << h.guest_out;
}

TEST(V3bQuarantine, AStrandedThreadCannotRegisterAConsoleControlHandlerAfterTheGuestEnded) {
    // Pass 2 variant of V3B-5: the handler is registered 1.5 s after main called exit(99), by a worker that is
    // stranded (pure compute) and still runs guest code in the quarantined host. The host raises CTRL_BREAK 3 s
    // after the guest ended. Natively the process is gone; here the late registration must not take effect.
    Scratch s("ctrl_late");
    SetEnvironmentVariableW(L"PZ_V3B_CTRL", L"1");
    SetEnvironmentVariableW(L"PZ_V3B_CTRL_DELAY_MS", L"3000");
    const HostRun h = run_private(s, kApp, "p2_ctrl_late");
    SetEnvironmentVariableW(L"PZ_V3B_CTRL_DELAY_MS", nullptr);
    SetEnvironmentVariableW(L"PZ_V3B_CTRL", nullptr);
    ASSERT_FALSE(h.proc.timed_out) << h.proc.out;
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.code, 99u) << h.proc.out;
    EXPECT_TRUE(h.first.quarantined) << "the case must strand its worker\n" << h.proc.out;
    EXPECT_EQ(line_with(h.proc.out, "PZV_CTRL "), "PZV_CTRL raised=1 host_handler=1")
        << "a stranded guest thread registered a console control handler in the quarantined host\n" << h.proc.out;
    EXPECT_EQ(h.guest_out.find("late guest ctrl handler ran"), std::string::npos) << h.guest_out;
}

// ---- 6. fast-fail emulation (ADR-062 item 6) ---------------------------------------------------------------------

TEST(V3bFastFail, OriginalConditionIsRecordedForEveryFallback) {
    // Native: each case ends with STATUS_STACK_BUFFER_OVERRUN (0xC0000409) through __fastfail. ADR-062 item 6:
    // the guest ends with 0xC0000409 "and the original condition is recorded". Measured at a5e0f40: the
    // inventory records STATUS_FATAL_APP_EXIT (abort, terminate, purecall) and STATUS_INVALID_CRUNTIME_PARAMETER
    // (invalid parameter); the /GS check compiled into the guest EXE takes the same fallback but its caller is
    // not a private module (private_win32.cpp:361-363, 397), so it ends through a plain TerminateProcess with
    // nothing recorded. (The condition reaches only the optional inventory file; GuestExitStatus has no field.)
    const struct {
        const char* name;
        const char* condition;
    } kCases[] = {{"x_abort", "0x40000015"}, {"x_terminate", "0x40000015"}, {"x_purecall", "0x40000015"},
                  {"x_ipp_default", "0xC0000417"}, {"x_gs_overrun", "0xC0000409"}};
    for (const auto& k : kCases) {
        SCOPED_TRACE(k.name);
        Scratch s(k.name);
        const ChildResult native = run_native(s, kApp, k.name);
        const HostRun h = run_private(s, kApp, k.name);
        ASSERT_TRUE(h.first.present) << h.load_error;
        EXPECT_EQ(h.first.code, native.exit_code) << h.proc.out;
        EXPECT_NE(h.fastfail.find(std::string{"condition "} + k.condition), std::string::npos)
            << "no fast-fail condition recorded (native: __fastfail, exit 0xC0000409)\n" << h.proc.out;
    }
}

// ---- 5. state between guests ------------------------------------------------------------------------------------

TEST(V3bState, StateAGuestChangedIsNotSeenByTheHostOrTheNextGuest) {
    // Baseline: what a private guest of probe_state prints after a guest that changed nothing.
    Scratch s("state");
    const HostRun base = run_private(s, kApp, "ok", "probe_state");
    ASSERT_TRUE(base.second.present) << base.proc.out;
    const HostRun h = run_private(s, kApp, "set_state", "probe_state");
    ASSERT_TRUE(h.first.present) << h.load_error;
    EXPECT_EQ(h.first.code, 0u);
    EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean")
        << h.proc.out;
    EXPECT_EQ(h.second_out, base.second_out) << "the next guest sees state the previous guest left";
    // Native (fresh process) values of the same probe, except the error mode, which a native child inherits
    // from its parent.
    const ChildResult native = run_native(s, kApp, "probe_state");
    std::string n = normalize(native.out);
    std::string g = h.second_out;
    const std::regex errmode{R"(SetErrorMode prev=0x[0-9A-F]+\n)"};
    EXPECT_EQ(std::regex_replace(g, errmode, ""), std::regex_replace(n, errmode, ""));
}

TEST(V3bState, GuestAndHostOutputKeepTheirOrder) {
    Scratch s("order");
    const HostRun h = run_private(s, kApp, "ok", "stdout_order");
    ASSERT_TRUE(h.order_ok) << h.proc.out;
    EXPECT_EQ(h.second_out, "guest line 1 (buffered)\nguest line 2 (buffered)\n") << h.proc.out;
}

// ---- 6. concrt140 -----------------------------------------------------------------------------------------------

// Pass 2 re-judgement (V3B-4, ruling: the concrt140 scheduler is an explicit unsupported feature).
//   Was:  ConcrtWorksLikeNative - the full native comparison (natively every case prints its result and exits 0).
//   Now:  ConcrtIsRefusedExplicitlyAndEndsOnlyTheGuest - the unsupported outcome, asserted exactly as measured:
//         concrt140's LoadLibrary("combase.dll") is refused with a recorded refusal that names the reason; scheduler
//         creation then throws scheduler_resource_allocation_error 0x8007007E, which ppl_cr_catch catches (exit 0)
//         and the other cases do not (abort: fast-fail condition 0x40000015 recorded, guest ends 0xC0000409);
//         nothing is stranded, the host state is intact and a second guest runs.
//   Why:  an explicit, recorded, guest-only failure is what the ruling promises; the test now pins that promise,
//         so a silent change (a hang, a stranded scheduler thread, a host-wide COM apartment) still fails it.
class V3bConcrt : public ::testing::TestWithParam<const char*> {};

TEST_P(V3bConcrt, ConcrtIsRefusedExplicitlyAndEndsOnlyTheGuest) {
    const std::string c = GetParam();
    Scratch s(c);
    const HostRun h = run_private(s, kPpl, c);
    ASSERT_FALSE(h.proc.timed_out) << h.proc.out;
    ASSERT_TRUE(h.first.present) << "no guest result; load error: " << h.load_error << "\n" << clip(h.proc.out);
    const bool combase_refused = std::any_of(h.refusals.begin(), h.refusals.end(), [](const std::string& r) {
        return r.find("LoadLibrary | combase.dll") != std::string::npos;
    });
    EXPECT_TRUE(combase_refused) << "no recorded refusal of combase.dll\n" << clip(h.proc.out);
    if (c == "ppl_cr_catch") {
        EXPECT_EQ(h.first.code, 0u) << h.proc.out;
        EXPECT_EQ(h.guest_out, "scheduler_resource_allocation_error hr=0x8007007E\n") << h.proc.out;
    } else {
        EXPECT_EQ(h.first.reason, "AbortOrTerminate") << h.proc.out;
        EXPECT_EQ(h.first.code, 0xC0000409u) << h.proc.out;
        EXPECT_NE(h.fastfail.find("condition 0x40000015"), std::string::npos) << h.proc.out;
    }
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_FALSE(h.first.quarantined) << h.proc.out;
    EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean")
        << h.proc.out;
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_TRUE(h.end && h.proc.exit_code == 0u) << h.proc.out;
}

INSTANTIATE_TEST_SUITE_P(Concrt, V3bConcrt, ::testing::Values("ppl_cr", "ppl_cr_catch", "ppl_invoke", "ppl_for"),
                         [](const ::testing::TestParamInfo<const char*>& i) { return std::string{i.param}; });

// ---- 4/7. memory per cycle ----------------------------------------------------------------------------------------

struct CycleSlope {
    bool ok{false};
    double slope{0.0};
    unsigned first_handles{0};
    unsigned last_handles{0};
    std::string diag;
};

// Runs `cycles` guests of one case in one host process (pz_m11_verify3b_host cycles) and fits the host's private
// bytes over cycles from..cycles by least squares.
CycleSlope cycle_slope(const Scratch& s, const std::string& c, unsigned cycles, unsigned from) {
    CycleSlope out{};
    const ChildResult r = run_child(quoted(PZ_M11_V3B_HOST) + L" cycles " + quoted(s.dir / "guest" / kApp) + L" " + widen(c) +
                                        L" " + std::to_wstring(cycles),
                                    s.dir / "guest", s.dir / ("cycles_" + c + ".out"), s.dir / ("cycles_" + c + ".err"), 1200000);
    out.diag = clip(r.out) + clip(r.err);
    if (r.timed_out) return out;
    std::istringstream in(r.out);
    std::string line;
    std::vector<std::pair<double, double>> pts;
    bool codes_ok = true;
    while (std::getline(in, line)) {
        unsigned i = 0, hc = 0, code = 0, stranded = 0;
        unsigned long long pb = 0;
        if (sscanf_s(line.c_str(), "PZV_CYCLE %u private=%llu handles=%u code=%u stranded=%u", &i, &pb, &hc, &code, &stranded) == 5) {
            codes_ok = codes_ok && code == 0u && stranded == 0u;
            if (i == from) out.first_handles = hc;
            out.last_handles = hc;
            if (i >= from) pts.emplace_back(static_cast<double>(i), static_cast<double>(pb));
        }
    }
    if (!codes_ok || pts.size() != cycles - from + 1u) return out;
    double mx = 0, my = 0;
    for (auto& p : pts) { mx += p.first; my += p.second; }
    mx /= static_cast<double>(pts.size());
    my /= static_cast<double>(pts.size());
    double sxx = 0, sxy = 0;
    for (auto& p : pts) { sxx += (p.first - mx) * (p.first - mx); sxy += (p.first - mx) * (p.second - my); }
    out.slope = sxy / sxx;
    out.ok = true;
    return out;
}

#if !defined(__SANITIZE_ADDRESS__)
TEST(V3bMemory, AGuestThatLeaks50MiBPerRunIsFullyReclaimed1000Cycles) {
    // Each run mallocs and touches 50 MiB plus 20000 small blocks and never frees them. After the guest ends its
    // heap must be gone: least-squares slope of the host's private bytes over cycles 6..1000 (the window of the
    // ADR-062 endurance tool) below 16384 bytes per cycle, and no handle growth. (A 21..300 window is dominated by
    // warm-up: measured 16217 and 18134 B/cycle in two runs, while 501..1000 is about 3 KB/cycle.)
    Scratch s("leak50");
    const CycleSlope r = cycle_slope(s, "leak50", 1000, 6);
    ASSERT_TRUE(r.ok) << r.diag;
    std::printf("V3B leak50: private-bytes slope over cycles 6..1000 = %.1f bytes/cycle, handles %u -> %u\n", r.slope,
                r.first_handles, r.last_handles);
    EXPECT_LT(r.slope, 16384.0);
    EXPECT_LE(r.last_handles, r.first_handles + 2u);
}
#else
TEST(V3bMemory, GuestBlocksLeftAllocatedAreReclaimedInASanitizerBuild) {
    // Pass 2 re-judgement of the 50 MiB test for the AddressSanitizer preset (V3B-7, ruling: limitation of the
    // preset).
    //   Was:  the release criterion (absolute slope < 16384 B/cycle over 1000 cycles); measured 3629153 B/cycle.
    //   Now:  a differential: slope of leak_small (20000 blocks of 48 bytes, never freed) minus the slope of "ok"
    //         (a guest that leaks nothing), both 200 cycles with quarantine_size_mb=0, below 262144 B/cycle.
    //   Why:  the absolute growth is not the guest's leak - "ok" alone grows the ASan host by 3182683 B/cycle
    //         (1570766 with quarantine_size_mb=0, 150 cycles); that part is accepted as the preset's limitation.
    //         What the preset can still show is whether blocks a guest left allocated are reclaimed, and they are
    //         not: with quarantine_size_mb=0, leak_small 2627954 vs ok 1570766 B/cycle (+1.06 MB = 20000 x 48 B
    //         plus ASan's chunk headers), while leak_big (one 50 MiB block) 1568434 matches ok. Cause: teardown
    //         destroys the private heap and forgets live_blocks (private_runtime.cpp:883-888); in this build the
    //         sanitizer serves the heap's blocks from its own allocator (private_win32.cpp:1697-1700), so
    //         HeapDestroy does not release them - the runtime already holds the list of every live block (V3B-16).
    //
    // Pass 3 re-judgement (ruling item 1: V3B-16 is a property of the sanitizer preset; the free loop was not merged).
    //   Was:  leak_small minus "ok" (a guest that allocates almost nothing) below 262144 B/cycle.
    //   Now:  leak_small minus churn_small below 262144 B/cycle. churn_small allocates the same 20000 x 48 B blocks
    //         and frees them again before returning, so both guests leave the same heap shape behind except for the
    //         blocks still allocated at teardown.
    //   Why:  the premise ("blocks left allocated are not reclaimed, freed ones are") was refuted by my own
    //         reproduction of the fix worker's probe (scratchpad\x6\asanheap, this machine, MSVC 14.42 ASan runtime,
    //         quarantine_size_mb=0, B/cycle): HeapCreate + 20000 x 48 B + HeapDestroy without freeing 573088
    //         (601292 with a thread), freeing every block first 542778 (631135); without HeapDestroy, freed, 0. The
    //         residue comes from destroying a heap that held that many blocks under ASan, freed or not, so "ok" was
    //         the wrong baseline: it measured the heap's size, not the blocks left allocated. The differential
    //         against churn_small still fails if live blocks are ever retained beyond what freeing them leaves.
    Scratch s("leak_asan");
    wchar_t buf[1024]{};
    const DWORD n = GetEnvironmentVariableW(L"ASAN_OPTIONS", buf, 1024);
    const std::optional<std::wstring> saved = (n > 0 && n < 1024) ? std::optional<std::wstring>(std::wstring(buf, n)) : std::nullopt;
    SetEnvironmentVariableW(L"ASAN_OPTIONS", ((saved ? *saved + L":" : std::wstring{}) + L"quarantine_size_mb=0").c_str());
    const CycleSlope base = cycle_slope(s, "ok", 200, 21);
    const CycleSlope churn = cycle_slope(s, "churn_small", 200, 21);
    const CycleSlope leak = cycle_slope(s, "leak_small", 200, 21);
    SetEnvironmentVariableW(L"ASAN_OPTIONS", saved ? saved->c_str() : nullptr);
    ASSERT_TRUE(base.ok) << base.diag;
    ASSERT_TRUE(churn.ok) << churn.diag;
    ASSERT_TRUE(leak.ok) << leak.diag;
    std::printf("V3B asan: private-bytes slope over cycles 21..200: ok %.1f, churn_small %.1f, leak_small %.1f bytes/cycle\n",
                base.slope, churn.slope, leak.slope);
    EXPECT_LT(leak.slope - churn.slope, 262144.0)
        << "blocks the guest left allocated cost more per cycle than the same blocks freed before the guest ended";
}
#endif

// ---- pass 2: adversarial variants of the fixed findings ----------------------------------------------------------

struct P2Case {
    const char* name;
    const char* second;
};

class V3bPass2 : public ::testing::TestWithParam<P2Case> {};

// Full native comparison with a chosen second guest: p2_cv_wakeall wakes the condition variables the first guest
// left waiters on (and 4096 more) and then waits on one itself, so a dangling waiter node of the first guest or a
// stale shard is touched; p2_tp_simple submits and waits for ten thread-pool items after a guest that used (or
// ended inside) the pool.
TEST_P(V3bPass2, EndsLikeNativeAndTheChosenSecondGuestRuns) {
    const P2Case k = GetParam();
    Scratch s(k.name);
    const ChildResult native = run_native(s, kApp, k.name);
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kApp, k.name, k.second);
    expect_matches_native(s, kApp, k.name, native, h, k.second);
}

INSTANTIATE_TEST_SUITE_P(
    Variants, V3bPass2,
    ::testing::Values(
        // V3B-1: condition variables
        P2Case{"p2_cv_storm", "ok"},                // 16 consumers (half timed 5 ms), 4000 notify_one
        P2Case{"p2_cv_shards", "ok"},               // 192 variables, wake in reverse, no wrong wake
        P2Case{"p2_cv_timed", "ok"},                // timeouts, error 1460, condition_variable_any + shared_mutex, SRW shared waiters
        P2Case{"p2_cvq_exit", "p2_cv_wakeall"},     // exit(88) with timed and untimed waiters queued
        P2Case{"p2_cvq_fault", "p2_cv_wakeall"},    // access violation with waiters queued
        // V3B-2: exit owner (p2_late_release_* are below: their stdout order races natively too)
        P2Case{"p2_owner_cv_atexit", "ok"},       // an atexit handler waits on a condition variable a worker signals
        P2Case{"p2_owner_once_atexit", "ok"},       // an atexit handler enters call_once a worker is inside
        P2Case{"p2_heap_lock_orphan", "ok"},        // a worker loops malloc/free holding stdout when main exits
        P2Case{"p2_fls_orphan", "ok"},              // main's FLS callback locks a mutex a malloc-looping worker holds
        // T4-1: thread pool
        P2Case{"p2_tp_cap", "p2_tp_simple"},        // 600 blocking items against the 500-worker cap
        P2Case{"p2_tp_nested", "p2_tp_simple"},     // 40 items each submitting children and waiting for them
        P2Case{"p2_tp_tls", "ok"},                  // thread_local values per worker stay consistent
        P2Case{"p2_tp_exit", "p2_tp_simple"},       // exit(97) from a pool item
        P2Case{"p2_tp_av", "p2_tp_simple"},         // access violation in a pool item
        P2Case{"p2_tp_timer_exit", "p2_tp_simple"}  // exit(98) while a pool timer fires every millisecond
        ),
    [](const ::testing::TestParamInfo<P2Case>& i) { return std::string{i.param.name}; });

TEST(V3bPass2Cv, AGuestTimedOutWithQueuedWaitersLeavesNothingTheNextGuestTouches) {
    // Natively p2_cvq_timeout never ends (main waits on a variable nobody wakes). Private mode: the host's timeout
    // ends it, nothing is stranded, and the second guest wakes the same variables and waits on one itself.
    Scratch s("cvq_timeout");
    const HostRun h = run_private(s, kApp, "p2_cvq_timeout", "p2_cv_wakeall", 2000);
    ASSERT_FALSE(h.proc.timed_out) << h.proc.out;
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.reason, "Timeout") << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean")
        << h.proc.out;
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_EQ(h.second_out, "wakeall guest: waiter woke\n") << h.proc.out;
}

TEST(V3bPass2Owner, AWorkerReleasingTheStdoutLockAfterExitDoesNotStrand) {
    // A worker holds the stdout lock 150 ms / 600 ms past main's exit(). After the release the worker and main
    // race for the stream (who appends first, whose fflush writes), natively too, so only the exit status,
    // stranding, the host and the second guest are compared.
    for (const char* c : {"p2_late_release_150", "p2_late_release_600"}) {
        SCOPED_TRACE(c);
        Scratch s(c);
        const ChildResult native = run_native(s, kApp, c);
        const HostRun h = run_private(s, kApp, c);
        ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
        EXPECT_EQ(h.first.code, native.exit_code) << describe(native, h);
        EXPECT_EQ(h.first.stranded, 0u) << describe(native, h);
        EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean");
        EXPECT_TRUE(h.second.present && h.second.code == 0u) << describe(native, h);
    }
}

TEST(V3bPass2Tp, ExitThreadFromAPoolItemEndsOnlyThatItemAndThePoolKeepsWorking) {
    // ExitThread inside a pool callback is not a supported pattern natively: run alone, 20 of 20 native runs
    // printed "ran=1, next callback ran=1" and exited 0, but under ctest -j 4 one native run ended 0xC000071C
    // (STATUS_INVALID_THREAD, raised by the pool). The native status is therefore not compared; private mode must
    // end the guest normally, strand nothing and leave the pool usable for the next guest.
    Scratch s("tp_exitthread");
    const HostRun h = run_private(s, kApp, "p2_tp_exitthread", "p2_tp_simple");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_TRUE(h.first.code == 0u || h.first.code == 0xC000071Cu) << h.proc.out;
    EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean");
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_EQ(h.second_out, "tp simple 10\n") << h.proc.out;
}

// ---- pass 2: new findings ----------------------------------------------------------------------------------------

TEST(V3bPass2Finding, V3B13_ASuspendedGuestThreadDoesNotStrandTheHost) {
    // V3B-13. A worker sleeps in a loop; main suspends it (SuspendThread -> 0) and calls exit(96).
    // Native: exit 0x60 in about 0.07 s; process teardown ends the suspended thread like any other.
    // Measured at 1f3cdd0: exit 96 but stranded=1, the host is quarantined (the second guest is refused) after
    // about 2.3 s. The private SuspendThread passes the request to ::SuspendThread (private_win32.cpp:1488) and the
    // exit path neither resumes nor ends a suspended guest thread, so it never reaches a cancellation point.
    Scratch s("suspended_exit");
    const ChildResult native = run_native(s, kApp, "p2_suspended_exit");
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kApp, "p2_suspended_exit");
    expect_matches_native(s, kApp, "p2_suspended_exit", native, h);
}

TEST(V3bPass2Finding, V3B15_TrySubmitThreadpoolCallbackIsProvidedLikeTheOtherPoolFunctions) {
    // V3B-15. Natively all nine thread-pool functions the case looks up exist. Private mode provides eight:
    // TrySubmitThreadpoolCallback has no entry in the private registry (private_win32.cpp:2823-2828), so a static
    // import fails the guest's load and GetProcAddress returns NULL ("exported natively by kernel32.dll but not
    // provided to guests"), although it is the simplest documented way to queue pool work.
    Scratch s("tp_avail");
    const ChildResult native = run_native(s, kApp, "p2_tp_avail");
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kApp, "p2_tp_avail");
    expect_matches_native(s, kApp, "p2_tp_avail", native, h);
}
// V3B-14 (ExitProcess from a DLL_THREAD_DETACH TLS callback) is the V3bExitRoute case x_tls_thdetach_exitprocess.

// ---- pass 3: the X8 lock table, X6 suspend/resume, X4 fast-fail recognition ---------------------------------------

class V3bPass3 : public ::testing::TestWithParam<P2Case> {};

// Full native comparison (exit status, both streams, stranding, host state, the chosen second guest, both waiter
// tables empty after each guest).
TEST_P(V3bPass3, EndsLikeNativeAndTheChosenSecondGuestRuns) {
    const P2Case k = GetParam();
    Scratch s(k.name);
    ChildResult native = run_native(s, kApp, k.name, 60000);
    // Pass 5: the native reference of p3_suspend_race_exit can itself deadlock (four threads suspend a fifth while
    // main exits; the coordinator saw one native time-out in a parallel run). The reference is taken again, up to
    // three runs in all; the private run is judged as before.
    for (int retry = 0; retry < 2 && native.timed_out && std::string{k.name} == "p3_suspend_race_exit"; ++retry) {
        std::printf("native reference of %s timed out; taken again\n", k.name);
        native = run_native(s, kApp, k.name, 60000);
    }
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kApp, k.name, k.second, 60000);
    expect_matches_native(s, kApp, k.name, native, h, k.second);
}

INSTANTIATE_TEST_SUITE_P(
    Variants, V3bPass3,
    ::testing::Values(
        // lock table (X8)
        P2Case{"p3_lock_storm", "ok"},                  // 16 threads, 5 locks in ONE shard: recursive CS, TryEnter, SRW x/s mixed
        P2Case{"p3_srw_cross", "ok"},                   // SRW released by a third thread, 20 hand-offs, none slower than 60 ms
        P2Case{"p3_lasterr", "ok"},                     // last error across contended waits and waking releases
        P2Case{"p3_waiters_exit", "p3_waiters_reuse"},  // exit(108) with 48 registered waiters; the next guest reuses the locks
        P2Case{"p3_waiters_fault", "p3_waiters_reuse"}, // the same, ended by an access violation
        P2Case{"p3_reinit_waiters", "ok"},              // InitializeCriticalSection / InitializeSRWLock over waiters
        P2Case{"p3_delete_waiters", "ok"},              // DeleteCriticalSection with waiters
        P2Case{"p3_lock_unmapped", "ok"},               // EnterCriticalSection on an unmapped address
        P2Case{"p3_srw_unowned", "ok"},                 // ReleaseSRWLockExclusive of a free lock
        // suspend / resume (X6, V3B-13)
        P2Case{"p3_kb_suspend_exit", "ok"},             // SuspendThread reached through kernelbase.dll, then exit
        P2Case{"p3_suspend_main_exit", "ok"},           // a worker suspends main and calls exit
        P2Case{"p3_suspend_pool_exit", "p2_tp_simple"}, // main suspends a pool worker and calls exit
        // four threads suspend/resume one thread in a loop while main exits; hangs the host in about 1 of 14 runs
        // (V3B-20; the deterministic reproducer is V3bPass3Finding.V3B20_...)
        P2Case{"p3_suspend_race_exit", "ok"}),
    [](const ::testing::TestParamInfo<P2Case>& i) { return std::string{i.param.name}; });

TEST(V3bPass3Locks, AGuestTimedOutWithRegisteredLockWaitersLeavesBothTablesEmpty) {
    // Natively p3_waiters_timeout never ends. Private mode: the host's timeout ends it with 48 waiters registered
    // in the lock table; nothing is stranded, both tables are empty, and the next guest uses the same locks.
    Scratch s("waiters_timeout");
    const HostRun h = run_private(s, kApp, "p3_waiters_timeout", "p3_waiters_reuse", 3000);
    ASSERT_FALSE(h.proc.timed_out) << h.proc.out;
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.reason, "Timeout") << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
    EXPECT_EQ(h.tables2, "locks=0 cvs=0") << h.proc.out;
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_EQ(h.second_out, "reuse: cs=36000 srw=36000\n") << h.proc.out;
}

TEST(V3bPass3Locks, ContendedThroughputStaysWithinAFactorOfNative) {
    // 4 threads x 250000 x (CS + SRW), all contended. X8 measured 1.2-2.7x native per lock kind; the bound here
    // (8x + 500 ms) only catches a regression to the slice-bounded behaviour (a lost wake costs up to 100 ms).
    Scratch s("lock_bench");
    const ChildResult native = run_native(s, kApp, "p3_lock_bench", 120000);
    const HostRun h = run_private(s, kApp, "p3_lock_bench", "ok", 120000);
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    double n_ms = 0, p_ms = 0;
    long long n1 = 0, n2 = 0;
    ASSERT_EQ(sscanf_s(normalize(native.out).c_str(), "bench n=%lld elapsed_ms=%lf", &n1, &n_ms), 2) << native.out;
    ASSERT_EQ(sscanf_s(h.guest_out.c_str(), "bench n=%lld elapsed_ms=%lf", &n2, &p_ms), 2) << h.guest_out;
    std::printf("V3B lock bench: native %.1f ms, private %.1f ms (x%.2f)\n", n_ms, p_ms, p_ms / (n_ms > 0 ? n_ms : 1));
    EXPECT_EQ(n1, 2000000);
    EXPECT_EQ(n2, 2000000);
    EXPECT_LE(p_ms, 8.0 * n_ms + 500.0);
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
}

TEST(V3bPass3Suspend, Wow64SuspendThreadIsNotOfferedAndTheRefusalIsRecorded) {
    // Known difference: natively GetProcAddress(kernel32, "Wow64SuspendThread") is non-NULL and suspends a 64-bit
    // thread too (-> 0). Private mode does not offer it (a second way around the tracked SuspendThread): NULL, a
    // recorded refusal, and the guest still ends like natively.
    Scratch s("wow64_suspend");
    const ChildResult native = run_native(s, kApp, "p3_wow64_suspend_exit");
    const HostRun h = run_private(s, kApp, "p3_wow64_suspend_exit");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(normalize(native.out), "Wow64SuspendThread -> 0; main calls exit(103)\n");
    EXPECT_EQ(h.guest_out, "Wow64SuspendThread -> -2; main calls exit(103)\n") << h.proc.out;
    EXPECT_EQ(h.first.code, native.exit_code);
    EXPECT_EQ(h.first.stranded, 0u);
    EXPECT_TRUE(std::any_of(h.refusals.begin(), h.refusals.end(), [](const std::string& r) {
        return r.find("Wow64SuspendThread") != std::string::npos;
    })) << h.proc.out;
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
}

TEST(V3bPass3Suspend, AHandleWithoutQueryAccessIsRefusedAndRecorded) {
    // Known difference (X6): SuspendThread on a handle that has THREAD_SUSPEND_RESUME but not
    // THREAD_QUERY_LIMITED_INFORMATION. Natively the thread is suspended (-> 0). Private mode cannot identify the
    // thread to resume it at exit, so it refuses: -1, ERROR_ACCESS_DENIED, and a recorded refusal.
    Scratch s("suspend_noquery");
    const ChildResult native = run_native(s, kApp, "p3_suspend_noquery");
    const HostRun h = run_private(s, kApp, "p3_suspend_noquery");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(normalize(native.out), "SuspendThread(handle without query access) -> 0 err 0\n");
    EXPECT_EQ(h.guest_out, "SuspendThread(handle without query access) -> -1 err 5\n") << h.proc.out;
    EXPECT_TRUE(std::any_of(h.refusals.begin(), h.refusals.end(), [](const std::string& r) {
        return r.find("SuspendThread") != std::string::npos && r.find("THREAD_QUERY_LIMITED_INFORMATION") != std::string::npos;
    })) << h.proc.out;
    EXPECT_EQ(h.first.code, 0u);
    EXPECT_EQ(h.first.stranded, 0u);
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
}

TEST(V3bPass3Finding, V3B18_AThreadSuspendedWhileReleasingALockStallsUnrelatedReleasesInItsShard) {
    // V3B-18 (see the case p3_shard_suspend in m11_v3b_app.cpp). Three critical sections in one shard of the lock
    // table; one has a registered waiter, so every release of a lock of that shard takes the shard's SRW lock
    // (private_sync.cpp lock_wake_slow). Thread A releases its own lock in a loop; H suspends A, enters and leaves
    // a free, uncontended, unrelated lock, resumes A - 3000 rounds; a watchdog in main resumes A if H makes no
    // progress for 1 s. Natively an uncontended release never waits: "stalled=no".
    // Measured at ed46211, release: native "stalled=no"; private "stalled=yes" - H's LeaveCriticalSection of a
    // free lock blocked in lock_wake_slow (AcquireSRWLockExclusive of the shard) behind A, which was suspended
    // while it held the shard lock, until the watchdog resumed A. Without the watchdog (a program that suspends a
    // thread and then releases its own lock - a sampling profiler, a GC, a debugger-like tool) the guest hangs
    // until the host timeout. The CV engine's shard lock (private_sync.cpp, the cv shard functions) has the same
    // shape.
    Scratch s("shard_suspend");
    const ChildResult native = run_native(s, kApp, "p3_shard_suspend", 60000);
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kApp, "p3_shard_suspend", "ok", 60000);
    expect_matches_native(s, kApp, "p3_shard_suspend", native, h);
}

TEST(V3bPass3Finding, V3B20_SuspendingAThreadInsideARuntimeLockDeadlocksTheHost) {
    // V3B-20. A worker calls FlsGetValue in a loop; main suspends and resumes it 20000 times (a sampling
    // profiler's pattern), then exit(110). Natively: about 0.1 s, exit 110. Private mode: k_FlsGetValue holds
    // GuestRuntime::mutex (kernel32_provider.cpp:912); when the worker is suspended there, the next ResumeThread
    // classifies its handle under the same mutex (private_win32.cpp:56, from p_ResumeThread at :1784) before it
    // resumes anything, so main blocks for good. The host's own timeout path then blocks on the same mutex
    // (GuestRuntime::claim_exit, guest_runtime.cpp:567, from GuestProcess::run, guest_process.cpp:869; in the race
    // case replace_exit_status, :580, from :873), so the HOST hangs, not only the guest: no timeout, no quarantine.
    // Measured at ed46211, release: every run (the watchdog fired after 25 s; worker suspended in
    // fls_index_valid, kernel32_provider.cpp:912; main in classify_guest_handle, private_win32.cpp:56). The handle
    // must be the one CreateThread returned (a duplicated handle is found under PrivateRuntimeState::mutex first). Seen first by chance in p3_suspend_race_exit (2 of 27 runs; the target
    // was suspended inside its DLL_THREAD_ATTACH FlsSetValue, and main's exit blocked in
    // begin_private_runtime_exit, guest_runtime.cpp:1433). The host watchdog (PZ_V3B_WATCHDOG_MS) prints every
    // thread's stack and ends the host child so the test reports instead of waiting.
    Scratch s("suspend_in_runtime_lock");
    const ChildResult native = run_native(s, kApp, "p3_suspend_in_runtime_lock", 30000);
    ASSERT_TRUE(native.started);
    SetEnvironmentVariableW(L"PZ_V3B_WATCHDOG_MS", L"30000");
    const HostRun h = run_private(s, kApp, "p3_suspend_in_runtime_lock", "ok", 10000);
    SetEnvironmentVariableW(L"PZ_V3B_WATCHDOG_MS", nullptr);
    ASSERT_NE(h.proc.exit_code, 0xDEAD0002u) << "the host hung (watchdog fired); stacks:\n" << clip(h.guest_out + h.proc.out, 12000);
    expect_matches_native(s, kApp, "p3_suspend_in_runtime_lock", native, h);
}

TEST(V3bPass3Finding, V3B22_AnExeThatMimicsTheGsFallbackAndContinuesIsNotEnded) {
    // V3B-22 (X4 false positive). x_ff_mimic: SetErrorMode(SEM_NOGPFAULTERRORBOX), probe PF_FASTFAIL_AVAILABLE,
    // SetUnhandledExceptionFilter(NULL), then UnhandledExceptionFilter with a non-continuable
    // STATUS_STACK_BUFFER_OVERRUN record (one parameter, address = the captured Rip in the EXE) - a crash reporter's
    // self-test could look like this - and the program prints the result and returns 0. Natively the filter returns
    // 1 and the program goes on (exit 0). Private mode: the guest is ended as a fast fail (AbortOrTerminate,
    // 0xC0000409) at the UnhandledExceptionFilter call (private_win32.cpp:444-457, 486-489): the recognition rule
    // matches the shape of the call, which an application can produce without any runtime failure.
    //
    // Pass 4 re-judgement (ruling: V3B-22 is a RECORDED DIFFERENCE; the verifier accepts it).
    //   Was:  the full native comparison (exit 0, the "returned 1" line and the program's normal end).
    //   Now:  the recorded private behaviour exactly: AbortOrTerminate with 0xC0000409, the fast-fail record
    //         "UnhandledExceptionFilter condition 0xC0000409 ended as 0xC0000409 (AbortOrTerminate)", the guest's
    //         output ends at the call (nothing after it runs, no DLL_PROCESS_DETACH), nothing stranded, host intact,
    //         a second guest runs; and the native reference is still exit 0 with the program going on, so the
    //         difference itself stays pinned (if either side changes, this test fails and the record is stale).
    //   Why:  the ruling changes what the correct private answer is.
    Scratch s("ff_mimic");
    const ChildResult native = run_native(s, kApp, "x_ff_mimic");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u);
    EXPECT_EQ(normalize(native.out),
              "tls process_attach main\nUnhandledExceptionFilter returned 1; the program goes on and returns 0\n"
              "thread_local dtor unset\nstatic dtor\ntls process_detach main\n");
    const HostRun h = run_private(s, kApp, "x_ff_mimic");
    ASSERT_FALSE(h.proc.timed_out) << h.proc.out;
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.reason, "AbortOrTerminate") << h.proc.out;
    EXPECT_EQ(h.first.code, 0xC0000409u) << h.proc.out;
    EXPECT_EQ(h.fastfail, "UnhandledExceptionFilter condition 0xC0000409 ended as 0xC0000409 (AbortOrTerminate)")
        << h.proc.out;
    EXPECT_EQ(h.guest_out, "tls process_attach main\n") << h.proc.out;
    EXPECT_EQ(h.lifecycle, "thread_attach=0 thread_detach=0 process_detach=not-reached") << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean");
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
}

TEST(V3bPass3Known, MainEndingWithExitThreadEndsTheGuestWithThatCode) {
    // Known difference (documented M11-A deviation, guest_runtime.cpp:166-167), pinned. x_tls_main_exitthread: a
    // worker is running, main calls ExitThread(5), and main's own DLL_THREAD_DETACH TLS callback would call
    // ExitProcess(41). Natively (measured): main gets DLL_THREAD_DETACH, the ExitProcess inside it ends the process
    // with the loader's fast fail 0xC0000409 (the V3B-14 rule). Private mode: main's ExitThread is a process exit
    // with code 5 - DLL_PROCESS_DETACH and main's thread_local destructors run, DLL_THREAD_DETACH does not, and the
    // running worker is ended. Asserted: that outcome exactly, nothing stranded, host intact, a second guest runs.
    Scratch s("main_exitthread");
    const ChildResult native = run_native(s, kApp, "x_tls_main_exitthread");
    EXPECT_EQ(native.exit_code, 0xC0000409u);
    const HostRun h = run_private(s, kApp, "x_tls_main_exitthread", "probe_state");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.code, 5u) << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_NE(h.guest_out.find("main calls ExitThread(5)\nfls callback main\ntls process_detach main\nthread_local dtor main\n"),
              std::string::npos)
        << h.guest_out;
    EXPECT_EQ(h.guest_out.find("calls ExitProcess(41)"), std::string::npos) << h.guest_out;
    EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean");
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
}

TEST(V3bPass3Item4, MainsThreadLocalDestructorWaitingForAnOrphanedSectionEndsByTheHostTimeoutWithoutStranding) {
    // Item 4 re-check, second form. Natively this case never ends (measured: still running after 20 s): main's
    // thread_local destructors run inside exit(), before the loader's shutdown, where a wait for a critical
    // section whose owner ended is not ended by the loader. So private mode is not compared with native; the host's
    // timeout must end it without stranding the exit owner or quarantining the host. (The DLL_PROCESS_DETACH form,
    // which natively ends with the guest's code, is Item4Recheck/x_pdetach_orphan_cs.)
    Scratch s("tl_main_orphan_cs");
    const HostRun h = run_private(s, kApp, "x_tl_main_orphan_cs", "ok", 5000);
    ASSERT_FALSE(h.proc.timed_out) << h.proc.out;
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.reason, "Timeout") << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_FALSE(h.first.quarantined) << h.proc.out;
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
}

#if defined(PZ_M11_V3B_GSDLL) && defined(PZ_M11_V3B_GSEXE)
TEST(V3bPass3FastFail, AGuestDllWithItsOwnGsCheckIsRefusedExplicitlySoTheX4RuleCannotMissIt) {
    // X4 false-negative probe: the /GS check of an application DLL (its own statically linked __report_gsfailure,
    // which the EXE-image rule does not cover). Natively both forms fast-fail (0xC0000409). Measured at ed46211:
    // private mode does not run application DLLs at all - LoadLibrary is refused and recorded ("module is neither
    // the guest image nor a bound provider module"), a static import fails the load ("Rejected by the
    // guest-process import policy"). So in M11-A the only images that carry their own /GS fallback are the EXE
    // (X4 rule) and the runtime closure (private modules): no false negative is reachable. This test pins the
    // refusal; if application DLLs are admitted later it fails and the DLL case must be covered by the rule.
    Scratch s("gs_dll");
    const ChildResult native_ll = run_native(s, kApp, "x_gs_dll");
    EXPECT_EQ(native_ll.exit_code, 0xC0000409u);
    const HostRun ll = run_private(s, kApp, "x_gs_dll", "ok");
    ASSERT_TRUE(ll.first.present) << ll.load_error << ll.proc.out;
    EXPECT_NE(ll.guest_out.find("m11_v3b_gsdll.dll not loaded"), std::string::npos) << ll.proc.out;
    EXPECT_TRUE(std::any_of(ll.refusals.begin(), ll.refusals.end(), [](const std::string& r) {
        return r.find("LoadLibrary") != std::string::npos && r.find("m11_v3b_gsdll.dll") != std::string::npos;
    })) << ll.proc.out;
    const ChildResult native_si = run_child(quoted(s.dir / "native" / "m11_v3b_gsexe.exe"), s.dir / "native",
                                            s.dir / "n_gsexe.out", s.dir / "n_gsexe.err", 20000);
    EXPECT_EQ(native_si.exit_code, 0xC0000409u);
    const HostRun si = run_private(s, "m11_v3b_gsexe.exe", "x", "x");
    EXPECT_FALSE(si.first.present) << si.proc.out;
    EXPECT_NE(si.load_error.find("m11_v3b_gsdll.dll!v3b_gs_overrun is Rejected"), std::string::npos) << si.proc.out;
}
#endif

#if defined(PZ_M11_V3B_ENDURANCE) && defined(PZ_M11_V3B_WINDOWED)
TEST(V3bPass2Finding, V3B17_AWindowedGuestEndedByTheHostTimeoutLeavesNothingBehind) {
    // V3B-17. The ADR-062 endurance tool's own criteria, private runtime forced, for the windowed D3D12 guest that
    // is ended by the host's timeout (2 s; without "--frames N" the guest renders until it is stopped) instead of
    // returning. Natively the process ends and Windows frees everything. Measured at 1f3cdd0, release, 40 cycles:
    // handles 335 -> 758 (+12 per cycle), private bytes +240603136 (6996056 B/cycle), modules 54 instead of 50
    // while the guest runs, stranded 0, window_provider/dxgi_bridge live state 0. The same guest returning after
    // 3 frames passes every criterion over 1000 cycles (8551 B/cycle, handles 223 -> 220). guest_exit fails by
    // design here (Timeout is not a normal exit reason) and is not asserted.
    //
    // Pass 3 re-judgement (ruling item 2: ruling 6 stands - the objects are reported, not released; the full fix
    // is deferred and the user was told).
    //   Was:  [PASS] of stranded_threads, handle_count_delta, private_bytes_slope, private_bytes_growth,
    //         module_count_delta, thread_count_delta.
    //   Now:  the runtime's own state stays flat ([PASS] of stranded_threads, module_count_delta, user/GDI object
    //         deltas, window_provider/dxgi_bridge live state), and the accepted leak is bounded per cycle: handles
    //         at most +16 per timed-out guest (measured +12) and private bytes at most +12 MiB per guest averaged
    //         over cycles 6..20 (measured 6.5-7.3 MiB); the retention report of every cycle that left objects
    //         (a handle step of 8 or more) is non-empty. Whether that
    //         report is exact and the same in every cycle is V3B-19 (V3bPass3Finding below).
    //   Why:  (1) The leak itself is accepted by the ruling, so asserting its absence only restates the ruling.
    //         (2) The slope criterion over a 6..20 window is unsound even for a clean run, as X7 said: measured
    //         here twice for the same guest returning after 3 frames, 20 cycles, warm-up 5 - private_bytes_slope
    //         136411 and 64395 B/cycle (FAIL) while private_bytes_growth passed (+1.9 / +2.2 MB). A short window is
    //         dominated by D3D12 warm-up. (3) thread_count_delta is not asserted: a display-driver thread
    //         (amdihk64.dll) and one pool worker appear after the reference cycle in timed-out runs and stay;
    //         they belong to the driver, not to the runtime. The bound fails if the per-guest leak grows (e.g.
    //         a second copy of the device per guest), which is what the ruling has to keep true.
    //
    // Pass 5 (coordinator ruling on the pass-4 V3B17 measurement): on the asan preset the private-bytes bound is
    // 16 MiB per timed-out guest; every other preset keeps 12.0.
    //   Was:  mib_per_cycle <= 12.0 on every preset.
    //   Now:  mib_per_cycle <= 16.0 when built with AddressSanitizer, <= 12.0 otherwise.
    //   Why:  measured on asan, alone, 10 runs: 10.93-13.84 MiB (3 of 10 over 12.0); with ASAN_OPTIONS=
    //         quarantine_size_mb=0: 9.11-11.46; release 6.5-7.3. Handles were +12.07 in every run on both presets,
    //         so the excess is the sanitizer's allocator (quarantine, redzones, shadow), not a larger product leak.
    //         The handle bound (16) is unchanged on every preset and still catches a second device per guest.
    // The flip (F1) removed PZ_TEST_FORCE_PRIVATE_RUNTIME: the private runtime is the only mode.
#if defined(__SANITIZE_ADDRESS__)
    constexpr double kMibPerTimedOutGuest = 16.0;
#else
    constexpr double kMibPerTimedOutGuest = 12.0;
#endif
    const fs::path tool = PZ_M11_V3B_ENDURANCE;
    Scratch s("win_timeout");
    const ChildResult r = run_child(quoted(tool) + L" --guest " + quoted(fs::path(PZ_M11_V3B_WINDOWED)) +
                                        L" --kind windowed --cycles 20 --warmup 5 --timeout-ms 2000 --expect-exit-code 258 --out " +
                                        quoted(s.dir / "win_timeout.json"),
                                    tool.parent_path(), s.dir / "win_timeout.out", s.dir / "win_timeout.err", 300000);
    ASSERT_FALSE(r.timed_out) << clip(r.out);
    const std::string out = normalize(r.out);
    ASSERT_NE(out.find("cycles_completed"), std::string::npos) << clip(out) << clip(r.err);
    for (const char* crit : {"stranded_threads", "module_count_delta", "user_objects_delta", "gdi_objects_delta",
                             "window_provider_live_state_objects", "dxgi_bridge_live_state_objects"}) {
        EXPECT_NE(out.find(std::string{"[PASS] "} + crit), std::string::npos)
            << crit << " failed for a windowed guest ended by the host timeout\n" << clip(out, 6000);
    }
    // Per-cycle samples: "cycle N: ... | handles H ... private P MiB | unreleased host objects: ...".
    std::map<unsigned, std::pair<unsigned, double>> sample;
    std::map<unsigned, std::string> report;
    const std::regex cyc{R"(cycle\s+(\d+):.*\| handles (\d+) .* private ([0-9.]+) MiB(?: \| unreleased host objects: (.*))?)"};
    std::istringstream in(out);
    for (std::string line; std::getline(in, line);) {
        std::smatch m;
        if (std::regex_search(line, m, cyc)) {
            const auto i = static_cast<unsigned>(std::stoul(m[1].str()));
            sample[i] = {static_cast<unsigned>(std::stoul(m[2].str())), std::stod(m[3].str())};
            report[i] = m[4].matched ? m[4].str() : std::string{};
        }
    }
    ASSERT_EQ(sample.size(), 20u) << clip(out, 6000);
    const double handles_per_cycle = (static_cast<double>(sample[20].first) - sample[6].first) / 14.0;
    const double mib_per_cycle = (sample[20].second - sample[6].second) / 14.0;
    std::printf("V3B-17: per timed-out guest over cycles 6..20: handles %+.2f, private %+.2f MiB\n", handles_per_cycle,
                mib_per_cycle);
    EXPECT_LE(handles_per_cycle, 16.0) << "the accepted leak grew: handles per timed-out guest\n" << clip(out, 6000);
    EXPECT_LE(mib_per_cycle, kMibPerTimedOutGuest) << "the accepted leak grew: private MiB per timed-out guest\n" << clip(out, 6000);
    // A guest that the 2 s timeout ends before it created its device leaves nothing and reports nothing (measured
    // under load in the full suite: cycle 1, or cycles 14/15, handles flat). A guest that did leave objects shows
    // up as a handle step of about +12 over the previous cycle; that cycle's report must not be empty.
    for (const auto& [i, rep] : report) {
        if (i < 2 || !sample.contains(i - 1) || sample[i].first < sample[i - 1].first + 8u) {
            continue;
        }
        EXPECT_FALSE(rep.empty()) << "cycle " << i << ": a timed-out guest left objects (handles "
                                  << sample[i - 1].first << " -> " << sample[i].first << ") but the report lists none";
    }
}
#endif

#if defined(PZ_M11_V3B_GFX) && defined(PZ_M11_V3B_WINDOWED)
// Pass 3 (V3B-17 report, attacked): windowed guests one after another in ONE host process (pz_m11_verify3b_host
// gfx), the D3D12 debug layer on or off for the whole process. Records: PZV_GFX i spec reason code stranded
// evaluated complete total kinds handles private wp_live br_live.
struct GfxRecord {
    std::string spec, reason, kinds;
    unsigned code{0}, stranded{0};
    bool evaluated{false}, complete{false};
    unsigned long long total{0};
    unsigned long long devices{0};  // pass 5: devices the guest created through this guest's bridge
};

std::vector<GfxRecord> run_gfx(const Scratch& s, const std::string& tag, bool debug_layer, const std::wstring& specs,
                               std::string* raw) {
    const fs::path exe = PZ_M11_V3B_WINDOWED;
    const ChildResult r = run_child(quoted(PZ_M11_V3B_HOST) + L" gfx " + quoted(exe) + (debug_layer ? L" 1 " : L" 0 ") + specs,
                                    exe.parent_path(), s.dir / ("gfx_" + tag + ".out"), s.dir / ("gfx_" + tag + ".err"), 300000);
    *raw = clip(normalize(r.out), 8000) + (r.timed_out ? "\n(host child timed out)" : "");
    std::vector<GfxRecord> v;
    std::istringstream in(normalize(r.out));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("PZV_GFX i=", 0) != 0) continue;
        GfxRecord g{};
        g.spec = field(line, "spec").value_or("");
        g.reason = field(line, "reason").value_or("");
        g.kinds = field(line, "kinds").value_or("");
        g.code = static_cast<unsigned>(std::stoul(field(line, "code").value_or("0") == "-" ? "0" : field(line, "code").value_or("0")));
        g.stranded = static_cast<unsigned>(std::stoul(field(line, "stranded").value_or("0")));
        g.evaluated = field(line, "evaluated").value_or("0") == "1";
        g.complete = field(line, "complete").value_or("0") == "1";
        g.total = std::stoull(field(line, "total").value_or("0"));
        g.devices = std::stoull(field(line, "devices").value_or("0"));
        v.push_back(g);
    }
    return v;
}

TEST(V3bPass3Finding, V3B19_TheRetentionReportOfEveryTimedOutGuestListsWhatItLeft) {
    // V3B-19. Three windowed guests ended by the host's 2 s timeout, one returning normally in between, debug
    // layer on (as in every gate run). Each timed-out guest leaves the same objects behind (the same code path,
    // the same frames), so its report must be the same. Measured at ed46211, release: the first timed-out guest
    // reports total 26 including ID3D12Device=1 and ID3D12RootSignature=1; every later one reports 24 and omits
    // both, although each guest created and leaked its own references to them (the endurance tool shows the same
    // from cycle 2 on). The device is a per-adapter singleton in D3D12 (and a root signature with the same blob is
    // cached), so a later guest's references land on objects the liveness sentinels already marked; the report
    // then under-counts. A normal guest reports 0 (correct).
    //
    // Pass 4 re-judgement (ruling: V3B-19 is a RECORDED LIMIT - a later guest's references to the per-adapter
    // device and the cached root signature are not counted; the verifier accepts it).
    //   Was:  every timed-out guest's report lists the same kinds as the first's.
    //   Now:  what the report does say, exactly (measured at 8ca0d3d, release, same with 2 s and 8 s limits): the
    //         first timed-out guest of the host process lists 13 kinds, total 26, including ID3D12Device=1 and
    //         ID3D12RootSignature=1; every later timed-out guest lists the same kinds and counts without those two
    //         (total 24) and all later reports are identical; a guest that returned normally reports 0; the debug
    //         layer is on, so the report says it is complete. If the report becomes exact, the later-guest
    //         assertions fail and the limit's record is stale.
    //   Also: the limits are 8 s instead of 2 s ("timeout:8000"), so that on a loaded machine every timed-out guest
    //         has created its device before the limit; the limit is not what this test is about (see V3bPass3Gfx).
    //   Why:  the ruling changes what the correct answer is.
    Scratch s("gfx_report");
    std::string raw;
    const auto v = run_gfx(s, "on", true, L"timeout:8000 normal timeout:8000 timeout:8000", &raw);
    ASSERT_EQ(v.size(), 4u) << raw;
    for (const auto& g : v) {
        EXPECT_EQ(g.stranded, 0u) << raw;
        EXPECT_TRUE(g.evaluated) << raw;
        EXPECT_TRUE(g.complete) << "the debug layer is on: the child count must be complete\n" << raw;
    }
    const std::string later =
        "IDXGIFactory=1,IDXGISwapChain=1,ID3D12CommandQueue=1,ID3D12CommandAllocator=4,ID3D12PipelineState=1,"
        "ID3D12GraphicsCommandList=4,ID3D12Resource=3,ID3D12DescriptorHeap=1,ID3D12Heap=3,ID3D12Fence=4,"
        "DXGI_proxy_shell=1";
    const std::string first =
        "ID3D12Device=1,IDXGIFactory=1,IDXGISwapChain=1,ID3D12CommandQueue=1,ID3D12CommandAllocator=4,"
        "ID3D12PipelineState=1,ID3D12GraphicsCommandList=4,ID3D12Resource=3,ID3D12DescriptorHeap=1,"
        "ID3D12RootSignature=1,ID3D12Heap=3,ID3D12Fence=4,DXGI_proxy_shell=1";
    EXPECT_EQ(v[1].total, 0u) << "a guest that returned normally left objects\n" << raw;
    EXPECT_EQ(v[0].kinds, first) << raw;
    EXPECT_EQ(v[0].total, 26u) << raw;
    EXPECT_EQ(v[2].kinds, later) << raw;
    EXPECT_EQ(v[2].total, 24u) << raw;
    EXPECT_EQ(v[3].kinds, v[2].kinds) << "two later timed-out guests report differently\n" << raw;
    EXPECT_EQ(v[3].total, v[2].total) << raw;
}

TEST(V3bPass3Gfx, WithoutTheDebugLayerTheReportSaysItIsIncompleteAndStillCountsTheGuestsObjects) {
    // Ruling 6 attacked: without the debug layer the D3D12 children cannot be counted. Measured at ed46211: the
    // report then says so (d3d12_children_complete false) and still lists the bridge's own objects for a timed-out
    // guest (total 7, then 6 - the same device omission as V3B-19); a normal guest reports 0.
    // Pass 4 (robustness; no assertion changed): the timed-out guests get 8 s instead of 2 s ("timeout:8000"). Once,
    // under load, the third guest's 2 s limit fell before it created its device, and its report was rightly empty
    // (total 0): the test then failed on the time limit, which is not what it is about. Measured at 8ca0d3d: the
    // reports are the same with 2 s and 8 s (7 and 6).
    // Pass 5 (the coordinator saw "counted 0 objects" once on debug in a parallel run, passing alone): the host now
    // prints how many devices the guest created through its bridge. A timed-out guest that created its device
    // must report objects (unchanged); one whose limit fell before it got that far has nothing to report, and is
    // run again (up to 3 attempts in all) so that the claim is still checked - never skipped.
    //   Was:  v[0].total > 0 and v[2].total > 0 in the one run.
    //   Now:  the same, in the first of up to 3 runs in which both timed-out guests created a device; a run in which
    //         a timed-out guest created a device and reported 0 objects fails at once.
    Scratch s("gfx_nodebug");
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::string raw;
        const auto v = run_gfx(s, "off" + std::to_string(attempt), false, L"timeout:8000 normal timeout:8000", &raw);
        ASSERT_EQ(v.size(), 3u) << raw;
        for (const auto& g : v) {
            EXPECT_EQ(g.stranded, 0u) << raw;
            EXPECT_TRUE(g.evaluated) << raw;
            EXPECT_FALSE(g.complete) << "without the debug layer the report cannot be complete; it must say so\n" << raw;
        }
        EXPECT_EQ(v[1].total, 0u) << raw;
        for (const std::size_t i : {std::size_t{0}, std::size_t{2}}) {
            if (v[i].devices != 0u) {
                EXPECT_GT(v[i].total, 0u) << "a timed-out guest that created its device reported no objects\n" << raw;
            }
        }
        if (v[0].devices != 0u && v[2].devices != 0u) {
            return;
        }
        std::printf("attempt %d: a timed-out guest's limit fell before it created its device (devices %llu / %llu)\n",
                    attempt, v[0].devices, v[2].devices);
    }
    ADD_FAILURE() << "in 3 runs a timed-out guest never got as far as its device within 8 s";
}
#endif

// ---- pass 4: X11 (exit paths inside exit-phase callbacks) and X10 (safepoint SuspendThread) ---------------------
// Guest: tests/exec/payloads/m11/verify3b/m11_v3b_p4.cpp. Lines starting with "T:" carry timings and are not
// compared with native.
#if defined(PZ_M11_V3B_P4)
constexpr const char* kP4 = "m11_v3b_p4.exe";

std::string strip_timings(const std::string& s) {
    std::istringstream in(s);
    std::string out;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("T:", 0) != 0) {
            out += line + "\n";
        }
    }
    return out;
}

// The host's PZV_DEBUG lines (the guest's debug log: "SuspendThread: ..." fallbacks, "exit: ..." notes).
std::vector<std::string> debug_lines(const HostRun& h, const std::string& prefix) {
    std::vector<std::string> v;
    std::istringstream in(normalize(h.proc.out));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("PZV_DEBUG " + prefix, 0) == 0) {
            v.push_back(line.substr(10));
        }
    }
    return v;
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += "    " + x + "\n";
    return s;
}

// Sets an environment variable of this test process (inherited by the host child) for one scope.
struct ScopedEnv {
    std::wstring name;
    ScopedEnv(const wchar_t* n, const wchar_t* v) : name(n) { SetEnvironmentVariableW(n, v); }
    ~ScopedEnv() { SetEnvironmentVariableW(name.c_str(), nullptr); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
};

void expect_p4_like_native(const Scratch& s, const std::string& c, ChildResult native, HostRun h) {
    native.out = strip_timings(normalize(native.out));
    h.guest_out = strip_timings(h.guest_out);
    expect_matches_native(s, kP4, c, native, h);
}

// The host's own end of a guest that never ends by itself: no host hang, Timeout, nothing stranded, the host
// intact, the next guest runs, both waiter tables empty.
void expect_host_ends_it(const HostRun& h) {
    ASSERT_FALSE(h.proc.timed_out) << "the host child hung\n" << clip(h.proc.out, 8000);
    ASSERT_NE(h.proc.exit_code, 0xDEAD0002u) << "the host hung (watchdog fired); stacks:\n" << clip(h.guest_out + h.proc.out, 12000);
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.reason, "Timeout") << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_FALSE(h.first.quarantined) << h.proc.out;
    EXPECT_EQ(h.host_line, "PZV_HOST printf=1 threads=1 mxcsr=same fpcw=same locale=same cwd=same errmode=same env=clean");
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
    EXPECT_EQ(h.tables2, "locks=0 cvs=0") << h.proc.out;
}

// ---- X11 ----

class V3bPass4X11 : public ::testing::TestWithParam<const char*> {};

// Full native comparison of an exit path taken inside an exit-phase callback: site flsjoin (a joined worker's FLS
// callback), flsowner (main's FLS callback during exit), pdetach (the EXE's static-TLS DLL_PROCESS_DETACH); how
// exit / _exit / quick_exit / ExitProcess / TerminateProcess (the 15 native cells of X11), abort(), the CRT's
// fast-fail paths (_invalid_parameter_noinfo_noreturn, a /GS overrun), ExitThread. And FLS slot operations inside
// the callback (FlsGetValue of its own slot, FlsSetValue of its own slot, of another slot allocated after or before).
TEST_P(V3bPass4X11, EndsLikeNativeAndTheHostRunsASecondGuest) {
    const std::string c = GetParam();
    Scratch s(c);
    const ChildResult native = run_native(s, kP4, c);
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kP4, c);
    expect_p4_like_native(s, c, native, h);
}

INSTANTIATE_TEST_SUITE_P(
    Cells, V3bPass4X11,
    ::testing::Values("xe_flsjoin_exit", "xe_flsjoin__exit", "xe_flsjoin_quickexit", "xe_flsjoin_exitprocess",
                      "xe_flsjoin_terminate", "xe_flsowner_exit", "xe_flsowner__exit", "xe_flsowner_quickexit",
                      "xe_flsowner_exitprocess", "xe_flsowner_terminate", "xe_pdetach_exit", "xe_pdetach__exit",
                      "xe_pdetach_quickexit", "xe_pdetach_exitprocess", "xe_pdetach_terminate",
                      // beyond the 15 cells (measured natively: 0xC0000409 for the three fast-fail forms)
                      "xe_flsjoin_abort", "xe_flsowner_abort", "xe_pdetach_abort", "xe_flsjoin_fastfail",
                      "xe_flsowner_fastfail", "xe_pdetach_fastfail", "xe_flsjoin_gsfail", "xe_flsowner_gsfail",
                      "xe_pdetach_gsfail", "xe_flsowner_exitthread", "xe_pdetach_exitthread",
                      // FLS slot operations inside the callback
                      "xf_flsjoin_get", "xf_flsowner_get", "xf_flsjoin_setown", "xf_flsowner_setown",
                      "xf_flsjoin_setother", "xf_flsowner_setother", "xf_flsjoin_setotherrev", "xf_flsowner_setotherrev"),
    [](const ::testing::TestParamInfo<const char*>& i) { return std::string{i.param}; });

TEST(V3bPass4Finding, V3B23_ExitThreadInsideAJoinedWorkersFlsCallbackEndsTheThreadWithItsCode) {
    // V3B-23. A worker's FLS callback (run when the worker returns) calls ExitThread(61); main joins the worker and
    // prints GetExitCodeThread. Natively (measured): the callback runs a second time for the same slot ("#2"),
    // then DLL_THREAD_DETACH, and the thread's exit code is 61. Private mode at 8ca0d3d: the callback runs once,
    // DLL_THREAD_DETACH is not delivered (lifecycle thread_detach=0) and the exit code is 0 - the code the guest
    // passed to ExitThread is lost. (A direct __fastfail inside a callback still ends the whole host: known,
    // private_win32.cpp:374; not tested.)
    Scratch s("xe_flsjoin_exitthread");
    const ChildResult native = run_native(s, kP4, "xe_flsjoin_exitthread");
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kP4, "xe_flsjoin_exitthread");
    expect_p4_like_native(s, "xe_flsjoin_exitthread", native, h);
}

TEST(V3bPass4Finding, V3B24_FlsFreeOfItsOwnSlotInsideTheCallbackRunsTheCallbackOnce) {
    // V3B-24. Main's FLS callback (run at process exit) calls FlsFree on its own slot. Natively (measured) the
    // callback runs once and the process ends with main's code (7) - nothing after it is printed. Private mode at
    // 8ca0d3d: FlsFree runs the callback AGAIN for the same value ("fls callback main #2"), returns 1, and
    // DLL_PROCESS_DETACH follows. X11 clears the slot only after the callback returns, so FlsFree still finds the
    // value: a callback that frees what the value points to frees it twice. The joined-worker form natively never
    // ends (FlsFree inside the worker's callback blocks); private mode runs that callback twice too (asserted
    // below: once).
    Scratch s("xf_free");
    const ChildResult native = run_native(s, kP4, "xf_flsowner_free");
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kP4, "xf_flsowner_free");
    expect_p4_like_native(s, "xf_flsowner_free", native, h);
    const HostRun j = run_private(s, kP4, "xf_flsjoin_free");
    ASSERT_TRUE(j.first.present) << j.load_error << j.proc.out;
    EXPECT_NE(j.guest_out.find("fls callback joined #1 (other)"), std::string::npos) << j.guest_out;
    EXPECT_EQ(j.guest_out.find("fls callback joined #2"), std::string::npos)
        << "the worker's FLS callback ran twice for one value\n" << j.guest_out;
    EXPECT_EQ(j.first.stranded, 0u) << j.proc.out;
}

// ---- X10 ----

TEST(V3bPass4Suspend, TwoOrThreeThreadsSuspendingEachOtherEndLikeNative) {
    // Item 2b. Two threads call SuspendThread on each other at the same moment; a ring of three. Natively one or
    // more end up suspended and main resumes them until all have ended (joined=1); which call returns -1 is a
    // race, so only "joined" and the end are compared. Measured at 8ca0d3d: joined=1, nothing stranded; the pair
    // costs the 1000 ms bound once (V3B-26).
    for (const char* c : {"sm_mutual2", "sm_ring3"}) {
        Scratch s(c);
        const ChildResult native = run_native(s, kP4, c);
        const HostRun h = run_private(s, kP4, c);
        ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
        const std::string want = std::string{c == std::string{"sm_mutual2"} ? "ring n=2" : "ring n=3"} + " joined=1";
        EXPECT_NE(normalize(native.out).find(want), std::string::npos) << native.out;
        EXPECT_NE(h.guest_out.find(want), std::string::npos) << c << "\n" << h.guest_out << h.proc.out;
        EXPECT_EQ(h.first.code, native.exit_code) << c;
        EXPECT_EQ(h.first.stranded, 0u) << c << h.proc.out;
        EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << c << h.proc.out;
        EXPECT_EQ(h.tables, "locks=0 cvs=0") << c;
    }
}

TEST(V3bPass4Suspend, ThreadsLeftSuspendingEachOtherAreEndedByTheHostsTimeLimit) {
    // Item 2b. The same, but main never resumes anyone: natively the process hangs until it is killed. The host's
    // time limit must end the guest (Timeout), resume and end every thread, and run the next guest.
    for (const char* c : {"sm_mutual_hang", "sm_ring3_hang"}) {
        Scratch s(c);
        ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"40000");
        const HostRun h = run_private(s, kP4, c, "ok", 5000);
        SCOPED_TRACE(c);
        expect_host_ends_it(h);
    }
}

TEST(V3bPass4Suspend, SuspendThreadRacingTheHostsTimeLimitNeverHangsOrStrands) {
    // Item 2g. One thread spins, one suspends itself in a loop, two others suspend/resume them in a loop; main waits
    // for the host's time limit, which falls at a different point of the loop each time (1.0 - 3.25 s). 10 rounds.
    Scratch s("sm_race");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"40000");
    for (int i = 0; i < 10; ++i) {
        const HostRun h = run_private(s, kP4, "sm_race", "ok", static_cast<DWORD>(1000 + 250 * i));
        SCOPED_TRACE("round " + std::to_string(i));
        expect_host_ends_it(h);
        if (::testing::Test::HasFatalFailure()) return;
    }
}

TEST(V3bPass4Suspend, StormOfMutualSuspensionsStaysWithinAFactorOfNative) {
    // V3B-26 (performance; the host survives). Two threads suspend each other 10 times each (suspend, a short
    // spin, resume). Natively about 30 ms. Private mode at 8ca0d3d, release: 3.1 s and 9.8 s in two runs - 6 and 17
    // suspensions ran into the 1000 ms bound, 13 and 2 fell back to "blocked in a system call the runtime does not
    // mark" (debug log). A thread that is
    // itself inside SuspendThread (suspend_at_safepoint polls for its target, private_win32.cpp:2077-2087 - host
    // code, no lock held) is never at a point the rules accept, so two such threads can only stop each other through
    // the fallbacks. The bound asserted: 10x native + 500 ms.
    Scratch s("sm_storm");
    const ChildResult native = run_native(s, kP4, "sm_storm");
    const HostRun h = run_private(s, kP4, "sm_storm");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    double n_ms = 0, p_ms = 0;
    const auto total = [](const std::string& out, double* ms) {
        const auto at = out.find("T: total ");
        return at != std::string::npos && sscanf_s(out.c_str() + at, "T: total %lf", ms) == 1;
    };
    ASSERT_TRUE(total(normalize(native.out), &n_ms)) << native.out;
    ASSERT_TRUE(total(h.guest_out, &p_ms)) << h.guest_out;
    std::printf("V3B-26 storm: native %.1f ms, private %.1f ms\n", n_ms, p_ms);
    EXPECT_NE(h.guest_out.find("storm n=2 joined=1"), std::string::npos) << h.guest_out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_LE(p_ms, 10.0 * n_ms + 500.0) << "fallbacks:\n" << joined(debug_lines(h, "SuspendThread:"));
}

class V3bPass4Callback : public ::testing::TestWithParam<const char*> {};

// Item 2d, rule (a) under a foreign lock: a guest thread runs guest code inside a callback that the system or the
// runtime calls with its own lock held (a thread-pool work item / timer / wait callback, an FLS callback of an
// ending thread, a window procedure called by SendMessage). Another guest thread suspends it there and never
// resumes it; main then uses stdout, the heap, FLS, a new thread and (window kinds) its own window. Compared with
// native; the exit resumes the victim.
TEST_P(V3bPass4Callback, AVictimSuspendedInsideTheCallbackIsNeverResumedAndTheRestRunsLikeNative) {
    const std::string c = GetParam();
    Scratch s(c);
    ScopedEnv win(L"PZ_V3B_WINDOWS", L"1");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"60000");
    const ChildResult native = run_native(s, kP4, c);
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kP4, c, "ok", 20000);
    expect_p4_like_native(s, c, native, h);
}

INSTANTIATE_TEST_SUITE_P(Callbacks, V3bPass4Callback,
                         ::testing::Values("sm_cb_tp", "sm_cb_tptimer", "sm_cb_tpwait", "sm_cb_flsthread", "sm_cb_wndsend"),
                         [](const ::testing::TestParamInfo<const char*>& i) { return std::string{i.param}; });

TEST(V3bPass4Callback, AVictimSuspendedUnderTheLoaderLockOrInsideExitOrCreateWindowStillLetsTheHostEndTheGuest) {
    // Item 2d, the callbacks that natively deadlock the process once their thread is suspended there (measured:
    // no end within 20 s): a static-TLS DLL_THREAD_ATTACH / DLL_THREAD_DETACH callback (the loader lock - natively
    // the new thread main creates never starts), an atexit handler of the exit owner, a window procedure inside
    // CreateWindowEx (WM_CREATE; natively main's own CreateWindowEx then blocks). Private mode: the guest's TLS
    // callbacks run under no host lock, so main's work goes on ("a new thread joined"; main returns 0 - better than
    // native); the atexit and WM_CREATE forms hang like native until the host's time limit. In every form the host
    // must survive, end the guest, strand nothing and run the next guest.
    ScopedEnv win(L"PZ_V3B_WINDOWS", L"1");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"60000");
    for (const char* c : {"sm_cb_tlsattach", "sm_cb_tlsdetach"}) {
        Scratch s(c);
        const HostRun h = run_private(s, kP4, c, "ok", 10000);
        SCOPED_TRACE(c);
        ASSERT_FALSE(h.proc.timed_out) << h.proc.out;
        ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
        EXPECT_EQ(strip_timings(h.guest_out),
                  "victim suspended inside its callback: 0\nmain work: stdout\nmain work: heap ok, fls ok, a new thread "
                  "joined\nmain returns 0\n");
        EXPECT_EQ(h.first.reason, "ExitRequested") << h.proc.out;
        EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
        EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    }
    for (const char* c : {"sm_cb_atexit", "sm_cb_wndcreate"}) {
        Scratch s(c);
        const HostRun h = run_private(s, kP4, c, "ok", 5000);
        SCOPED_TRACE(c);
        expect_host_ends_it(h);
        EXPECT_NE(h.guest_out.find("victim suspended inside its callback: 0"), std::string::npos) << h.guest_out;
    }
}

TEST(V3bPass4Callback, VectoredHandlersAndApcsAreNotOfferedSoTheirCallbacksCannotBeReached) {
    // Item 2d, VEH and APC: AddVectoredExceptionHandler / RemoveVectoredExceptionHandler and QueueUserAPC are not
    // provided to guests (GetProcAddress NULL, recorded), so a thread cannot be suspended inside such a callback.
    // Natively the VEH case runs (exit 0). Pinned so a later change that offers them gets this re-checked.
    Scratch s("sm_cb_veh");
    const HostRun h = run_private(s, kP4, "sm_cb_veh");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.guest_out, "AddVectoredExceptionHandler / RemoveVectoredExceptionHandler not offered\n") << h.proc.out;
    EXPECT_EQ(h.first.code, 3u);
    EXPECT_EQ(h.first.stranded, 0u);
}

class V3bPass4Mark : public ::testing::TestWithParam<const char*> {};

// Item 2e, the blocking marks: a thread blocked in each kind of wait is suspended and resumed 50 times; every
// SuspendThread must return 0 at once (rule (b)), with no fallback in the debug log; then the thread is woken
// (or, for SleepEx / a console read, left in its wait) and the guest ends like natively.
TEST_P(V3bPass4Mark, EverySuspensionOfABlockedThreadStopsItAtOnceWithoutAFallback) {
    const std::string c = GetParam();
    const bool in = c == "sm_mark_stdin";
    Scratch s(c);
    ScopedEnv win(L"PZ_V3B_WINDOWS", L"1");
    const ChildResult native = run_native(s, kP4, c, 30000, in);
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kP4, c, "ok", 30000, in);
    EXPECT_NE(h.guest_out.find("of 50 suspensions returned 0"), std::string::npos) << h.guest_out;
    expect_p4_like_native(s, c, native, h);
    EXPECT_TRUE(debug_lines(h, "SuspendThread:").empty())
        << "a suspension of a thread blocked in a marked wait fell back:\n" << joined(debug_lines(h, "SuspendThread:"));
}

INSTANTIATE_TEST_SUITE_P(Waits, V3bPass4Mark,
                         ::testing::Values("sm_mark_wfmo", "sm_mark_wfmoalert", "sm_mark_sleepex", "sm_mark_srw",
                                           "sm_mark_cv", "sm_mark_initonce", "sm_mark_stdin", "sm_mark_getmessage",
                                           "sm_mark_msgwait"),
                         [](const ::testing::TestParamInfo<const char*>& i) { return std::string{i.param}; });

TEST(V3bPass4Mark, ACallbackRunningInsideAWaitIsNotTakenForBlocked) {
    // Item 2e. A thread waits in GetMessage; another thread sends it a message, so the window procedure runs inside
    // the wait and does host work (FLS, malloc, CreateEvent/CloseHandle) for 400 ms. Main suspends and resumes the
    // waiting thread in a loop and uses the same services itself. If the callback were taken for blocked (the mark
    // of the outer wait), the thread would be stopped holding what the services take and main would hang.
    // Measured at 8ca0d3d: main's services stay usable; the debug log notes up to ~20 suspensions left "blocked in
    // a system call the runtime does not mark" at ZwCreateEvent called from CreateEventW - a system call that does
    // not block (rule (c) under load: the thread did not run between the samples). Reported in V3B-27.
    // Not compared with native: natively this program deadlocks in about half the runs (measured 5 of 10, asan
    // build of the guest, 15 s limit; seen first in the asan suite run): main suspends the thread while its window
    // procedure holds the process heap's or the FLS lock, and main's own malloc / FlsSetValue then waits for it.
    // Private mode must not: the thread is stopped only where it holds nothing of the host's, so main always ends.
    Scratch s("sm_mark_msgsent");
    ScopedEnv win(L"PZ_V3B_WINDOWS", L"1");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"60000");
    const HostRun h = run_private(s, kP4, "sm_mark_msgsent", "ok", 30000);
    ASSERT_FALSE(h.proc.timed_out) << h.proc.out;
    ASSERT_NE(h.proc.exit_code, 0xDEAD0002u) << "the host hung (watchdog fired); stacks:\n" << clip(h.guest_out + h.proc.out, 12000);
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(strip_timings(h.guest_out),
              "blocked in msgsent: 50 of 50 suspensions returned 0\ncallback inside the wait: main's services stayed "
              "usable (yes)\nthe thread was woken and ended\n")
        << h.proc.out;
    EXPECT_EQ(h.first.reason, "ExitRequested") << h.proc.out;
    EXPECT_EQ(h.first.code, 0u) << h.proc.out;
    EXPECT_EQ(h.first.stranded, 0u) << h.proc.out;
    EXPECT_TRUE(h.second.present && h.second.code == 0u && h.second.stranded == 0u) << h.proc.out;
    EXPECT_EQ(h.tables, "locks=0 cvs=0") << h.proc.out;
    std::printf("V3B-27 msgsent fallbacks:\n%s", joined(debug_lines(h, "SuspendThread:")).c_str());
}

TEST(V3bPass4Suspend, GetThreadContextOfTheGuestsOwnThreadsMatchesNativeAndSetThreadContextIsNotOffered) {
    // Item 2h. GetThreadContext of a suspended guest thread (CONTEXT_CONTROL, _ALL, _DEBUG_REGISTERS), of a handle
    // without THREAD_GET_CONTEXT, of the calling thread's pseudo-handle, of an event, NULL, an invalid value and
    // the process pseudo-handle. Known difference: SetThreadContext is not offered (NULL, recorded).
    Scratch s("sm_gtc");
    const ChildResult native = run_native(s, kP4, "sm_gtc");
    const HostRun h = run_private(s, kP4, "sm_gtc");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    const std::string first = "GetThreadContext offered: 1, SetThreadContext offered: ";
    const std::string n = normalize(native.out);
    ASSERT_EQ(n.rfind(first + "1\n", 0), 0u) << n;
    EXPECT_EQ(h.guest_out, first + "0\n" + n.substr(first.size() + 2)) << h.proc.out;
    EXPECT_TRUE(std::any_of(h.refusals.begin(), h.refusals.end(), [](const std::string& r) {
        return r.find("SetThreadContext") != std::string::npos;
    })) << h.proc.out;
    EXPECT_EQ(h.first.code, native.exit_code);
    EXPECT_EQ(h.first.stranded, 0u);
}

TEST(V3bPass4Suspend, EveryOtherWayToSuspendOrStopAThreadIsRefusedAndRecorded) {
    // Item 2 (other routes): NtSuspendThread, NtResumeThread, ZwSuspendThread, NtSuspendProcess, TerminateThread,
    // DebugActiveProcess, Wow64SuspendThread - natively offered, here NULL with a recorded refusal each;
    // kernelbase!SuspendThread is the tracked function.
    Scratch s("sm_routes");
    const HostRun h = run_private(s, kP4, "sm_routes");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.guest_out,
              "ntdll.dll!NtSuspendThread offered: 0\nntdll.dll!NtResumeThread offered: 0\nntdll.dll!ZwSuspendThread "
              "offered: 0\nntdll.dll!NtSuspendProcess offered: 0\nntdll.dll!RtlSuspendThread offered: 0\n"
              "kernel32.dll!TerminateThread offered: 0\nkernel32.dll!DebugActiveProcess offered: 0\n"
              "kernel32.dll!Wow64SuspendThread offered: 0\nkernelbase.dll!SuspendThread offered: 1\n");
    for (const char* f : {"NtSuspendThread", "NtResumeThread", "ZwSuspendThread", "NtSuspendProcess", "TerminateThread",
                          "DebugActiveProcess", "Wow64SuspendThread"}) {
        EXPECT_TRUE(std::any_of(h.refusals.begin(), h.refusals.end(), [&](const std::string& r) {
            return r.find(std::string{"GetProcAddress | "} + f + ":") != std::string::npos;
        })) << f << "\n" << h.proc.out;
    }
}

TEST(V3bPass4Suspend, TheSuspendRecordTableGrowingPast512WhileVictimsAreStoppedDoesNotHang) {
    // Item 2c (the lead: remember_thread allocates under SuspendLock). 6 victims call OutputDebugStringA with a
    // 300 KB string without pause (host heap blocks taken and freed); 507 parked threads are suspended and resumed
    // once (512 records); rounds of suspending every victim until one stops outside guest code (or 25 s); then a
    // thread suspends a 513th thread id - the record map rehashes (a 64 KB host allocation) under SuspendLock.
    // Measured at 8ca0d3d: the victims stop in guest code (rule (a)) or in the marked sleep (rule (b)) - never in
    // the host heap - so the allocation never meets a held heap lock and nothing hangs. The hang the lead
    // predicts needs a thread left suspended by a fallback while it holds what the allocation needs; that is
    // constructed with GuestRuntime::mutex in V3B25 below.
    Scratch s("sm_heaplock");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"90000");
    const HostRun h = run_private(s, kP4, "sm_heaplock", "ok", 30000);
    EXPECT_NE(h.guest_out.find("trigger (record 513, a new thread id) returned"), std::string::npos) << h.guest_out;
    expect_host_ends_it(h);
}

TEST(V3bPass4Finding, V3B25_ARefusalRecordedUnderSuspendLockHangsTheHostWhenAFallbackLeftTheMutexHolderSuspended) {
    // V3B-25 (host hang). SuspendLock is not a leaf: p_SuspendThread calls GuestRuntime::record_refusal (which
    // takes GuestRuntime::mutex and the diagnostics mutex, and allocates) while it holds SuspendLock
    // (private_win32.cpp:2197-2201), and remember_thread / not_started.emplace / self_pending allocate under it
    // (:1759, :1683, :2210). The host's end needs SuspendLock first (resume_guest_threads_at_exit, :2102, called
    // from guest_process.cpp:873 "before any runtime lock is taken"), on the premise that no thread can hold it
    // while it waits for something a suspended thread holds - but fallback (d) deliberately leaves a thread
    // suspended in host code "as natively", whatever it holds.
    // sm_envlock_big: a victim calls SetEnvironmentVariableW with a 64 MB value in a loop (k_SetEnvironmentVariableW
    // copies it and rebuilds both environment blocks under GuestRuntime::mutex, ~40 ms per call), so the
    // SuspendThread of it runs into the 1000 ms bound and leaves it suspended holding GuestRuntime::mutex. Another
    // thread then calls SuspendThread with a handle that lacks THREAD_QUERY_LIMITED_INFORMATION (a duplicate the
    // runtime owns, so admitting it takes no mutex): the refusal is recorded under SuspendLock and blocks on
    // GuestRuntime::mutex. At the time limit the host's end spins in SuspendLock forever: the victim is never
    // resumed. Natively SuspendThread on that handle returns 0 and the process is killed at its time limit.
    // Measured at 8ca0d3d, release: host hung (watchdog) in 2 of 3 runs; stacks: host main in SuspendLock
    // (resume_guest_threads_at_exit), the suspender in record_refusal (guest_runtime.cpp:1022), the victim in
    // rebuild_environment_views_unlocked. The run that ended had the victim stopped in guest code (rule (a)).
    // Repeated alone (6 runs, gtest_repeat): hung in 3 (host main in SuspendLock each time, the victim "stopped in
    // host or system code" after ~1040 ms); in the others the victim was stopped in guest code.
    Scratch s("sm_envlock_big");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"30000");
    const HostRun h = run_private(s, kP4, "sm_envlock_big", "ok", 8000);
    expect_host_ends_it(h);
}

TEST(V3bPass4Finding, V3B28_AGuestThreadThatKeepsGuestRuntimeMutexBusyStarvesTheHostsEndOfTheGuest) {
    // V3B-28 (host hang, no suspension involved in the hang itself). sm_envlock_ctl: a victim calls
    // SetEnvironmentVariableW with an 8 MB value in a loop - each call holds GuestRuntime::mutex for ~5 ms and the
    // next one takes it again a few hundred nanoseconds later; main suspends the victim once (it stops in guest
    // code) and waits for the time limit. At the limit the host's end resumes the victim and then calls
    // GuestRuntime::claim_exit, which takes GuestRuntime::mutex (guest_runtime.cpp:609) BEFORE it signals the
    // cancellation (signal_exit). The waiting host thread is woken at each release but the victim re-takes the
    // slim reader/writer lock first (no fairness), and since nothing is signalled yet the victim never reaches its
    // cancellation point: the host's end waits for good. Natively the process is killed at its time limit.
    // Measured at 8ca0d3d, release: the watchdog fired in 2 of 6 runs of this case (host main in claim_exit,
    // guest_process.cpp:875; the victim in rebuild_environment_views_unlocked) and once in the first sm_envlock
    // run (host main in append_debug_log, private_win32.cpp:2144, the same mutex). sm_envspin (never suspended)
    // ended in 5 of 5 runs. Three runs here.
    Scratch s("sm_envlock_ctl");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"30000");
    for (int i = 0; i < 3; ++i) {
        const HostRun h = run_private(s, kP4, "sm_envlock_ctl", "ok", 8000);
        SCOPED_TRACE("run " + std::to_string(i));
        expect_host_ends_it(h);
        if (::testing::Test::HasFatalFailure()) return;
    }
}

// =====================================================================================================================
// Pass 5 (X12, X13, F1 at a607fb4)
// =====================================================================================================================

// The host's line that starts with `prefix` ("PZV_INIT ", "PZV_TIMES ", "PZV_METRICS "), without the prefix.
std::string host_line(const HostRun& h, const std::string& prefix) {
    std::istringstream in(normalize(h.proc.out));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind(prefix, 0) == 0) {
            return line.substr(prefix.size());
        }
    }
    return {};
}

long long host_value(const std::string& line, const std::string& key) {
    const std::string padded = " " + line;
    const auto at = padded.find(" " + key + "=");
    if (at == std::string::npos) {
        return -1;
    }
    const std::string v = padded.substr(at + key.size() + 2u);
    return v.rfind("SIZE_MAX", 0) == 0 ? -2 : std::atoll(v.c_str());
}

TEST(V3bPass5Finding, V3B29_AFaultTheGuestCatchesInsideSetEnvironmentVariableLeavesTheRuntimeMutexHeld) {
    // V3B-29 (host crash / host hang). SetEnvironmentVariableW(name, value) with a value pointer that cannot be read,
    // inside the guest's __try. Natively (measured) the access violation is raised before any lock is taken (the
    // value is measured first), the guest's handler catches it and the environment stays usable: exit 0.
    // The runtime reads the value while it holds GuestRuntime::mutex (set_env, kernel32_provider.cpp:1472: the
    // std::wstring copy after the lock_guard at :1456). The guest's __except unwinds through the host frames without
    // running the lock_guard's destructor, so the mutex stays held by the guest thread:
    //  - p5_envfault_main: the same thread takes the mutex again (FlsGetValue -> thread_fls_get,
    //    guest_runtime.cpp:709): std::mutex throws resource_deadlock_would_occur inside a noexcept function ->
    //    std::terminate -> the HOST process ends with 0xC0000409 (measured at a607fb4 release, 3 of 3 runs).
    //  - p5_envfault: the worker's exit pass takes it again (run_thread_fls_callbacks, guest_runtime.cpp:304): the
    //    host process ends with 0xC0000409 (3 of 3).
    //  - p5_envfault_park: the worker waits afterwards; the main thread's exit blocks in thread_fls_get, is
    //    stranded, the guest is quarantined, and the host then waits forever in GuestProcess::run_facts
    //    (guest_process.cpp:366) on the orphaned mutex - watchdog, 2 of 2 runs.
    // Every case must end like natively and leave the host able to run a second guest.
    for (const char* c : {"p5_envfault_main", "p5_envfault", "p5_envfault_park"}) {
        SCOPED_TRACE(c);
        Scratch s(c);
        ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"30000");
        const ChildResult native = run_native(s, kP4, c);
        ASSERT_TRUE(native.started);
        const HostRun h = run_private(s, kP4, c, "ok", 8000);
        EXPECT_NE(h.proc.exit_code, 0xC0000409u) << "the host process was ended\n" << clip(h.proc.out, 4000);
        EXPECT_NE(h.proc.exit_code, 0xDEAD0002u) << "the host hung (watchdog)\n" << clip(h.guest_out + h.proc.out, 8000);
        expect_p4_like_native(s, c, native, h);
    }
}

TEST(V3bPass5Finding, V3B30_AThrowFromAnFlsCallbackRunByFlsFreeEndsTheGuestNotTheHost) {
    // V3B-30 (host crash). A worker's FlsFree runs the slot's callback (X13: free_fls_slot, guest_runtime.cpp:699
    // `cb(v)`, called directly - not through invoke_fls_callback_guarded as the exit pass is), and the callback
    // throws a C++ exception; the worker has a catch around FlsFree. Natively (measured) the process ends with
    // 0xC0000409. In the runtime the exception reaches the noexcept frames free_fls_slot / k_FlsFree:
    // std::terminate ends the HOST process with 0xC0000409 (measured at a607fb4 release, 2 of 2 runs; the same
    // direct call was in k_FlsFree before X13). The guest must end with 0xC0000409 and the host run a second guest.
    Scratch s("p5_ff_wthrow");
    const ChildResult native = run_native(s, kP4, "p5_ff_wthrow");
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kP4, "p5_ff_wthrow");
    EXPECT_NE(h.proc.exit_code, 0xC0000409u) << "the host process was ended\n" << clip(h.proc.out, 4000);
    expect_p4_like_native(s, "p5_ff_wthrow", native, h);
}

TEST(V3bPass5Finding, V3B31_RunFactsAndDebugOutputWaitWithoutBoundOnAMutexAStrandedThreadKeepsBusy) {
    // V3B-31 (unbounded host wait; P1). A guest thread calls SetEnvironmentVariableW with a 64 MB value in a loop
    // and never reaches a cancellation point. At the time limit the host's end is bounded (run 5.0 s = 3 s limit +
    // 2 s drain, teardown 1 ms): the thread is stranded and the guest quarantined, by design. But
    // GuestProcess::run_facts() (guest_process.cpp:366) and debug_output() (:329) then take GuestRuntime::mutex
    // with no bound while the stranded thread keeps taking it (~40 ms per call): measured at a607fb4 release,
    // 5 runs (8 MB x2, 64 MB x3): run_facts 1853 / 79 / 100995 / 6693 / 4316 ms, debug_output 8075 / 75 / 0 /
    // 2559 / 3890 ms. With V3B-29's orphaned mutex the same call never returns. Asserted: each at most 2 s (the
    // drain's own bound).
    Scratch s("p5_envspin_nocp_big");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"150000");
    const HostRun h = run_private(s, kP4, "p5_envspin_nocp_big", "ok", 3000);
    ASSERT_NE(h.proc.exit_code, 0xDEAD0002u) << "the host hung (watchdog)\n" << clip(h.guest_out + h.proc.out, 8000);
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.reason, "Timeout");
    EXPECT_EQ(h.first.stranded, 1u) << "a thread without a cancellation point is stranded (by design)";
    EXPECT_TRUE(h.first.quarantined);
    const std::string t = host_line(h, "PZV_TIMES ");
    std::printf("V3B-31: %s\n", t.c_str());
    EXPECT_LE(host_value(t, "run"), 6000) << t;
    EXPECT_LE(host_value(t, "teardown"), 2500) << t;
    EXPECT_LE(host_value(t, "run_facts"), 2000) << t;
    EXPECT_LE(host_value(t, "debug_output"), 2000) << t;
}

TEST(V3bPass5Finding, V3B32_FlsGetValueOfAFreedSlotLeavesTheLastErrorAsNatively) {
    // V3B-32 (Low). A slot the thread freed (nobody allocated it again). Natively (measured, release): FlsGetValue
    // returns NULL and leaves the last error untouched (0); FlsSetValue SUCCEEDS (1) and FlsGetValue then returns
    // the value; only FlsFree fails (87). The runtime refuses all three with ERROR_INVALID_PARAMETER (87)
    // (thread_fls_get / thread_fls_set return false for a slot not in use). Also seen in p5_ff_setduring and
    // p5_ff_freeduring (another thread's FlsGetValue after the FlsFree: err 87 against 0).
    Scratch s("p5_ff_getfreed");
    const ChildResult native = run_native(s, kP4, "p5_ff_getfreed");
    ASSERT_TRUE(native.started);
    const HostRun h = run_private(s, kP4, "p5_ff_getfreed");
    expect_p4_like_native(s, "p5_ff_getfreed", native, h);
}

TEST(V3bPass5HostEnd, FourThreadsKeepingTheRuntimeMutexBusyStillLetTheHostEndTheGuest) {
    // X12 P1 (V3B-28 with four victims, each with a cancellation point every 8 calls). Three runs.
    Scratch s("p5_envspin4");
    ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"30000");
    for (int i = 0; i < 3; ++i) {
        const HostRun h = run_private(s, kP4, "p5_envspin4", "ok", 3000);
        SCOPED_TRACE("run " + std::to_string(i));
        expect_host_ends_it(h);
        if (::testing::Test::HasFatalFailure()) return;
    }
}

TEST(V3bPass5Fls, CallbacksThatNeverReturnAreEndedByTheHostsTimeLimit) {
    // X13 under suspension and at the time limit: a worker's FLS callback run at its exit sleeps forever while main
    // suspends and resumes it 20 times and leaves it suspended (p5_ff_tl_exitcb); a callback run by the worker's
    // FlsFree sleeps forever (p5_ff_tl_freecb). Natively both are killed at the time limit.
    for (const char* c : {"p5_ff_tl_exitcb", "p5_ff_tl_freecb"}) {
        SCOPED_TRACE(c);
        Scratch s(c);
        ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"30000");
        const HostRun h = run_private(s, kP4, c, "ok", 3000);
        expect_host_ends_it(h);
        EXPECT_NE(h.guest_out.find("p5 callback sleepforever #1 (other)"), std::string::npos) << h.guest_out;
    }
}

TEST(V3bPass5Fls, ExitThreadInACallbackRunByAWorkersFlsFreeEndsTheWorkerWithItsCode) {
    // A worker's FlsFree runs the callback, which calls ExitThread(77). Natively (measured): the worker ends with 77
    // after one callback; the FLS lock stays held, so every later slot operation of another thread blocks (the
    // probe thread does not return within 3 s) and the process still ends with 0. Recorded difference: the
    // runtime's later slot operations return - FlsSetValue / FlsGetValue work, FlsFree of the slot fails (87,
    // the slot stays "being freed" for the guest's life), the probe thread's value gets the callback at its exit,
    // and the index is not handed out again. Asserted: the native part and the runtime's recorded part.
    Scratch s("p5_ff_wexit");
    const ChildResult native = run_native(s, kP4, "p5_ff_wexit");
    ASSERT_TRUE(native.started);
    EXPECT_NE(normalize(native.out).find("worker ended, exit code 77, callback runs 1"), std::string::npos) << native.out;
    const HostRun h = run_private(s, kP4, "p5_ff_wexit");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.code, native.exit_code);
    EXPECT_EQ(h.first.stranded, 0u);
    EXPECT_TRUE(h.second.present && h.second.code == 0u) << h.proc.out;
    EXPECT_EQ(h.guest_out,
              "p5 callback exit77 #1 (other)\n"
              "worker ended, exit code 77, callback runs 1\n"
              "p5 callback probe #2 (other)\n"
              "after: FlsSetValue 1 err=0, FlsGetValue probe err=0, FlsFree 0 err=87, FlsAlloc gives another index\n"
              "main returns 0\n");
}

TEST(V3bPass5Fls, AnotherThreadUsingTheSlotWhileItIsFreedOrReused) {
    // Native (measured, release): (setduring) another thread's FlsSetValue inside main's FlsFree callback returns
    // 1 and main's FlsFree then calls the callback for that thread's value too ("t1 #2"); (freeduring) another
    // thread's FlsFree of the slot blocks until main's FlsFree returned; (reuse2) main's FlsFree calls the callback
    // for the other thread's value ("old #1"). The runtime passes only the calling thread's value to the callback
    // (documented M11-A limitation, X13), and a concurrent FlsFree returns FALSE (87) at once (X13's recorded
    // difference). Pinned here (no crash, no hang, the stale value never reaches a callback, the index is reused),
    // with the last-error difference of V3B-32 left out.
    struct Case {
        const char* c;
        const char* expected;
    };
    const Case cases[] = {
        {"p5_ff_setduring",
         "p5 callback letother #1 (main)\nother thread's call during this FlsFree returned 1 err=0\nmain: FlsFree returned 1 "
         "err=0\nother thread after the FlsFree: FlsGetValue NULL err=*; it ends\nother thread ended; callback runs 1\n"
         "FlsAlloc gives the same index\nmain returns 0\n"},
        {"p5_ff_freeduring",
         "p5 callback letother #1 (main)\nother thread's call during this FlsFree returned 0 err=87\nmain: FlsFree "
         "returned 1 err=0\nother thread after the FlsFree: FlsGetValue NULL err=*; it ends\nother thread ended; "
         "callback runs 1\nFlsAlloc gives the same index\nmain returns 0\n"},
        {"p5_ff_reuse2",
         "main: FlsFree 1, FlsAlloc gives the same index\nthread: after the reuse FlsGetValue NULL err=0\nthread: "
         "FlsSetValue(new) 1; it ends\nnew allocation's callback new (other)\nthread ended; old callback runs 0\nmain "
         "returns 0\n"},
    };
    for (const Case& k : cases) {
        SCOPED_TRACE(k.c);
        Scratch s(k.c);
        ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"30000");
        const HostRun h = run_private(s, kP4, k.c);
        ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
        EXPECT_EQ(h.first.code, 0u);
        EXPECT_EQ(h.first.stranded, 0u);
        EXPECT_TRUE(h.second.present && h.second.code == 0u) << h.proc.out;
        const std::regex err{R"(FlsGetValue NULL err=\d+; it ends)"};
        EXPECT_EQ(std::regex_replace(h.guest_out, err, "FlsGetValue NULL err=*; it ends"), k.expected);
    }
}

TEST(V3bPass5Init, TheExecutablesInitializerCountsAreTruthfulForEveryWayAnInitializerEnds) {
    // F1 (gate G3 instrumentation, pg_initterm / pg_initterm_e): a C++ static initializer of the EXE that returns,
    // starts and joins a thread, throws, faults, calls exit(9) or never returns (the host's time limit). Natively
    // (measured): 0, 0, 0xC0000409, 0xC0000005, 9 (the spin is killed). The guest must end the same way, the host
    // run a second guest, and the counts must say exactly what ran: both tables started; the C++ table completed
    // only when the initializer returned; one entry fewer ran to completion otherwise.
    std::map<std::string, std::string> init;
    for (const char* c : {"p5_ini_ok", "p5_ini_thread", "p5_ini_throw", "p5_ini_fault", "p5_ini_exit", "p5_ini_spin"}) {
        SCOPED_TRACE(c);
        Scratch s(c);
        ScopedEnv wd(L"PZ_V3B_WATCHDOG_MS", L"30000");
        const bool spin = std::string{c} == "p5_ini_spin";
        HostRun h = run_private(s, kP4, c, "ok", spin ? 3000 : 15000);
        if (spin) {
            expect_host_ends_it(h);
        } else {
            const ChildResult native = run_native(s, kP4, c);
            ASSERT_TRUE(native.started);
            expect_p4_like_native(s, c, native, h);
        }
        init[c] = host_line(h, "PZV_INIT ");
    }
    const auto v = [&](const char* c, const char* k) { return host_value(init[c], k); };
    for (const auto& [c, line] : init) {
        std::printf("%s: %s\n", c.c_str(), line.c_str());
        EXPECT_EQ(host_value(line, "started"), 2) << c << ": " << line;
        EXPECT_EQ(host_value(line, "entry_invoked"), 1) << c << ": " << line;
    }
    for (const char* c : {"p5_ini_ok", "p5_ini_thread"}) {
        EXPECT_EQ(v(c, "completed"), 2) << c << ": " << init[c];
        EXPECT_EQ(v(c, "entries"), v("p5_ini_ok", "entries")) << c << ": " << init[c];
    }
    for (const char* c : {"p5_ini_throw", "p5_ini_fault", "p5_ini_exit", "p5_ini_spin"}) {
        EXPECT_EQ(v(c, "completed"), 1) << c << ": " << init[c];
        EXPECT_EQ(v(c, "entries"), v("p5_ini_ok", "entries") - 1) << c << ": " << init[c];
    }
}

TEST(V3bPass5Metrics, OpenGuestHandlesCountsTheGuestsFilesUntilTeardown) {
    // F1 (GuestProcessMetrics::open_guest_handles). The guest opens a file and duplicates the handle, keeps both
    // and returns; two threads meanwhile call GetFileType in a loop (each call classifies the handle under the
    // private runtime's state lock). The host samples metrics() while the guest runs, then after run() and after
    // teardown(). Asserted: 2 seen while it runs, 2 after run(), 0 after teardown(). Recorded (not asserted): while
    // the guest runs, SIZE_MAX is returned whenever the try_lock meets plain contention (measured at a607fb4
    // release: 271569 of 3455178 samples) - SIZE_MAX does not only mean "a stranded thread held the lock" as the
    // header says (guest_process.hpp:190).
    Scratch s("p5_files");
    ScopedEnv m(L"PZ_V3B_METRICS", L"1");
    const HostRun h = run_private(s, kP4, "p5_files");
    ASSERT_TRUE(h.first.present) << h.load_error << h.proc.out;
    EXPECT_EQ(h.first.code, 0u);
    EXPECT_EQ(h.guest_out, "opened 1, duplicated 1\nmain returns 0 with both handles open\n");
    const std::string line = host_line(h, "PZV_METRICS ");
    std::printf("open_guest_handles: %s\n", line.c_str());
    EXPECT_GT(host_value(line, "samples"), 0) << line;
    EXPECT_EQ(host_value(line, "max"), 2) << line;
    EXPECT_EQ(host_value(line, "after_run"), 2) << line;
    EXPECT_EQ(host_value(line, "after_teardown"), 0) << line;
}
#endif

}  // namespace

#endif
