// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-E2 (ADR-061 items 1-4 and 6): regression tests for the guest C runtime provider findings
// F1, F2, F4, F5, F9, F10, F11, F15 and F16, using the conformance guest
// tests/exec/payloads/m11/console/m11_e2_probe_app.cpp (built twice: default stack and 64 MiB).
//
// Out-of-process runs go through pz_m11_guest_runner with its host-survival epilogue enabled: after
// the guest's teardown the runner uses its own printf / stderr / stdout mode / std::cout and then
// runs a second guest, so each test proves that the host survived and continues correctly.
// Differential tests compare with a native run of the same EXE, byte for byte.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "pz/abi/guest_process.hpp"

#if defined(PZ_M11_CONSOLE_DIR)

namespace {

using pz::abi::GuestExitReason;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;
using pz::abi::ImportDisposition;

const std::filesystem::path kConsoleDir{PZ_M11_CONSOLE_DIR};
constexpr const wchar_t* kE2Exe = L"m11_e2_probe_app.exe";
constexpr const wchar_t* kE2BigExe = L"m11_e2_bigstack_app.exe";

constexpr DWORD kHeapCorruption = 0xC0000374u;
constexpr DWORD kStackOverflow = 0xC00000FDu;

constexpr const char* kSecondGuestOut = "E2_HELLO printf\nE2_HELLO cout 42\nE2_HELLO puts\n";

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
    // Standard input is the NUL device: with no input handle a console child would read its
    // (hidden) console and block.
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

// Sets the runner's epilogue environment for the lifetime of the object (inherited by the runner).
class EpilogueEnv {
public:
    EpilogueEnv() {
        (void)SetEnvironmentVariableW(L"PZ_M11_RUNNER_EPILOGUE", L"1");
        (void)SetEnvironmentVariableW(L"PZ_M11_RUNNER_SECOND", kE2Exe);
        (void)SetEnvironmentVariableW(L"PZ_M11_RUNNER_SECOND_ARG", L"hello");
    }
    ~EpilogueEnv() {
        (void)SetEnvironmentVariableW(L"PZ_M11_RUNNER_EPILOGUE", nullptr);
        (void)SetEnvironmentVariableW(L"PZ_M11_RUNNER_SECOND", nullptr);
        (void)SetEnvironmentVariableW(L"PZ_M11_RUNNER_SECOND_ARG", nullptr);
    }
    EpilogueEnv(const EpilogueEnv&) = delete;
    EpilogueEnv& operator=(const EpilogueEnv&) = delete;
};

constexpr const char* kEpilogueStart = "HOST_PRINTF after-teardown\n";

struct GuestRun {
    ProcResult proc;
    std::string guest_out;  // the guest's own output (everything before the RUNNER_DONE line)
    std::string done_line;  // RUNNER_DONE ... (or a RUNNER_*_ERROR line)
    std::string epilogue;   // everything after the RUNNER_DONE line except RUNNER_ATEXIT
    int atexit_markers{0};
    bool atexit_marker_last{false};
};

// Raw split (byte-exact, so guests that write UTF-16 are compared correctly): the guest's output
// is everything before "RUNNER_DONE"/"RUNNER_" at the start of a line or after the guest's bytes.
GuestRun run_guest(const wchar_t* exe, const std::wstring& args) {
    GuestRun g{};
    EpilogueEnv env;
    const std::wstring runner_args = L"\"" + kConsoleDir.wstring() + L"\" " + exe + L" " + args;
    g.proc = run_process(std::filesystem::path{PZ_M11_RUNNER}.wstring(), runner_args);
    const std::string& out = g.proc.out;
    const std::size_t done = out.find("RUNNER_");
    if (done == std::string::npos) {
        g.guest_out = out;
        return g;
    }
    g.guest_out = out.substr(0, done);
    const std::size_t eol = out.find('\n', done);
    g.done_line = out.substr(done, eol == std::string::npos ? std::string::npos : eol - done);
    std::string rest = (eol == std::string::npos) ? std::string{} : out.substr(eol + 1u);
    std::istringstream is(rest);
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(is, line)) {
        lines.push_back(line);
    }
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i] == "RUNNER_ATEXIT") {
            ++g.atexit_markers;
            g.atexit_marker_last = (i + 1u == lines.size());
        } else {
            g.epilogue += lines[i];
            g.epilogue += '\n';
        }
    }
    return g;
}

