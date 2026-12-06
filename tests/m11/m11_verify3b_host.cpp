// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-B: host program for guest runs in private-runtime mode (ADR-062), one child process per test case.
//
// Usage:
//   pz_m11_verify3b_host run <guest_exe> <case> <guest_stdout> <guest_stderr> <inventory.tsv> <timeout_ms> <second_case>
//     Runs "<guest_exe> <case>" as a private-runtime guest (standard output and error in the two files), then
//     checks this host's own state, then runs "<guest_exe> <second_case>" with its output on this host's standard
//     output between the markers PZV_BEFORE and PZV_AFTER.
//   pz_m11_verify3b_host cycles <guest_exe> <case> <n> [<timeout_ms>]
//     Runs the case n times in this host process and samples private bytes and the handle count after each run.
//   pz_m11_verify3b_host gfx <windowed_exe> <debug_layer 0|1> <normal|timeout>...
//     Windowed D3D12 guests one after another with the window provider and DXGI bridge (pass 3, V3B-17 report):
//     PZV_GFX i=.. spec=.. reason=.. code=.. stranded=.. evaluated=.. complete=.. total=.. kinds=.. handles=..
//   PZV_TABLES locks=<n> cvs=<n>   (after the first guest)  PZV_TABLES2 ... (after the second guest)
//
// Records on the host's standard output (the first guest's output never goes there):
//   PZV_RESULT reason=<r> code=<c> stranded=<n> quarantined=<0|1> fault=<hex|none>
//   PZV_FACTS refusals=<n> exited_normally=<0|1>
//   PZV_REFUSAL <module> <function> <detail>          (first 64)
//   PZV_LIFECYCLE thread_attach=<n> thread_detach=<n> process_detach=<delivered|skipped|not-reached>
//   PZV_FASTFAIL <via> <condition>                    (only when the inventory records one)
//   PZV_LOAD_ERROR <text>
//   PZV_HOST printf=<0|1> threads=<0|1> mxcsr=<same|changed> fpcw=<same|changed> locale=<same|changed>
//            cwd=<same|changed> errmode=<same|changed> env=<clean|leaked> ctrl=<same|changed>
//   PZV_SECOND reason=<r> code=<c> stranded=<n>    or    PZV_SECOND failed <text>
//   PZV_CYCLE <i> private=<bytes> handles=<n> code=<c> stranded=<n>
//   PZV_END
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <Psapi.h>
#include <DbgHelp.h>
#include <TlHelp32.h>
#include <fcntl.h>
#include <float.h>
#include <io.h>
#include <locale.h>
#include <sys/stat.h>
#include <xmmintrin.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "pz/abi/guest_process.hpp"
#include "pz/abi/private_runtime_diagnostics.hpp"
#if defined(PZ_V3B_GFX)
#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/window_provider.hpp"
#endif

