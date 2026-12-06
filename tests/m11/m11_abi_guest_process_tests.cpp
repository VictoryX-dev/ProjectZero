// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-E2/E3: GuestProcess + C/C++ runtime provider conformance tests.
//
// The conformance guests are ordinary MSVC /MD console programs (tests/exec/payloads/m11/console).
// Differential tests run the same EXE natively and through pz_m11_guest_runner (out of process,
// so stdout can be captured at the handle level); lifecycle tests run guests in this process.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "pz/abi/guest_process.hpp"
#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/exec/host_imports.hpp"

#if defined(PZ_M11_CONSOLE_DIR)

namespace {

using pz::abi::GuestExitReason;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;
using pz::abi::ImportDisposition;

const std::filesystem::path kConsoleDir{PZ_M11_CONSOLE_DIR};
constexpr const wchar_t* kConsoleExe = L"m11_md_console_app.exe";
constexpr const wchar_t* kProbeExe = L"m11_probe_app.exe";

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

ProcResult run_process(const std::wstring& exe, const std::wstring& args, const std::filesystem::path& cwd) {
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
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nullptr;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    const std::wstring wd = cwd.wstring();
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, wd.c_str(), &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return r;
    }
    CloseHandle(wr);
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

std::vector<std::string> lines_of(const std::string& s) {
    std::vector<std::string> v;
    std::istringstream is(s);
    std::string line;
    while (std::getline(is, line)) {
        v.push_back(line);
    }
    return v;
}

struct RunnerResult {
    ProcResult proc;
    std::string guest_out;  // runner output without RUNNER_ lines
    std::optional<std::string> done_line;
    int atexit_markers{0};
    bool atexit_marker_last{false};
};

RunnerResult run_guest(const std::wstring& exe, const std::wstring& args) {
    RunnerResult rr{};
    const std::wstring runner_args = L"\"" + kConsoleDir.wstring() + L"\" " + exe + L" " + args;
    rr.proc = run_process(std::filesystem::path{PZ_M11_RUNNER}.wstring(), runner_args, kConsoleDir);
    const auto ls = lines_of(rr.proc.out);
    for (std::size_t i = 0; i < ls.size(); ++i) {
        const std::string& l = ls[i];
        if (l.rfind("RUNNER_DONE", 0) == 0) {
            rr.done_line = l;
        } else if (l == "RUNNER_ATEXIT") {
            ++rr.atexit_markers;
            rr.atexit_marker_last = (i + 1 == ls.size());
        } else if (l.rfind("RUNNER_", 0) == 0) {
            rr.done_line = l;  // load/run error lines
        } else {
            rr.guest_out += l;
            rr.guest_out += '\n';
        }
    }
    return rr;
}

std::size_t count_occurrences(const std::string& hay, const std::string& needle) {
    std::size_t n = 0;
    for (std::size_t pos = hay.find(needle); pos != std::string::npos; pos = hay.find(needle, pos + needle.size())) {
        ++n;
    }
    return n;
}

// True if the guest printed "check <name> ... ok".
bool check_passed(const std::string& out, const std::string& name) {
    for (const auto& l : lines_of(out)) {
        if (l.rfind("check " + name + " ", 0) == 0) {
            return l.size() >= 3 && l.compare(l.size() - 3, 3, " ok") == 0;
        }
    }
    return false;
}

std::unique_ptr<GuestProcess> make_guest(const wchar_t* exe, std::vector<std::wstring> args,
                                         std::vector<pz::abi::AbiProvider*> providers = {}) {
    GuestProcessConfig cfg{};
    cfg.host_package_root = kConsoleDir;
    cfg.exe_relative_path = exe;
    cfg.arguments = std::move(args);
    cfg.providers = std::move(providers);
    auto gp = GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        return nullptr;
    }
    return std::move(*gp);
}

std::size_t loaded_module_count() {
    HMODULE mods[1024];
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        return 0;
    }
    return needed / sizeof(HMODULE);
}

std::size_t diag_count(std::string_view subsystem, pz::core::ErrorCategory ec) {
    std::size_t n = 0;
    for (const auto& r : pz::core::CompatibilityDiagnostics::instance().snapshot_records()) {
        if (r.subsystem == subsystem && r.error_category == ec) {
            ++n;
        }
    }
    return n;
}

// ---- Differential: native vs guest ------------------------------------------------------------------