// "RUNNER_DONE reason=<r> code=<c> stranded=0 rejections=" (the rejection count is checked
// separately where it matters).
std::string done(const char* reason, DWORD code) {
    return std::string("RUNNER_DONE reason=") + reason + " code=" + std::to_string(code) + " stranded=0 rejections=";
}

bool done_is(const GuestRun& g, const char* reason, DWORD code) {
    return g.done_line.rfind(done(reason, code), 0) == 0;
}

std::uint64_t rejections_of(const GuestRun& g) {
    const std::size_t pos = g.done_line.find("rejections=");
    return pos == std::string::npos ? 0u : std::stoull(g.done_line.substr(pos + 11u));
}

std::string narrow(const std::wstring& w) {
    std::string s;
    for (const wchar_t c : w) {
        s.push_back(static_cast<char>(c));
    }
    return s;
}

// The host process survived the guest, still owns working C and C++ standard streams with their
// original state, ran a second guest correctly and ran its own atexit handler exactly once.
void expect_host_survived(const GuestRun& g) {
    EXPECT_EQ(g.proc.exit_code, 0u) << g.proc.out;
    const std::string expected = std::string{kEpilogueStart} + "HOST_STDERR after-teardown\n" +
                                 "HOST_STDOUT_MODE text\n" + "HOST_COUT 255 1234567 1.5\n" + kSecondGuestOut +
                                 "HOST_SECOND reason=ExitRequested code=0\n";
    EXPECT_EQ(g.epilogue, expected) << g.proc.out;
    EXPECT_EQ(g.atexit_markers, 1) << g.proc.out;
    EXPECT_TRUE(g.atexit_marker_last) << g.proc.out;
}

std::unique_ptr<GuestProcess> make_guest(const wchar_t* exe, std::vector<std::wstring> args) {
    GuestProcessConfig cfg{};
    cfg.host_package_root = kConsoleDir;
    cfg.exe_relative_path = exe;
    cfg.arguments = std::move(args);
    auto gp = GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        return nullptr;
    }
    return std::move(*gp);
}

// Differential helper: same output and exit code natively and as a guest, host survives.
void expect_matches_native(const wchar_t* exe, const std::wstring& args, DWORD code, const char* reason) {
    const ProcResult native = run_native(exe, args);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, code) << native.out;
    const GuestRun guest = run_guest(exe, args);
    ASSERT_TRUE(guest.proc.started);
    EXPECT_TRUE(done_is(guest, reason, code)) << narrow(args) << ": " << guest.proc.out;
    EXPECT_EQ(guest.guest_out, native.out) << "args: " << narrow(args);
    expect_host_survived(guest);
}

// ---- F1: setvbuf(stdout, guest buffer) ----------------------------------------------------------------

TEST(M11AbiE2, F1_SetvbufWithGuestBuffersStaysInsideTheGuest) {
    expect_matches_native(kE2Exe, L"setvbuf", 0u, "ExitRequested");
}

// ---- F4: _setmode on stdout ---------------------------------------------------------------------------

TEST(M11AbiE2, F4_SetmodeOnGuestStdoutLeavesHostStdoutAlone) {
    const ProcResult native = run_native(kE2Exe, L"setmode");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u);
    // UTF-16 text after the narrow line (the CR bytes are stripped on both sides).
    EXPECT_NE(native.out.find(std::string("E\0" "2\0", 4)), std::string::npos);
    const GuestRun guest = run_guest(kE2Exe, L"setmode");
    EXPECT_EQ(guest.guest_out, native.out);
    EXPECT_TRUE(done_is(guest, "ExitRequested", 0u)) << guest.proc.out;
    expect_host_survived(guest);
}