namespace {

class DescriptorRedirect {
public:
    DescriptorRedirect(int fd, const std::filesystem::path& file) : fd_(fd) {
        (void)std::fflush(nullptr);
        saved_ = _dup(fd);
        int target = -1;
        if (saved_ >= 0 && _wsopen_s(&target, file.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _SH_DENYNO,
                                     _S_IREAD | _S_IWRITE) == 0) {
            active_ = _dup2(target, fd) == 0;
            (void)_close(target);
        }
    }
    ~DescriptorRedirect() { restore(); }
    DescriptorRedirect(const DescriptorRedirect&) = delete;
    DescriptorRedirect& operator=(const DescriptorRedirect&) = delete;
    [[nodiscard]] bool active() const noexcept { return active_; }
    void restore() noexcept {
        (void)std::fflush(nullptr);
        if (saved_ >= 0) {
            (void)_dup2(saved_, fd_);
            (void)_close(saved_);
            saved_ = -1;
        }
        active_ = false;
    }

private:
    int fd_;
    int saved_{-1};
    bool active_{false};
};

struct GuestRun {
    bool ran{false};
    pz::abi::GuestExitStatus status{};
    pz::abi::GuestRunFacts facts{};
    std::string failure{};
    std::vector<std::string> debug{};  // pass 4: the runtime's debug log (SuspendThread fallback lines, X10)
    // Pass 5 (PZ_V3B_METRICS): open_guest_handles sampled while the guest runs, after run(), after teardown().
    std::uint64_t metric_samples{0};
    std::uint64_t metric_sizemax{0};
    std::size_t metric_max{0};
    std::size_t metric_after_run{0};
    std::size_t metric_after_teardown{0};
    long long ms_run{0}, ms_teardown{0}, ms_facts{0}, ms_debug{0};
};

GuestRun run_guest(const std::filesystem::path& exe, const std::wstring& guest_case, std::chrono::milliseconds timeout,
                   const std::filesystem::path& inventory) {
    GuestRun result{};
    pz::abi::GuestProcessConfig cfg{};
    cfg.host_package_root = exe.parent_path();
    cfg.exe_relative_path = exe.filename();
    cfg.arguments.push_back(guest_case);
    cfg.private_runtime_inventory = inventory;
    cfg.timeout = timeout;
#if defined(PZ_V3B_GFX)
    // Pass 4: PZ_V3B_WINDOWS=1 attaches the window provider (headless), so a guest can reach user32 (X10 cases
    // with window procedures and message waits). Kept alive for the life of this host process: a stranded thread
    // may still call it.
    if (GetEnvironmentVariableW(L"PZ_V3B_WINDOWS", nullptr, 0) != 0) {
        auto windows = pz::abi::WindowProvider::create();
        if (!windows.has_value()) {
            result.failure = "window provider failed";
            return result;
        }
        cfg.window_mode = pz::abi::WindowMode::Headless;
        cfg.providers = {windows->get()};
        static std::vector<std::decay_t<decltype(*windows)>> keep;
        keep.push_back(std::move(*windows));
    }
#endif
    auto gp = pz::abi::GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        result.failure = "create failed: " + std::string{gp.error().message};
        return result;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        result.failure = "load failed: module=" + loaded.error().module + " symbol=" + loaded.error().symbol +
                         " detail=" + loaded.error().detail;
        return result;
    }
    // Pass 5: PZ_V3B_METRICS=1 samples GuestProcess::metrics().open_guest_handles from a host thread while the
    // guest runs (SIZE_MAX samples counted apart), then once after run() and once after teardown().
    const bool sample_metrics = GetEnvironmentVariableW(L"PZ_V3B_METRICS", nullptr, 0) != 0;
    std::atomic<bool> sampling{sample_metrics};
    std::thread sampler;
    if (sample_metrics) {
        pz::abi::GuestProcess* const p = gp->get();
        sampler = std::thread([p, &sampling, &result] {
            while (sampling.load()) {
                const std::size_t n = p->metrics().open_guest_handles;
                ++result.metric_samples;
                if (n == static_cast<std::size_t>(-1)) {
                    ++result.metric_sizemax;
                } else if (n > result.metric_max) {
                    result.metric_max = n;
                }
                Sleep(0);
            }
        });
    }
    // Pass 5: how long each step of the host's end takes (PZV_TIMES): a step that waits on a lock a guest thread
    // keeps busy shows up here before it becomes a hang.
    const auto t0 = std::chrono::steady_clock::now();
    const auto ms_since = [](std::chrono::steady_clock::time_point t) {
        return static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count());
    };
    auto status = (*gp)->run();
    result.ms_run = ms_since(t0);
    if (sample_metrics) {
        sampling.store(false);
        sampler.join();
        result.metric_after_run = (*gp)->metrics().open_guest_handles;
    }
    auto t1 = std::chrono::steady_clock::now();
    (*gp)->teardown();
    result.ms_teardown = ms_since(t1);
    if (sample_metrics) {
        result.metric_after_teardown = (*gp)->metrics().open_guest_handles;
    }
    t1 = std::chrono::steady_clock::now();
    result.facts = (*gp)->run_facts();
    result.ms_facts = ms_since(t1);
    t1 = std::chrono::steady_clock::now();
    result.debug = (*gp)->debug_output();
    result.ms_debug = ms_since(t1);
    if (!status.has_value()) {
        result.failure = "run failed: " + std::string{status.error().message};
        return result;
    }
    result.ran = true;
    result.status = *status;
    return result;
}

void out_line(const std::string& s) {
    std::fputs(s.c_str(), stdout);
    std::fputs("\n", stdout);
    std::fflush(stdout);
}

// Pass 3: the private runtime's host-process-wide wait tables (X8), which must be empty after every teardown.
void print_tables(const char* tag) {
    out_line(std::string{tag} + " locks=" + std::to_string(pz::abi::private_lock_waiters_registered()) +
             " cvs=" + std::to_string(pz::abi::private_cv_waiters_queued()));
}