TEST(M11GuestProcess, ConsoleGuestMatchesNativeStdoutAndExitCode) {
    const std::wstring args = L"alpha \"beta gamma\"";
    const ProcResult native = run_process((kConsoleDir / kConsoleExe).wstring(), args, kConsoleDir);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 23u) << native.out;
    EXPECT_NE(native.out.find("failures=0"), std::string::npos) << native.out;

    const RunnerResult guest = run_guest(kConsoleExe, args);
    ASSERT_TRUE(guest.proc.started);
    EXPECT_EQ(guest.proc.exit_code, 0u) << guest.proc.out;
    ASSERT_TRUE(guest.done_line.has_value()) << guest.proc.out;
    EXPECT_EQ(*guest.done_line, "RUNNER_DONE reason=ExitRequested code=23 stranded=0 rejections=0") << guest.proc.out;
    EXPECT_EQ(guest.guest_out, native.out);

    // Guest atexit handlers and static destructors ran exactly once; the host's own atexit
    // handler ran exactly once, after the guest finished.
    EXPECT_EQ(count_occurrences(guest.guest_out, "atexit-handler-1\n"), 1u);
    EXPECT_EQ(count_occurrences(guest.guest_out, "atexit-handler-2\n"), 1u);
    EXPECT_EQ(count_occurrences(guest.guest_out, "static-destructor value=7\n"), 1u);
    EXPECT_EQ(guest.atexit_markers, 1);
    EXPECT_TRUE(guest.atexit_marker_last);
    // C++ exceptions across frames, catch-by-base, rethrow, host-thrown and per-thread throws.
    EXPECT_TRUE(check_passed(guest.guest_out, "exceptions")) << guest.guest_out;
    EXPECT_TRUE(check_passed(guest.guest_out, "threads")) << guest.guest_out;
    EXPECT_TRUE(check_passed(guest.guest_out, "asset-files")) << guest.guest_out;
    EXPECT_TRUE(check_passed(guest.guest_out, "heap")) << guest.guest_out;
}

TEST(M11GuestProcess, ExitSemanticsMatchNative) {
    struct ModeCase {
        const wchar_t* arg;
        DWORD code;
        const char* reason;
    };
    const ModeCase kModes[] = {
        {L"--mode=return", 31u, "ExitRequested"},
        {L"--mode=exit-process", 41u, "ExitRequested"},
        {L"--mode=quick-exit", 43u, "ExitRequested"},
    };
    for (const auto& m : kModes) {
        const ProcResult native = run_process((kConsoleDir / kConsoleExe).wstring(), m.arg, kConsoleDir);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.exit_code, m.code);
        const RunnerResult guest = run_guest(kConsoleExe, m.arg);
        ASSERT_TRUE(guest.done_line.has_value()) << guest.proc.out;
        EXPECT_EQ(*guest.done_line, std::string("RUNNER_DONE reason=") + m.reason + " code=" +
                                        std::to_string(m.code) + " stranded=0 rejections=0");
        EXPECT_EQ(guest.guest_out, native.out);
        EXPECT_EQ(guest.atexit_markers, 1);
        EXPECT_TRUE(guest.atexit_marker_last);
    }
}

TEST(M11GuestProcess, AbortEndsOnlyTheGuest) {
    // WP-E3 (W2A-8): abort() with the default abort behaviour ends natively by __fastfail with
    // 0xC0000409 (previously the runtime reported 3).
    const ProcResult native = run_process((kConsoleDir / kConsoleExe).wstring(), L"--mode=abort", kConsoleDir);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0xC0000409u);
    const RunnerResult guest = run_guest(kConsoleExe, L"--mode=abort");
    ASSERT_TRUE(guest.done_line.has_value()) << guest.proc.out;
    EXPECT_EQ(*guest.done_line, "RUNNER_DONE reason=AbortOrTerminate code=3221226505 stranded=0 rejections=0");
    EXPECT_EQ(guest.guest_out, native.out);
    EXPECT_EQ(guest.guest_out, "mode=abort\n");
    EXPECT_EQ(guest.proc.exit_code, 0u);  // the host process survived and exited normally
    EXPECT_EQ(guest.atexit_markers, 1);
}