// ---- F2: guest descriptor table -----------------------------------------------------------------------

TEST(M11AbiE2, F2_DescriptorNumbersAndStdHandlesMatchNative) {
    expect_matches_native(kE2Exe, L"fileno", 0u, "ExitRequested");
}

TEST(M11AbiE2, F2_UnknownDescriptorsFailWithEbadfAndTheGuestHandlerLikeNative) {
    expect_matches_native(kE2Exe, L"badfd", 0u, "ExitRequested");
}

// The guest wraps every handle value 4..65536 with _open_osfhandle, writes 16 bytes through each
// descriptor it gets, then closes descriptors 3..8191. Measured natively with this harness's handle
// shape (stdout and stderr on one pipe, stdin NUL; release /MD, Windows 11): the pipe receives
// exactly two "GUEST-WROTE-HERE" - one through each standard output handle - and the program exits
// 0; its final E2_HANDLES line is lost because closing those descriptors closed its own standard
// output handles. (A native run also writes into every other handle it inherited from its parent,
// so the native run is not repeated here; the guest must reach none of the runner's handles.) The
// guest admits and writes only its own two output handles - nothing of the runner's - and ends the
// same way. The test runs out of process because the guest closes its standard handles.
TEST(M11AbiE2, F2_OpenOsfhandleAdmitsOnlyGuestHandlesOutOfProcess) {
    const GuestRun guest = run_guest(kE2Exe, L"handles 65536");
    EXPECT_TRUE(done_is(guest, "ExitRequested", 0u)) << guest.proc.out;
    EXPECT_EQ(guest.guest_out, "GUEST-WROTE-HEREGUEST-WROTE-HERE") << guest.proc.out;
    expect_host_survived(guest);
}

