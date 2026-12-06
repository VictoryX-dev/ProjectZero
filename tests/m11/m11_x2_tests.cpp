// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X2: tests for the verifier V3-B findings V3B-4, V3B-5, V3B-9 and V3B-11 (private-runtime
// lifecycle, ADR-062). The verifier's own reproducers (m11_verify3b_tests.cpp) stay the reference;
// these add the public exit-status fields, the quarantine inventory and the native combase measurement.
//
// Guests that end normally run in this test process (one ctest process per test). A guest that is
// quarantined, or that needs a console control event, runs in a child process (the verifier's host,
// pz_m11_verify3b_host) with its own console.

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
#include <optional>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

#include "pz/abi/guest_process.hpp"

#if defined(PZ_M11_X2_APP) && defined(PZ_M11_X2_PROBE) && defined(PZ_M11_V3B_APP) && defined(PZ_M11_V3B_PPL) && \
    defined(PZ_M11_V3B_HOST)

namespace {

namespace fs = std::filesystem;

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// ---- in-process private-runtime run ----------------------------------------------------------------------

struct InProcessRun {
    bool ran{false};
    std::string failure;
    pz::abi::GuestExitStatus status{};
    pz::abi::GuestRunFacts facts{};
    std::optional<pz::abi::ImportLedgerEntry> combase_load;
};

InProcessRun run_private_in_process(const fs::path& exe, const wchar_t* guest_case) {
    InProcessRun r{};
    pz::abi::GuestProcessConfig cfg{};
    cfg.host_package_root = exe.parent_path();
    cfg.exe_relative_path = exe.filename();
    cfg.arguments.push_back(guest_case);
    cfg.timeout = std::chrono::seconds{20};
    auto gp = pz::abi::GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        r.failure = "create: " + std::string{gp.error().message};
        return r;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        r.failure = "load: " + loaded.error().module + "!" + loaded.error().symbol + " " + loaded.error().detail;
        return r;
    }
    auto st = (*gp)->run();
    (*gp)->teardown();
    r.facts = (*gp)->run_facts();
    r.combase_load = (*gp)->ledger().find("combase.dll", "(LoadLibrary)");
    if (!st.has_value()) {
        r.failure = "run: " + std::string{st.error().message};
        return r;
    }
    r.ran = true;
    r.status = *st;
    return r;
}