TEST(M11GuestProcess, UncaughtCxxExceptionTerminatesOnlyTheGuest) {
    // WP-E3 (W2A-8): std::terminate -> abort() -> __fastfail, 0xC0000409 natively.
    const ProcResult native = run_process((kConsoleDir / kConsoleExe).wstring(), L"--mode=throw", kConsoleDir);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0xC0000409u);
    const RunnerResult guest = run_guest(kConsoleExe, L"--mode=throw");
    ASSERT_TRUE(guest.done_line.has_value()) << guest.proc.out;
    EXPECT_EQ(*guest.done_line, "RUNNER_DONE reason=AbortOrTerminate code=3221226505 stranded=0 rejections=0");
    EXPECT_EQ(guest.guest_out, native.out);
    EXPECT_EQ(guest.guest_out, "mode=throw\n");
    EXPECT_EQ(guest.proc.exit_code, 0u);
    EXPECT_EQ(guest.atexit_markers, 1);
}

TEST(M11GuestProcess, UnhandledFaultEndsOnlyTheGuest) {
    const RunnerResult guest = run_guest(kConsoleExe, L"--mode=fault");
    ASSERT_TRUE(guest.done_line.has_value()) << guest.proc.out;
    EXPECT_EQ(*guest.done_line, "RUNNER_DONE reason=UnhandledFault code=3221225477 stranded=0 rejections=0");
    EXPECT_EQ(guest.guest_out, "mode=fault\n");
    EXPECT_EQ(guest.proc.exit_code, 0u);
    EXPECT_EQ(guest.atexit_markers, 1);
}

TEST(M11GuestProcess, AllFourStartupFlavoursReceiveTheirArguments) {
    struct Flavour {
        const wchar_t* exe;
        DWORD code;
    };
    const Flavour kFlavours[] = {
        {L"m11_startup_main.exe", 51u},
        {L"m11_startup_wmain.exe", 52u},
        {L"m11_startup_winmain.exe", 53u},
        {L"m11_startup_wwinmain.exe", 54u},
    };
    for (const auto& f : kFlavours) {
        const ProcResult native = run_process((kConsoleDir / f.exe).wstring(), L"alpha \"beta gamma\"", kConsoleDir);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.exit_code, f.code) << "native";

        auto gp = make_guest(f.exe, {L"alpha", L"beta gamma"});
        ASSERT_NE(gp, nullptr);
        auto loaded = gp->load();
        ASSERT_TRUE(loaded.has_value()) << loaded.error().module << "!" << loaded.error().symbol << ": "
                                        << loaded.error().detail;
        EXPECT_EQ(gp->ledger().disposition_conflicts(), 0u);
        auto st = gp->run();
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st->reason, GuestExitReason::ExitRequested);
        EXPECT_EQ(st->exit_code, f.code);
        gp->teardown();
    }
}

// ---- In-process lifecycle -----------------------------------------------------------------------------

TEST(M11GuestProcess, PathEscapeIsDeniedWithDiagnostic) {
    const std::size_t before = diag_count("pz_abi::GuestProcess", pz::core::ErrorCategory::PermissionDenied);
    auto gp = make_guest(kConsoleExe, {L"--mode=escape"});
    ASSERT_NE(gp, nullptr);
    auto loaded = gp->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().detail;
    auto st = gp->run();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->reason, GuestExitReason::ExitRequested);
    EXPECT_EQ(st->exit_code, 0u);  // the guest observed every escape and write attempt fail
    EXPECT_GE(gp->metrics().runtime_rejections, 5u);
    gp->teardown();
    EXPECT_GE(diag_count("pz_abi::GuestProcess", pz::core::ErrorCategory::PermissionDenied), before + 5u);
    // The package asset is untouched.
    EXPECT_TRUE(std::filesystem::exists(kConsoleDir / "m11_console_asset.txt"));
}

TEST(M11GuestProcess, UnlistedImportFailsLoadWithModuleAndSymbol) {
    auto gp = make_guest(kProbeExe, {});
    ASSERT_NE(gp, nullptr);
    auto loaded = gp->load();
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().module, "KERNEL32.dll");
    EXPECT_EQ(loaded.error().symbol, "GetComputerNameW");
    EXPECT_EQ(loaded.error().error.category, pz::core::ErrorCategory::UnsupportedFeature);
    const auto e = gp->ledger().find("KERNEL32.dll", "GetComputerNameW");
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->disposition, ImportDisposition::Rejected);
    const auto report = gp->import_report();
    ASSERT_TRUE(report.has_value());
    EXPECT_EQ(report->totals.rejected, 1u);
    EXPECT_EQ(report->unrecorded, 0u);
    EXPECT_EQ(gp->ledger().disposition_conflicts(), 0u);
    EXPECT_GE(diag_count("pz_abi::ImportResolution", pz::core::ErrorCategory::UnsupportedFeature), 1u);
}