void print_inventory_records(const std::filesystem::path& tsv) {
    std::ifstream in(tsv, std::ios::binary);
    std::string line;
    std::string attach = "?", detach = "?", process = "?";
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("lifecycle\t", 0) == 0) {
            const std::size_t a = line.find('\t', 10u);
            if (a == std::string::npos) continue;
            const std::string key = line.substr(10u, a - 10u);
            const std::string value = line.substr(a + 1u);
            if (key == "thread_attach") attach = value;
            if (key == "thread_detach") detach = value;
            if (key == "process_detach") process = value;
        } else if (line.rfind("fastfail\t", 0) == 0) {
            std::string s = "PZV_FASTFAIL " + line.substr(9u);
            for (char& c : s) {
                if (c == '\t') c = ' ';
            }
            out_line(s);
        }
    }
    out_line("PZV_LIFECYCLE thread_attach=" + attach + " thread_detach=" + detach + " process_detach=" + process);
}

struct HostState {
    unsigned mxcsr{0};
    unsigned fpcw{0};
    std::string locale;
    std::wstring cwd;
    UINT errmode{0};
};

HostState capture_host_state() {
    HostState s{};
    s.mxcsr = _mm_getcsr();
    _controlfp_s(&s.fpcw, 0, 0);
    const char* l = setlocale(LC_ALL, nullptr);
    s.locale = l != nullptr ? l : "";
    wchar_t buf[MAX_PATH] = {};
    GetCurrentDirectoryW(MAX_PATH, buf);
    s.cwd = buf;
    s.errmode = GetErrorMode();
    return s;
}

// The host's own C runtime and process state must be unaffected by the guest that just ended.
void check_host(const HostState& before) {
    char buf[64] = {};
    const int n = std::snprintf(buf, sizeof buf, "%.2f", 1.5);
    const bool printf_ok = n == 4 && std::strcmp(buf, "1.50") == 0;
    int counter = 0;
    for (int i = 0; i < 50; ++i) {
        std::thread t([&counter] { ++counter; });
        t.join();
    }
    const HostState now = capture_host_state();
    char* v = nullptr;
    std::size_t vl = 0;
    _dupenv_s(&v, &vl, "V3B_LEAK");
    const bool env_clean = v == nullptr;
    std::free(v);
    // Ctrl handlers: a handler the guest added would still be registered if SetConsoleCtrlHandler(nullptr, ..)
    // is not the only change; only the NULL-handler disposition is observable cheaply, so record it.
    std::string line = "PZV_HOST printf=" + std::to_string(printf_ok ? 1 : 0) + " threads=" + std::to_string(counter == 50 ? 1 : 0) +
                       // Bits 0-5 are sticky status flags the host's own arithmetic sets; compare the control bits.
                       " mxcsr=" + ((now.mxcsr & ~0x3Fu) == (before.mxcsr & ~0x3Fu) ? "same" : "changed") +
                       " fpcw=" + (now.fpcw == before.fpcw ? "same" : "changed") +
                       " locale=" + (now.locale == before.locale ? "same" : "changed") +
                       " cwd=" + (now.cwd == before.cwd ? "same" : "changed") +
                       " errmode=" + (now.errmode == before.errmode ? "same" : "changed") +
                       " env=" + (env_clean ? "clean" : "leaked");
    out_line(line);
    char raw[96];
    std::snprintf(raw, sizeof raw, "PZV_HOSTRAW mxcsr_before=0x%08X mxcsr_after=0x%08X", before.mxcsr, now.mxcsr);
    out_line(raw);
}

std::string hex32(std::uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

// Pass 4 (X10 fallback counters): PZ_V3B_FALLBACK_LOG=<file> appends every "SuspendThread:" debug line of every
// guest this host runs, prefixed with the guest's case, so a whole suite run can be counted.
void log_fallbacks(const std::wstring& guest_case, const GuestRun& g) {
    wchar_t path[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"PZ_V3B_FALLBACK_LOG", path, MAX_PATH) == 0) {
        return;
    }
    std::string name;
    for (const wchar_t c : guest_case) {
        name.push_back(static_cast<char>(c & 0x7F));
    }
    std::string lines;
    for (const auto& d : g.debug) {
        if (d.rfind("SuspendThread:", 0) == 0) {
            lines += name + "\t" + d + "\n";
        }
    }
    if (lines.empty()) {
        return;
    }
    const HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, lines.data(), static_cast<DWORD>(lines.size()), &w, nullptr);
        CloseHandle(h);
    }
}

