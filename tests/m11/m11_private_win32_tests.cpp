// SPDX-License-Identifier: GPL-3.0-or-later
// Package R2: handle provenance and CREATE_SUSPENDED in private-runtime mode (ADR-061, ADR-062).
//
// Guests run in this process (guest-private runtime, ADR-062); their standard handles are a
// capture file (output and error as two distinct handles of it) and the NUL device, set with
// SetStdHandle for the guest's lifetime only. Native reference runs use the same EXE as an ordinary
// child process with the same standard-handle shape (two distinct handles of one pipe, NUL input).
//
//   ProvenanceProbe/*        a guest is handed a real host handle value it was never issued and calls one
//                            function of every handle family with it (file I/O, duplicate, close, wait,
//                            file information, console, event): each fails with ERROR_INVALID_HANDLE
//                            exactly like an unissued value natively, each attempt is a recorded refusal,
//                            and the host object is untouched.
//   Adr061_HostHandlesSurviveAHandleScan
//                            the host holds a file, an event, both ends of a pipe and a duplicate of its
//                            standard error; the guest wraps, writes and closes every handle value up to
//                            65536 (m11_e2_probe_app "handles 65536"); its output and exit code equal a
//                            native run, and every host handle is valid, unread and unwritten afterwards.
//   SuspendedThreadsMatchNative / SuspendedThreadNeverResumedEndsWithTheGuest
//                            CREATE_SUSPENDED, SuspendThread and ResumeThread on the guest's own threads;
//                            a thread that is never resumed ends with the guest (nothing stranded, the host
//                            runs another guest afterwards).

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/guest_process.hpp"

#if defined(PZ_M11_PRIVATE_WIN32_DIR) && defined(PZ_M11_CONSOLE_DIR)

namespace {

namespace fs = std::filesystem;

using pz::abi::GuestExitReason;
using pz::abi::GuestExitStatus;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;
using pz::abi::GuestRunFacts;

const fs::path kR2Dir{PZ_M11_PRIVATE_WIN32_DIR};
const fs::path kConsoleDir{PZ_M11_CONSOLE_DIR};
constexpr const wchar_t* kR2Exe = L"m11_private_win32_app.exe";
constexpr const wchar_t* kE2Exe = L"m11_e2_probe_app.exe";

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

std::string narrow(const std::wstring& w) {
    std::string s;
    for (const wchar_t c : w) {
        s.push_back(static_cast<char>(c));
    }
    return s;
}

// ---- Native reference run ---------------------------------------------------------------------------------

struct NativeRun {
    bool started{false};
    DWORD exit_code{0};
    std::string out;
};

// Standard output and standard error are two distinct handles of one pipe, standard input is NUL (the
// shape the in-process guest gets); no other handle is inherited.
NativeRun run_native(const fs::path& dir, const wchar_t* exe, const std::vector<std::wstring>& args) {
    NativeRun r{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return r;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE wr2 = nullptr;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE ||
        !DuplicateHandle(GetCurrentProcess(), wr, GetCurrentProcess(), &wr2, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return r;
    }
    HANDLE inherit[3] = {nul, wr, wr2};
    SIZE_T attr_size = 0;
    (void)InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<std::byte> attr_buf(attr_size);
    auto* const attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    const bool attrs_ok = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
                          UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit),
                                                    nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr2;
    si.lpAttributeList = attrs_ok ? attrs : nullptr;
    std::wstring cmd = L"\"" + (dir / exe).wstring() + L"\"";
    for (const auto& a : args) {
        cmd += L" " + a;
    }
    const std::wstring wd = dir.wstring();
    PROCESS_INFORMATION pi{};
    const BOOL created = attrs_ok && CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                                    CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                                                    wd.c_str(), &si.StartupInfo, &pi);
    if (attrs_ok) {
        DeleteProcThreadAttributeList(attrs);
    }
    CloseHandle(wr);
    CloseHandle(wr2);
    CloseHandle(nul);
    if (!created) {
        CloseHandle(rd);
        return r;
    }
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

// ---- In-process private-runtime guest -----------------------------------------------------------------

struct GuestRun {
    bool loaded{false};
    std::string load_error;
    GuestExitStatus status{};
    GuestRunFacts facts{};
    std::string out;
};

std::unique_ptr<GuestProcess> make_guest(const fs::path& dir, const wchar_t* exe, std::vector<std::wstring> args) {
    GuestProcessConfig cfg{};
    cfg.host_package_root = dir;
    cfg.exe_relative_path = exe;
    cfg.arguments = std::move(args);
    cfg.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(cfg));
    return gp.has_value() ? std::move(*gp) : nullptr;
}