// The embedder holds a private file (Win32 handle) and a private CRT descriptor. The guest tries
// to wrap and write every handle value up to beyond the private handle and to close every
// descriptor 3..8191; afterwards the file content is unchanged, the handle and the descriptor are
// still valid, and a second guest runs correctly.
TEST(M11AbiE2, F2_GuestCannotReachEmbedderHandlesOrDescriptors) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                      ("pz_m11_e2_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const std::filesystem::path private_path = dir / "host_private.txt";
    const std::filesystem::path fd_path = dir / "host_fd.txt";
    HANDLE h = CreateFileW(private_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(h, INVALID_HANDLE_VALUE);
    constexpr char kPrivate[] = "HOST-PRIVATE\n";
    DWORD wrote = 0;
    ASSERT_TRUE(WriteFile(h, kPrivate, sizeof(kPrivate) - 1u, &wrote, nullptr));
    int host_fd = -1;
    ASSERT_EQ(_wsopen_s(&host_fd, fd_path.c_str(), _O_CREAT | _O_TRUNC | _O_RDWR | _O_BINARY, _SH_DENYNO,
                        _S_IREAD | _S_IWRITE),
              0);
    ASSERT_GE(host_fd, 0);
    const std::intptr_t host_fd_handle = _get_osfhandle(host_fd);

    const std::uintptr_t max_handle = reinterpret_cast<std::uintptr_t>(h) + 0x1000u;
    auto gp = make_guest(kE2Exe, {L"handles", std::to_wstring(max_handle)});
    ASSERT_NE(gp, nullptr);
    auto loaded = gp->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().module << "!" << loaded.error().symbol << ": "
                                    << loaded.error().detail;
    auto st = gp->run();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(st->exit_code, 0u);  // _fileno(stdout) == 1 and the guest closed only what it opened
    gp->teardown();
    gp.reset();

    // The private handle is valid and its file content unchanged.
    LARGE_INTEGER size{};
    ASSERT_TRUE(GetFileSizeEx(h, &size));
    EXPECT_EQ(size.QuadPart, static_cast<LONGLONG>(sizeof(kPrivate) - 1u));
    ASSERT_NE(SetFilePointer(h, 0, nullptr, FILE_BEGIN), INVALID_SET_FILE_POINTER);
    char back[64] = {};
    DWORD got = 0;
    ASSERT_TRUE(ReadFile(h, back, sizeof(back), &got, nullptr));
    EXPECT_EQ(std::string(back, got), std::string(kPrivate));
    // The private descriptor still refers to the same handle and still works.
    EXPECT_EQ(_get_osfhandle(host_fd), host_fd_handle);
    EXPECT_EQ(_write(host_fd, "ok", 2), 2);
    EXPECT_EQ(_close(host_fd), 0);
    EXPECT_TRUE(CloseHandle(h));

    // A second guest runs correctly.
    auto second = make_guest(kE2Exe, {L"hello"});
    ASSERT_NE(second, nullptr);
    ASSERT_TRUE(second->load().has_value());
    auto st2 = second->run();
    ASSERT_TRUE(st2.has_value());
    EXPECT_EQ(st2->reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(st2->exit_code, 0u);
    second->teardown();

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ---- F10: implicit standard streams, _seh_filter_exe, onexit tables -------------------------------------

TEST(M11AbiE2, F10_PerrorAndImplicitStdStreamFunctionsMatchNative) {
    expect_matches_native(kE2Exe, L"perror", 0u, "ExitRequested");
}

// Standard input is the NUL device: every implicit-stdin function (C and C++) sees end of file on
// the guest's own stdin, as natively.
TEST(M11AbiE2, F10_ImplicitStdinFunctionsUseTheGuestStdin) {
    expect_matches_native(kE2Exe, L"stdin", 0u, "ExitRequested");
    const GuestRun guest = run_guest(kE2Exe, L"stdin");
    EXPECT_EQ(guest.guest_out, "E2_STDIN getchar=-1 getwchar=65535 gets=null eof=1 cin=fail fileno=0\n");
}

TEST(M11AbiE2, F10_SignalHandlerIsReachedThroughTheSehFilterLikeNative) {
    expect_matches_native(kE2Exe, L"sehfilter", 7u, "ExitRequested");
}

TEST(M11AbiE2, F10_OnexitTableRunsInNativeOrder) {
    expect_matches_native(kE2Exe, L"onexit", 0u, "ExitRequested");
}

// The 25 imports ADR-061 audited, with the disposition the guest-private runtime's ledger records for
// each (ADR-062): every one the x64 runtime exports is resolved against the guest's own private
// ucrtbase / msvcp140 (pz_private_runtime, Interposed) - _lock_locales, _dup2 and std::wcout included,
// which the retired forwarding provider rejected. _set_SSE2_enable is x86-only: the x64 ucrtbase does
// not export it, the native loader refuses an EXE importing it (STATUS_ENTRYPOINT_NOT_FOUND), and
// the private runtime rejects the import.
TEST(M11AbiE2, F10_AuditedImportsHaveTheirAdr061Disposition) {
    struct Case {
        const char* module;  // as the import is spelled where it is recorded (the EXE or a private module)
        const char* symbol;
    };
    const Case kResolved[] = {
        {"api-ms-win-crt-runtime-l1-1-0.dll", "perror"},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_wperror"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "puts"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "putchar"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "getchar"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "gets_s"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "__acrt_iob_func"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "_fileno"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "_open_osfhandle"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "_get_osfhandle"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "_setmode"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "_write"},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_seh_filter_exe"},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_initialize_onexit_table"},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_register_onexit_function"},
        {"api-ms-win-crt-runtime-l1-1-0.dll", "_execute_onexit_table"},
        {"api-ms-win-crt-string-l1-1-0.dll", "_strdup"},
        {"api-ms-win-crt-time-l1-1-0.dll", "_Getdays"},
        {"api-ms-win-crt-time-l1-1-0.dll", "_W_Gettnames"},
        {"api-ms-win-crt-locale-l1-1-0.dll", "_lock_locales"},
        {"api-ms-win-crt-stdio-l1-1-0.dll", "_dup2"},
        {"MSVCP140.dll", "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A"},
        {"MSVCP140.dll", "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A"},
        {"MSVCP140.dll", "?wcout@std@@3V?$basic_ostream@_WU?$char_traits@_W@std@@@1@A"},
    };

    // The regression guest's real import ledger (its own imports and those of its private runtime
    // modules): no rejections, no conflicts, every audited import resolved by the private runtime.
    auto gp = make_guest(kE2Exe, {L"hello"});
    ASSERT_NE(gp, nullptr);
    auto loaded = gp->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().module << "!" << loaded.error().symbol << ": "
                                    << loaded.error().detail;
    const auto report = gp->import_report();
    ASSERT_TRUE(report.has_value());
    EXPECT_EQ(report->unrecorded, 0u);
    EXPECT_EQ(report->totals.rejected, 0u);
    EXPECT_EQ(gp->ledger().disposition_conflicts(), 0u);
    for (const auto& c : kResolved) {
        const auto e = gp->ledger().find(c.module, c.symbol);
        ASSERT_TRUE(e.has_value()) << c.module << "!" << c.symbol;
        EXPECT_EQ(e->provider, "pz_private_runtime") << c.module << "!" << c.symbol;
        EXPECT_EQ(e->disposition, ImportDisposition::Interposed) << c.module << "!" << c.symbol;
    }
    std::map<std::string, const pz::abi::ImageImportRow*> by_symbol;
    for (const auto& row : report->rows) {
        by_symbol[row.symbol_name] = &row;
    }
    for (const char* s : {"perror", "_wperror", "puts", "_seh_filter_exe", "_execute_onexit_table", "_strdup",
                          "_open_osfhandle", "__acrt_iob_func", "_fileno", "_dup2",
                          "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A",
                          "?wcout@std@@3V?$basic_ostream@_WU?$char_traits@_W@std@@@1@A"}) {
        const auto it = by_symbol.find(s);
        ASSERT_NE(it, by_symbol.end()) << s;
        EXPECT_EQ(it->second->disposition, ImportDisposition::Interposed) << s;
        EXPECT_EQ(it->second->provider, "pz_private_runtime") << s;
    }
    auto st = gp->run();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->exit_code, 0u);
    gp->teardown();
    gp.reset();  // one active GuestProcess per host process

    // _set_SSE2_enable (m11_e2_sse2_app.exe imports it from api-ms-win-crt-math-l1-1-0.dll; native:
    // the process ends 0xC0000139 before main, no output): Rejected, and the load fails naming it.
    auto sse2 = make_guest(L"m11_e2_sse2_app.exe", {});
    ASSERT_NE(sse2, nullptr);
    const auto sse2_loaded = sse2->load();
    ASSERT_FALSE(sse2_loaded.has_value());
    EXPECT_EQ(sse2_loaded.error().symbol, "_set_SSE2_enable") << sse2_loaded.error().detail;
    const auto e = sse2->ledger().find("api-ms-win-crt-math-l1-1-0.dll", "_set_SSE2_enable");
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->provider, "pz_private_runtime");
    EXPECT_EQ(e->disposition, ImportDisposition::Rejected);
    sse2->teardown();
}

