// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime conformance matrix (package R5): 80 cases, each run natively and as a guest of the runtime in
// private-runtime mode (ADR-062), and compared.
//
// One value-parameterized test per case of tests/exec/payloads/m11/rtmatrix/m11_rtmatrix_app.cpp:
//   (a) the guest EXE runs as an ordinary Windows process (CreateProcessW, timeout), capturing its exit
//       code, standard output and standard error;
//   (b) pz_m11_rtmatrix_host runs the same EXE as a guest (guest-private runtime, ADR-062) in a
//       child process of this test (timeout), then checks its own runtime and runs a second guest;
//   (c) the two are compared.
// Guests never run inside the gtest process: several cases hang or kill a host, and some strand threads
// and quarantine the host process by design.
//
// Every case not named in kKnownDifferences must match native: the host child reached its end, the guest
// exit code equals the native one (one case whose native status is itself undefined: see CaseSpec), no thread was stranded, standard output and standard error equal the
// native ones after the normalizations below, and a second guest ran with exit code 0.
// A case named in kKnownDifferences must produce exactly the recorded private-mode outcome. The test
// therefore fails when the behaviour gets worse AND when it gets fixed; whoever fixes a case deletes its
// entry (the failure message says so).
//
// Normalizations applied to BOTH sides before standard output and standard error are compared (values
// that legitimately differ from run to run); everything else is compared byte for byte:
//   1. thread ids:        "tid=<digits>"                                  -> "tid=<TID>"
//   2. all-zero pointer:  16 hex digits, all zero (printf %p of null)     -> "<NULL>"
//   3. other pointers:    16 uppercase hex digits (printf %p)             -> "<ADDR>"
//   4. handle values:     "handle 0x<hex>"                                -> "handle 0x<H>"
//   5. paths that depend on the working directory or the temp directory:
//                         "cwd=", "fullpath=", "_tempnam=", "_mktemp="    -> value replaced by "<PATH>"
//   6. a looping worker that prints a counter whenever it gets scheduled ("stray worker still alive <n>"):
//      the number of lines depends on timing, so any run of such lines becomes one line.
// Cases whose output is UTF-16 (setmode16) are compared as bytes; the normalizations do not touch them
// because none of the patterns can match inside UTF-16 text.
//
// Diagnostics: set PZ_RTMATRIX_KEEP=1 to keep the scratch directories (named in the failure output).

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <ostream>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(PZ_M11_RTMATRIX_APP) && defined(PZ_M11_RTMATRIX_HOST)