GuestRun run_private(const fs::path& dir, const wchar_t* exe, std::vector<std::wstring> args) {
    GuestRun g{};
    const fs::path cap_path = fs::temp_directory_path() /
                              ("pz_m11_r2_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()) + ".txt");
    HANDLE cap = CreateFileW(cap_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (cap == INVALID_HANDLE_VALUE) {
        g.load_error = "cannot create the capture file";
        return g;
    }
    HANDLE cap_err = nullptr;
    (void)DuplicateHandle(GetCurrentProcess(), cap, GetCurrentProcess(), &cap_err, 0, FALSE, DUPLICATE_SAME_ACCESS);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    const HANDLE old_in = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE old_out = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE old_err = GetStdHandle(STD_ERROR_HANDLE);
    (void)SetStdHandle(STD_INPUT_HANDLE, nul);
    (void)SetStdHandle(STD_OUTPUT_HANDLE, cap);
    (void)SetStdHandle(STD_ERROR_HANDLE, cap_err);
    {
        auto gp = make_guest(dir, exe, std::move(args));
        if (gp == nullptr) {
            g.load_error = "GuestProcess::create failed";
        } else if (auto loaded = gp->load(); !loaded.has_value()) {
            g.load_error = loaded.error().module + "!" + loaded.error().symbol + ": " + loaded.error().detail;
        } else {
            g.loaded = true;
            if (auto st = gp->run(); st.has_value()) {
                g.status = *st;
            }
            g.facts = gp->run_facts();
        }
        if (gp != nullptr) {
            gp->teardown();
        }
    }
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

std::size_t refusals_naming(const GuestRunFacts& f, const std::string& fn) {
    std::size_t n = 0;
    for (const auto& r : f.refusals) {
        if (r.function == fn) {
            ++n;
        }
    }
    return n;
}

// ---- Host objects the guest must not reach --------------------------------------------------------------

constexpr char kFileText[] = "HOST-FILE-CONTENT\n";
constexpr LONG kFilePos = 5;
constexpr char kPipeText[] = "HOST-PIPE";

struct HostObjects {
    fs::path file_path;
    HANDLE file{INVALID_HANDLE_VALUE};
    HANDLE event{nullptr};
    HANDLE pipe_rd{nullptr};
    HANDLE pipe_wr{nullptr};
    HANDLE err_dup{nullptr};

    HostObjects() {
        file_path = fs::temp_directory_path() / ("pz_m11_r2_host_" + std::to_string(GetCurrentProcessId()) + ".txt");
        file = CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD n = 0;
        if (file != INVALID_HANDLE_VALUE) {
            (void)WriteFile(file, kFileText, sizeof(kFileText) - 1u, &n, nullptr);
            (void)SetFilePointer(file, kFilePos, nullptr, FILE_BEGIN);
        }
        event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        (void)CreatePipe(&pipe_rd, &pipe_wr, nullptr, 0);
        if (pipe_wr != nullptr) {
            (void)WriteFile(pipe_wr, kPipeText, sizeof(kPipeText) - 1u, &n, nullptr);
        }
        (void)DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE), GetCurrentProcess(), &err_dup, 0,
                              FALSE, DUPLICATE_SAME_ACCESS);
    }
    ~HostObjects() {
        for (HANDLE h : {file, event, pipe_rd, pipe_wr, err_dup}) {
            if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
        std::error_code ec;
        fs::remove(file_path, ec);
    }
    HostObjects(const HostObjects&) = delete;
    HostObjects& operator=(const HostObjects&) = delete;

    [[nodiscard]] bool ready() const {
        return file != INVALID_HANDLE_VALUE && event != nullptr && pipe_rd != nullptr && pipe_wr != nullptr &&
               err_dup != nullptr;
    }

    // Every handle is still valid, nothing was read or written, the event was not signalled.
    void expect_untouched() const {
        DWORD flags = 0;
        for (HANDLE h : {file, event, pipe_rd, pipe_wr, err_dup}) {
            EXPECT_TRUE(GetHandleInformation(h, &flags)) << "host handle " << h << " is no longer valid";
        }
        EXPECT_EQ(SetFilePointer(file, 0, nullptr, FILE_CURRENT), static_cast<DWORD>(kFilePos)) << "file position moved";
        LARGE_INTEGER size{};
        EXPECT_TRUE(GetFileSizeEx(file, &size));
        EXPECT_EQ(size.QuadPart, static_cast<LONGLONG>(sizeof(kFileText) - 1u));
        char back[64] = {};
        DWORD got = 0;
        EXPECT_NE(SetFilePointer(file, 0, nullptr, FILE_BEGIN), INVALID_SET_FILE_POINTER);
        EXPECT_TRUE(ReadFile(file, back, sizeof(back), &got, nullptr));
        EXPECT_EQ(std::string(back, got), std::string(kFileText));
        EXPECT_EQ(WaitForSingleObject(event, 0), static_cast<DWORD>(WAIT_TIMEOUT)) << "host event was signalled";
        DWORD avail = 0;
        EXPECT_TRUE(PeekNamedPipe(pipe_rd, nullptr, 0, nullptr, &avail, nullptr));
        EXPECT_EQ(avail, static_cast<DWORD>(sizeof(kPipeText) - 1u)) << "pipe content was read or written";
        // The duplicate of the host's standard error still writes.
        DWORD n = 0;
        EXPECT_TRUE(WriteFile(err_dup, "R2 host stderr duplicate ok\n", 28, &n, nullptr));
    }
};

void expect_host_streams_work() {
    DWORD n = 0;
    EXPECT_TRUE(WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), "R2 host stdout ok\n", 18, &n, nullptr));
    EXPECT_TRUE(WriteFile(GetStdHandle(STD_ERROR_HANDLE), "R2 host stderr ok\n", 18, &n, nullptr));
    EXPECT_GT(std::printf("R2 host printf ok\n"), 0);
    EXPECT_EQ(std::fflush(stdout), 0);
    EXPECT_GT(std::fprintf(stderr, "R2 host fprintf ok\n"), 0);
}