// _dup2 onto a free descriptor and std::wcout, both rejected under the retired forwarding provider,
// behave as natively: the duplicate shares stdout's text mode, the wide stream prints narrow text.
TEST(M11AbiE2, F10_DupTwoAndWcoutBehaveLikeNative) {
    expect_matches_native(kE2Exe, L"audited", 0u, "ExitRequested");
    const GuestRun guest = run_guest(kE2Exe, L"audited");
    EXPECT_EQ(guest.guest_out,
              "E2_AUDIT dup2 write\nE2_AUDIT dup2=0 write=20 close=0\nE2_AUDIT wcout 42 1.5\n");
}

// ---- ADR-061 item 2: guest-owned C++ standard streams (msvcp facet hypothesis) ---------------------------

// The guest leaves std::cout in hex/showbase and imbued with a numpunct facet whose code lives in
// the guest image; the host's std::cout afterwards still prints decimal, ungrouped numbers.
TEST(M11AbiE2, Item2_GuestCoutStateAndFacetsStayInTheGuest) {
    expect_matches_native(kE2Exe, L"cout", 0u, "ExitRequested");
}

// ---- ADR-061 item 4: runtime-allocated memory is guest heap ------------------------------------------

TEST(M11AbiE2, Item4_StrdupAndTimeNamesAreFreeableByTheGuest) {
    expect_matches_native(kE2Exe, L"strdup", 0u, "ExitRequested");
}