// A provider that reports failure the way WP-D window/DXGI providers do: ::SetLastError.
class SetLastErrorProvider final : public pz::abi::AbiProvider {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "test_set_last_error"; }
    [[nodiscard]] pz::core::Status attach(const pz::abi::AbiProviderContext& ctx) noexcept override {
        const auto addr = pz::core::HostVirtAddr{reinterpret_cast<std::uintptr_t>(&fake_get_computer_name)};
        if (auto st = ctx.registry->register_symbol("KERNEL32.dll", "GetComputerNameW", addr); !st.has_value()) {
            return st;
        }
        ctx.ledger->record(pz::abi::ImportRecord{.provider = name(),
                                                 .module_name = "KERNEL32.dll",
                                                 .symbol_name = "GetComputerNameW",
                                                 .disposition = ImportDisposition::Interposed});
        return {};
    }
    void on_guest_process_exit() noexcept override {}

private:
    static BOOL WINAPI fake_get_computer_name(LPWSTR, LPDWORD) noexcept {
        ::SetLastError(0xBEEFu);
        return FALSE;
    }
};

TEST(M11GuestProcess, GuestSeesOneLastErrorValuePerThread) {
    // Native reference: (a) and (b) behave identically outside Project Zero.
    const ProcResult native = run_process((kConsoleDir / kProbeExe).wstring(), L"", kConsoleDir);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code & 3u, 3u) << native.out;

    SetLastErrorProvider provider;
    auto gp = make_guest(kProbeExe, {}, {&provider});
    ASSERT_NE(gp, nullptr);
    auto loaded = gp->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().detail;
    auto st = gp->run();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->reason, GuestExitReason::ExitRequested);
    // bit 0: shim-set error, bit 1: host-forwarded error, bit 2: provider ::SetLastError.
    EXPECT_EQ(st->exit_code, 7u);
    EXPECT_EQ(gp->ledger().disposition_conflicts(), 0u);
    gp->teardown();
}

// A provider that registers nothing and records where AbiProvider::on_guest_thread_exit runs.
class ThreadExitRecorder final : public pz::abi::AbiProvider {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "test_thread_exit_recorder"; }
    [[nodiscard]] pz::core::Status attach(const pz::abi::AbiProviderContext&) noexcept override { return {}; }
    void on_guest_process_exit() noexcept override { process_exited.store(true, std::memory_order_release); }
    void on_guest_thread_exit() noexcept override {
        if (process_exited.load(std::memory_order_acquire)) {
            late_calls.fetch_add(1u, std::memory_order_relaxed);
        }
        const DWORD tid = GetCurrentThreadId();
        if (tid == exit_begin_thread.load(std::memory_order_acquire) &&
            exit_begin_calls.load(std::memory_order_acquire) == 0u) {
            thread_exit_before_exit_begin.store(true, std::memory_order_release);
        }
        const std::uint32_t i = calls.fetch_add(1u, std::memory_order_acq_rel);
        if (i < kMaxRecorded) {
            thread_ids[i].store(tid, std::memory_order_release);
        }
    }
    void on_guest_exit_begin() noexcept override {
        if (process_exited.load(std::memory_order_acquire)) {
            late_calls.fetch_add(1u, std::memory_order_relaxed);
        }
        exit_begin_thread.store(GetCurrentThreadId(), std::memory_order_release);
        exit_begin_calls.fetch_add(1u, std::memory_order_acq_rel);
    }

    static constexpr std::uint32_t kMaxRecorded = 64u;
    std::atomic<std::uint32_t> calls{0};
    std::atomic<std::uint32_t> late_calls{0};
    std::atomic<std::uint32_t> exit_begin_calls{0};
    std::atomic<DWORD> exit_begin_thread{0};
    std::atomic<bool> thread_exit_before_exit_begin{false};
    std::atomic<bool> process_exited{false};
    std::array<std::atomic<DWORD>, kMaxRecorded> thread_ids{};
};