void print_result(const char* tag, const GuestRun& g) {
    const auto& st = g.status;
    out_line(std::string{tag} + " reason=" + std::string{pz::abi::to_string(st.reason)} + " code=" + std::to_string(st.exit_code) +
             " stranded=" + std::to_string(st.stranded_threads) + " quarantined=" + (st.quarantined ? "1" : "0") +
             " fault=" + (st.fault.has_value() ? hex32(st.fault->code) : std::string{"none"}));
}

// ---- PZ_V3B_STACKS=1: where every other thread of this process is (attribution of stranded threads) ----------

// Guest modules are mapped by the project loader and are not in the system loader's list: name an address
// in one by its image's export directory (DLL name and the nearest export at or below it).
bool name_in_mapped_image_raw(DWORD64 addr, char* out, std::size_t cap) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi) == 0 || mbi.AllocationBase == nullptr) {
        return false;
    }
    const auto* base = static_cast<const unsigned char*>(mbi.AllocationBase);
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        const DWORD rva = static_cast<DWORD>(addr - reinterpret_cast<DWORD64>(base));
        const auto& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (dd.VirtualAddress == 0) {
            std::snprintf(out, cap, "image@%p+0x%X", static_cast<const void*>(base), rva);
            return true;
        }
        const auto* ed = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dd.VirtualAddress);
        const auto* funcs = reinterpret_cast<const DWORD*>(base + ed->AddressOfFunctions);
        const auto* names = reinterpret_cast<const DWORD*>(base + ed->AddressOfNames);
        const auto* ords = reinterpret_cast<const WORD*>(base + ed->AddressOfNameOrdinals);
        DWORD best = 0;
        const char* best_name = nullptr;
        for (DWORD i = 0; i < ed->NumberOfNames; ++i) {
            const DWORD f = funcs[ords[i]];
            if (f <= rva && f > best) {
                best = f;
                best_name = reinterpret_cast<const char*>(base + names[i]);
            }
        }
        std::snprintf(out, cap, "%s!%s+0x%X", reinterpret_cast<const char*>(base + ed->Name),
                      best_name != nullptr ? best_name : "?", rva - best);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::string name_in_mapped_image(DWORD64 addr) {
    char out[256] = {};
    return name_in_mapped_image_raw(addr, out, sizeof out) ? std::string{out} : std::string{};
}

std::string name_of(DWORD64 addr) {
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    char out[400];
    if (SymFromAddr(GetCurrentProcess(), addr, &disp, sym)) {
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof line;
        DWORD ld = 0;
        IMAGEHLP_MODULE64 mod{};
        mod.SizeOfStruct = sizeof mod;
        const char* mname = SymGetModuleInfo64(GetCurrentProcess(), addr, &mod) ? mod.ModuleName : "?";
        if (SymGetLineFromAddr64(GetCurrentProcess(), addr, &ld, &line)) {
            std::snprintf(out, sizeof out, "%s!%s+0x%llX (%s:%lu)", mname, sym->Name, disp, line.FileName, line.LineNumber);
        } else {
            std::snprintf(out, sizeof out, "%s!%s+0x%llX", mname, sym->Name, disp);
        }
        return out;
    }
    std::string s = name_in_mapped_image(addr);
    if (!s.empty()) return s;
    std::snprintf(out, sizeof out, "0x%016llX", addr);
    return out;
}

void dump_other_threads() {
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        const HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (t == nullptr) continue;
        if (SuspendThread(t) != static_cast<DWORD>(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_FULL;
            std::vector<std::string> frames;
            if (GetThreadContext(t, &ctx)) {
                for (int i = 0; i < 24 && ctx.Rip != 0; ++i) {
                    frames.push_back(name_of(ctx.Rip));
                    DWORD64 image = 0;
                    PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
                    if (fe == nullptr) {
                        ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
                        ctx.Rsp += 8;
                    } else {
                        void* hd = nullptr;
                        DWORD64 est = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fe, &ctx, &hd, &est, nullptr);
                    }
                }
            }
            ResumeThread(t);
            out_line("PZV_STACK tid=" + std::to_string(te.th32ThreadID));
            for (const auto& f : frames) out_line("PZV_FRAME   " + f);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
}

std::size_t private_bytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc);
    return pmc.PrivateUsage;
}