// ---- F9 / F11: heap provenance ------------------------------------------------------------------------------

TEST(M11AbiE2, F9_DoubleAndWildFreesEndTheGuestWithHeapCorruption) {
    expect_matches_native(kE2Exe, L"dfree", kHeapCorruption, "UnhandledFault");
    expect_matches_native(kE2Exe, L"wild", kHeapCorruption, "UnhandledFault");
}

TEST(M11AbiE2, F9_AlignedFreeOfAPlainBlockEndsTheGuestWithHeapCorruption) {
    // Natively undefined (reads a header below the block); the guest ends deterministically.
    const GuestRun guest = run_guest(kE2Exe, L"alignedmismatch");
    EXPECT_TRUE(done_is(guest, "UnhandledFault", kHeapCorruption)) << guest.proc.out;
    EXPECT_GE(rejections_of(guest), 1u);  // the refusal is recorded as a diagnostic
    EXPECT_EQ(guest.guest_out, "E2_ALIGNEDMISMATCH\n");
    expect_host_survived(guest);
}

TEST(M11AbiE2, F11_PlainFreeOfAnAlignedBlockIsHeapCorruptionLikeNative) {
    const ProcResult native = run_native(kE2Exe, L"alignedfree");
    EXPECT_EQ(native.exit_code, kHeapCorruption);
    const GuestRun guest = run_guest(kE2Exe, L"alignedfree");
    EXPECT_TRUE(done_is(guest, "UnhandledFault", kHeapCorruption)) << guest.proc.out;
    EXPECT_GE(rejections_of(guest), 1u);
    EXPECT_EQ(guest.guest_out, native.out);
    expect_host_survived(guest);
    // Aligned and plain blocks interleaved through many cycles stay consistent.
    expect_matches_native(kE2Exe, L"alignedcycle", 0u, "ExitRequested");
}

// ---- F16: realloc concurrent with frees -----------------------------------------------------------------

TEST(M11AbiE2, F16_ConcurrentReallocAndFreeStayConsistent) {
    expect_matches_native(kE2Exe, L"reallocstress", 0u, "ExitRequested");
}

// ---- F5: thread stacks --------------------------------------------------------------------------------------

TEST(M11AbiE2, F5_MainThreadUsesTheImageStackReserve) {
    expect_matches_native(kE2BigExe, L"stack 32", 0u, "ExitRequested");
    // The default 1 MiB image still overflows, natively and as a guest.
    expect_matches_native(kE2Exe, L"stack 32", kStackOverflow, "UnhandledFault");
}

TEST(M11AbiE2, F5_ThreadStackSizesAreHonoured) {
    const wchar_t* const kOk[] = {
        L"thread create 32 64 1",   // STACK_SIZE_PARAM_IS_A_RESERVATION
        L"thread create 32 64 0",   // commit size above the image reserve
        L"thread beginex 32 64 1",  // _beginthreadex with the reservation flag
        L"thread begin 32 64 0",    // _beginthread
    };
    for (const wchar_t* args : kOk) {
        expect_matches_native(kE2Exe, args, 0u, "ExitRequested");
    }
    // A default-size thread still overflows as it does natively.
    expect_matches_native(kE2Exe, L"thread create 32 0 0", kStackOverflow, "UnhandledFault");
}