// The runtime tells every attached provider when a guest thread ends, on that thread, before the
// thread is reported finished - including a main thread that ended through the exit path (exit()
// abandons its frames instead of returning) - and never after the provider was detached.
TEST(M11GuestProcess, ProvidersAreToldOnEachGuestThreadThatItEnded) {
    ThreadExitRecorder recorder;
    auto gp = make_guest(kConsoleExe, {L"alpha", L"beta gamma"}, {&recorder});
    ASSERT_NE(gp, nullptr);
    auto loaded = gp->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().detail;
    EXPECT_EQ(recorder.calls.load(), 0u);  // nothing ran yet
    EXPECT_EQ(recorder.exit_begin_calls.load(), 0u);
    auto st = gp->run();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->reason, GuestExitReason::ExitRequested);  // the guest left through exit()
    EXPECT_EQ(st->stranded_threads, 0u);
    const auto facts = gp->run_facts();
    gp->teardown();

    const std::uint32_t calls = recorder.calls.load();
    ASSERT_GE(calls, 1u);
    ASSERT_LE(calls, ThreadExitRecorder::kMaxRecorded);
    EXPECT_EQ(recorder.late_calls.load(), 0u);
    EXPECT_TRUE(recorder.process_exited.load());
    bool saw_main = false;
    for (std::uint32_t i = 0; i < calls; ++i) {
        const DWORD tid = recorder.thread_ids[i].load();
        EXPECT_NE(tid, GetCurrentThreadId()) << "notified on the embedder thread";
        saw_main = saw_main || tid == facts.main_thread_host_id;
    }
    EXPECT_TRUE(saw_main) << "the guest main thread (ended by the exit path) was not notified";
    // The exit itself was announced exactly once, on the thread that called exit() (here the main
    // thread, from the CRT startup code after main returned), before that thread ended.
    EXPECT_EQ(recorder.exit_begin_calls.load(), 1u);
    EXPECT_EQ(recorder.exit_begin_thread.load(), facts.main_thread_host_id);
    EXPECT_FALSE(recorder.thread_exit_before_exit_begin.load());
    // One notification per guest thread: the main thread plus every thread the guest created.
    EXPECT_EQ(calls, 1u + static_cast<std::uint32_t>(facts.thread_calls));
}

TEST(M11GuestProcess, LedgerForConsoleGuestHasNoConflictsOrRejections) {
    auto gp = make_guest(kConsoleExe, {L"--mode=return"});
    ASSERT_NE(gp, nullptr);
    auto loaded = gp->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().module << "!" << loaded.error().symbol << ": "
                                    << loaded.error().detail;
    const auto report = gp->import_report();
    ASSERT_TRUE(report.has_value());
    EXPECT_EQ(report->unrecorded, 0u);
    EXPECT_EQ(report->totals.rejected, 0u);
    EXPECT_EQ(gp->ledger().disposition_conflicts(), 0u);
    for (const auto& [module, t] : report->per_module) {
        std::printf("LEDGER %-40s interposed=%zu forwarded=%zu rejected=%zu\n", module.c_str(), t.interposed,
                    t.host_forwarded, t.rejected);
    }
    std::printf("LEDGER TOTAL interposed=%zu forwarded=%zu rejected=%zu conflicts=%zu\n", report->totals.interposed,
                report->totals.host_forwarded, report->totals.rejected, gp->ledger().disposition_conflicts());
    // Every import of the EXE has a concrete provider and disposition (ADR-062). The C/C++ runtime
    // imports are bound to the guest's private runtime modules (pz_private_runtime, Interposed), except
    // _initterm / _initterm_e (gate G3 instrumentation, Interposed); each KERNEL32 import has the
    // provider and disposition listed here.
    using KDisp = std::pair<std::string_view, ImportDisposition>;
    constexpr auto kI = ImportDisposition::Interposed;
    constexpr auto kF = ImportDisposition::HostForwarded;
    const std::map<std::string_view, KDisp> kKernel32 = {
        {"SetUnhandledExceptionFilter", {"pz_private_runtime", kI}},
        {"UnhandledExceptionFilter", {"pz_private_runtime", kI}},
        {"TerminateProcess", {"pz_private_runtime", kI}},
        {"IsProcessorFeaturePresent", {"pz_private_runtime", kI}},
        {"GetModuleHandleW", {"pz_private_runtime", kI}},
        {"GetModuleFileNameW", {"pz_private_runtime", kI}},
        {"GetSystemTimeAsFileTime", {"win32_shim", kI}},
        {"GetCurrentThreadId", {"win32_shim", kI}},
        {"GetCurrentProcessId", {"win32_shim", kI}},
        {"QueryPerformanceCounter", {"win32_shim", kI}},
        {"GetCurrentProcess", {"pz_kernel32", kI}},
        {"IsDebuggerPresent", {"pz_kernel32", kI}},
        {"ExitProcess", {"pz_kernel32", kI}},
        {"RtlVirtualUnwind", {"pz_kernel32", kF}},
        {"RtlLookupFunctionEntry", {"pz_kernel32", kF}},
        {"RtlCaptureContext", {"pz_kernel32", kF}},
        {"InitializeSListHead", {"pz_kernel32", kF}},
    };
    std::size_t kernel32_rows = 0;
    for (const auto& row : report->rows) {
        const std::string where = row.module_name + "!" + row.symbol_name;
        ASSERT_TRUE(row.recorded) << where;
        const std::string mod = pz::abi::ImportLedger::normalize_module_name(row.module_name);
        if (mod == "kernel32") {
            ++kernel32_rows;
            const auto it = kKernel32.find(row.symbol_name);
            ASSERT_NE(it, kKernel32.end()) << where << " provider=" << row.provider;
            EXPECT_EQ(row.provider, it->second.first) << where;
            EXPECT_EQ(row.disposition, it->second.second) << where;
            continue;
        }
        EXPECT_EQ(row.disposition, kI) << where;
        if (row.symbol_name == "_initterm" || row.symbol_name == "_initterm_e") {
            EXPECT_EQ(row.provider, "pz_gate_g3_instrumentation") << where;
        } else {
            EXPECT_TRUE(mod.starts_with("api-ms-win-crt-") || mod == "vcruntime140" || mod == "vcruntime140_1" ||
                        mod == "msvcp140")
                << where;
            EXPECT_EQ(row.provider, "pz_private_runtime") << where;
        }
    }
    EXPECT_EQ(kernel32_rows, kKernel32.size());
    auto st = gp->run();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->exit_code, 31u);
}