DWORD handle_count() {
    DWORD n = 0;
    GetProcessHandleCount(GetCurrentProcess(), &n);
    return n;
}

int run_mode(int argc, wchar_t** argv) {
    if (argc < 9) {
        return 3;
    }
    const std::filesystem::path exe{argv[2]};
    const std::wstring guest_case{argv[3]};
    const std::filesystem::path inventory{argv[6]};
    const std::chrono::milliseconds timeout{std::wcstol(argv[7], nullptr, 10)};
    const std::wstring second_case{argv[8]};

    // Pass 3: PZ_V3B_WATCHDOG_MS=<n> - if this run has not ended after n ms, print every other thread's stack
    // (PZV_WATCHDOG, PZV_STACK/PZV_FRAME) and end the host with 0xDEAD0002 (diagnoses a host hang, file:line).
    static HANDLE watchdog_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (wchar_t wd[16] = {}; GetEnvironmentVariableW(L"PZ_V3B_WATCHDOG_MS", wd, 16) != 0) {
        static DWORD watchdog_ms = 0;
        watchdog_ms = std::wcstoul(wd, nullptr, 10);
        CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            if (WaitForSingleObject(watchdog_done, watchdog_ms) == WAIT_TIMEOUT) {
                out_line("PZV_WATCHDOG the run did not end in time; stacks of the other threads:");
                dump_other_threads();
                TerminateProcess(GetCurrentProcess(), 0xDEAD0002u);
            }
            return 0;
        }, nullptr, 0, nullptr));
    }
    struct WatchdogDone {
        ~WatchdogDone() { SetEvent(watchdog_done); }
    } const watchdog_guard{};

    // PZ_V3B_CTRL=1: the host registers its own console control handler before the guest runs and, after
    // the guest ended, raises CTRL_BREAK in its own console. Natively the guest's handlers ended with its
    // process; the host's handler must be the one that receives the event.
    const bool ctrl_check = GetEnvironmentVariableW(L"PZ_V3B_CTRL", nullptr, 0) != 0;
    static std::atomic<int> host_ctrl_hits{0};
    if (ctrl_check) {
        SetConsoleCtrlHandler([](DWORD) -> BOOL { host_ctrl_hits.fetch_add(1); return TRUE; }, TRUE);
    }
    const HostState before = capture_host_state();
    GuestRun first{};
    {
        DescriptorRedirect out{1, argv[4]};
        DescriptorRedirect err{2, argv[5]};
        if (!out.active() || !err.active()) {
            out.restore();
            err.restore();
            out_line("PZV_LOAD_ERROR cannot redirect the guest output");
            return 2;
        }
        first = run_guest(exe, guest_case, timeout, inventory);
    }
    log_fallbacks(guest_case, first);
    if (first.ran) {
        print_result("PZV_RESULT", first);
        out_line("PZV_FACTS refusals=" + std::to_string(first.facts.refusals_total) +
                 " exited_normally=" + (first.facts.exited_normally ? "1" : "0"));
        for (const auto& r : first.facts.refusals) {
            out_line("PZV_REFUSAL " + r.module + " | " + r.function + " | " + r.detail);
        }
        out_line("PZV_TIMES run=" + std::to_string(first.ms_run) + " teardown=" + std::to_string(first.ms_teardown) +
                 " run_facts=" + std::to_string(first.ms_facts) + " debug_output=" + std::to_string(first.ms_debug));
        // Pass 5: gate G3 instrumentation counts (the EXE's _initterm / _initterm_e, F1).
        out_line("PZV_INIT started=" + std::to_string(first.facts.initializer_tables_started) +
                 " completed=" + std::to_string(first.facts.initializer_tables_completed) +
                 " entries=" + std::to_string(first.facts.initializer_entries_run) +
                 " entry_invoked=" + (first.facts.entry_invoked ? "1" : "0"));
        if (GetEnvironmentVariableW(L"PZ_V3B_METRICS", nullptr, 0) != 0) {
            const auto sz = [](std::size_t v) {
                return v == static_cast<std::size_t>(-1) ? std::string{"SIZE_MAX"} : std::to_string(v);
            };
            out_line("PZV_METRICS samples=" + std::to_string(first.metric_samples) +
                     " sizemax=" + std::to_string(first.metric_sizemax) + " max=" + sz(first.metric_max) +
                     " after_run=" + sz(first.metric_after_run) + " after_teardown=" + sz(first.metric_after_teardown));
        }
        // Pass 4: the runtime's own debug lines (not the guest's OutputDebugString lines, which start otherwise).
        for (const auto& d : first.debug) {
            if (d.rfind("SuspendThread:", 0) == 0 || d.rfind("exit:", 0) == 0) {
                out_line("PZV_DEBUG " + d);
            }
        }
        print_inventory_records(inventory);
        if (first.status.stranded_threads != 0u && GetEnvironmentVariableW(L"PZ_V3B_STACKS", nullptr, 0) != 0) {
            dump_other_threads();
        }
        if (GetEnvironmentVariableW(L"PZ_V3B_KEEP", nullptr, 0) != 0) {
            std::error_code kec;
            std::filesystem::copy_file(inventory, std::filesystem::path{inventory} += L".first",
                                       std::filesystem::copy_options::overwrite_existing, kec);
        }
    } else {
        out_line("PZV_LOAD_ERROR " + first.failure);
    }
    print_tables("PZV_TABLES");
    check_host(before);
    if (GetEnvironmentVariableW(L"PZ_V3B_WNDMSG", nullptr, 0) != 0) {
        // Every top-level window this process still owns gets WM_USER+77 (the guest's window procedure
        // answers 0x77). Natively the guest's windows ended with its process.
        struct Ctx {
            int windows{0};
            int answered{0};
        } ctx;
        EnumWindows(
            [](HWND h, LPARAM p) -> BOOL {
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (pid == GetCurrentProcessId()) {
                    auto* c = reinterpret_cast<Ctx*>(p);
                    ++c->windows;
                    DWORD_PTR r = 0;
                    if (SendMessageTimeoutW(h, WM_USER + 77, 0, 0, SMTO_ABORTIFHUNG, 500, &r) != 0 && r == 0x77) {
                        ++c->answered;
                    }
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
        out_line("PZV_WND windows=" + std::to_string(ctx.windows) + " guest_wndproc_answered=" + std::to_string(ctx.answered));
    }
    if (ctrl_check) {
        wchar_t delay[16] = {};
        if (GetEnvironmentVariableW(L"PZ_V3B_CTRL_DELAY_MS", delay, 16) != 0) {
            Sleep(static_cast<DWORD>(std::wcstoul(delay, nullptr, 10)));
        }
        const BOOL raised = GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, 0);
        Sleep(700);
        out_line("PZV_CTRL raised=" + std::to_string(raised ? 1 : 0) + " host_handler=" + std::to_string(host_ctrl_hits.load()));
    }
    if (first.ran) {
        out_line("PZV_BEFORE");
        const GuestRun second = run_guest(exe, second_case, std::chrono::milliseconds{20000}, inventory);
        log_fallbacks(second_case, second);
        std::fflush(stdout);
        out_line("PZV_AFTER");
        if (second.ran) {
            print_result("PZV_SECOND", second);
        } else {
            out_line("PZV_SECOND failed " + second.failure);
        }
        print_tables("PZV_TABLES2");
    }
    std::error_code ec;
    std::filesystem::remove(inventory, ec);
    out_line("PZV_END");
    return first.ran ? 0 : 2;
}

int cycles_mode(int argc, wchar_t** argv) {
    if (argc < 5) {
        return 3;
    }
    const std::filesystem::path exe{argv[2]};
    const std::wstring guest_case{argv[3]};
    const int n = static_cast<int>(std::wcstol(argv[4], nullptr, 10));
    // Optional guest timeout (pass 2: guests ended by the host's timeout, cycle after cycle).
    const long timeout_ms = argc > 5 ? std::wcstol(argv[5], nullptr, 10) : 20000L;
    for (int i = 1; i <= n; ++i) {
        GuestRun g{};
        {
            DescriptorRedirect out{1, L"NUL"};
            DescriptorRedirect err{2, L"NUL"};
            g = run_guest(exe, guest_case, std::chrono::milliseconds{timeout_ms}, {});
        }
        if (!g.ran) {
            out_line("PZV_CYCLE_FAILED " + std::to_string(i) + " " + g.failure);
            return 2;
        }
        // Attribution of growth: the process heap's live and committed bytes, the number of heaps, and the
        // committed private memory outside the process heap (VirtualAlloc'd regions, other heaps' segments).
        HEAP_SUMMARY hs{};
        hs.cb = sizeof hs;
        (void)HeapSummary(GetProcessHeap(), 0, &hs);
        std::size_t committed_private = 0;
        std::size_t regions = 0;
        MEMORY_BASIC_INFORMATION mbi{};
        for (const char* p = nullptr; VirtualQuery(p, &mbi, sizeof mbi) == sizeof mbi;
             p = static_cast<const char*>(mbi.BaseAddress) + mbi.RegionSize) {
            if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE) {
                committed_private += mbi.RegionSize;
                ++regions;
            }
        }
        out_line("PZV_CYCLE " + std::to_string(i) + " private=" + std::to_string(private_bytes()) +
                 " handles=" + std::to_string(handle_count()) + " code=" + std::to_string(g.status.exit_code) +
                 " stranded=" + std::to_string(g.status.stranded_threads) + " heap_alloc=" + std::to_string(hs.cbAllocated) +
                 " heap_commit=" + std::to_string(hs.cbCommitted) + " heaps=" + std::to_string(GetProcessHeaps(0, nullptr)) +
                 " vprivate=" + std::to_string(committed_private) + " regions=" + std::to_string(regions));
    }
    out_line("PZV_END");
    return 0;
}