TEST(M11AbiE2, F5_AbsurdStackReservationsFailWithAWindowsError) {
    // ADR-061 item 6 bounds guest reservations (pz::kernel::kMaxGuestStackReserve = 1 GiB); natively
    // a 64 TiB reservation succeeds, so these cases are guest-only.
    const GuestRun create = run_guest(kE2Exe, L"thread create 1 huge 1");
    EXPECT_TRUE(done_is(create, "ExitRequested", 0u)) << create.proc.out;
    EXPECT_EQ(create.guest_out, "E2_THREAD create fail err=8 errno=0\n");  // ERROR_NOT_ENOUGH_MEMORY
    expect_host_survived(create);
    const GuestRun beginex = run_guest(kE2Exe, L"thread beginex 1 4095 1");
    EXPECT_TRUE(done_is(beginex, "ExitRequested", 0u)) << beginex.proc.out;
    EXPECT_EQ(beginex.guest_out, "E2_THREAD beginex fail err=8 errno=12\n");  // ENOMEM
    expect_host_survived(beginex);
}

// ---- F15: DOS device names ----------------------------------------------------------------------------------

TEST(M11AbiE2, F15_DosDeviceNamesAreRefusedWithDiagnostics) {
    const GuestRun guest = run_guest(kE2Exe, L"devices");
    // The private runtime serves the NUL device (ruling on V3A-10: a data sink that reaches no host
    // state; a guest-owned handle closed with the guest - M11X5.PathFormsMatchNative,
    // M11X5.NulHandlesAreClosedWithTheGuest). "NUL" opens as natively, and "sub\NUL" fails as
    // natively because the directory "sub" does not exist (ERROR_PATH_NOT_FOUND: a name that is not
    // found, not a refusal, so no diagnostic). Every other device name is refused with a diagnostic
    // (also M11X5.OtherDosDevicesStayRefused).
    EXPECT_EQ(guest.guest_out,
              std::string("E2_DEV [sub\\NUL] refused\n") +
                  "E2_DEV [NUL] opened\n"
                  "E2_DEV [nul.txt] refused\n"
                  "E2_DEV [CON] refused\n"
                  "E2_DEV [aux ] refused\n"
                  "E2_DEV [COM1.log] refused\n"
                  "E2_DEV [lpt9] refused\n"
                  "E2_DEV [conout$] refused\n"
                  "E2_DEV [sub\\com3] refused\n"
                  "E2_DEV [PRN.] refused\n"
                  "E2_DEV control opened\n");
    EXPECT_TRUE(done_is(guest, "ExitRequested", 0u)) << guest.proc.out;
    // One diagnostic per refused name: the eight that are not NUL forms.
    EXPECT_GE(rejections_of(guest), 8u);
    expect_host_survived(guest);
}

// ---- Path queries inside the package --------------------------------------------------------------------------

// An existing file, a missing file and a file in a missing directory, all next to the EXE, answer
// _waccess, _wstat64 and GetFileAttributesW as natively. (The host-path check compared a canonical
// path with the long-path ("\\?\" prefixed) form of the package root, so every path inside the package was refused.)
TEST(M11AbiE2, PathQueriesInsideThePackageMatchNative) {
    const ProcResult native = run_native(kE2Exe, L"fsquery");
    ASSERT_TRUE(native.started);
    // The native run is the reference; these two lines guard the reference itself.
    EXPECT_NE(native.out.find("E2_FS existing-file access=0 errno=0 stat=0 errno=0"), std::string::npos) << native.out;
    EXPECT_NE(native.out.find("E2_FS missing-file access=-1 errno=2 stat=-1 errno=2 size=-1 attributes=none error=2"),
              std::string::npos)
        << native.out;
    expect_matches_native(kE2Exe, L"fsquery", 0u, "ExitRequested");
}

}  // namespace

#endif  // PZ_M11_CONSOLE_DIR