TEST(M11GuestProcess, TwentyFiveSequentialRunsDoNotLeak) {
    constexpr int kRuns = 25;
    constexpr int kWarmup = 3;
    DWORD handles_after_warmup = 0;
    std::size_t modules_after_warmup = 0;
    std::optional<std::uint64_t> heap_live;
    std::optional<std::size_t> shim_handles;
    for (int i = 0; i < kRuns; ++i) {
        auto gp = make_guest(kConsoleExe, {L"alpha"});
        ASSERT_NE(gp, nullptr);
        auto loaded = gp->load();
        ASSERT_TRUE(loaded.has_value()) << loaded.error().detail;
        auto st = gp->run();
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st->reason, GuestExitReason::ExitRequested) << "run " << i;
        EXPECT_EQ(st->exit_code, 23u) << "run " << i;
        EXPECT_EQ(st->stranded_threads, 0u);
        const auto m = gp->metrics();
        EXPECT_EQ(m.active_threads, 0u) << "run " << i;
        EXPECT_EQ(m.stranded_threads, 0u) << "run " << i;
        EXPECT_EQ(m.open_guest_handles, 0u) << "run " << i;
        EXPECT_EQ(m.issued_host_handles, 1u) << "run " << i;  // only the guest main thread handle
        // The guest's loader holds the EXE and its private runtime closure (ADR-062): msvcp140,
        // vcruntime140, vcruntime140_1 and ucrtbase for this guest - the same five in every run.
        EXPECT_EQ(m.loaded_modules, 5u) << "run " << i;
        if (!heap_live.has_value()) {
            heap_live = m.shim_heap_live_bytes;
            shim_handles = m.shim_open_handles;
        } else {
            EXPECT_EQ(m.shim_heap_live_bytes, *heap_live) << "run " << i;
            EXPECT_EQ(m.shim_open_handles, *shim_handles) << "run " << i;
        }
        gp->teardown();
        gp.reset();
        if (i + 1 == kWarmup) {
            (void)GetProcessHandleCount(GetCurrentProcess(), &handles_after_warmup);
            modules_after_warmup = loaded_module_count();
        }
    }
    DWORD handles_end = 0;
    (void)GetProcessHandleCount(GetCurrentProcess(), &handles_end);
    std::printf("handles after warm-up=%lu end=%lu modules after warm-up=%zu end=%zu\n", handles_after_warmup,
                handles_end, modules_after_warmup, loaded_module_count());
    EXPECT_LE(handles_end, handles_after_warmup + 2u);
    EXPECT_EQ(loaded_module_count(), modules_after_warmup);
}

}  // namespace

#endif  // PZ_M11_CONSOLE_DIR