#if defined(PZ_V3B_GFX)
// Pass 3 (V3B-17 report): windowed guests run one after another in this process with the window provider and
// the DXGI bridge attached, the D3D12 debug layer on or off for the whole process (it is process-wide and
// irreversible, so "off" needs a fresh process). Each spec is one guest:
//   normal        --frames 3, returns after three frames
//   timeout       renders until the host's 2 s timeout ends it
//   timeout:<ms>  the same with a limit of <ms> (pass 4)
// After each teardown: the retention report, the providers' live state, handles and private bytes.
int gfx_mode(int argc, wchar_t** argv) {
    if (argc < 5) {
        return 3;
    }
    const std::filesystem::path exe{argv[2]};
    const bool debug_layer = std::wcscmp(argv[3], L"1") == 0;
    for (int i = 4; i < argc; ++i) {
        const std::wstring spec{argv[i]};
        auto windows = pz::abi::WindowProvider::create();
        if (!windows.has_value()) {
            out_line("PZV_GFX_FAILED window provider");
            return 2;
        }
        pz::abi::DxgiBridgeConfig bcfg{};
        bcfg.enable_debug_layer = debug_layer;
        auto bridge = pz::abi::DxgiBridge::create(bcfg, windows->get());
        if (!bridge.has_value()) {
            out_line("PZV_GFX_FAILED bridge");
            return 2;
        }
        pz::abi::GuestProcessConfig cfg{};
        cfg.host_package_root = exe.parent_path();
        cfg.exe_relative_path = exe.filename();
        if (spec == L"normal") {
            cfg.arguments = {L"--frames", L"3"};
            cfg.timeout = std::chrono::milliseconds{60000};
        } else if (spec.rfind(L"timeout:", 0) == 0) {
            // Pass 4: "timeout:<ms>" - a longer limit, so that a loaded machine still creates the device first.
            cfg.timeout = std::chrono::milliseconds{std::wcstoul(spec.c_str() + 8, nullptr, 10)};
        } else {
            cfg.timeout = std::chrono::milliseconds{2000};
        }
        cfg.window_mode = pz::abi::WindowMode::Headless;
        cfg.providers = {windows->get(), bridge->get()};
        auto gp = pz::abi::GuestProcess::create(std::move(cfg));
        if (!gp.has_value() || !(*gp)->load().has_value()) {
            out_line("PZV_GFX_FAILED guest");
            return 2;
        }
        const auto status = (*gp)->run();
        (*gp)->teardown();
        const pz::abi::GuestRunFacts facts = (*gp)->run_facts();
        std::string kinds;
        bool evaluated = false;
        bool complete = false;
        std::uint64_t total = 0;
        std::size_t stranded = status.has_value() ? status->stranded_threads : 0u;
        if (facts.exit.has_value()) {
            const pz::abi::HostObjectRetention& r = facts.exit->unreleased_host_objects;
            evaluated = r.evaluated;
            complete = r.d3d12_children_complete;
            total = r.total;
            for (const auto& k : r.by_kind) {
                std::string name = k.kind;
                for (char& ch : name) {
                    if (ch == ' ') ch = '_';
                }
                kinds += (kinds.empty() ? "" : ",") + name + "=" + std::to_string(k.count);
            }
        }
        out_line("PZV_GFX i=" + std::to_string(i - 3) + " spec=" + (spec == L"normal" ? "normal" : "timeout") +
                 " reason=" + (status.has_value() ? std::string(pz::abi::to_string(status->reason)) : std::string{"failed"}) +
                 " code=" + (status.has_value() ? std::to_string(status->exit_code) : std::string{"-"}) +
                 " stranded=" + std::to_string(stranded) + " evaluated=" + (evaluated ? "1" : "0") +
                 " complete=" + (complete ? "1" : "0") + " total=" + std::to_string(total) +
                 " kinds=" + (kinds.empty() ? std::string{"-"} : kinds) + " handles=" + std::to_string(handle_count()) +
                 " private=" + std::to_string(private_bytes()) +
                 " wp_live=" + std::to_string(pz::abi::WindowProvider::live_state_objects()) +
                 " br_live=" + std::to_string(pz::abi::DxgiBridge::live_state_objects()) +
                 // Pass 5: whether the guest got as far as its device before the limit (a fresh bridge per guest).
                 " devices=" + std::to_string((*bridge)->counters().devices_created) +
                 " presents=" + std::to_string((*bridge)->counters().presents));
        if (stranded != 0u) {
            // The stranded threads may still call the providers: keep them (as the gate runner does) and stop.
            (void)windows->release();
            (void)bridge->release();
            (void)gp->release();
            out_line("PZV_GFX_STOP stranded");
            break;
        }
    }
    out_line("PZV_END");
    return 0;
}
#endif