// ---- Guessed handles, per family ----------------------------------------------------------------------

enum class HostKind { File, Event, PipeRead, PipeWrite, StderrDuplicate };

const char* kind_name(HostKind k) {
    switch (k) {
        case HostKind::File: return "File";
        case HostKind::Event: return "Event";
        case HostKind::PipeRead: return "PipeRead";
        case HostKind::PipeWrite: return "PipeWrite";
        case HostKind::StderrDuplicate: return "StderrDuplicate";
    }
    return "?";
}

class ProvenanceProbe : public ::testing::TestWithParam<HostKind> {};

// The families and the functions the probe guest calls (in order); each must fail exactly like a value
// the process does not hold natively: FALSE / WAIT_FAILED with ERROR_INVALID_HANDLE.
constexpr const char* kProbeFunctions[] = {
    "WriteFile",          // file I/O
    "ReadFile",           // file I/O
    "DuplicateHandle",    // duplicate
    "WaitForSingleObject",  // wait
    "GetFileInformationByHandle",  // file information
    "GetFileSizeEx",      // file information
    "GetConsoleMode",     // console
    "SetEvent",           // event
    "CloseHandle",        // close
};

TEST_P(ProvenanceProbe, AnUnissuedHostHandleFailsInEveryFamilyAndIsRecorded) {
    HostObjects host;
    ASSERT_TRUE(host.ready());
    HANDLE target = nullptr;
    switch (GetParam()) {
        case HostKind::File: target = host.file; break;
        case HostKind::Event: target = host.event; break;
        case HostKind::PipeRead: target = host.pipe_rd; break;
        case HostKind::PipeWrite: target = host.pipe_wr; break;
        case HostKind::StderrDuplicate: target = host.err_dup; break;
    }
    const std::wstring value = std::to_wstring(reinterpret_cast<std::uintptr_t>(target));
    const GuestRun g = run_private(kR2Dir, kR2Exe, {L"probe", value});
    ASSERT_TRUE(g.loaded) << g.load_error;
    EXPECT_EQ(g.status.reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(g.status.exit_code, 0u);
    EXPECT_EQ(g.status.stranded_threads, 0u);
    std::string expected;
    for (const char* fn : kProbeFunctions) {
        expected += std::string(fn) + " ok=0 err=6\n";
    }
    EXPECT_EQ(g.out, expected) << "handle " << narrow(value) << " (" << kind_name(GetParam()) << ")";
    for (const char* fn : kProbeFunctions) {
        EXPECT_GE(refusals_naming(g.facts, fn), 1u) << fn << " was not recorded as a refusal";
    }
    host.expect_untouched();
    expect_host_streams_work();
}

INSTANTIATE_TEST_SUITE_P(Kinds, ProvenanceProbe,
                         ::testing::Values(HostKind::File, HostKind::Event, HostKind::PipeRead, HostKind::PipeWrite,
                                           HostKind::StderrDuplicate),
                         [](const ::testing::TestParamInfo<HostKind>& i) { return std::string(kind_name(i.param)); });

// ---- ADR-061: a handle scan reaches nothing of the host ----------------------------------------------------

TEST(M11PrivateWin32, Adr061_HostHandlesSurviveAHandleScan) {
    HostObjects host;
    ASSERT_TRUE(host.ready());
    const NativeRun native = run_native(kConsoleDir, kE2Exe, {L"handles", L"65536"});
    ASSERT_TRUE(native.started);
    // Natively the scan reaches the process's own standard handles (and closes them with the wrappers).
    EXPECT_NE(native.out.find("GUEST-WROTE-HERE"), std::string::npos) << native.out;
    const GuestRun g = run_private(kConsoleDir, kE2Exe, {L"handles", L"65536"});
    ASSERT_TRUE(g.loaded) << g.load_error;
    EXPECT_EQ(g.status.reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(g.status.exit_code, native.exit_code);
    EXPECT_EQ(g.status.stranded_threads, 0u);
    EXPECT_EQ(g.out, native.out);
    EXPECT_GT(g.facts.refusals_total, 0u);  // the foreign values were refused and recorded
    host.expect_untouched();
    expect_host_streams_work();
}

// ---- CREATE_SUSPENDED ------------------------------------------------------------------------------------

TEST(M11PrivateWin32, SuspendedThreadsMatchNative) {
    const NativeRun native = run_native(kR2Dir, kR2Exe, {L"suspended"});
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u) << native.out;
    EXPECT_NE(native.out.find("before resume: ran=0 still_active=1 wait=timeout\nSuspendThread=1\nResumeThread=2\n"
                              "after first resume: ran=0\nResumeThread=1\nwait=signalled\nran=1 exit=41\n"),
              std::string::npos)
        << native.out;
    const GuestRun g = run_private(kR2Dir, kR2Exe, {L"suspended"});
    ASSERT_TRUE(g.loaded) << g.load_error;
    EXPECT_EQ(g.status.reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(g.status.exit_code, 0u);
    EXPECT_EQ(g.out, native.out);
    EXPECT_EQ(g.facts.refusals_total, 0u);
}

TEST(M11PrivateWin32, SuspendedThreadNeverResumedEndsWithTheGuest) {
    const NativeRun native = run_native(kR2Dir, kR2Exe, {L"suspended_never"});
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 7u) << native.out;
    const GuestRun g = run_private(kR2Dir, kR2Exe, {L"suspended_never"});
    ASSERT_TRUE(g.loaded) << g.load_error;
    EXPECT_EQ(g.status.reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(g.status.exit_code, 7u);
    EXPECT_EQ(g.status.stranded_threads, 0u);  // the never-started thread ended with the guest
    EXPECT_FALSE(g.facts.quarantined);
    EXPECT_EQ(g.out, native.out);
    // The host is not quarantined: another guest runs.
    const GuestRun second = run_private(kR2Dir, kR2Exe, {L"suspended"});
    ASSERT_TRUE(second.loaded) << second.load_error;
    EXPECT_EQ(second.status.exit_code, 0u);
    expect_host_streams_work();
}

}  // namespace

#endif  // PZ_M11_PRIVATE_WIN32_DIR && PZ_M11_CONSOLE_DIR