std::string hex(std::uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

// ---- child process ----------------------------------------------------------------------------------------

struct ChildResult {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    std::string out;
};

// Runs `command_line` with its standard output in `out_file`, in a console of its own (a console
// control event it raises reaches only it), killed with its job at the end.
ChildResult run_child(std::wstring command_line, const fs::path& cwd, const fs::path& out_file, DWORD timeout_ms) {
    ChildResult r{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    const HANDLE out = CreateFileW(out_file.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const HANDLE in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (out == INVALID_HANDLE_VALUE || in == INVALID_HANDLE_VALUE || job == nullptr) {
        if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
        if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
        if (job != nullptr) CloseHandle(job);
        return r;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    (void)SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, cwd.c_str(), &si, &pi);
    CloseHandle(out);
    CloseHandle(in);
    if (!created) {
        CloseHandle(job);
        return r;
    }
    r.started = true;
    (void)AssignProcessToJobObject(job, pi.hProcess);
    (void)ResumeThread(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) {
        r.timed_out = true;
        (void)TerminateJobObject(job, 0xDEAD0002u);
        (void)WaitForSingleObject(pi.hProcess, 10000);
    }
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    r.out = read_file(out_file);
    return r;
}

std::wstring quoted(const fs::path& p) { return L"\"" + p.wstring() + L"\""; }

struct ScratchDir {
    fs::path dir;
    explicit ScratchDir(const char* name) {
        static std::atomic<unsigned> seq{0};
        std::error_code ec;
        dir = fs::temp_directory_path(ec) /
              ("pz_x2_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(seq.fetch_add(1)) + "_" + name);
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
    }
    ~ScratchDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
};

class ScopedEnv {
public:
    ScopedEnv(const wchar_t* name, const wchar_t* value) : name_(name) { SetEnvironmentVariableW(name, value); }
    ~ScopedEnv() { SetEnvironmentVariableW(name_, nullptr); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    const wchar_t* name_;
};

// ---- V3B-9: the fast-fail condition is part of the public exit status ------------------------------------

struct FastFailCase {
    const wchar_t* name;
    std::uint32_t condition;
};

class X2FastFailStatus : public ::testing::TestWithParam<FastFailCase> {};

TEST_P(X2FastFailStatus, ExitStatusCarriesTheOriginalConditionAndWhereItWasRaised) {
    // Natively each case ends through __fastfail with STATUS_STACK_BUFFER_OVERRUN; ADR-062 item 6: the
    // guest ends with that status and the original condition is recorded - in GuestExitStatus.
    const FastFailCase& c = GetParam();
    const InProcessRun r = run_private_in_process(PZ_M11_V3B_APP, c.name);
    ASSERT_TRUE(r.ran) << r.failure;
    EXPECT_EQ(r.status.reason, pz::abi::GuestExitReason::AbortOrTerminate);
    EXPECT_EQ(hex(r.status.exit_code), hex(0xC0000409u));
    EXPECT_EQ(hex(r.status.fast_fail_condition), hex(c.condition));
    // The runtime module that took the fallback, as "<module>+0x<offset> via <fallback>".
    EXPECT_TRUE(std::regex_search(r.status.fast_fail_site,
                                  std::regex{R"(^[A-Za-z0-9_]+\.(dll|exe)\+0x[0-9A-F]+ via (UnhandledExceptionFilter|TerminateProcess)$)"}))
        << r.status.fast_fail_site;
    EXPECT_FALSE(r.status.quarantined);
    std::printf("X2 fast-fail: condition %s site %s\n", hex(r.status.fast_fail_condition).c_str(),
                r.status.fast_fail_site.c_str());
}

INSTANTIATE_TEST_SUITE_P(Cases, X2FastFailStatus,
                         ::testing::Values(FastFailCase{L"x_abort", 0x40000015u}, FastFailCase{L"x_terminate", 0x40000015u},
                                           FastFailCase{L"x_purecall", 0x40000015u},
                                           FastFailCase{L"x_ipp_default", 0xC0000417u}),
                         [](const ::testing::TestParamInfo<FastFailCase>& i) {
                             std::string n;
                             for (const wchar_t* p = i.param.name; *p != L'\0'; ++p) {
                                 n.push_back(static_cast<char>(*p));
                             }
                             return n;
                         });

TEST(X2FastFailStatus, ANormalEndHasNoCondition) {
    const InProcessRun r = run_private_in_process(PZ_M11_V3B_APP, L"x_exit");
    ASSERT_TRUE(r.ran) << r.failure;
    EXPECT_EQ(r.status.exit_code, 32u);
    EXPECT_EQ(r.status.fast_fail_condition, 0u);
    EXPECT_TRUE(r.status.fast_fail_site.empty()) << r.status.fast_fail_site;
}

// ---- V3B-5 / V3B-11: a quarantined guest ------------------------------------------------------------------

std::string line_with(const std::string& text, const std::string& prefix) {
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(prefix, 0) == 0) return line;
        at = end + 1;
    }
    return {};
}

TEST(X2Quarantine, StrandedGuestLeavesNoConsoleHandlerAndWritesItsInventory) {
    // spin_ctrl: a console control handler, a worker spinning in pure guest code (stranded: the host is
    // quarantined), exit(5). Afterwards the host raises CTRL_BREAK in its own console: its own handler
    // must get it (natively the guest's handler ended with the guest), and the inventory must have been
    // written with the quarantine row (it is kept as <inventory>.first by PZ_V3B_KEEP).
    ScratchDir s("quarantine");
    const fs::path exe{PZ_M11_X2_APP};
    const fs::path gout = s.dir / "g.out";
    const fs::path gerr = s.dir / "g.err";
    const fs::path inv = s.dir / "g.tsv";
    ChildResult c{};
    {
        ScopedEnv ctrl{L"PZ_V3B_CTRL", L"1"};
        ScopedEnv keep{L"PZ_V3B_KEEP", L"1"};
        c = run_child(quoted(PZ_M11_V3B_HOST) + L" run " + quoted(exe) + L" spin_ctrl " + quoted(gout) + L" " + quoted(gerr) +
                          L" " + quoted(inv) + L" 15000 ok",
                      exe.parent_path(), s.dir / "h.out", 120000);
    }
    ASSERT_TRUE(c.started);
    ASSERT_FALSE(c.timed_out) << c.out;
    EXPECT_EQ(line_with(c.out, "PZV_RESULT "), "PZV_RESULT reason=ExitRequested code=5 stranded=1 quarantined=1 fault=none")
        << c.out;
    EXPECT_EQ(line_with(c.out, "PZV_CTRL "), "PZV_CTRL raised=1 host_handler=1") << c.out;
    const std::string guest_out = read_file(gout);
    EXPECT_EQ(guest_out.find("guest ctrl handler ran"), std::string::npos) << guest_out;
    // V3B-11: lifecycle rows come from the inventory (missing rows print "?").
    const std::string lifecycle = line_with(c.out, "PZV_LIFECYCLE ");
    EXPECT_TRUE(std::regex_match(lifecycle, std::regex{R"(PZV_LIFECYCLE thread_attach=1 thread_detach=0 process_detach=(skipped|not-reached))"}))
        << lifecycle << "\n" << c.out;
    fs::path kept = inv;
    kept += L".first";
    const std::string tsv = read_file(kept);
    EXPECT_NE(tsv.find("quarantine\tstranded\t1\t"), std::string::npos) << tsv.substr(0, 400);
    EXPECT_NE(tsv.find("console control handlers removed"), std::string::npos);
    EXPECT_NE(tsv.find("module\tucrtbase.dll\t"), std::string::npos);
}

// ---- V3B-4: concrt140's run-time load of combase.dll --------------------------------------------------------

TEST(X2Concrt, NativeConcrtCallsRoInitializeOnItsSchedulerThreads) {
    // The measurement behind the disposition: natively concrt140 resolves combase!RoInitialize and
    // RoUninitialize and calls RoInitialize on its scheduler threads (COM/WinRT apartment state of the
    // whole process), so the private runtime does not serve combase to it.
    ScratchDir s("probe");
    const fs::path exe{PZ_M11_X2_PROBE};
    const ChildResult c = run_child(quoted(exe) + L" ppl_for", exe.parent_path(), s.dir / "p.out", 60000);
    ASSERT_TRUE(c.started);
    ASSERT_FALSE(c.timed_out) << c.out;
    EXPECT_EQ(c.exit_code, 0u) << c.out;
    EXPECT_NE(c.out.find("parallel_for sum=49995000"), std::string::npos) << c.out;
    EXPECT_NE(c.out.find("RESOLVE combase.dll!RoInitialize found"), std::string::npos) << c.out;
    EXPECT_TRUE(std::regex_search(c.out, std::regex{R"(CALL combase!RoInitialize calls=[1-9][0-9]* last_thread=other)"})) << c.out;
}

TEST(X2Concrt, CombaseLoadHasAnExplicitRejectedDisposition) {
    // In private mode concrt140's LoadLibrary("combase.dll") is refused with a ledger entry naming the
    // importing module and a refusal naming the reason; scheduler creation fails with
    // HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND), which ppl_cr_catch catches (exit 0).
    const InProcessRun r = run_private_in_process(PZ_M11_V3B_PPL, L"ppl_cr_catch");
    ASSERT_TRUE(r.ran) << r.failure;
    EXPECT_EQ(r.status.exit_code, 0u);
    ASSERT_TRUE(r.combase_load.has_value());
    EXPECT_EQ(r.combase_load->disposition, pz::abi::ImportDisposition::Rejected);
    EXPECT_NE(r.combase_load->provider.find("concrt140.dll"), std::string::npos) << r.combase_load->provider;
    bool refused = false;
    for (const auto& f : r.facts.refusals) {
        if (f.function == "LoadLibrary" && f.detail.find("combase.dll: COM/WinRT") != std::string::npos) {
            refused = true;
        }
    }
    EXPECT_TRUE(refused);
}

// ---- KERNEL32 and KERNELBASE are two modules -------------------------------------------------------------------

std::string lines_with(const std::string& text, const std::string& prefix) {
    std::string out;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(prefix, 0) == 0) out += line + "\n";
        at = end + 1;
    }
    return out;
}

TEST(X2ModuleIdentity, KernelbaseHandleAnswersLikeNativeWithoutWideningThePolicy) {
    // Natively KERNELBASE is a module of its own: its own handle (by name, ANSI name, LoadLibrary and
    // GetModuleHandleEx by address), and the core API-set contracts name it. The private runtime used to
    // alias it to KERNEL32. Its import policy is that of KERNEL32: neither handle yields a function the
    // other does not, or a different one (PRIV line, private mode only).
    ScratchDir s("modid");
    const fs::path exe{PZ_M11_X2_APP};
    const ChildResult native = run_child(quoted(exe) + L" modid", exe.parent_path(), s.dir / "n.out", 30000);
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const fs::path gout = s.dir / "g.out";
    const ChildResult h = run_child(quoted(PZ_M11_V3B_HOST) + L" run " + quoted(exe) + L" modid " + quoted(gout) + L" " +
                                        quoted(s.dir / "g.err") + L" " + quoted(s.dir / "g.tsv") + L" 15000 ok",
                                    exe.parent_path(), s.dir / "h.out", 60000);
    ASSERT_TRUE(h.started);
    ASSERT_FALSE(h.timed_out) << h.out;
    EXPECT_EQ(line_with(h.out, "PZV_RESULT "), "PZV_RESULT reason=ExitRequested code=0 stranded=0 quarantined=0 fault=none")
        << h.out;
    const std::string priv = read_file(gout);
    const std::string native_id = lines_with(native.out, "ID ");
    EXPECT_EQ(native_id,
              "ID kernelbase present=1 distinct_from_kernel32=1 ansi_same=1 loadlibrary_same=1\n"
              "ID by_address(kernel32 base) ok=1 same=1\nID by_address(kernelbase base) ok=1 same=1\n"
              "ID api-ms-win-core-synch-l1-2-0 is kernelbase\n");
    EXPECT_EQ(lines_with(priv, "ID "), native_id) << priv;
    EXPECT_EQ(lines_with(priv, "PRIV "), "PRIV kernelbase_only=0 different_pointer=0\n") << priv;
    // The file name of a host module is not exposed to a guest (spec 2.2), for KERNEL32 as for KERNELBASE.
    std::printf("X2 module identity: native %s           private %s", lines_with(native.out, "FILE ").c_str(),
                lines_with(priv, "FILE ").c_str());
}

}  // namespace

#endif