// ---- Pass 5: PZ_V3B_TERMLOG=<file> - where the host process is ended by std::terminate or an exception ----------
// (diagnoses a host crash: the guest's stdout is redirected while it runs, so this writes to its own file).
wchar_t g_termlog[MAX_PATH] = {};

void termlog_write(const std::string& s) {
    const HANDLE h = CreateFileW(g_termlog, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, s.data(), static_cast<DWORD>(s.size()), &w, nullptr);
        CloseHandle(h);
    }
}

void termlog_stack(const char* what) {
    static std::atomic<int> once{0};
    if (once.fetch_add(1) != 0) {
        return;
    }
    void* frames[48] = {};
    const USHORT n = RtlCaptureStackBackTrace(0, 48, frames, nullptr);
    std::string s = std::string{"PZV_TERM "} + what + " tid=" + std::to_string(GetCurrentThreadId()) + "\n";
    for (USHORT i = 0; i < n; ++i) {
        s += "PZV_TERMFRAME   " + name_of(reinterpret_cast<DWORD64>(frames[i])) + "\n";
    }
    termlog_write(s);
}

void install_termlog() {
    if (GetEnvironmentVariableW(L"PZ_V3B_TERMLOG", g_termlog, MAX_PATH) == 0) {
        return;
    }
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    std::set_terminate([] {  // this thread only (the runtime's terminate handler is per thread)
        termlog_stack("std::terminate");
        std::abort();
    });
    AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* ep) -> LONG {
        const DWORD code = ep->ExceptionRecord->ExceptionCode;
        if (code == 0xC0000005u || code == 0xC0000409u || code == 0xE06D7363u || code == 0xC0000374u) {
            char b[128];
            std::snprintf(b, sizeof b, "PZV_EXC tid=%lu code=0x%08lX at ", GetCurrentThreadId(), code);
            termlog_write(std::string{b} + name_of(reinterpret_cast<DWORD64>(ep->ExceptionRecord->ExceptionAddress)) + "\n");
            if (code == 0xE06D7363u) {
                termlog_stack("C++ exception raised");  // the first one only
            }
        }
        return EXCEPTION_CONTINUE_SEARCH;
    });
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    install_termlog();
    if (argc > 1 && std::wcscmp(argv[1], L"run") == 0) {
        return run_mode(argc, argv);
    }
    if (argc > 1 && std::wcscmp(argv[1], L"cycles") == 0) {
        return cycles_mode(argc, argv);
    }
#if defined(PZ_V3B_GFX)
    if (argc > 1 && std::wcscmp(argv[1], L"gfx") == 0) {
        return gfx_mode(argc, argv);
    }
#endif
    std::fprintf(stderr,
                 "usage: pz_m11_verify3b_host run <exe> <case> <out> <err> <inventory> <timeout_ms> <second_case>\n"
                 "       pz_m11_verify3b_host cycles <exe> <case> <n> [<timeout_ms>]\n");
    return 3;
}