namespace {

namespace fs = std::filesystem;

constexpr const char* kAppName = "m11_rtmatrix_app.exe";
constexpr DWORD kDefaultGuestTimeoutMs = 15000;
constexpr DWORD kNativeTimeoutMs = 30000;
constexpr DWORD kHostSlackMs = 60000;

// ---- Cases ----------------------------------------------------------------------------------------------

struct CaseSpec {
    const char* name;
    // Native wall-clock limit and the guest's GuestProcessConfig::timeout (milliseconds).
    DWORD native_timeout_ms;
    DWORD guest_timeout_ms;
    // The case never ends natively; the test expects the native run to be killed by its timeout.
    bool native_hangs;
    // The case is undefined behaviour whose native status varies from run to run between the access
    // violation and the heap-corruption fast-fail (measured: 14 of 300 native runs of
    // aligned_free_malloc ended 0xC0000005, the rest 0xC0000374). The guest status must then be one of
    // those two instead of equal to the single native run of this test.
    bool exit_is_av_or_heap_corruption;
};

constexpr CaseSpec kAny(const char* name) {
    return {name, kNativeTimeoutMs, kDefaultGuestTimeoutMs, false, false};
}

constexpr std::array<CaseSpec, 84> kCases = {{
    // exit paths
    kAny("nested_exit"),
    kAny("quick_exit"),
    kAny("_Exit"),
    kAny("_exit"),
    kAny("abort"),
    kAny("terminate"),
    kAny("throw_main"),
    kAny("throw_worker"),
    kAny("terminate_process"),
    kAny("exitthread_main"),
    kAny("exitthread_worker"),
    kAny("endthreadex_worker"),
    {"atexit_block", 5000, 5000, true, false},  // hangs natively too: short limit on both sides
    kAny("atexit_thread"),
    kAny("tl_order"),
    kAny("tl_fault"),
    kAny("tl_worker"),
    // exit while another thread is blocked or busy
    kAny("main_cv_worker_exit"),
    kAny("main_cv_worker_exitprocess"),
    kAny("main_mutex_worker_exit"),
    kAny("main_sleep_worker_exit"),
    kAny("main_wfso_worker_exit"),
    kAny("main_join_worker_exit"),
    kAny("main_spin_worker_exit"),
    kAny("spin_worker"),
    kAny("late_print_worker"),
    kAny("late_free_worker"),
    kAny("print_worker"),
    kAny("main_getchar_worker_exit"),
    // threads
    kAny("beginthread_sizes"),
    kAny("many_threads"),
    // heap provenance
    kAny("free_interior"),
    kAny("free_stack"),
    kAny("free_processheap"),
    kAny("free_virtualalloc"),
    kAny("realloc_interior"),
    kAny("msize_stack"),
    {"aligned_free_malloc", kNativeTimeoutMs, kDefaultGuestTimeoutMs, false, true},
    kAny("free_runtime_alloc"),
    kAny("delete_mismatch"),
    kAny("mt_heap_exit"),
    // locale and the C++ library
    kAny("locale_basic"),
    kAny("locale_named"),
    kAny("locale_loop"),
    kAny("locinfo_exit"),
    kAny("locinfo_fault"),
    kAny("lockfile_exit"),
    kAny("lockfile_fault"),
    kAny("printf_badptr"),
    kAny("fwrite_badptr"),
    kAny("ofstream_exit"),
    kAny("cout_exit"),
    kAny("cout_badwrite"),
    kAny("locale_worker_exit"),
    kAny("ntaexit_main"),
    kAny("ntaexit_worker_exitthread"),
    kAny("sync_false"),
    kAny("rdbuf_left"),
    kAny("cin_tie"),
    kAny("fp_state"),
    // stdio and descriptors
    kAny("freopen"),
    kAny("fclose_stdout"),
    kAny("close_fd1"),
    kAny("dup_reuse"),
    kAny("osfhandle"),
    kAny("scan_handles"),
    kAny("open_paths"),
    kAny("fd_exhaust"),
    kAny("files_left_open"),
    kAny("wide_mix"),
    kAny("setvbuf_stdout"),
    kAny("setmode16"),
    // faults and invalid parameters
    kAny("doublefree"),
    kAny("atexit_fault"),
    kAny("aligned_stale"),
    kAny("seh_filter"),
    kAny("ipp_strcpy_s"),
    kAny("ipp_guest_handler"),
    // baseline
    kAny("ok"),
    kAny("sinit_exit"),
    // W2A-11 reproducers (package T4)
    kAny("wcout_basic"),
    kAny("async_deferred"),
    kAny("async_launch"),
    kAny("async_abandoned"),
}};

// ---- Known differences ------------------------------------------------------------------------------------

struct KnownDifference {
    const char* name;
    // The exact private-mode outcome today.
    std::uint32_t exit_code;
    const char* reason;  // GuestExitReason as text
    std::size_t stranded;
    bool second_guest_runs;  // false: the host refuses a second guest (quarantine)
    bool stdout_matches_native;
    bool stderr_matches_native;
    const char* cause;
    const char* owner;
    // The outcome depends on timing: the case may also match native exactly (as an unlisted case does).
    // The test then accepts exactly two outcomes - matches native, or the recorded outcome - and the
    // recorded one is announced on stderr. Only allowed for owners design:quarantine and
    // design:cancellation-timing (checked by the catalog test).
    bool may_also_match_native = false;
};

// Cases that differ from native in private mode today, with the exact outcome measured on the
// msvc-release preset. Each entry is a debt, not an exemption: it is asserted in full.
constexpr const char* kStrandCause =
    "a pure compute loop is not a cancellation point: the thread is stranded and the host is quarantined by design (ADR-061)";

constexpr std::array<KnownDifference, 12> kKnownDifferences = {{
    // name, exit code, reason, stranded, second guest runs, stdout == native, stderr == native, cause, owner
    {"spin_worker", 0x0u, "ExitRequested", 1, false, true, true, kStrandCause, "design:quarantine"},
    {"main_spin_worker_exit", 0x1Au, "ExitRequested", 1, false, true, true, kStrandCause, "design:quarantine"},
    {"late_free_worker", 0x0u, "ExitRequested", 1, false, true, true, kStrandCause, "design:quarantine"},
    // Every lock acquisition is a cancellation point (V3B-8): the printing worker is no longer stranded and a
    // second guest runs, but it ends at its next printf after the exit began, while natively it is killed at
    // an arbitrary instruction: whether it printed one more line than the native run depends on timing.
    {"print_worker", 0x0u, "ExitRequested", 0, true, false, true,
     "the worker ends at its next printf (a cancellation point) after the exit began; natively it is killed at once, "
     "so the number of its lines before the exit output depends on timing",
     "design:cancellation-timing", true},
    {"late_print_worker", 0x0u, "ExitRequested", 1, false, true, true, kStrandCause, "design:quarantine"},
    {"freopen", 0xC0000409u, "AbortOrTerminate", 0, true, true, true,
     "freopen onto a file is refused (package is read-only), the runtime's invalid-parameter path fast-fails", "policy:write-refusal"},
    {"ofstream_exit", 0x63u, "ExitRequested", 0, true, false, true,
     "std::ofstream on a new file is refused, the stream never reaches the exit(0) in the facet, guest falls through to 99",
     "policy:write-refusal"},
    {"open_paths", 0x0u, "ExitRequested", 0, true, false, true,
     "every open outside the package, any write, tmpfile() and system() report errno 13 / failure", "policy:write-refusal"},
    {"free_virtualalloc", 0xC0000374u, "UnhandledFault", 0, true, true, true,
     "free() of a VirtualAlloc block is caught by heap provenance checks (heap corruption) instead of an access violation",
     "design:heap-provenance"},
    {"atexit_block", 0x102u, "Timeout", 0, true, true, true,
     "an atexit handler that never returns: native hangs forever, the guest ends at the runtime's timeout", "native-hang"},
    {"beginthread_sizes", 0x0u, "ExitRequested", 0, true, false, true,
     "thread stack reservations of 1 GiB + 64 KiB and larger are refused (_beginthreadex fails with errno 12)", "ADR-061"},
    {"scan_handles", 0x0u, "ExitRequested", 0, true, false, true,
     "the writes match native, but the scan wraps 3 handles instead of 6 (\"wrapped=\" line): natively other "
     "handles the process holds are wrappable too, the guest only reaches handles it was issued (handle provenance)",
     "design:handle-provenance"},
}};

const KnownDifference* find_known(std::string_view name) {
    for (const auto& k : kKnownDifferences) {
        if (name == k.name) {
            return &k;
        }
    }
    return nullptr;
}

// ---- Process helpers ------------------------------------------------------------------------------------------

struct ChildResult {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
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
    return CreateFileW(p.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, disposition,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

// Runs a command line in `cwd` with standard output and error in files and standard input from NUL.
// The process runs in a job object that kills everything it started when the limit is reached.
ChildResult run_child(const std::wstring& command_line, const fs::path& cwd, const fs::path& out_file,
                      const fs::path& err_file, DWORD timeout_ms) {
    ChildResult r{};
    HANDLE out = open_inheritable(out_file, GENERIC_WRITE, CREATE_ALWAYS);
    HANDLE err = open_inheritable(err_file, GENERIC_WRITE, CREATE_ALWAYS);
    HANDLE nul = open_inheritable(L"NUL", GENERIC_READ, OPEN_EXISTING);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (out == INVALID_HANDLE_VALUE || err == INVALID_HANDLE_VALUE || nul == INVALID_HANDLE_VALUE || job == nullptr) {
        for (HANDLE h : {out, err, nul}) {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
        if (job != nullptr) {
            CloseHandle(job);
        }
        return r;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    (void)SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

    // Only the three standard handles are inherited. Some cases write to every file handle they can
    // find (scan_handles), so nothing else of this process (test log, result files) may leak into them.
    SIZE_T attr_bytes = 0;
    (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_bytes);
    std::vector<unsigned char> attr_storage(attr_bytes);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
    HANDLE inherited[3] = {nul, out, err};
    const bool have_attrs =
        InitializeProcThreadAttributeList(attrs, 1, 0, &attr_bytes) != FALSE &&
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr,
                                  nullptr) != FALSE;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = command_line;
    const BOOL created = have_attrs && CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                                      CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                                                      nullptr, cwd.c_str(), &si.StartupInfo, &pi);
    if (have_attrs) {
        DeleteProcThreadAttributeList(attrs);
    }
    CloseHandle(out);
    CloseHandle(err);
    CloseHandle(nul);
    if (!created) {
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
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(job);  // kills any process the child left behind
    r.out = read_file(out_file);
    r.err = read_file(err_file);
    return r;
}

std::wstring quoted(const fs::path& p) {
    return L"\"" + p.wstring() + L"\"";
}

// ---- Output normalization -------------------------------------------------------------------------------------

std::string normalize(std::string s) {
    static const std::regex tid{R"(tid=\d+)"};
    static const std::regex null_ptr{R"(\b0{16}\b)"};
    static const std::regex ptr{R"(\b[0-9A-F]{16}\b)"};
    static const std::regex handle{R"(handle 0x[0-9a-fA-F]+)"};
    static const std::regex path{R"(\b(cwd|fullpath|_tempnam|_mktemp)=[^\n]*)"};
    static const std::regex stray{R"((stray worker still alive \d+\n)+)"};
    s = std::regex_replace(s, tid, "tid=<TID>");
    s = std::regex_replace(s, null_ptr, "<NULL>");
    s = std::regex_replace(s, ptr, "<ADDR>");
    s = std::regex_replace(s, handle, "handle 0x<H>");
    s = std::regex_replace(s, path, "$1=<PATH>");
    s = std::regex_replace(s, stray, "stray worker still alive <N>\n");
    return s;
}

// ---- Host record parsing --------------------------------------------------------------------------------------

struct GuestRecord {
    bool present{false};
    std::string reason;
    std::uint32_t code{0};
    std::size_t stranded{0};
};

struct HostRecords {
    GuestRecord first;
    GuestRecord second;
    std::string load_error;
    std::string second_failure;
    bool host_line{false};
    bool printf_ok{false};
    bool cout_ok{false};
    bool fopen_ok{false};
    bool threads_ok{false};
    bool end{false};
};

std::optional<std::string> field(const std::string& line, const std::string& key) {
    const std::string pat = " " + key + "=";
    const auto at = line.find(pat);
    if (at == std::string::npos) {
        return std::nullopt;
    }
    const auto from = at + pat.size();
    const auto to = line.find(' ', from);
    return line.substr(from, to == std::string::npos ? std::string::npos : to - from);
}

GuestRecord parse_guest_record(const std::string& line) {
    GuestRecord g{};
    const auto reason = field(line, "reason");
    const auto code = field(line, "code");
    const auto stranded = field(line, "stranded");
    if (reason && code && stranded) {
        g.present = true;
        g.reason = *reason;
        g.code = static_cast<std::uint32_t>(std::strtoul(code->c_str(), nullptr, 10));
        g.stranded = static_cast<std::size_t>(std::strtoull(stranded->c_str(), nullptr, 10));
    }
    return g;
}

HostRecords parse_host(const std::string& text) {
    HostRecords h{};
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("PZRTM_RESULT ", 0) == 0) {
            h.first = parse_guest_record(line);
        } else if (line.rfind("PZRTM_SECOND failed ", 0) == 0) {
            h.second_failure = line.substr(20);
        } else if (line.rfind("PZRTM_SECOND ", 0) == 0) {
            h.second = parse_guest_record(line);
        } else if (line.rfind("PZRTM_LOAD_ERROR ", 0) == 0) {
            h.load_error = line.substr(17);
        } else if (line.rfind("PZRTM_HOST ", 0) == 0) {
            h.host_line = true;
            h.printf_ok = field(line, "printf") == "1";
            h.cout_ok = field(line, "cout") == "1";
            h.fopen_ok = field(line, "fopen") == "1";
            h.threads_ok = field(line, "threads") == "1";
        } else if (line == "PZRTM_END") {
            h.end = true;
        }
    }
    return h;
}

std::string clip(const std::string& s, std::size_t n = 1500) {
    return s.size() <= n ? s : s.substr(0, n) + "...[" + std::to_string(s.size() - n) + " more bytes]";
}

std::string hex(std::uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

// ---- The test -------------------------------------------------------------------------------------------------------

void PrintTo(const CaseSpec& c, std::ostream* os) {
    *os << c.name;
}

class RtMatrixTest : public ::testing::TestWithParam<CaseSpec> {};

TEST_P(RtMatrixTest, GuestMatchesNative) {
    const CaseSpec spec = GetParam();
    const std::string name = spec.name;

    std::error_code ec;
    const fs::path scratch = fs::temp_directory_path(ec) / ("pz_rtmatrix_" + std::to_string(GetCurrentProcessId()) + "_" + name);
    ASSERT_FALSE(ec);
    fs::remove_all(scratch, ec);
    const fs::path native_dir = scratch / "native";
    const fs::path guest_dir = scratch / "guest";
    ASSERT_TRUE(fs::create_directories(native_dir, ec) && fs::create_directories(guest_dir, ec)) << scratch.string();
    for (const fs::path& d : {native_dir, guest_dir}) {
        fs::copy_file(PZ_M11_RTMATRIX_APP, d / kAppName, fs::copy_options::overwrite_existing, ec);
        ASSERT_FALSE(ec) << "cannot copy the guest EXE: " << ec.message();
    }
    const bool keep = GetEnvironmentVariableW(L"PZ_RTMATRIX_KEEP", nullptr, 0) != 0;
    struct Cleanup {
        const fs::path& dir;
        bool keep;
        ~Cleanup() {
            if (!keep) {
                std::error_code e;
                fs::remove_all(dir, e);
            }
        }
    } cleanup{scratch, keep};
    SCOPED_TRACE("scratch directory: " + scratch.string());

    const std::wstring wname(name.begin(), name.end());

    // (a) native
    const ChildResult native = run_child(quoted(native_dir / kAppName) + L" " + wname, native_dir,
                                         scratch / "native_stdout.txt", scratch / "native_stderr.txt",
                                         spec.native_timeout_ms);
    ASSERT_TRUE(native.started) << "cannot start the native guest";
    EXPECT_EQ(native.timed_out, spec.native_hangs)
        << (spec.native_hangs ? "the case no longer hangs natively" : "the native run timed out");

    // (b) the private-runtime host
    const fs::path guest_out = scratch / "guest_stdout.txt";
    const fs::path guest_err = scratch / "guest_stderr.txt";
    const ChildResult host = run_child(quoted(PZ_M11_RTMATRIX_HOST) + L" " + quoted(guest_dir / kAppName) + L" " + wname +
                                           L" private " + quoted(guest_out) + L" " + quoted(guest_err) + L" " +
                                           std::to_wstring(spec.guest_timeout_ms),
                                       guest_dir, scratch / "host_stdout.txt", scratch / "host_stderr.txt",
                                       spec.guest_timeout_ms + kHostSlackMs);
    ASSERT_TRUE(host.started) << "cannot start pz_m11_rtmatrix_host";
    const HostRecords rec = parse_host(host.out);
    const std::string guest_stdout = read_file(guest_out);
    const std::string guest_stderr = read_file(guest_err);

    // (c) the host child got to the end and its own runtime still works
    ASSERT_FALSE(host.timed_out) << "the host process hung (limit " << spec.guest_timeout_ms + kHostSlackMs
                                 << " ms); host output:\n" << clip(host.out) << "\nhost stderr:\n" << clip(host.err);
    ASSERT_TRUE(host.exit_code == 0 && rec.end) << "the host process did not get to the end: exit " << hex(host.exit_code)
                                                << " load error: " << rec.load_error << "\nhost output:\n"
                                                << clip(host.out) << "\nhost stderr:\n" << clip(host.err);
    ASSERT_TRUE(rec.first.present) << "no guest result record; host output:\n" << clip(host.out);
    EXPECT_TRUE(rec.host_line && rec.printf_ok && rec.cout_ok && rec.fopen_ok && rec.threads_ok)
        << "the host's own runtime is damaged after the guest: printf=" << rec.printf_ok << " cout=" << rec.cout_ok
        << " fopen=" << rec.fopen_ok << " threads=" << rec.threads_ok;

    const bool second_ran = rec.second.present;
    const bool second_ok = second_ran && rec.second.code == 0 && rec.second.stranded == 0;
    const bool out_equal = normalize(native.out) == normalize(guest_stdout);
    const bool err_equal = normalize(native.err) == normalize(guest_stderr);

    const KnownDifference* known = find_known(name);
    const bool undefined_exit_ok = [&] {
        const auto undefined_status = [](std::uint32_t c) { return c == 0xC0000005u || c == 0xC0000374u; };
        return spec.exit_is_av_or_heap_corruption ? undefined_status(native.exit_code) && undefined_status(rec.first.code)
                                                  : rec.first.code == native.exit_code;
    }();
    const bool matches_native = undefined_exit_ok && rec.first.stranded == 0u && out_equal && err_equal && second_ok;
    if (known != nullptr && known->may_also_match_native && matches_native) {
        return;
    }
    const std::string diag = "\n  native:  exit " + hex(native.exit_code) + (native.timed_out ? " (timed out)" : "") +
                             "\n  private: exit " + hex(rec.first.code) + " reason " + rec.first.reason + " stranded " +
                             std::to_string(rec.first.stranded) + "\n  second guest: " +
                             (second_ran ? "exit " + hex(rec.second.code) + " stranded " + std::to_string(rec.second.stranded)
                                         : "not run (" + rec.second_failure + ")") +
                             "\n  native stdout:  [" + clip(native.out) + "]\n  private stdout: [" + clip(guest_stdout) +
                             "]\n  native stderr:  [" + clip(native.err) + "]\n  private stderr: [" + clip(guest_stderr) + "]";

    if (known == nullptr) {
        if (spec.exit_is_av_or_heap_corruption) {
            const auto undefined_status = [](std::uint32_t c) { return c == 0xC0000005u || c == 0xC0000374u; };
            EXPECT_TRUE(undefined_status(native.exit_code) && undefined_status(rec.first.code))
                << "native and guest must each end with an access violation or heap corruption" << diag;
        } else {
            EXPECT_EQ(rec.first.code, native.exit_code) << "guest exit code differs from native" << diag;
        }
        EXPECT_EQ(rec.first.stranded, 0u) << "the guest left stranded threads" << diag;
        EXPECT_TRUE(out_equal) << "standard output differs from native" << diag;
        EXPECT_TRUE(err_equal) << "standard error differs from native" << diag;
        EXPECT_TRUE(second_ok) << "the second guest did not run to completion with exit code 0" << diag;
        return;
    }

    const std::string fixed = std::string{" - the recorded known difference of case '"} + known->name + "' (owner " + known->owner +
                              ": " + known->cause + ") no longer holds; if the behaviour improved, delete its entry from "
                              "kKnownDifferences" + diag;
    EXPECT_EQ(rec.first.code, known->exit_code) << "exit code" << fixed;
    EXPECT_EQ(rec.first.reason, known->reason) << "exit reason" << fixed;
    EXPECT_EQ(rec.first.stranded, known->stranded) << "stranded threads" << fixed;
    EXPECT_EQ(second_ran && second_ok, known->second_guest_runs) << "second guest" << fixed;
    EXPECT_EQ(out_equal, known->stdout_matches_native) << "standard output vs native" << fixed;
    EXPECT_EQ(err_equal, known->stderr_matches_native) << "standard error vs native" << fixed;
    if (known->may_also_match_native && !::testing::Test::HasFailure()) {
        std::fprintf(stderr, "RTMATRIX %s: timing-dependent quarantine (stranded %zu, second guest refused)\n", known->name,
                     rec.first.stranded);
    }
}

std::string case_name(const ::testing::TestParamInfo<CaseSpec>& info) {
    return info.param.name;
}

INSTANTIATE_TEST_SUITE_P(Matrix, RtMatrixTest, ::testing::ValuesIn(kCases), case_name);

TEST(RtMatrixCatalog, CaseNamesAreUniqueAndKnownDifferencesNameCases) {
    for (std::size_t i = 0; i < kCases.size(); ++i) {
        for (std::size_t j = i + 1; j < kCases.size(); ++j) {
            EXPECT_STRNE(kCases[i].name, kCases[j].name);
        }
    }
    for (const auto& k : kKnownDifferences) {
        const bool found = std::any_of(kCases.begin(), kCases.end(), [&k](const CaseSpec& c) { return std::string_view{c.name} == k.name; });
        EXPECT_TRUE(found) << k.name;
        // An entry may match native on some runs only when its outcome depends on where a thread is when the
        // exit begins: stranded or not (design:quarantine), or ended at a cancellation point one output line
        // earlier or later than the native kill (design:cancellation-timing). Nothing else may be timing-dependent.
        const std::string_view owner{k.owner};
        EXPECT_TRUE(!k.may_also_match_native || owner == "design:quarantine" || owner == "design:cancellation-timing")
            << k.name << ": may_also_match_native is only for design:quarantine and design:cancellation-timing";
        // A quarantine entry strands a thread; a cancellation-timing entry strands none and a second guest runs.
        if (owner == "design:cancellation-timing") {
            EXPECT_EQ(k.stranded, 0u) << k.name;
            EXPECT_TRUE(k.second_guest_runs) << k.name;
        }
    }
}

// ---- ADR-062 acceptance criterion 9b: finding -> reproducer cases -----------------------------------------------
//
// "Every reproducer of the earlier verification findings W2A-1, W2A-2, W2A-4, W2A-5 and W2A-11 ends with the
// native status in private-runtime mode, the host continues, and a second guest runs." The matrix test above
// judges each case; this table makes the MAPPING a checked fact. The test below fails when a listed case does not
// exist, when a finding has no case, or when a listed case is a known difference whose recorded outcome is a refused
// second guest (host hang or host death cannot be recorded as a known difference: the matrix test asserts that the
// host reached its end before it looks at the entry). A mapped case may be a known difference only for a harmless
// reason, stated in `harmless`; none is at present.
struct FindingCase {
    const char* finding;
    const char* case_name;
    const char* harmless;  // nullptr: the case must match native exactly (not listed in kKnownDifferences)
};

constexpr std::array<const char*, 5> kFindings = {"W2A-1", "W2A-2", "W2A-4", "W2A-5", "W2A-11"};

constexpr std::array<FindingCase, 21> kFindingCases = {{
    // W2A-1: a guest thread exits or faults while holding a lock of the runtime (stream, locale, _Lockit).
    {"W2A-1", "locinfo_exit", nullptr},    // exit(0) while std::_Locinfo holds the _Lockit lock
    {"W2A-1", "locinfo_fault", nullptr},   // null write while std::_Locinfo holds the _Lockit lock
    {"W2A-1", "lockfile_exit", nullptr},   // exit(0) while the guest holds the stdout FILE lock (_lock_file)
    {"W2A-1", "lockfile_fault", nullptr},  // null write while the guest holds the stdout FILE lock
    {"W2A-1", "cout_exit", nullptr},       // exit(0) from inside a num_put facet, i.e. inside cout's sentry
    {"W2A-1", "cout_badwrite", nullptr},   // access violation inside cout.write, i.e. inside cout's sentry
    // W2A-2: std::notify_all_at_thread_exit registers a guest pointer in a process-global list of msvcp140.
    {"W2A-2", "ntaexit_main", nullptr},                // registered on the main thread, which then returns
    {"W2A-2", "ntaexit_worker_exitthread", nullptr},   // registered on a worker that ends with _endthreadex
    // W2A-4: an invalid-parameter condition inside a forwarded runtime function.
    {"W2A-4", "ipp_strcpy_s", nullptr},        // strcpy_s overflow with the default handler
    {"W2A-4", "ipp_guest_handler", nullptr},   // the same with a guest handler installed, then fputs(null stream)
    {"W2A-4", "setmode16", nullptr},           // _setmode(stdout, _O_U16TEXT) on a descriptor the host's table does not know
    // W2A-5: blocking acquisitions that are not cancellation points (_Cnd_wait, _Mtx_lock, join), process ended elsewhere.
    {"W2A-5", "main_cv_worker_exit", nullptr},          // main in condition_variable::wait, worker calls exit()
    {"W2A-5", "main_cv_worker_exitprocess", nullptr},   // the same, worker calls ExitProcess
    {"W2A-5", "main_mutex_worker_exit", nullptr},       // main in mutex::lock of a never-released mutex, worker calls exit()
    {"W2A-5", "main_join_worker_exit", nullptr},        // main in thread::join of a sleeping thread, worker calls exit()
    // W2A-11: wide console output, std::async, descriptor and FILE limits.
    {"W2A-11", "wcout_basic", nullptr},       // std::wcout and std::wcerr output
    {"W2A-11", "async_deferred", nullptr},    // std::async(launch::deferred)
    {"W2A-11", "async_launch", nullptr},      // std::async(launch::async), value and void result
    {"W2A-11", "async_abandoned", nullptr},   // a future never released while its task is still running at exit
    // The limits are measured natively by the native run of the same case; the guest output (the count printed
    // by the case) must equal it byte for byte, which is the standard output comparison of the matrix test.
    {"W2A-11", "fd_exhaust", nullptr},        // number of _open descriptors until errno
    {"W2A-11", "files_left_open", nullptr},   // number of FILEs fopen opens until failure (_getmaxstdio limit)
}};

TEST(RtMatrixCatalog, EveryW2aFindingHasReproducerCasesThatMustMatchNative) {
    for (const char* finding : kFindings) {
        const auto n = std::count_if(kFindingCases.begin(), kFindingCases.end(),
                                     [finding](const FindingCase& f) { return std::string_view{f.finding} == finding; });
        EXPECT_GT(n, 0) << "finding " << finding << " has no reproducer case";
    }
    for (const FindingCase& f : kFindingCases) {
        const bool finding_known = std::any_of(kFindings.begin(), kFindings.end(),
                                               [&f](const char* k) { return std::string_view{k} == f.finding; });
        EXPECT_TRUE(finding_known) << "unknown finding " << f.finding;
        const bool exists = std::any_of(kCases.begin(), kCases.end(),
                                        [&f](const CaseSpec& c) { return std::string_view{c.name} == f.case_name; });
        EXPECT_TRUE(exists) << f.finding << ": case '" << f.case_name << "' is not in the case list";
        const KnownDifference* k = find_known(f.case_name);
        if (k == nullptr) {
            EXPECT_EQ(f.harmless, nullptr) << f.case_name << ": a harmless-difference reason is given but the case matches native";
            continue;
        }
        EXPECT_NE(f.harmless, nullptr) << f.finding << ": case '" << f.case_name
                                       << "' is a known difference (" << k->cause << ") and no harmless reason is stated";
        EXPECT_TRUE(k->second_guest_runs) << f.finding << ": case '" << f.case_name
                                          << "' is recorded as refusing a second guest";
    }
}

}  // namespace

#endif  // PZ_M11_RTMATRIX_APP && PZ_M11_RTMATRIX_HOST
