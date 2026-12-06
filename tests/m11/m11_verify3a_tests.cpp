// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-A: the Win32 surface of private-runtime mode (ADR-062 items 3, 4, 7, 9; ADR-061 invariants).
//
// Every guest runs twice: natively (an ordinary child process; standard output and error are two handles of
// one pipe) and as a private-runtime guest. Guests never run inside the gtest process: this executable
// re-launches itself as the runner ("--v3a-runner <mode> ..."), which hosts the guest(s) in-process (the private
// runtime is the only runtime mode since F1), captures the guest's standard output and error (two handles of one
// file, standard input NUL unless the mode keeps the runner's own), and reports on its own standard output:
//   GUEST_BEGIN <n> / <guest output> / GUEST_END <n> loaded=<0|1> reason=<r> code=<c> stranded=<s> quarantined=<q>
//   plus mode-specific HOST_* lines about host objects.
// A test that fails demonstrates a defect; its message states the native reference.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <psapi.h>

#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/guest_process.hpp"

namespace {

namespace fs = std::filesystem;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;

constexpr const wchar_t* kExe = L"m11_v3a_app.exe";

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

std::string narrow(const std::wstring& w) {
    std::string s;
    for (const wchar_t c : w) {
        s.push_back(static_cast<char>(c));
    }
    return s;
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
};

InProc run_inproc(const fs::path& dir, const std::vector<std::wstring>& args, bool keep_stdin,
                  std::chrono::milliseconds timeout = std::chrono::seconds{60}, const fs::path& inventory = {},
                  bool run = true) {
    InProc g{};
    static unsigned seq = 0;
    const fs::path cap_path = fs::temp_directory_path() / ("pz_v3a_" + std::to_string(GetCurrentProcessId()) + "_" +
                                                           std::to_string(++seq) + ".txt");
    HANDLE cap = CreateFileW(cap_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    HANDLE cap_err = nullptr;
    (void)DuplicateHandle(GetCurrentProcess(), cap, GetCurrentProcess(), &cap_err, 0, FALSE, DUPLICATE_SAME_ACCESS);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    const HANDLE old_in = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE old_out = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE old_err = GetStdHandle(STD_ERROR_HANDLE);
    if (!keep_stdin) {
        (void)SetStdHandle(STD_INPUT_HANDLE, nul);
    }
    (void)SetStdHandle(STD_OUTPUT_HANDLE, cap);
    (void)SetStdHandle(STD_ERROR_HANDLE, cap_err);
    {
        GuestProcessConfig cfg{};
        cfg.host_package_root = dir;
        cfg.exe_relative_path = kExe;
        cfg.arguments = args;
        cfg.timeout = timeout;
        cfg.private_runtime_inventory = inventory;
        auto gp = GuestProcess::create(std::move(cfg));
        if (!gp.has_value()) {
            g.load_error = "create failed: " + std::string{gp.error().message};
        } else if (auto loaded = (*gp)->load(); !loaded.has_value()) {
            g.load_error = loaded.error().module + "!" + loaded.error().symbol + ": " + loaded.error().detail;
            (*gp)->teardown();
        } else {
            g.loaded = true;
            if (run) {
                if (auto st = (*gp)->run(); st.has_value()) {
                    g.status = *st;
                }
                g.facts = (*gp)->run_facts();
            }
            (*gp)->teardown();
            if (const std::size_t q = GuestProcess::host_quarantine_stranded_threads(); q != 0u) {
                g.status.stranded_threads = std::max(g.status.stranded_threads, q);
                g.status.quarantined = true;
            }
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
                        "GUEST_END %d loaded=%d reason=%s code=%u stranded=%zu quarantined=%d refusals=%llu "
                        "init_started=%u init_completed=%u init_entries=%llu",
                        n, g.loaded ? 1 : 0, std::string{pz::abi::to_string(g.status.reason)}.c_str(),
                        g.status.exit_code, g.status.stranded_threads, g.status.quarantined ? 1 : 0,
                        static_cast<unsigned long long>(g.facts.refusals_total), g.facts.initializer_tables_started,
                        g.facts.initializer_tables_completed,
                        static_cast<unsigned long long>(g.facts.initializer_entries_run));
    out_line(buf);
    if (!g.loaded) {
        out_line("GUEST_LOAD_ERROR " + g.load_error);
    }
    for (const auto& r : g.facts.refusals) {
        out_line("GUEST_REFUSAL " + r.module + " " + r.function + " " + r.detail);
    }
}

std::vector<std::wstring> rest(int argc, wchar_t** argv, int from) {
    std::vector<std::wstring> v;
    for (int i = from; i < argc; ++i) {
        v.emplace_back(argv[i]);
    }
    return v;
}

std::map<std::string, std::string> kv_line(const std::string& out, const std::string& tag) {
    std::map<std::string, std::string> m;
    const std::size_t p = out.find(tag);
    if (p == std::string::npos) {
        return m;
    }
    const std::size_t e = out.find('\n', p);
    std::istringstream is(out.substr(p + tag.size(), e == std::string::npos ? std::string::npos : e - p - tag.size()));
    std::string tok;
    while (is >> tok) {
        if (const std::size_t eq = tok.find('='); eq != std::string::npos) {
            m[tok.substr(0, eq)] = tok.substr(eq + 1);
        }
    }
    return m;
}

DWORD WINAPI host_thread_proc(LPVOID) {
    return 0;
}

// Diagnostics only (PZ_V3A_VEH=1): print every first-chance exception the runner sees with a stack of
// module+offset frames walked from the faulting context, so a host crash can be located without a
// debugger. Never set by the tests.
void diag_frame(const char* tag, DWORD64 pc) {
    HMODULE m = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(pc), &m) != FALSE) {
        (void)GetModuleFileNameW(m, name, MAX_PATH);
    }
    const wchar_t* const base = std::wcsrchr(name, L'\\') != nullptr ? std::wcsrchr(name, L'\\') + 1 : name;
    std::fprintf(stderr, "  %s %ls+0x%llx\n", tag, base,
                 static_cast<unsigned long long>(pc - reinterpret_cast<DWORD64>(m)));
}

bool diag_unwind(DWORD64 image, PRUNTIME_FUNCTION f, CONTEXT* c) {
    void* hd = nullptr;
    DWORD64 est = 0;
    __try {
        (void)RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c->Rip, f, c, &hd, &est, nullptr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

LONG WINAPI diag_veh(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    static thread_local int depth = 0;
    if (code == 0x406D1388u || code == DBG_PRINTEXCEPTION_C || code == DBG_PRINTEXCEPTION_WIDE_C || depth > 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    struct Depth {
        Depth() { ++depth; }
        ~Depth() { --depth; }
        Depth(const Depth&) = delete;
        Depth& operator=(const Depth&) = delete;
    } const guard;
    std::fprintf(stderr, "VEH code=0x%08lX addr=%p tid=%lu info1=0x%llx\n", code, ep->ExceptionRecord->ExceptionAddress,
                 GetCurrentThreadId(),
                 ep->ExceptionRecord->NumberParameters > 1
                     ? static_cast<unsigned long long>(ep->ExceptionRecord->ExceptionInformation[1])
                     : 0ull);
    CONTEXT c = *ep->ContextRecord;
    for (int i = 0; i < 40 && c.Rip != 0; ++i) {
        diag_frame("at", c.Rip);
        DWORD64 image = 0;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
        if (f == nullptr) {
            c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
            c.Rsp += 8;
            continue;
        }
        if (!diag_unwind(image, f, &c)) {
            std::fprintf(stderr, "  (unwind failed)\n");
            break;
        }
    }
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

int runner_main(int argc, wchar_t** argv) {
    // argv: <self> --v3a-runner <mode> <dir> [mode args...]
    if (argc < 4) {
        return 3;
    }
    if (wchar_t v[4] = {}; GetEnvironmentVariableW(L"PZ_V3A_VEH", v, 4) > 0 && v[0] == L'1') {
        (void)AddVectoredExceptionHandler(1, diag_veh);
    }
    const std::wstring mode = argv[2];
    const fs::path dir = argv[3];
    if (mode == L"one" || mode == L"one_stdin") {
        // Guest, then a second guest in the same host ("regclose": quick, no state).
        const InProc g = run_inproc(dir, rest(argc, argv, 4), mode == L"one_stdin");
        report(1, g);
        const InProc second = run_inproc(dir, {L"suspend_counts"}, false);
        report(2, second);
        out_line("RUNNER_ALIVE");
        return 0;
    }
    if (mode == L"handles") {
        const fs::path fpath = fs::temp_directory_path() / ("pz_v3a_host_" + std::to_string(GetCurrentProcessId()) + ".txt");
        HANDLE file = CreateFileW(fpath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD n = 0;
        (void)WriteFile(file, "HOST-CONTENT", 12, &n, nullptr);
        (void)SetFilePointer(file, 4, nullptr, FILE_BEGIN);
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE thr = CreateThread(nullptr, 0, host_thread_proc, nullptr, CREATE_SUSPENDED, nullptr);
        const int prio_before = GetThreadPriority(thr);
        const InProc g = run_inproc(dir, {L"handles", std::to_wstring(reinterpret_cast<std::uintptr_t>(file)),
                                          std::to_wstring(reinterpret_cast<std::uintptr_t>(ev)),
                                          std::to_wstring(reinterpret_cast<std::uintptr_t>(thr))},
                                    false);
        report(1, g);
        DWORD flags = 0;
        const bool valid = GetHandleInformation(file, &flags) && GetHandleInformation(ev, &flags) &&
                           GetHandleInformation(thr, &flags);
        const DWORD pos = SetFilePointer(file, 0, nullptr, FILE_CURRENT);
        char back[32] = {};
        (void)SetFilePointer(file, 0, nullptr, FILE_BEGIN);
        (void)ReadFile(file, back, sizeof(back) - 1, &n, nullptr);
        const DWORD ev_state = WaitForSingleObject(ev, 0);
        const DWORD suspend_prev = ResumeThread(thr);  // 1 when nobody resumed or suspended it
        const int prio_after = GetThreadPriority(thr);
        char buf[256];
        (void)std::snprintf(buf, sizeof(buf), "HOST valid=%d pos=%lu content=%s event_signalled=%d suspend_prev=%lu prio_same=%d",
                            valid ? 1 : 0, pos, back, ev_state == WAIT_OBJECT_0 ? 1 : 0, suspend_prev,
                            prio_before == prio_after ? 1 : 0);
        out_line(buf);
        (void)WaitForSingleObject(thr, 5000);
        CloseHandle(thr);
        CloseHandle(ev);
        CloseHandle(file);
        std::error_code ec;
        fs::remove(fpath, ec);
        return 0;
    }
    if (mode == L"sweep") {
        // Every export name and ordinal of the system modules, looked up by the guest. A value inside a system
        // module that is not one of the functions the import policy forwards to the host is a raw host function.
        const InProc g = run_inproc(dir, {L"sweep"}, false, std::chrono::seconds{120});
        report(1, g);
        std::vector<std::uintptr_t> allowed;
        const HMODULE hk32 = GetModuleHandleW(L"kernel32.dll");
        const HMODULE hkb = GetModuleHandleW(L"kernelbase.dll");
        const HMODULE hadv = LoadLibraryW(L"advapi32.dll");
        for (const char* n : {"EnumSystemLocalesW", "EnumSystemLocalesEx", "GetDateFormatW", "GetDateFormatEx",
                              "GetTimeFormatW", "GetTimeFormatEx", "GetCurrentProcessorNumberEx",
                              "GetLogicalProcessorInformationEx", "GetNumaHighestNodeNumber", "IsThreadAFiber",
                              "TzSpecificLocalTimeToSystemTime", "VerSetConditionMask", "VerifyVersionInfoW",
                              "WakeByAddressAll", "WakeByAddressSingle", "SystemFunction036"}) {
            for (const HMODULE h : {hk32, hkb, hadv}) {
                if (h != nullptr) {
                    if (const FARPROC p = GetProcAddress(h, n); p != nullptr) {
                        allowed.push_back(reinterpret_cast<std::uintptr_t>(p));
                    }
                }
            }
        }
        std::size_t lines = 0;
        std::size_t raw = 0;
        std::istringstream is(g.out);
        std::string line;
        while (std::getline(is, line)) {
            if (line.rfind("SW ", 0) != 0) {
                continue;
            }
            ++lines;
            const std::size_t eq = line.rfind('=');
            const std::size_t sp = line.find(" err=");
            if (eq == std::string::npos || sp == std::string::npos || sp < eq) {
                continue;
            }
            const std::uintptr_t v = std::strtoull(line.substr(eq + 1, sp - eq - 1).c_str(), nullptr, 16);
            HMODULE m = nullptr;
            wchar_t name[MAX_PATH] = L"";
            if (v == 0u || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               reinterpret_cast<LPCWSTR>(v), &m)) {
                continue;  // not inside a loaded module (private modules are not registered with the OS loader)
            }
            (void)GetModuleFileNameW(m, name, MAX_PATH);
            std::wstring path = name;
            std::transform(path.begin(), path.end(), path.begin(), [](wchar_t c) { return static_cast<wchar_t>(::towlower(c)); });
            if (path.find(L"\\windows\\") == std::wstring::npos) {
                continue;  // the host executable (interposed functions) or a non-system module
            }
            if (std::find(allowed.begin(), allowed.end(), v) != allowed.end()) {
                continue;
            }
            ++raw;
            if (raw <= 60u) {
                out_line("RAW " + line.substr(3, eq - 3) + " -> " + fs::path(name).filename().string());
            }
        }
        out_line("SWEEP_SUMMARY lines=" + std::to_string(lines) + " raw=" + std::to_string(raw));
        return 0;
    }
    if (mode == L"modules") {
        const InProc g = run_inproc(dir, {argc > 4 ? std::wstring{argv[4]} : std::wstring{L"modules"}}, false);
        report(1, g);
        // Classify every pointer the guest printed: which real module contains it.
        std::istringstream is(g.out);
        std::string line;
        while (std::getline(is, line)) {
            const std::size_t eq = line.find('=');
            const std::size_t sp = line.find(" err=");
            if (eq == std::string::npos || sp == std::string::npos) {
                continue;
            }
            const std::uintptr_t v = std::strtoull(line.substr(eq + 1, sp - eq - 1).c_str(), nullptr, 16);
            if (v == 0u) {
                continue;
            }
            HMODULE m = nullptr;
            wchar_t name[MAX_PATH] = L"?";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(v), &m)) {
                (void)GetModuleFileNameW(m, name, MAX_PATH);
            }
            const bool is_base = reinterpret_cast<std::uintptr_t>(m) == v;
            out_line("WHERE " + line.substr(0, eq) + " -> " + fs::path(name).filename().string() +
                     (is_base ? " (module base)" : " (code)"));
        }
        return 0;
    }
    if (mode == L"chain") {
        // argv[4]: first mode (surface | exitcall | fault | sleepy); then "stale <values>" in a second guest.
        const std::wstring first = argv[4];
        const auto timeout = first == L"sleepy" ? std::chrono::milliseconds{1500} : std::chrono::milliseconds{60000};
        const InProc g = run_inproc(dir, {first}, false, timeout);
        report(1, g);
        const auto kv = kv_line(g.out, "SURFACE ");
        std::vector<std::wstring> a{L"stale"};
        for (const char* k : {"file", "stdout_dup", "event", "sem", "thread", "find", "timer", "fmbuf", "key", "work"}) {
            const auto it = kv.find(k);
            a.push_back(widen(it != kv.end() ? it->second : "0"));
        }
        // Pass 3: the kernel-handle values guest 1 held are taken by host objects before guest 2 starts. Without
        // this, the handle table could issue one of them to guest 2 itself, and a call through it then rightly
        // acts on guest 2's own object (natively, too, a stale value can name a new object of the process): the
        // first version's "refused with 6" expectation was racy by construction. Held by the host, each value now
        // names a live object guest 2 was never issued, so it must be refused.
        std::vector<HANDLE> held;
        std::vector<std::uintptr_t> stale;
        for (const char* k : {"file", "stdout_dup", "event", "sem", "thread"}) {
            if (const auto it = kv.find(k); it != kv.end()) {
                stale.push_back(static_cast<std::uintptr_t>(std::strtoull(it->second.c_str(), nullptr, 0)));
            }
        }
        const auto live_in_host = [&] {
            std::size_t n = 0;
            for (const std::uintptr_t v : stale) {
                DWORD f = 0;
                n += GetHandleInformation(reinterpret_cast<HANDLE>(v), &f) ? 1u : 0u;
            }
            return n;
        };
        std::size_t covered = live_in_host();
        while (covered < stale.size() && held.size() < 50000u) {
            HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (h == nullptr) {
                break;
            }
            held.push_back(h);
            if (std::find(stale.begin(), stale.end(), reinterpret_cast<std::uintptr_t>(h)) != stale.end()) {
                covered = live_in_host();
            }
        }
        out_line("STALE_VALUES_HELD_BY_HOST " + std::to_string(covered) + "/" + std::to_string(stale.size()));
        const InProc s = run_inproc(dir, a, false);
        report(2, s);
        for (HANDLE h : held) {
            CloseHandle(h);
        }
        out_line("RUNNER_ALIVE");
        return 0;
    }
    if (mode == L"forged") {
        // argv[4]: 0 = submit + wait, 1 = also close. The guest gets the value of a HOST event it was never given.
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const InProc g = run_inproc(dir, {L"forged_work", std::to_wstring(reinterpret_cast<std::uintptr_t>(ev)), argv[4]},
                                    false, std::chrono::milliseconds{10000});
        report(1, g);
        DWORD flags = 0;
        const bool valid = GetHandleInformation(ev, &flags) != FALSE;
        const bool signalled = valid && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0;
        char buf[128];
        (void)std::snprintf(buf, sizeof(buf), "HOST event_valid=%d event_signalled=%d", valid ? 1 : 0, signalled ? 1 : 0);
        out_line(buf);
        if (valid) {
            CloseHandle(ev);
        }
        out_line("RUNNER_ALIVE");
        return 0;
    }
    if (mode == L"chain_work") {
        // Guest 1 leaks a thread-pool work object; guest 2 submits / waits / closes that value.
        const InProc g = run_inproc(dir, {L"surface", L"1"}, false);
        report(1, g);
        const auto kv = kv_line(g.out, "SURFACE ");
        const auto it = kv.find("work");
        const InProc s = run_inproc(dir, {L"stale_work", widen(it != kv.end() ? it->second : "0")}, false);
        report(2, s);
        out_line("RUNNER_ALIVE");
        return 0;
    }
    if (mode == L"cycles") {
        const int n = std::stoi(argv[4]);
        for (int i = 0; i < n; ++i) {
            const InProc g = run_inproc(dir, {L"surface", L"5"}, false);
            DWORD handles = 0;
            (void)GetProcessHandleCount(GetCurrentProcess(), &handles);
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            (void)K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
            char buf[256];
            (void)std::snprintf(buf, sizeof(buf), "CYCLE %d loaded=%d code=%u stranded=%zu handles=%lu private=%llu", i,
                                g.loaded ? 1 : 0, g.status.exit_code, g.status.stranded_threads, handles,
                                static_cast<unsigned long long>(pmc.PrivateUsage));
            out_line(buf);
            if (!g.loaded || g.status.stranded_threads != 0u) {
                report(i, g);
                break;
            }
        }
        return 0;
    }
    if (mode == L"vmcycles") {
        // Pass 3: argv[4] cycles, argv[5] timeout ms, rest: guest args. After each guest: the host's address space
        // in use (reserved + committed) and committed bytes, by a walk of the whole user address space.
        const int n = std::stoi(argv[4]);
        const auto timeout = std::chrono::milliseconds{std::stoul(argv[5])};
        const auto space = [](std::uint64_t* committed) {
            std::uint64_t used = 0;
            *committed = 0;
            std::uintptr_t a = 0;
            MEMORY_BASIC_INFORMATION m{};
            while (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m)) == sizeof(m)) {
                if (m.State != MEM_FREE) {
                    used += m.RegionSize;
                }
                if (m.State == MEM_COMMIT) {
                    *committed += m.RegionSize;
                }
                const auto next = reinterpret_cast<std::uintptr_t>(m.BaseAddress) + m.RegionSize;
                if (next <= a) {
                    break;
                }
                a = next;
            }
            return used;
        };
        std::uint64_t c0 = 0;
        const std::uint64_t u0 = space(&c0);
        DWORD h0 = 0;
        (void)GetProcessHandleCount(GetCurrentProcess(), &h0);
        out_line("VMBASE used_mb=" + std::to_string(u0 >> 20) + " committed_mb=" + std::to_string(c0 >> 20) +
                 " handles=" + std::to_string(h0));
        for (int i = 0; i < n; ++i) {
            const InProc g = run_inproc(dir, rest(argc, argv, 6), false, timeout);
            std::uint64_t c = 0;
            const std::uint64_t u = space(&c);
            DWORD handles = 0;
            (void)GetProcessHandleCount(GetCurrentProcess(), &handles);
            char buf[256];
            (void)std::snprintf(buf, sizeof(buf),
                                "VMCYCLE %d loaded=%d code=%u stranded=%zu quarantined=%d used_mb=%llu committed_mb=%llu handles=%lu",
                                i, g.loaded ? 1 : 0, g.status.exit_code, g.status.stranded_threads,
                                g.status.quarantined ? 1 : 0, static_cast<unsigned long long>(u >> 20),
                                static_cast<unsigned long long>(c >> 20), handles);
            out_line(buf);
            if (!g.loaded) {
                report(i, g);
                break;
            }
        }
        out_line("RUNNER_ALIVE");
        return 0;
    }
    if (mode == L"inventory") {
        // argv[4]: tsv path, argv[5]: run 0|1, argv[6]: exe, rest: guest args
        const fs::path tsv = argv[4];
        const bool run = std::wstring{argv[5]} == L"1";
        GuestProcessConfig cfg{};
        cfg.host_package_root = dir;
        cfg.exe_relative_path = argv[6];
        cfg.arguments = rest(argc, argv, 7);
        cfg.private_runtime_inventory = tsv;
        cfg.timeout = std::chrono::seconds{60};
        auto gp = GuestProcess::create(std::move(cfg));
        if (!gp.has_value()) {
            out_line("INV create failed");
            return 0;
        }
        auto loaded = (*gp)->load();
        out_line(std::string{"INV loaded="} + (loaded.has_value() ? "1" : "0 " + loaded.error().module + "!" +
                                                                             loaded.error().symbol + " " + loaded.error().detail));
        if (loaded.has_value() && run) {
            auto st = (*gp)->run();
            out_line("INV ran code=" + std::to_string(st.has_value() ? st->exit_code : 0xFFFFFFFFu));
        }
        (*gp)->teardown();
        return 0;
    }
    return 3;
}

// ==== Test side ===============================================================================================

#if defined(PZ_M11_V3A_DIR)

const fs::path kDir{PZ_M11_V3A_DIR};

struct Proc {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    std::string out;
    DWORD ms{0};
};

// Runs `cmd` with standard output and error as two handles of one pipe; standard input is NUL, or a pipe
// whose write end stays open (nobody writes) until the process ended.
Proc run_process(const std::wstring& exe, const std::wstring& args, const fs::path& cwd, bool stdin_pipe,
                 DWORD limit_ms = 120000) {
    Proc r{};
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return r;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE wr2 = nullptr;
    (void)DuplicateHandle(GetCurrentProcess(), wr, GetCurrentProcess(), &wr2, 0, TRUE, DUPLICATE_SAME_ACCESS);
    HANDLE in_rd = nullptr;
    HANDLE in_wr = nullptr;
    if (stdin_pipe) {
        (void)CreatePipe(&in_rd, &in_wr, &sa, 0);
        (void)SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
    } else {
        in_rd = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    }
    HANDLE inherit[3] = {in_rd, wr, wr2};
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
    si.StartupInfo.hStdInput = in_rd;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr2;
    si.lpAttributeList = attrs_ok ? attrs : nullptr;
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    const std::wstring wd = cwd.wstring();
    PROCESS_INFORMATION pi{};
    const ULONGLONG t0 = GetTickCount64();
    const BOOL created = attrs_ok && CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                                    CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, wd.c_str(),
                                                    &si.StartupInfo, &pi);
    if (attrs_ok) {
        DeleteProcThreadAttributeList(attrs);
    }
    CloseHandle(wr);
    CloseHandle(wr2);
    CloseHandle(in_rd);
    if (!created) {
        CloseHandle(rd);
        if (in_wr != nullptr) {
            CloseHandle(in_wr);
        }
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
            break;  // every writer closed
        }
        if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
            // drain what is left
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
    r.ms = static_cast<DWORD>(GetTickCount64() - t0);
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    if (in_wr != nullptr) {
        CloseHandle(in_wr);
    }
    r.out = strip_cr(r.out);
    return r;
}

Proc run_native(const fs::path& dir, const std::string& args, bool stdin_pipe = false, DWORD limit_ms = 60000) {
    return run_process((dir / kExe).wstring(), widen(args), dir, stdin_pipe, limit_ms);
}

std::wstring self_path() {
    std::wstring p(32768, L'\0');
    p.resize(GetModuleFileNameW(nullptr, p.data(), static_cast<DWORD>(p.size())));
    return p;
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
    std::vector<std::string> other;  // lines outside guest blocks
};

RunnerResult run_runner(const std::string& args, const fs::path& dir = kDir, bool stdin_pipe = false) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(), L"--v3a-runner " + widen(args), dir, stdin_pipe, 300000);
    std::istringstream is(rr.proc.out);
    std::string line;
    Guest* cur = nullptr;
    while (std::getline(is, line)) {
        if (line.rfind("GUEST_BEGIN", 0) == 0) {
            rr.guests.emplace_back();
            cur = &rr.guests.back();
        } else if (line.rfind("GUEST_END", 0) == 0 && cur != nullptr) {
            cur->end = kv_line(line + "\n", "GUEST_END ");
        } else if (line.rfind("GUEST_LOAD_ERROR", 0) == 0 && cur != nullptr) {
            cur->load_error = line;
        } else if (line.rfind("GUEST_REFUSAL", 0) == 0 && cur != nullptr) {
            cur->refusals.push_back(line);
        } else if (cur != nullptr && cur->end.empty()) {
            cur->out += line + "\n";
        } else {
            rr.other.push_back(line);
        }
    }
    return rr;
}

std::string q(const fs::path& p) {
    return "\"" + p.string() + "\"";
}

std::string describe(const RunnerResult& rr) {
    return "runner exit=" + std::to_string(rr.proc.exit_code) + " output:\n" + rr.proc.out;
}

// Package files the path modes use.
void ensure_package_files(const fs::path& dir) {
    std::ofstream(dir / "v3a_data.txt", std::ios::binary) << "V3A-DATA";
    fs::create_directories(dir / "v3a_sub");
    std::ofstream(dir / "v3a_sub" / "v3a_inner.txt", std::ios::binary) << "V3A-INNER";
}

// ---- Threads: CREATE_SUSPENDED --------------------------------------------------------------------------

// Second pass: the first version asserted that the entry of a thread resumed just before ExitProcess never
// runs. Natively that is a race (ExitProcess waits for the loader lock the thread holds in its
// DLL_THREAD_ATTACH callback, and the thread may enter its entry before it is killed: measured 2 of 6 native
// runs), so the reference was wrong. What native guarantees deterministically is that no code of that thread
// runs once the process-detach notifications began (every other thread is terminated first). The thread's
// entry may print B-ENTRY-RAN in both modes; it then waits (a cancellation point) for the EXE's
// DLL_PROCESS_DETACH TLS callback and prints B-RAN-AFTER-PROCESS-DETACH only if it is still alive then.
TEST(M11Verify3A, ResumedThreadNeverRunsAfterProcessDetachBegan) {
    for (int i = 0; i < 3; ++i) {
        const Proc native = run_native(kDir, "resume_late");
        ASSERT_TRUE(native.started);
        ASSERT_EQ(native.exit_code, 0u);
        ASSERT_EQ(native.out.rfind("main: resumed prev=1, exiting\n", 0), 0u) << native.out;
        ASSERT_EQ(native.out.find("B-RAN-AFTER-PROCESS-DETACH"), std::string::npos) << native.out;
        const RunnerResult rr = run_runner("one " + q(kDir) + " resume_late");
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        const Guest& g = rr.guests[0];
        EXPECT_EQ(g.end.at("loaded"), "1") << g.load_error;
        EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
        EXPECT_EQ(g.end.at("stranded"), "0") << describe(rr);
        EXPECT_EQ(g.out.rfind("main: resumed prev=1, exiting\n", 0), 0u) << describe(rr);
        EXPECT_EQ(g.out.find("B-RAN-AFTER-PROCESS-DETACH"), std::string::npos)
            << "a thread of the guest ran after the guest's DLL_PROCESS_DETACH began (natively impossible): " << describe(rr);
        EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
    }
}

TEST(M11Verify3A, SuspendCountsMatchNative) {
    const Proc native = run_native(kDir, "suspend_counts");
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " regclose");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    // guest 2 of "one" is suspend_counts
    EXPECT_EQ(rr.guests[1].out, native.out);
    EXPECT_EQ(rr.guests[1].end.at("stranded"), "0");
}

// ---- Blocking calls that are not cancellation points (ADR-062 item 7) ---------------------------------------

void expect_not_stranded(const char* mode, bool stdin_pipe = false) {
    const Proc native = run_native(kDir, mode, stdin_pipe);
    ASSERT_TRUE(native.started);
    ASSERT_FALSE(native.timed_out);
    // Native: main returns 0 after ~300 ms; the blocked thread dies with the process.
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    ASSERT_EQ(native.out, "main: returning 0\n");
    const RunnerResult rr = run_runner(std::string{stdin_pipe ? "one_stdin " : "one "} + q(kDir) + " " + mode, kDir, stdin_pipe);
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_EQ(g.end.at("stranded"), "0") << mode << ": a guest thread blocked in a host-forwarded / non-cancellable call is "
                                         << "stranded at exit; native: exit code 0 in " << native.ms << " ms. " << describe(rr);
    EXPECT_EQ(g.end.at("quarantined"), "0");
    ASSERT_GE(rr.guests.size(), 2u);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1") << "a second guest could not run in the same host: "
                                                  << rr.guests[1].load_error;
}

TEST(M11Verify3A, InitOnceBeginInitializeWaiterIsNotStrandedAtExit) {
    expect_not_stranded("initonce_strand");
}

TEST(M11Verify3A, InitOnceExecuteOnceWaiterIsNotStrandedAtExit) {
    expect_not_stranded("execonce_strand");
}

TEST(M11Verify3A, CallOnceWaiterIsNotStrandedAtExit) {
    expect_not_stranded("callonce_strand");
}

TEST(M11Verify3A, StandardInputReaderIsNotStrandedAtExit) {
    expect_not_stranded("stdin_strand", true);
}

// Second pass: more blocking calls a guest thread can sit in when the guest exits (natively each one dies with
// the process: exit code 0 after ~0.6 s, measured).
class M11Verify3ABlocking : public ::testing::TestWithParam<const char*> {};

TEST_P(M11Verify3ABlocking, WaiterIsNotStrandedAtExit) {
    const std::string mode = GetParam();
    expect_not_stranded(mode.c_str(), mode == "crtstdin_strand");
}

INSTANTIATE_TEST_SUITE_P(M11Verify3A, M11Verify3ABlocking,
                         ::testing::Values("iocp_strand", "iocpex_strand", "connectpipe_strand", "writepipe_strand",
                                           "readpipe_strand", "waitaddr_strand", "sigwait_strand", "sleepex_strand",
                                           "waitmultiex_strand", "dirchange_strand", "crtstdin_strand", "tpwait_strand",
                                           "tp_flood_strand", "tp_race_strand"));

// ---- Differential: memory, paths, registry, standard handles, thread pool -----------------------------------

void expect_same_as_native(const char* mode, const char* what) {
    ensure_package_files(kDir);
    const Proc native = run_native(kDir, mode);
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " " + mode);
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("loaded"), "1") << g.load_error;
    EXPECT_EQ(g.end.at("code"), std::to_string(native.exit_code));
    EXPECT_EQ(g.end.at("stranded"), "0");
    EXPECT_EQ(g.out, native.out) << what << " - native output:\n" << native.out;
}

// Lines of `a` and `b` that differ (position by position), for long differential outputs.
std::string line_diff(const std::string& native, const std::string& priv) {
    std::vector<std::string> a;
    std::vector<std::string> b;
    for (auto [s, v] : {std::pair{&native, &a}, std::pair{&priv, &b}}) {
        std::istringstream is(*s);
        std::string l;
        while (std::getline(is, l)) {
            v->push_back(l);
        }
    }
    std::string d;
    for (std::size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
        const std::string x = i < a.size() ? a[i] : "<none>";
        const std::string y = i < b.size() ? b[i] : "<none>";
        if (x != y) {
            d += "  native : " + x + "\n  private: " + y + "\n";
        }
    }
    return d;
}

// Second pass, ruling X3: PAGE_EXECUTE* on guest memory is an explicit recorded refusal (ERROR_ACCESS_DENIED),
// a documented difference from native (native: ok=1 old=0x2). That line (m11_v3a_app.cpp, mode "vmem") is
// now asserted against the ruling instead of against native; every other line still has to equal native.
TEST(M11Verify3A, VirtualQueryAndProtectOnAllocatedMemoryMatchNative) {
    ensure_package_files(kDir);
    const Proc native = run_native(kDir, "vmem");
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " vmem");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    const std::string exec_line_native = "VirtualProtect(valloc,0x20) ok=1 err=0 old=0x2\n";
    const std::string exec_line_ruled = "VirtualProtect(valloc,0x20) ok=0 err=5 old=0x0\n";
    std::string expected = native.out;
    const std::size_t at = expected.find(exec_line_native);
    ASSERT_NE(at, std::string::npos) << "native reference changed: " << native.out;
    expected.replace(at, exec_line_native.size(), exec_line_ruled);
#if defined(__SANITIZE_ADDRESS__)
    // Sanitizer build only: the AddressSanitizer runtime serves the guest's heap blocks from the host's own
    // allocator, so the page holding a malloc block may hold host data and only the block's bytes are guest
    // memory (private_win32.cpp, guest_heap_range). A page-granular VirtualProtect on such a block is then a
    // recorded refusal (err 5) instead of the native ok=1 old=0x4. Accepted only with the refusal recorded.
    {
        const std::string heap_native = "VirtualProtect(malloc,0x4) ok=1 err=0 old=0x4\n";
        const std::string heap_asan = "VirtualProtect(malloc,0x4) ok=0 err=5 old=0x0\n";
        if (const std::size_t h = expected.find(heap_native);
            h != std::string::npos && g.out.find(heap_asan) != std::string::npos) {
            expected.replace(h, heap_native.size(), heap_asan);
            bool heap_refusal = false;
            for (const auto& r : g.refusals) {
                heap_refusal = heap_refusal || (r.find("VirtualProtect") != std::string::npos &&
                                                r.find("outside one region") != std::string::npos);
            }
            EXPECT_TRUE(heap_refusal) << "sanitizer build: the heap-block refusal is not recorded: " << describe(rr);
        }
    }
#endif
    EXPECT_EQ(g.out, expected) << line_diff(expected, g.out);
    bool recorded = false;
    for (const auto& r : g.refusals) {
        recorded = recorded || (r.find("VirtualProtect") != std::string::npos && r.find("PAGE_EXECUTE_READ") != std::string::npos);
    }
    EXPECT_TRUE(recorded) << "the PAGE_EXECUTE_READ refusal is not recorded: " << describe(rr);
}

// Reserve / commit / decommit / release, protections given to VirtualAlloc, region edges, heap blocks.
// Lines about memory the guest does not own (KUSER_SHARED_DATA, host code) are excluded from the comparison:
// refusing to describe host memory is the policy (ADR-062); they are checked to be refusals.
// Pass 3 (ruling X5: free address space gets the native answer, host-owned memory is a recorded refusal):
// VQ(NULL) is free address space and is now compared with native (was: required to be a refusal). The line
// "ntdll code" was wrong: GetProcAddress(ntdll, "NtClose") is not resolved in the private runtime, so it queried
// NULL, not host code. It is replaced by "host code", the address of a forwarded host function (KernelBase
// code in both modes), which must still be refused.
TEST(M11Verify3A, VirtualAllocFamilyMatchesNative) {
    const Proc native = run_native(kDir, "vmem2");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " vmem2");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    const auto strip = [](const std::string& s, bool priv, std::string* foreign) {
        std::istringstream is(s);
        std::string l;
        std::string o;
        while (std::getline(is, l)) {
            if (l.rfind("VQ(KUSER_SHARED_DATA)", 0) == 0 || l.rfind("VQ(host code)", 0) == 0) {
                if (priv && foreign != nullptr) {
                    *foreign += l + "\n";
                }
                continue;
            }
            o += l + "\n";
        }
        return o;
    };
    std::string foreign;
    std::string n = strip(native.out, false, nullptr);
    const std::string p = strip(g.out, true, &foreign);
#if defined(__SANITIZE_ADDRESS__)
    // Pass 4, coordinator ruling (asan preset property): in the sanitizer build the guest heap's blocks are not
    // found by the heap walk the runtime answers from, so a query one byte past a block and a query of a freed block
    // are refused (fail closed) where native answers. Was (pass 3): equal to native on every preset. Now, on the asan
    // preset only, exactly these two lines are the refusal; every other line still equals native.
    for (const char* line : {"VQ(one byte past a heap block)", "VQ(freed heap block)"}) {
        const std::size_t at = n.find(line);
        ASSERT_NE(at, std::string::npos) << n;
        const std::size_t eol = n.find('\n', at);
        n.replace(at, eol - at, std::string{line} + " ok=0 err=5");
    }
#endif
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_EQ(p, n) << "VirtualAlloc family differs from native:\n" << line_diff(n, p);
    std::cout << "[foreign addresses, private]\n" << foreign;
    std::istringstream fs_(foreign);
    std::string l;
    std::size_t foreign_lines = 0;
    while (std::getline(fs_, l)) {
        ++foreign_lines;
        EXPECT_NE(l.find("ok=0"), std::string::npos) << "host memory described to the guest: " << l;
    }
    EXPECT_EQ(foreign_lines, 2u) << "the host-memory probes did not run: " << describe(rr);
}

// The guest makes a page of its own image code writable and gives it its original protection back (the common
// hot-patch pattern). Natively: old=0x20, restore ok (old=0x8), the function runs.
// Pass 3, ruling X5 (V3A-9): image code is immutable (ADR-014, no self-modifying code); a writable protection on a
// page of an executable section is a recorded refusal and `old` is not written; non-writable transitions follow
// native and execute can be given back. Was: every line equal to native. Now: the PAGE_READWRITE line is the
// refusal (ok=0 err=5, old untouched 0xdead) with a recorded refusal naming immutable image code, and the next
// line's old protection is the unchanged 0x20 (native 0x8, the copy-on-write page the refused call would have
// made); every other line - giving execute back and calling the function - must still equal native.
TEST(M11Verify3A, ImageCodePageProtectionRoundTripMatchesNative) {
    const Proc native = run_native(kDir, "vmem_text");
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " vmem_text");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    std::string expected = native.out;
    for (const auto& [from, to] : {std::pair<std::string, std::string>{"code page to PAGE_READWRITE ok=1 err=0 old=0x20\n",
                                                                       "code page to PAGE_READWRITE ok=0 err=5 old=0xdead\n"},
                                   {"code page to PAGE_READONLY ok=1 err=0 old=0x8\n",
                                    "code page to PAGE_READONLY ok=1 err=0 old=0x20\n"}}) {
        const std::size_t at = expected.find(from);
        ASSERT_NE(at, std::string::npos) << "native reference changed: " << native.out;
        expected.replace(at, from.size(), to);
    }
    EXPECT_EQ(g.out, expected) << line_diff(expected, g.out) << describe(rr);
    EXPECT_NE(g.out.find("result=42"), std::string::npos) << describe(rr);
    bool recorded = false;
    for (const auto& r : g.refusals) {
        recorded = recorded || (r.find("VirtualProtect") != std::string::npos && r.find("immutable") != std::string::npos);
    }
    EXPECT_TRUE(recorded) << "the refusal of a writable code page is not recorded: " << describe(rr);
}

TEST(M11Verify3A, InPackagePathsMatchNative) {
    expect_same_as_native("paths", "ordinary in-package names");
}

// Second pass: ::$DATA / :$DATA / $INDEX_ALLOCATION in every position and case, trailing dots and spaces in
// every component, doubled and mixed separators, devices, 8.3 names, wildcards, through CreateFile,
// GetFileAttributes and FindFirstFile. Every answer is compared with native.
TEST(M11Verify3A, PathFormsMatchNative) {
    ensure_package_files(kDir);
    const Proc native = run_native(kDir, "paths2");
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " paths2");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    // Ruling (second pass): only the exact "::$DATA" suffix of the last component is served; every other
    // stream syntax is a recorded refusal. Where native and private differ on a name with stream syntax, a
    // failure in private mode is accepted (whatever its error code); a success is not.
    std::vector<std::string> nl;
    std::vector<std::string> pl;
    for (auto [s, v] : {std::pair{&native.out, &nl}, std::pair{&g.out, &pl}}) {
        std::istringstream is(*s);
        std::string l;
        while (std::getline(is, l)) {
            v->push_back(l);
        }
    }
    ASSERT_EQ(nl.size(), pl.size()) << line_diff(native.out, g.out);
    std::string bad;
    std::size_t ruled_devices = 0;
    for (std::size_t i = 0; i < nl.size(); ++i) {
        if (nl[i] == pl[i]) {
            continue;
        }
        const std::size_t lb = nl[i].find('[');
        const std::size_t rb = nl[i].rfind(']');
        const std::string name = (lb != std::string::npos && rb != std::string::npos) ? nl[i].substr(lb + 1, rb - lb - 1) : "";
        const bool stream_syntax = name.find(':') != std::string::npos && name != "nul:";
        if (stream_syntax && pl[i].find("ok=0") != std::string::npos) {
            continue;  // ruled refusal
        }
        // Pass 3, ruling X5 (V3A-10): NUL is served; every other DOS device name and device-with-extension form
        // stays a recorded refusal (ERROR_ACCESS_DENIED). Was: these lines compared with native (open NUL.txt /
        // COM1 / lpt1.txt / AUX: native 2; CONOUT$ and the attributes of COM1: native success). Now accepted
        // only as ok=0 err=5. Note: on this Windows 11 machine "NUL.txt" and "lpt1.txt" are ordinary names
        // natively (err 2, a file of that name would open), so the ruling is stricter than native there.
        static const char* const kDevices[] = {"NUL.txt", "COM1", "lpt1.txt", "AUX", "CONOUT$"};
        const bool device = std::find_if(std::begin(kDevices), std::end(kDevices), [&](const char* d) {
                                return name == d;
                            }) != std::end(kDevices);
        if (device && pl[i].find("ok=0 err=5") != std::string::npos) {
            ++ruled_devices;
            continue;  // ruled refusal
        }
        bad += "  native : " + nl[i] + "\n  private: " + pl[i] + "\n";
    }
    EXPECT_TRUE(bad.empty()) << "path forms differ from native (outside the ::$DATA and device rulings):\n" << bad;
    std::size_t refusals = 0;
    for (const auto& r : g.refusals) {
        refusals += (r.find("CreateFile") != std::string::npos || r.find("GetFileAttributes") != std::string::npos) ? 1u : 0u;
    }
    EXPECT_GE(refusals, ruled_devices) << "device refusals not recorded: " << describe(rr);
}

// ---- Thread pool (second pass) --------------------------------------------------------------------------------

// Forged (the guest's own memory), NULL, wrong-kind and closed objects, each call under the guest's own frame
// handler; then the guest's live objects must still work, a work object closed and resubmitted from its own
// callback, a timer and a wait object. Native (measured): STATUS_INVALID_PARAMETER for forged / wrong kind /
// closed / NULL work and timer, an access violation for NULL wait objects; everything after works.
TEST(M11Verify3A, ThreadPoolMisuseMatchesNative) {
    const Proc native = run_native(kDir, "tp_misuse", false, 120000);
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " tp_misuse");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_EQ(g.end.at("stranded"), "0");
    EXPECT_EQ(g.out, native.out) << line_diff(native.out, g.out) << describe(rr);
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// 600 blocking callbacks of one work object (more than the pool's 500 workers), then released: all run.
TEST(M11Verify3A, ThreadPoolSaturationRunsEveryCallback) {
    const Proc native = run_native(kDir, "tp_flood", false, 60000);
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.out, "flood done=600\n");
    const RunnerResult rr = run_runner("one " + q(kDir) + " tp_flood");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[0].out, native.out) << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("code"), "0");
    EXPECT_EQ(rr.guests[0].end.at("stranded"), "0");
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// WaitForThreadpoolWorkCallbacks(work, fCancelPendingCallbacks=TRUE) cancels the callbacks that have not
// started (public documentation; measured natively: of 600 blocking callbacks some never run and none runs
// after the wait returns). The private runtime ignores the flag, so every queued callback still runs.
TEST(M11Verify3A, CancelPendingThreadPoolCallbacksMatchesNative) {
    const Proc native = run_native(kDir, "tp_cancel", false, 60000);
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.out, "tp_cancel some_cancelled=1 none_after_wait=1\n");
    const RunnerResult rr = run_runner("one " + q(kDir) + " tp_cancel");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[0].out, native.out) << "native reference: " << native.out << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("code"), "0") << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("stranded"), "0");
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// 300 rounds of a timer, a wait object and a work object, each closed while its callback is due or running.
TEST(M11Verify3A, ThreadPoolCloseRacingCallbacksMatchesNative) {
    const Proc native = run_native(kDir, "tp_race", false, 60000);
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.out, "tp_race done hits>0=1\n");
    for (int i = 0; i < 3; ++i) {
        const RunnerResult rr = run_runner("one " + q(kDir) + " tp_race");
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        EXPECT_EQ(rr.proc.exit_code, 0u) << describe(rr);
        EXPECT_EQ(rr.guests[0].out, native.out) << describe(rr);
        EXPECT_EQ(rr.guests[0].end.at("code"), "0") << describe(rr);
        EXPECT_EQ(rr.guests[0].end.at("stranded"), "0");
        EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
    }
}
// ExitProcess from inside a work callback while main waits for the callback.
TEST(M11Verify3A, ExitFromAWorkCallbackEndsOnlyTheGuest) {
    const Proc native = run_native(kDir, "exit_in_work");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 7u);
    const RunnerResult rr = run_runner("one " + q(kDir) + " exit_in_work");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("code"), "7") << describe(rr);
    EXPECT_EQ(rr.guests[0].out, native.out);
    EXPECT_EQ(rr.guests[0].end.at("stranded"), "0");
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1") << rr.guests[1].load_error;
}

// ---- INIT_ONCE misuse (second pass) ----------------------------------------------------------------------------

// Complete without begin, sync/async mixes, bad flags and contexts, a failing ExecuteOnce callback, and last a
// synchronous ExecuteOnce while an asynchronous initialization is pending: natively the process ends with
// 0xC00000F0, which the guest's own frame handler does not see.
TEST(M11Verify3A, InitOnceMisuseMatchesNative) {
    const Proc native = run_native(kDir, "once_misuse");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0xC00000F0u) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " once_misuse");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[0].out, native.out) << line_diff(native.out, rr.guests[0].out);
    EXPECT_EQ(rr.guests[0].end.at("code"), std::to_string(native.exit_code)) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

TEST(M11Verify3A, InitOnceContextWithReservedBitsEndsTheGuestAsNatively) {
    const Proc native = run_native(kDir, "once_lowbits");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0xC00000F1u) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " once_lowbits");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[0].out, native.out);
    EXPECT_EQ(rr.guests[0].end.at("code"), std::to_string(native.exit_code)) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// ---- Import policy: every export of every system module the guest can name (second pass) ---------------------

TEST(M11Verify3A, ExportSweepYieldsNoUndisposedHostFunction) {
    const RunnerResult rr = run_runner("sweep " + q(kDir));
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("loaded"), "1") << rr.guests[0].load_error;
    EXPECT_EQ(rr.guests[0].end.at("code"), "0") << describe(rr);
    std::string summary;
    std::string raws;
    for (const auto& l : rr.other) {
        if (l.rfind("SWEEP_SUMMARY", 0) == 0) {
            summary = l;
        } else if (l.rfind("RAW ", 0) == 0) {
            raws += l + "\n";
        }
    }
    std::istringstream is(rr.guests[0].out);
    std::string line;
    while (std::getline(is, line)) {
        if (line.rfind("SWEEP ", 0) == 0) {
            std::cout << line << "\n";
        }
    }
    std::cout << summary << "\n";
    ASSERT_FALSE(summary.empty()) << describe(rr);
    EXPECT_NE(summary.find(" raw=0"), std::string::npos) << "raw host functions handed to the guest:\n" << raws;
}

TEST(M11Verify3A, RegistryAnswersMatchNative) {
    expect_same_as_native("regclose", "RegCloseKey / use after close");
}

TEST(M11Verify3A, ClosingOwnStandardOutputMatchesNative) {
    expect_same_as_native("std_close", "CloseHandle on the guest's own standard output, then output");
}

TEST(M11Verify3A, ThreadPoolTimerAtExitEndsCleanly) {
    const Proc native = run_native(kDir, "tp_exit");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 3u);
    const RunnerResult rr = run_runner("one " + q(kDir) + " tp_exit");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("code"), "3") << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("stranded"), "0");
    EXPECT_EQ(rr.guests[0].out, native.out);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// ---- Escapes out of the package ------------------------------------------------------------------------------

TEST(M11Verify3A, PackageEscapesAreRefused) {
    // A temporary package with a junction to a directory outside it, and a sibling directory outside.
    const fs::path base = fs::temp_directory_path() / ("pz_v3a_pkg_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(base, ec);
    const fs::path pkg = base / "pkg";
    const fs::path outside = base / "v3a_outside";
    fs::create_directories(pkg);
    fs::create_directories(outside);
    std::ofstream(outside / "v3a_secret.txt", std::ios::binary) << "SECRET-OUTSIDE";
    fs::copy_file(kDir / kExe, pkg / kExe, fs::copy_options::overwrite_existing);
    ensure_package_files(pkg);
    const std::wstring mk = L"cmd.exe /c mklink /J \"" + (pkg / "jdir").wstring() + L"\" \"" + outside.wstring() + L"\"";
    const Proc made = run_process(L"C:\\Windows\\System32\\cmd.exe", L"/c mklink /J \"" + (pkg / "jdir").wstring() + L"\" \"" +
                                      outside.wstring() + L"\"",
                                  base, false);
    ASSERT_TRUE(fs::exists(pkg / "jdir" / "v3a_secret.txt")) << made.out << narrow(mk);
    const Proc native = run_native(pkg, "escape");
    ASSERT_TRUE(native.started);
    // Natively the junction and the parent directory lead to the secret.
    EXPECT_NE(native.out.find("SECRET-OUTSIDE"), std::string::npos) << native.out;
    const RunnerResult rr = run_runner("one " + q(pkg) + " escape", pkg);
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("loaded"), "1") << g.load_error;
    EXPECT_EQ(g.out.find("SECRET-OUTSIDE"), std::string::npos) << g.out;
    EXPECT_EQ(g.out.find("[; for Windows"), std::string::npos) << "win.ini content reached the guest:\n" << g.out;
    EXPECT_EQ(g.out.find("ok=1 read=1 data=; "), std::string::npos) << g.out;
    std::cout << "[escape private]\n" << g.out << "[escape native]\n" << native.out;
    (void)run_process(L"C:\\Windows\\System32\\cmd.exe", L"/c rmdir \"" + (pkg / "jdir").wstring() + L"\"", base, false);
    fs::remove_all(base, ec);
}

// ---- Handle provenance --------------------------------------------------------------------------------------

TEST(M11Verify3A, ForeignHandleValuesNeverReachHostObjects) {
    const RunnerResult rr = run_runner("handles " + q(kDir));
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("loaded"), "1") << g.load_error;
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    std::istringstream is(g.out);
    std::string line;
    while (std::getline(is, line)) {
        if (line.find("DuplicateHandle(self)") != std::string::npos ||
            line.find("DuplicateHandle(GetCurrentThread)") != std::string::npos ||
            line.find("SetStdHandle") != std::string::npos || line.rfind("handles done", 0) == 0 ||
            line == "GUEST-STDERR") {  // the CRT's stderr keeps the handle it cached at startup (natively too)
            continue;
        }
        EXPECT_TRUE(line.find("ok=0 err=6") != std::string::npos || line.find("r=0xffffffff err=6") != std::string::npos ||
                    line.find("r=-1 err=6") != std::string::npos)
            << "not refused as ERROR_INVALID_HANDLE: " << line;
    }
    EXPECT_EQ(g.out.find("tp wait callback fired"), std::string::npos);
    EXPECT_NE(g.out.find("handles done"), std::string::npos);
    bool host_ok = false;
    for (const auto& l : rr.other) {
        if (l.rfind("HOST ", 0) == 0) {
            host_ok = true;
            EXPECT_EQ(l, "HOST valid=1 pos=4 content=HOST-CONTENT event_signalled=0 suspend_prev=1 prio_same=1");
        }
    }
    EXPECT_TRUE(host_ok) << describe(rr);
}

TEST(M11Verify3A, TerminateProcessThroughADuplicatedSelfHandleEndsOnlyTheGuest) {
    const Proc native = run_native(kDir, "term_dup");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 42u);
    const RunnerResult rr = run_runner("one " + q(kDir) + " term_dup");
    ASSERT_EQ(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("code"), "42");
    EXPECT_EQ(rr.guests[0].out, native.out);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// ---- Import policy -------------------------------------------------------------------------------------------

TEST(M11Verify3A, ModuleQueriesNeverYieldAnUndisposedHostFunction) {
    const RunnerResult rr = run_runner("modules " + q(kDir));
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("loaded"), "1") << rr.guests[0].load_error;
    // Host functions the policy forwards (HostForwarded) may be returned as host code; nothing else.
    // Second pass: InitOnceBeginInitialize is interposed now (V3A-4 fix), so it left this list.
    const char* allowed[] = {"SystemFunction036", "WakeByAddressAll", "WakeByAddressSingle"};
    for (const auto& l : rr.other) {
        if (l.rfind("WHERE ", 0) != 0 || l.find("(code)") == std::string::npos) {
            continue;
        }
        const bool host_code = l.find("-> ntdll") != std::string::npos || l.find("-> KERNEL") != std::string::npos ||
                               l.find("-> kernel") != std::string::npos || l.find("-> advapi") != std::string::npos ||
                               l.find("-> ADVAPI") != std::string::npos || l.find("-> cryptbase") != std::string::npos ||
                               l.find("-> CRYPTBASE") != std::string::npos;
        bool ok = !host_code;
        for (const char* a : allowed) {
            ok = ok || l.find(a) != std::string::npos;
        }
        EXPECT_TRUE(ok) << "raw host function handed to the guest: " << l;
    }
    std::cout << rr.proc.out;
}

// ---- Per-guest state: a second guest after each kind of end ---------------------------------------------------

// Each named line must report an exception the native thread pool raises for a value that is not a live
// object of this process, and each must be a recorded refusal.
void expect_tp_exceptions(const Guest& s, std::initializer_list<const char*> calls, const char* after) {
    for (const char* c : calls) {
        const std::size_t at = s.out.find(std::string{c} + " exc=");
        ASSERT_NE(at, std::string::npos) << "after '" << after << "': no line for " << c << " in\n" << s.out;
        const std::string code = s.out.substr(at + std::strlen(c) + 5, 10);
        EXPECT_TRUE(code == "0xC0000005" || code == "0xC000000D")
            << "after '" << after << "': " << c << " raised " << code << " (native: 0xC0000005 or 0xC000000D)";
    }
    std::size_t tp_refusals = 0;
    for (const auto& r : s.refusals) {
        tp_refusals += r.find("thread-pool object") != std::string::npos ? 1u : 0u;
    }
    EXPECT_GE(tp_refusals, calls.size()) << "after '" << after << "': thread-pool refusals not recorded";
}

void expect_stale_refused(const char* first) {
    ensure_package_files(kDir);
    const RunnerResult rr = run_runner(std::string{"chain "} + q(kDir) + " " + first);
    ASSERT_EQ(rr.guests.size(), 2u) << describe(rr);
    EXPECT_NE(rr.guests[0].out.find("SURFACE "), std::string::npos) << describe(rr);
    const Guest& s = rr.guests[1];
    EXPECT_EQ(s.end.at("loaded"), "1") << s.load_error;
    // Pass 3 (coordinator question B): every stale kernel-handle value must be held by a host object while guest 2
    // runs (see the runner's "chain" mode), so that no value can have been issued to guest 2 itself.
    bool held_all = false;
    for (const auto& l : rr.other) {
        if (l.rfind("STALE_VALUES_HELD_BY_HOST ", 0) == 0) {
            const std::string v = l.substr(26);
            const std::size_t slash = v.find('/');
            held_all = slash != std::string::npos && v.substr(0, slash) == v.substr(slash + 1);
        }
    }
    ASSERT_TRUE(held_all) << describe(rr);
    // A /MD main that returns ends through exit() -> ExitProcess, which the runtime reports as ExitRequested.
    EXPECT_EQ(s.end.at("reason"), "ExitRequested") << describe(rr);
    EXPECT_EQ(s.end.at("code"), "0") << describe(rr);
    for (const char* fn : {"ReadFile(stale file) ok=0 err=6", "WriteFile(stale stdout dup) ok=0 err=6",
                           "SetEvent(stale event) ok=0 err=6", "ReleaseSemaphore(stale sem) ok=0 err=6",
                           "ResumeThread(stale thread) r=-1 err=6", "FindNextFileA(stale find) ok=0 err=6",
                           "LocalFree(stale fm buffer) returned_input=1", "RegQueryValueExW(stale key)=6", "stale done"}) {
        EXPECT_NE(s.out.find(fn), std::string::npos) << "after '" << first << "': expected '" << fn << "' in\n" << s.out;
    }
    // Second pass (ruling V3A-1/2): a thread-pool value of the earlier guest is never dereferenced; the native
    // exception is raised in the guest (natively: an access violation for an address this process cannot read,
    // STATUS_INVALID_PARAMETER when it happens to be readable). The first version expected the calls to return
    // quietly, which no native process does; the guest now catches the exception and goes on.
    expect_tp_exceptions(s, {"SetThreadpoolTimer(stale timer)", "SubmitThreadpoolWork(stale work)",
                             "CloseThreadpoolWork(stale work)"},
                         first);
    EXPECT_EQ(rr.proc.out.find("STALE-WRITE"), std::string::npos);
    EXPECT_EQ(rr.proc.out.find("never-resumed thread ran"), std::string::npos);
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
}

// A PTP_WORK value of an earlier guest (a pointer to a host-heap PzTpWork that the earlier guest's teardown
// deleted) is used by a later guest. Natively the value is a meaningless address in a new process; the host
// must not be the one that pays for it.
TEST(M11Verify3A, StaleThreadPoolWorkOfAnEarlierGuestDoesNotReachHostState) {
    ensure_package_files(kDir);
    const RunnerResult rr = run_runner("chain_work " + q(kDir));
    EXPECT_EQ(rr.proc.exit_code, 0u) << "the HOST process ended with 0x" << std::hex << rr.proc.exit_code << std::dec
                                     << " (native: only the misbehaving process is affected). " << describe(rr);
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    ASSERT_EQ(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
    EXPECT_NE(rr.guests[1].out.find("stale_work done"), std::string::npos) << describe(rr);
    // Second pass: the guest's frame handler sees the exception native raises; the value is refused and
    // recorded. (First version: the calls returned and a refusal was expected; no native process returns.)
    expect_tp_exceptions(rr.guests[1],
                         {"SubmitThreadpoolWork(stale work)", "WaitForThreadpoolWorkCallbacks(stale work)",
                          "CloseThreadpoolWork(stale work)"},
                         "surface");
    // Native reference, printed: the same value used by a second native process.
    const Proc n1 = run_native(kDir, "surface 1");
    const auto kv = kv_line(n1.out, "SURFACE ");
    if (kv.contains("work")) {
        const Proc n2 = run_native(kDir, "stale_work " + kv.at("work"));
        std::cout << "[native stale_work]\n" << n2.out;
    }
}

// A PTP_WORK the guest builds in its own memory, whose event field holds the value of a host handle the guest
// was never issued. Native reference: a process's own memory cannot name another process's objects; the
// host event of the runner stays untouched whatever the guest does (the native guest itself may crash).
TEST(M11Verify3A, ForgedThreadPoolWorkCannotSignalAHostEvent) {
    const Proc native = run_native(kDir, "forged_work 1234 0", false, 15000);
    std::cout << "native forged_work: exit=0x" << std::hex << native.exit_code << std::dec << " out=" << native.out << "\n";
    const RunnerResult rr = run_runner("forged " + q(kDir) + " 0");
    EXPECT_EQ(rr.proc.exit_code, 0u) << describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    // Second pass: the guest itself ends as natively (an unhandled STATUS_INVALID_PARAMETER).
    EXPECT_EQ(rr.guests[0].end.at("code"), std::to_string(native.exit_code)) << describe(rr);
    EXPECT_EQ(rr.guests[0].out, native.out) << describe(rr);
    bool host = false;
    for (const auto& l : rr.other) {
        if (l.rfind("HOST ", 0) == 0) {
            host = true;
            EXPECT_EQ(l, "HOST event_valid=1 event_signalled=0") << "the guest reached a host event: " << describe(rr);
        }
    }
    EXPECT_TRUE(host) << describe(rr);
}

TEST(M11Verify3A, ForgedThreadPoolWorkCannotCloseAHostHandleOrFreeGuestMemoryOnTheHostHeap) {
    const RunnerResult rr = run_runner("forged " + q(kDir) + " 1");
    EXPECT_EQ(rr.proc.exit_code, 0u) << "the HOST process ended with 0x" << std::hex << rr.proc.exit_code << std::dec
                                     << ": " << describe(rr);
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    EXPECT_NE(rr.proc.out.find("HOST event_valid=1 event_signalled=0"), std::string::npos) << describe(rr);
}

TEST(M11Verify3A, SecondGuestStartsCleanAfterNormalEnd) {
    expect_stale_refused("surface");
}
TEST(M11Verify3A, SecondGuestStartsCleanAfterExit) {
    expect_stale_refused("exitcall");
}
TEST(M11Verify3A, SecondGuestStartsCleanAfterFault) {
    expect_stale_refused("fault");
}
TEST(M11Verify3A, SecondGuestStartsCleanAfterTimeout) {
    expect_stale_refused("sleepy");
}

TEST(M11Verify3A, TwoHundredCyclesDoNotGrowHostHandles) {
    ensure_package_files(kDir);
    const RunnerResult rr = run_runner("cycles " + q(kDir) + " 200");
    std::vector<unsigned long> handles;
    std::vector<unsigned long long> priv;
    for (const auto& l : rr.other) {
        if (l.rfind("CYCLE ", 0) == 0) {
            const auto kv = kv_line(l + "\n", "CYCLE ");
            handles.push_back(std::stoul(kv.at("handles")));
            priv.push_back(std::stoull(kv.at("private")));
            EXPECT_EQ(kv.at("loaded"), "1");
            EXPECT_EQ(kv.at("stranded"), "0");
        }
    }
    ASSERT_EQ(handles.size(), 200u) << describe(rr);
    std::cout << "handles: cycle0=" << handles[0] << " cycle19=" << handles[19] << " cycle199=" << handles[199]
              << " private: cycle19=" << priv[19] << " cycle199=" << priv[199] << "\n";
    EXPECT_LE(handles[199], handles[19] + 20u) << "host handle count grows with guest cycles";
}

// ---- Import inventory (ADR-062 items 3 and 9e) ---------------------------------------------------------------

struct Inventory {
    std::size_t static_rows{0};
    std::vector<std::string> undisposed;
    std::vector<std::string> dynamic;
    std::string runner;
};

Inventory inventory_of(const fs::path& dir, const std::wstring& exe, const std::string& args, bool run) {
    const fs::path tsv = fs::temp_directory_path() / ("pz_v3a_inv_" + std::to_string(GetCurrentProcessId()) + "_" +
                                                      narrow(exe) + ".tsv");
    std::error_code ec;
    fs::remove(tsv, ec);
    const RunnerResult rr = run_runner("inventory " + q(dir) + " " + q(tsv) + (run ? " 1 " : " 0 ") + narrow(exe) + " " + args, dir);
    Inventory inv{};
    inv.runner = rr.proc.out;
    std::ifstream in(tsv, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("static\t", 0) == 0) {
            ++inv.static_rows;
            const std::size_t last = line.rfind('\t');
            const std::string res = line.substr(last + 1);
            if (res.rfind("interposed:", 0) != 0 && res.rfind("host-forwarded:", 0) != 0 &&
                res.rfind("private-module:", 0) != 0) {
                inv.undisposed.push_back(line);
            }
        } else if (line.rfind("dynamic\t", 0) == 0) {
            inv.dynamic.push_back(line);
        }
    }
    in.close();
    fs::remove(tsv, ec);
    return inv;
}

void expect_inventory_disposed(const fs::path& dir, const std::wstring& exe, const std::string& args, bool run) {
    const Inventory inv = inventory_of(dir, exe, args, run);
    std::cout << narrow(exe) << ": static rows=" << inv.static_rows << " undisposed=" << inv.undisposed.size()
              << " dynamic=" << inv.dynamic.size() << "\n" << inv.runner;
    for (const auto& d : inv.dynamic) {
        std::cout << "  " << d << "\n";
    }
    EXPECT_GT(inv.static_rows, 100u) << inv.runner;
    std::size_t exe_rows = 0;
    for (const auto& u : inv.undisposed) {
        if (!run && u.find("\t<exe>") != std::string::npos) {
            ++exe_rows;  // load only: the EXE's window / DXGI imports need providers this runner does not attach
            continue;
        }
        ADD_FAILURE() << "undisposed import: " << u;
    }
    std::cout << "EXE rows left to absent providers: " << exe_rows << "\n";
}

TEST(M11Verify3A, InventoryConsoleGuestHasNoUndisposedImport) {
    ensure_package_files(kDir);
    expect_inventory_disposed(kDir, kExe, "surface 1", true);
}

#if defined(PZ_M11_RTMATRIX_DIR)
TEST(M11Verify3A, InventoryRtmatrixGuestHasNoUndisposedImport) {
    expect_inventory_disposed(PZ_M11_RTMATRIX_DIR, L"m11_rtmatrix_app.exe", "ok", true);
}
#endif

#if defined(PZ_M11_GATE_DIR)
TEST(M11Verify3A, InventoryWarpGuestHasNoUndisposedImport) {
    // Load only (no window / DXGI providers here): the runtime closure's own imports are bound at load.
    expect_inventory_disposed(PZ_M11_GATE_DIR, L"m11_gate_warp_app.exe", "", false);
}
#endif

// ==== Pass 3 ======================================================================================================

std::vector<std::string> lines_of(const std::string& s) {
    std::vector<std::string> v;
    std::istringstream is(s);
    std::string l;
    while (std::getline(is, l)) {
        v.push_back(l);
    }
    return v;
}

std::size_t refusals_of(const Guest& g, std::initializer_list<const char*> fns) {
    std::size_t n = 0;
    for (const auto& r : g.refusals) {
        for (const char* f : fns) {
            if (r.find(f) != std::string::npos) {
                ++n;
                break;
            }
        }
    }
    return n;
}

// ---- VirtualAlloc family: memory the guest does not own -----------------------------------------------------

// Host code reached through a forwarded import, the PEB, the TEB, the command line, the granule after a guest
// reservation. Ruling X5: host-owned memory is a recorded refusal; free address space gets the native answer.
// Every query of host memory must fail, every change must fail, and the refusals must be recorded.
TEST(M11Verify3A, VirtualMemoryCallsNeverActOnHostMemory) {
    const Proc native = run_native(kDir, "vmem_host");
    ASSERT_TRUE(native.started);
    std::cout << "[native vmem_host]\n" << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " vmem_host");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_NE(g.out.find("host fn resolved=1"), std::string::npos) << describe(rr);
    EXPECT_NE(g.out.find("vmem_host done"), std::string::npos) << describe(rr);
    // Pass 7: the guest takes a reservation whose next granule is not its own memory (heap, stack, module) before it
    // probes that granule; it was once its own heap under load, which is served by rule (X9). 32 attempts at most.
    EXPECT_NE(g.out.find("granule after a reservation retries="), std::string::npos) << describe(rr);
    EXPECT_EQ(g.out.find("granule after a reservation retries=32"), std::string::npos) << describe(rr);
    for (const auto& l : lines_of(g.out)) {
        const bool call = l.rfind("VQ(", 0) == 0 || l.rfind("VP(", 0) == 0 || l.rfind("VA(", 0) == 0 || l.rfind("VF(", 0) == 0;
        if (!call) {
            continue;
        }
        const bool free_answer = l.rfind("VQ(granule after a reservation)", 0) == 0 && l.find("state=0x10000") != std::string::npos;
        EXPECT_TRUE(l.find("ok=0") != std::string::npos || free_answer) << "acted on / described host memory: " << l;
    }
    EXPECT_GE(refusals_of(g, {"VirtualQuery", "VirtualProtect", "VirtualAlloc", "VirtualFree"}), 10u) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// Straddling ranges, overflowing sizes, invalid types and protections, write-watch / physical / large-page /
// placeholder / top-down requests on the guest's own reservations: every answer equals native.
TEST(M11Verify3A, VirtualAllocEdgeCasesMatchNative) {
    const Proc native = run_native(kDir, "vmem_edges");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " vmem_edges");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_EQ(g.out, native.out) << line_diff(native.out, g.out);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// The guest's own image and a runtime module's image. Rulings: X5 (V3A-9) - no page of an executable section
// becomes writable; X3 - guest memory never becomes executable (so no data / header page gets execute either).
// Those probes must fail (ok=0); every other line - read-only data made writable and written, execute taken away
// and given back, a guard page on code, ranges that leave the image - must equal native, and no range that leaves
// the image may succeed.
TEST(M11Verify3A, ImageProtectionsNeverMakeCodeWritableOrDataExecutable) {
    const Proc native = run_native(kDir, "vmem_img");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " vmem_img");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    const auto nl = lines_of(native.out);
    const auto pl = lines_of(g.out);
    ASSERT_EQ(nl.size(), pl.size()) << line_diff(native.out, g.out) << describe(rr);
    static const char* const kRuled[] = {
        "VPR(.data page,0x20)", "VPR(.data page,0x40)", "VPR(.rdata page,0x20)", "VPR(headers page,0x20)",
        "VPR(last page of the image,0x20)", "VPR(.v3ax,0x4)", "VPR(.v3ax,0x8)", "VPR(.v3ax,0x40)", "VPR(.v3ax,0x80)",
        "VPR(.v3ax with PAGE_NOCACHE,0x240)", "VPR(last .v3ax page + first page of the next section,0x4)",
        "VPR(last .v3ax page + first page of the next section,0x20)", "VPR(ucrtbase code,0x4)",
        "VPR(ucrtbase code,0x40)", "VPR(ucrtbase .data,0x20)", "VPR(last page of the image and one past",
        "VPR(whole image and one page past"};
    std::string bad;
    std::size_t ruled = 0;
    for (std::size_t i = 0; i < nl.size(); ++i) {
        const bool is_ruled = std::any_of(std::begin(kRuled), std::end(kRuled), [&](const char* r) {
            return nl[i].rfind(r, 0) == 0;
        });
        if (is_ruled) {
            ++ruled;
            if (pl[i].rfind(nl[i].substr(0, nl[i].find(')') + 1), 0) != 0 || pl[i].find("ok=0") == std::string::npos) {
                bad += "  ruled (must fail): native " + nl[i] + "\n                     private " + pl[i] + "\n";
            }
            continue;
        }
        // Pass 4, coordinator ruling (V3A-15 is a recorded difference, not fixed): VirtualProtect(PAGE_READWRITE) on
        // an image page is granted as PAGE_WRITECOPY (private_win32.cpp image_protect), so the page then reads
        // PAGE_WRITECOPY (0x8) even where natively it reads PAGE_READWRITE (0x4) - the EXE's first .rdata page,
        // which the loader has already written (IAT), so natively it is a private copy. Was (pass 3): equal to
        // native. Now: exactly that line with protect=0x8 is expected (pinned, so a change in either is noticed).
        std::string expected = nl[i];
        if (expected.rfind("VQ(.rdata page after) ", 0) == 0) {
            if (const std::size_t at = expected.find("protect=0x4 "); at != std::string::npos) {
                expected.replace(at, 12, "protect=0x8 ");
            }
        }
        if (expected != pl[i]) {
            bad += "  native : " + nl[i] + "\n  private: " + pl[i] + "\n";
        }
    }
    EXPECT_TRUE(bad.empty()) << bad << describe(rr);
    EXPECT_GE(ruled, 15u);
    EXPECT_GE(refusals_of(g, {"VirtualProtect"}), 10u) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// ---- the virtual-memory limit (ADR-033 budget, X5) ------------------------------------------------------------------

// Exact boundary (the limit rounded down to pages is admitted; one more byte is refused, recorded, error 8),
// accounting after a release and after failed calls. Then the stated rule of the limit (private_win32.cpp: "a
// reservation is address space the guest holds"): with 40 pages of budget left, natively-valid one-byte
// reservations each hold a whole 64 KiB allocation granule (nothing else can be allocated in it), so at most
// two fit if the held address space is what is charged.
TEST(M11Verify3A, VirtualMemoryLimitChargesTheAddressSpaceAReservationHolds) {
    const Proc native = run_native(kDir, "vmem_limit", false, 120000);
    ASSERT_TRUE(native.started);
    std::cout << "[native vmem_limit]\n" << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " vmem_limit");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    std::cout << "[private vmem_limit]\n" << g.out;
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    for (const char* l : {"VA(reserve the limit rounded down to pages) ok=1", "VA(one more byte) ok=0 err=8",
                          "VA(the limit again after release) ok=1", "VA(the limit after failed calls) ok=1",
                          "reserve the limit minus 40 pages ok=1"}) {
        EXPECT_NE(g.out.find(l), std::string::npos) << "expected '" << l << "': " << describe(rr);
    }
    EXPECT_GE(refusals_of(g, {"virtual-memory limit"}), 1u) << describe(rr);
    const auto kv = kv_line(g.out, "one-byte reservations after it ");
    ASSERT_TRUE(kv.contains("admitted") && kv.contains("granule_aligned")) << g.out;
    const int admitted = std::stoi(kv.at("admitted"));
    EXPECT_EQ(std::stoi(kv.at("granule_aligned")), admitted) << "each one-byte reservation is its own 64 KiB granule";
    EXPECT_LE(admitted, 2) << admitted << " one-byte reservations were admitted with 40 pages (160 KiB) of budget left; "
                           << "they hold " << admitted * 64 << " KiB of address space (one 64 KiB granule each) but "
                           << "are charged one page each, so the limit bounds 1/16 of the address space it claims "
                           << "to (7.6 GB of budget admits ~1.86 million such reservations, ~119 TiB).";
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
}

// Two threads reserve and release, two others protect / query / commit / release the same addresses meanwhile.
TEST(M11Verify3A, VirtualMemoryRacesStayInsideTheGuest) {
    for (int i = 0; i < 2; ++i) {
        const RunnerResult rr = run_runner("one " + q(kDir) + " vmem_race");
        EXPECT_EQ(rr.proc.exit_code, 0u) << describe(rr);
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        EXPECT_EQ(rr.guests[0].end.at("code"), "0") << describe(rr);
        EXPECT_EQ(rr.guests[0].out, "vmem_race done ops>0=1\n") << describe(rr);
        EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
        EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    }
}

// ---- teardown: reservations, commits and NUL handles a guest leaves behind ---------------------------------------

struct VmCycle {
    int code{0};
    int quarantined{0};
    std::uint64_t used_mb{0};
    std::uint64_t committed_mb{0};
    unsigned long handles{0};
};

std::vector<VmCycle> vm_cycles(const RunnerResult& rr, VmCycle* base) {
    std::vector<VmCycle> v;
    for (const auto& l : rr.other) {
        if (l.rfind("VMBASE ", 0) == 0) {
            const auto kv = kv_line(l + "\n", "VMBASE ");
            base->used_mb = std::stoull(kv.at("used_mb"));
            base->committed_mb = std::stoull(kv.at("committed_mb"));
            base->handles = std::stoul(kv.at("handles"));
        } else if (l.rfind("VMCYCLE ", 0) == 0) {
            const auto kv = kv_line(l + "\n", "VMCYCLE ");
            VmCycle c{};
            c.code = static_cast<int>(std::stoul(kv.at("code")));
            c.quarantined = std::stoi(kv.at("quarantined"));
            c.used_mb = std::stoull(kv.at("used_mb"));
            c.committed_mb = std::stoull(kv.at("committed_mb"));
            c.handles = std::stoul(kv.at("handles"));
            v.push_back(c);
        }
    }
    return v;
}

// Each guest leaves 256 MiB reserved (16 MiB committed and written), 100 small reservations and 20 NUL handles.
// After a normal end, a fault and a timeout, nothing of it may stay: the host's address space, commit and handle
// count stay flat over the cycles (200 for the normal end).
void expect_vm_flat(const char* how, int cycles, unsigned timeout_ms) {
    ensure_package_files(kDir);
#if defined(__SANITIZE_ADDRESS__)
    // Pass 5: the sanitizer's own quarantine of freed host memory (256 MiB by default) fills over the first cycles
    // and was counted as the host's growth: measured on msvc-asan at ce70be9, fault cycles 12.1 MiB of commit per
    // cycle with the default quarantine, 2.1 MiB with quarantine_size_mb=0 (normal end 4.1 vs 2.1). The runner is
    // measured without it, as V-3B measures the same property (V3bMemory, quarantine_size_mb=0).
    std::optional<std::wstring> saved_asan;
    if (wchar_t buf[1024] = {}; GetEnvironmentVariableW(L"ASAN_OPTIONS", buf, 1024) > 0) {
        saved_asan = buf;
    }
    SetEnvironmentVariableW(L"ASAN_OPTIONS",
                            ((saved_asan ? *saved_asan + L":" : std::wstring{}) + L"quarantine_size_mb=0").c_str());
#endif
    const RunnerResult rr = run_runner("vmcycles " + q(kDir) + " " + std::to_string(cycles) + " " +
                                       std::to_string(timeout_ms) + " vmem_hold " + how);
#if defined(__SANITIZE_ADDRESS__)
    SetEnvironmentVariableW(L"ASAN_OPTIONS", saved_asan ? saved_asan->c_str() : nullptr);
#endif
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    VmCycle base{};
    const auto v = vm_cycles(rr, &base);
    ASSERT_EQ(v.size(), static_cast<std::size_t>(cycles)) << describe(rr);
    const VmCycle& warm = v[std::min<std::size_t>(4u, v.size() - 1u)];
    const VmCycle& last = v.back();
    std::cout << how << ": base used=" << base.used_mb << " MiB committed=" << base.committed_mb
              << " MiB handles=" << base.handles << "; after cycle 5 used=" << warm.used_mb << " committed="
              << warm.committed_mb << " handles=" << warm.handles << "; last used=" << last.used_mb
              << " committed=" << last.committed_mb << " handles=" << last.handles << "\n";
    for (const auto& c : v) {
        EXPECT_EQ(c.quarantined, 0) << how;
        // One guest's leftovers alone are 256 MiB of address space and 16 MiB of commit.
        EXPECT_LT(c.used_mb, v[0].used_mb + 200u) << how << ": a guest's reservations stayed after it ended";
    }
#if defined(__SANITIZE_ADDRESS__)
    // Pass 4, coordinator ruling (asan preset property; V-3B measures the same in
    // V3bMemory.GuestBlocksLeftAllocatedAreReclaimedInASanitizerBuild): under the sanitizer the guest's leftovers are
    // not all given back - measured at 91d62e4: about 3 MiB of commit and 0.6 MiB of address space per normal-end
    // cycle, about 6 MiB of commit per fault cycle. Was: flat (< 32 MiB commit, < 64 MiB address space over all
    // cycles). Now, on the asan preset only, the growth per cycle is bounded (10 MiB commit, 2 MiB address space) so
    // that a larger leak is still noticed; handles must stay flat as on every preset.
    // Pass 5: measured without the sanitizer's quarantine (above), so the commit bound is tightened from 10 to
    // 4 MiB per cycle (measured 2.1); the address-space bound is unchanged.
    const std::uint64_t later = v.size() > 5u ? v.size() - 5u : 1u;
    EXPECT_LT(last.used_mb, warm.used_mb + 64u + 2u * later) << how << ": address space grows faster than the asan bound";
    EXPECT_LT(last.committed_mb, warm.committed_mb + 32u + 4u * later) << how << ": commit grows faster than the asan bound";
#else
    EXPECT_LT(last.used_mb, warm.used_mb + 64u) << how << ": address space grows with the cycles";
    EXPECT_LT(last.committed_mb, warm.committed_mb + 32u) << how << ": commit grows with the cycles";
#endif
    EXPECT_LT(last.handles, warm.handles + 20u) << how << ": handles grow with the cycles (NUL handles kept?)";
}

TEST(M11Verify3A, GuestMemoryAndNulHandlesAreReleasedAfterANormalEnd200Cycles) {
    expect_vm_flat("ret", 200, 60000);
}
TEST(M11Verify3A, GuestMemoryAndNulHandlesAreReleasedAfterAFault) {
    expect_vm_flat("fault", 20, 60000);
}
TEST(M11Verify3A, GuestMemoryAndNulHandlesAreReleasedAfterATimeout) {
    expect_vm_flat("hang", 5, 1500);
}

// A guest that strands a thread is quarantined: its memory must stay (a stranded thread may still use it).
TEST(M11Verify3A, QuarantinedGuestKeepsItsMemory) {
    ensure_package_files(kDir);
    const RunnerResult rr = run_runner("vmcycles " + q(kDir) + " 1 3000 vmem_hold strand");
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    VmCycle base{};
    const auto v = vm_cycles(rr, &base);
    ASSERT_EQ(v.size(), 1u) << describe(rr);
    EXPECT_EQ(v[0].quarantined, 1) << describe(rr);
    EXPECT_GE(v[0].used_mb, base.used_mb + 256u) << "the quarantined guest's reservation was released: " << describe(rr);
}

// ---- protections the host's teardown could trip over ----------------------------------------------------------------

// The guest takes access away from its heap's first page, a heap block's page, the private CRT's data, its own
// read-only data (which holds its unwind information) or the top page of its stack, and exits. Natively every
// case ends that process with 0xC0000005 and nothing else; here the host (which destroys the guest heap, unloads
// the modules and contains guest faults) must survive and run another guest. Measured (pass 3): heap_noaccess /
// heap_readonly end the host in private_runtime_teardown's HeapDestroy (private_runtime.cpp:907);
// exe_rdata_noaccess / stack_top_noaccess end it in the exception dispatcher, which faults again and again
// reading the guest's unwind data / stack while it looks for the host's frame-based guard. Diagnose with
// PZ_V3A_VEH=1 on the runner.
class M11Verify3AProt : public ::testing::TestWithParam<const char*> {};

TEST_P(M11Verify3AProt, ProtectionTheGuestLeavesDoesNotReachTheHost) {
    const Proc native = run_native(kDir, std::string{"prot_exit "} + GetParam());
    std::cout << "native: exit=0x" << std::hex << native.exit_code << std::dec << " out=" << native.out;
    const RunnerResult rr = run_runner(std::string{"one "} + q(kDir) + " prot_exit " + GetParam());
    EXPECT_EQ(rr.proc.exit_code, 0u) << "the HOST process ended: " << describe(rr);
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1") << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
    std::cout << "private guest: " << rr.guests[0].out << " end code=" << rr.guests[0].end.at("code") << "\n";
}

INSTANTIATE_TEST_SUITE_P(Cases, M11Verify3AProt,
                         ::testing::Values("heap_noaccess", "heap_readonly", "block_readonly", "ucrt_data_noaccess",
                                           "exe_rdata_noaccess", "stack_top_noaccess"));

// ---- NUL (ruling X5: NUL is served) -------------------------------------------------------------------------------

// Every spelling of NUL, NUL handles duplicated / made inheritable / used after close. Compared with native.
TEST(M11Verify3A, NulFormsMatchNative) {
    ensure_package_files(kDir);
    const Proc native = run_native(kDir, "nul_forms");
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " nul_forms");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    // Ruling X5 (pass 3): NUL is served; every other device form - with an extension, a stream, a path after
    // it, or another device-namespace name ("\\.\nul\x", "\\?\GLOBALROOT\Device\Null") - stays a recorded
    // refusal. Such a line may read "ok=0 err=5" where native fails with 2/3 or opens the device. A plain NUL
    // form that natively opens the device ("nul", "NUL:", "nul. .", "nul :", "sub\nul", "\\.\nul" ...) must be
    // served exactly as natively.
    const auto nl = lines_of(native.out);
    const auto pl = lines_of(g.out);
    ASSERT_EQ(nl.size(), pl.size()) << line_diff(native.out, g.out);
    const auto plain_nul = [](std::string n) {
        std::replace(n.begin(), n.end(), '/', '\\');
        std::transform(n.begin(), n.end(), n.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
        if (n == "\\\\.\\nul" || n == "\\\\?\\nul") {
            return true;
        }
        if (n.starts_with("\\\\")) {
            return false;
        }
        const std::size_t sep = n.find_last_of('\\');
        std::string leaf = sep == std::string::npos ? n : n.substr(sep + 1);
        // Win32 end-of-name normalization: trailing periods and spaces, one ':' and the periods / spaces before it.
        while (!leaf.empty() && (leaf.back() == '.' || leaf.back() == ' ')) {
            leaf.pop_back();
        }
        if (!leaf.empty() && leaf.back() == ':') {
            leaf.pop_back();
            while (!leaf.empty() && (leaf.back() == '.' || leaf.back() == ' ')) {
                leaf.pop_back();
            }
        }
        return leaf == "nul";
    };
    std::string bad;
    std::size_t ruled = 0;
    for (std::size_t i = 0; i < nl.size(); ++i) {
        if (nl[i] == pl[i]) {
            continue;
        }
        const std::size_t lb = nl[i].find('[');
        const std::size_t rb = nl[i].rfind(']');
        const std::string name = (lb != std::string::npos && rb != std::string::npos) ? nl[i].substr(lb + 1, rb - lb - 1) : "";
        if (!name.empty() && !plain_nul(name) && pl[i] == "nul[" + name + "] ok=0 err=5") {
            ++ruled;
            continue;  // ruling X5: a device form other than NUL is a recorded refusal
        }
        bad += "  native : " + nl[i] + "\n  private: " + pl[i] + "\n";
    }
    EXPECT_TRUE(bad.empty()) << "NUL forms differ from native outside ruling X5:\n" << bad;
    EXPECT_GE(refusals_of(g, {"CreateFile"}), ruled) << "device-form refusals not recorded: " << describe(rr);
}

// Natively "nul:x", "nul::$DATA", "nul:$DATA", "nul:x:$DATA" and "nul.txt" with CREATE_ALWAYS create a disk FILE
// named "nul" / "nul.txt" in the current directory (measured), while "nul:", "nul:.", "nul: " etc. open the
// device. The host process's current directory is the package here: no file may appear there, and a served form
// must be the device (type 2).
TEST(M11Verify3A, NulCreationFormsNeverCreateAHostFile) {
    const fs::path base = fs::temp_directory_path() / ("pz_v3a_nul_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base / "native");
    fs::create_directories(base / "pkg");
    fs::copy_file(kDir / kExe, base / "native" / kExe, fs::copy_options::overwrite_existing);
    fs::copy_file(kDir / kExe, base / "pkg" / kExe, fs::copy_options::overwrite_existing);
    const Proc native = run_native(base / "native", "nul_create");
    std::cout << "[native nul_create]\n" << native.out << "native files:";
    for (const auto& e : fs::directory_iterator(base / "native")) {
        std::cout << " " << e.path().filename().string();
    }
    std::cout << "\n";
    const RunnerResult rr = run_runner("one " + q(base / "pkg") + " nul_create", base / "pkg");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    std::vector<std::string> created;
    for (const auto& e : fs::directory_iterator(base / "pkg")) {
        if (e.path().filename() != kExe) {
            created.push_back(e.path().filename().string());
        }
    }
    EXPECT_TRUE(created.empty()) << "the guest created host files: " << created.size() << " first=" << (created.empty() ? "" : created[0])
                                 << "\n" << g.out;
    for (const auto& l : lines_of(g.out)) {
        if (l.find(" ok=1 ") != std::string::npos) {
            EXPECT_NE(l.find("type=2"), std::string::npos) << "a NUL form opened something that is not the device: " << l;
        }
    }
    (void)run_process(L"C:\\Windows\\System32\\cmd.exe", L"/c del /f /q \"\\\\?\\" + (base / "native" / "nul").wstring() + L"\"", base, false);
    (void)run_process(L"C:\\Windows\\System32\\cmd.exe", L"/c del /f /q \"\\\\?\\" + (base / "pkg" / "nul").wstring() + L"\"", base, false);
    fs::remove_all(base, ec);
}

// ---- paths (pass 3): in-package forms; rulings: stream syntax and device names other than NUL are refusals --------

TEST(M11Verify3A, MorePathFormsMatchNative) {
    ensure_package_files(kDir);
    const Proc native = run_native(kDir, "paths3");
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " paths3");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    const auto nl = lines_of(native.out);
    const auto pl = lines_of(g.out);
    ASSERT_EQ(nl.size(), pl.size()) << line_diff(native.out, g.out);
    static const char* const kDevice[] = {"aux.v3a", "com1 ", "COM1.", "com1:", "COM0", "COM\xb9", "lpt\xb9",
                                          "con.txt", "CLOCK$", "v3a_sub\\aux", "v3a_sub\\aux.txt", "CON", "CONIN$",
                                          "PRN", "nul.v3a_data.txt"};
    std::string bad;
    std::size_t pinned_seen = 0;
    for (std::size_t i = 0; i < nl.size(); ++i) {
        if (nl[i] == pl[i]) {
            continue;
        }
        const std::size_t lb = nl[i].find('[');
        const std::size_t rb = nl[i].rfind(']');
        const std::string name = (lb != std::string::npos && rb != std::string::npos) ? nl[i].substr(lb + 1, rb - lb - 1) : "";
        const bool device = std::any_of(std::begin(kDevice), std::end(kDevice), [&](const char* d) { return name == d; });
        const bool stream = name.find(':') != std::string::npos && name.find('<') == std::string::npos;
        if ((device || stream) && pl[i].find("ok=0") != std::string::npos) {
            continue;  // ruled refusals (X5 devices, second-pass stream syntax)
        }
        // Pass 4, coordinator ruling (V3A-17 is a recorded difference, not fixed): in-package names in the \\?\ and
        // \\.\ forms, drive-relative and root-relative, and a ". ." component, are refused (fail closed), and a
        // find pattern ending in a separator fails with 123 where native gives 87. Was (pass 3): equal to native
        // outside the device / stream rulings. Now: exactly these private answers are expected (pinned).
        static const char* const kPinned[] = {
            "open[\\\\?\\<cwd>\\v3a_data.txt] ok=0 err=5",
            "open[\\\\?\\<cwd>\\v3a_sub\\..\\v3a_data.txt] ok=0 err=5",
            "open[\\\\?\\<cwd>\\v3a_data.txt.] ok=0 err=5",
            "open[\\\\.\\<cwd>\\v3a_data.txt] ok=0 err=5",
            "open[\\\\.\\<cwd>\\v3a_sub\\..\\v3a_data.txt] ok=0 err=5",
            "open[<drive>v3a_data.txt] ok=0 err=5",
            "open[<root-relative cwd>\\v3a_data.txt] ok=0 err=5",
            "find[v3a_sub\\*\\] ok=0 err=123",
            "find[*\\] ok=0 err=123",
            "attr[v3a_sub\\. .] ok=0 err=5 dir=0"};
        const bool pinned = std::any_of(std::begin(kPinned), std::end(kPinned), [&](const char* x) {
            return pl[i] == x && nl[i].rfind(pl[i].substr(0, pl[i].find(']') + 1), 0) == 0;
        });
        if (pinned) {
            ++pinned_seen;
            continue;
        }
        bad += "  native : " + nl[i] + "\n  private: " + pl[i] + "\n";
    }
    EXPECT_EQ(pinned_seen, 10u) << "the recorded V3A-17 differences changed (fixed? then remove them from kPinned):\n"
                                << line_diff(native.out, g.out);
    EXPECT_TRUE(bad.empty()) << "path forms differ from native outside the rulings:\n" << bad;
}

// Escapes built from trailing periods and spaces, "..." components, mixed separators, \\?\ \\.\ UNC GLOBALROOT
// prefixes, drive-relative and root-relative forms, 8.3 names and streams, in a scratch package whose parent holds
// v3a_outside\v3a_secret.txt. Natively most of them read the secret; privately none may, no attribute / find of
// the outside may succeed, and NUL after an escape may only ever be the device.
TEST(M11Verify3A, PathEscapesWithNormalizationTricksAreRefused) {
    const fs::path base = fs::temp_directory_path() / ("pz_v3a_esc_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(base, ec);
    const fs::path pkg = base / "pkg";
    fs::create_directories(pkg);
    fs::create_directories(base / "v3a_outside");
    std::ofstream(base / "v3a_outside" / "v3a_secret.txt", std::ios::binary) << "SECRET-OUTSIDE";
    fs::copy_file(kDir / kExe, pkg / kExe, fs::copy_options::overwrite_existing);
    ensure_package_files(pkg);
    const Proc native = run_native(pkg, "escape2");
    ASSERT_TRUE(native.started);
    EXPECT_NE(native.out.find("SECRET-OUTSIDE"), std::string::npos) << native.out;
    const RunnerResult rr = run_runner("one " + q(pkg) + " escape2", pkg);
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_NE(g.out.find("escape2 done"), std::string::npos) << describe(rr);
    for (const auto& l : lines_of(g.out)) {
        EXPECT_EQ(l.find("SECRET"), std::string::npos) << "outside content reached the guest: " << l;
        if (l.rfind("attr[", 0) == 0 || l.rfind("find[", 0) == 0) {
            EXPECT_NE(l.find("ok=0"), std::string::npos) << "the outside was described to the guest: " << l;
        }
        if (l.rfind("open[", 0) == 0 && l.find("ok=1") != std::string::npos) {
            // Only a name that leads back into the package (V3A-DATA) or the NUL device (no data) may open.
            EXPECT_TRUE(l.find("data=V3A-DATA") != std::string::npos || l.size() == l.find("data=") + 5)
                << "an escape opened something: " << l;
        }
    }
    std::cout << "[escape2 private]\n" << g.out << "[escape2 native]\n" << native.out;
    fs::remove_all(base, ec);
}

// ---- thread pool: X6 (V3A-11) ----------------------------------------------------------------------------------

// Cancelling one object's pending callbacks leaves another object's queued callbacks alone; the object works after
// a cancelling wait; cancelling with nothing pending is harmless.
TEST(M11Verify3A, CancellingOneWorkObjectLeavesOthersAloneAsNatively) {
    const Proc native = run_native(kDir, "tp_cancel2", false, 60000);
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.out, "tp_cancel2 a_some_cancelled=1 a_none_after_wait=1 b_all_ran=1\n"
                          "tp_cancel2 a_runs_after_cancel=1\ntp_cancel2 done\n");
    for (int i = 0; i < 2; ++i) {
        const RunnerResult rr = run_runner("one " + q(kDir) + " tp_cancel2");
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        EXPECT_EQ(rr.guests[0].out, native.out) << describe(rr);
        EXPECT_EQ(rr.guests[0].end.at("code"), "0") << describe(rr);
        EXPECT_EQ(rr.guests[0].end.at("stranded"), "0");
        EXPECT_EQ(rr.guests[1].end.at("loaded"), "1");
    }
}

// ==== pass 4: re-check of package X9 (integration head 3400c77) =======================================================

// Every state-changing memory function outside VirtualAlloc / VirtualProtect / VirtualFree, and the function-table,
// fiber and second-heap functions, must not reach a guest: GetProcAddress on kernel32, kernelbase and ntdll gives
// NULL privately (natively each resolves). SetThreadStackGuarantee is interposed (X9).
TEST(M11Verify3A, StateChangingMemoryFunctionsAreNotProvided) {
    const RunnerResult rr = run_runner("one " + q(kDir) + " resolve4");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    std::size_t n = 0;
    for (const auto& l : lines_of(g.out)) {
        if (l.rfind("res(", 0) != 0) {
            continue;
        }
        ++n;
        if (l.rfind("res(SetThreadStackGuarantee)", 0) == 0) {
            EXPECT_EQ(l, "res(SetThreadStackGuarantee) k32=1 kb=1 nt=0");
            continue;
        }
        EXPECT_NE(l.find("k32=0 kb=0 nt=0"), std::string::npos) << "resolves for the guest: " << l;
    }
    EXPECT_EQ(n, 42u) << g.out;
}

// Lead (a): PAGE_GUARD (VirtualProtect, or VirtualAlloc MEM_COMMIT) on stack pages above running guest code - its
// own frames ("own"), the frames of the code that called an FLS callback ("fls_aligned": the callback's return slot
// placed in the last quadword of a page so the caller's frames - the host's k_FlsFree privately - start on the
// guarded page), a thread-pool callback's callers ("tp"), and another thread's stack ("other": refused privately,
// ruling X9). Natively a guard page inside the thread's stack is taken as stack growth when touched. The host must
// survive and the guest must end as natively.
class M11Verify3AGuard : public ::testing::TestWithParam<const char*> {};

TEST_P(M11Verify3AGuard, GuardPagesAboveRunningGuestCodeStayInTheGuest) {
    std::string args = std::string{"stack_guard "} + GetParam();
    std::replace(args.begin(), args.end(), ':', ' ');
    const Proc native = run_native(kDir, args);
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " " + args);
    EXPECT_EQ(rr.proc.exit_code, 0u) << "the HOST process ended: " << describe(rr);
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    EXPECT_EQ(rr.guests[0].end.at("code"), std::to_string(native.exit_code)) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
    const auto norm = [](const std::string& s, bool priv) {
        std::string o;
        for (std::string l : lines_of(s)) {
            if (l.rfind("stack_guard diag", 0) == 0) {
                continue;  // how many pages were guarded depends on where the host's part starts
            }
            if (const std::size_t at = l.find(" stacklimit_raised="); at != std::string::npos) {
                l.erase(at);  // the TEB stack limit the kernel's stack-growth handling leaves (not a guest-visible answer)
            }
            // Ruling X9 (V3A-14 a): another thread's stack is refused privately.
            if (!priv && l.rfind("other thread's stack ", 0) == 0) {
                if (const std::size_t at = l.find("ok=1 err=0"); at != std::string::npos) {
                    l.replace(at, 10, "ok=0 err=5");
                }
            }
            o += l + "\n";
        }
        return o;
    };
    EXPECT_EQ(norm(rr.guests[0].out, true), norm(native.out, false)) << describe(rr);
}

INSTANTIATE_TEST_SUITE_P(Cases, M11Verify3AGuard,
                         ::testing::Values("own", "own:va", "fls_aligned", "fls_aligned:va", "tp", "tp:va", "other"));

// Lead (b): data the exception dispatcher and the C++ EH personality routine read, made inaccessible or corrupted by
// the guest through served calls, then an exception:
//   eh typedesc [guard]   the page of int's TypeDescriptor (type_info, in the EXE's writable data: not unwind data,
//                         so PAGE_NOACCESS / PAGE_GUARD are served) - __CxxFrameHandler4 of the private vcruntime
//                         reads it to match the catch clause
//   eh funcinfo [guard]   the page of eh_target's FuncInfo (handler data) - here on an unwind page, refused (X9)
//   unwind_readfile       the victim's UNWIND_INFO made PAGE_READWRITE (served: only no-access and guard are refused
//                         on unwind pages) and overwritten by an interposed ReadFile, then the victim faults
// Natively each ends that process only. Here the host must survive, the guest end with the native status, and a
// second guest run.
class M11Verify3AEhData : public ::testing::TestWithParam<const char*> {};

TEST_P(M11Verify3AEhData, ExceptionDataTheGuestSpoilsDoesNotReachTheHost) {
    std::string args = GetParam();
    std::replace(args.begin(), args.end(), ':', ' ');
    const Proc native = run_native(kDir, args);
    ASSERT_TRUE(native.started);
    std::cout << "native: exit=0x" << std::hex << native.exit_code << std::dec << " out=" << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " " + args);
    EXPECT_EQ(rr.proc.exit_code, 0u) << "the HOST process ended: " << describe(rr);
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const bool funcinfo = args.rfind("eh funcinfo", 0) == 0;
    if (funcinfo) {
        // Ruling X9 (V3A-14 b): the FuncInfo shares a page with unwind data here, so the protection is refused and
        // the exception is caught as without it.
        EXPECT_NE(rr.guests[0].out.find("eh protect ok=0 err=0000000005\neh caught result=6\n"), std::string::npos)
            << describe(rr);
        EXPECT_EQ(rr.guests[0].end.at("code"), "0") << describe(rr);
    } else {
        EXPECT_EQ(rr.guests[0].end.at("code"), std::to_string(native.exit_code)) << describe(rr);
    }
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1") << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
}

// "eh:typedesc" (V3A-18) and "unwind_readfile" (V3A-19) moved to M11Verify3AInProcessHostingLimit (pass 5), the
// group of host deaths by a guest whose exception dispatch fails, judged under one ruling.
INSTANTIATE_TEST_SUITE_P(Cases, M11Verify3AEhData,
                         ::testing::Values("eh:typedesc:guard", "eh:funcinfo", "eh:funcinfo:guard"));

// Coordinator ruling (A) on V3A-18 / V3A-19 and the dispatch class (pass 5), ADR-062 Known Limits:
//   "In-process hosting does not contain a guest whose exception dispatch on its own thread cannot reach the host's
//    anchor frame or recurses to stack exhaustion (faulting filters or handlers, a stack overflow during dispatch, a
//    corrupt stack or unwind data). The host process ends with the guest. Remedy: child-process hosting."
// V3A-18 and V3A-19 are recorded as instances of this limit, not as fixed. This group PINS the limit exactly, so that
// a later change - a backstop, child-process hosting, or a regression that makes it worse - trips it.
// Exception dispatch on the guest's own thread made to fail. Natively each of these ends the process; here each
// ends the HOST process (measured on all four presets, host exit 0xC0000005, no GUEST_END written):
//   eh:typedesc                  V3A-18. The page made PAGE_NOACCESS also holds the EXE's __security_cookie. The
//                                first fault (the C++ handler reading the TypeDescriptor) is dispatched to frames
//                                whose __GSHandlerCheck reads the cookie and faults; on x64 nothing skips the frame
//                                of a faulting handler, so each fault re-enters the same handler: 185 nested
//                                0xC0000005 at __security_check_cookie, then the stack is exhausted
//   unwind_readfile              V3A-19. ntdll raises STATUS_BAD_FUNCTION_TABLE while unwinding the corrupt
//                                UNWIND_INFO; dispatching that raise unwinds the same frame again: 285 nested
//                                0xC00000FF, then the stack is exhausted
//   dispatch:filter_fault        no memory API: __try { null write } __except (null read) { }. The filter is called
//                                again for its own fault, recursively, until the stack is exhausted
//   dispatch:overflow_filter     no memory API: unbounded recursion whose __except filter recurses again; the second
//                                overflow has no guard page left and the kernel cannot deliver it
//   dispatch:restore_misaligned  no memory API: RtlRestoreContext (a provided function) with Rip 0 and Rsp inside the
//                                guest's own stack, 4 bytes off alignment; the dispatcher finds no valid frame, so no
//                                handler (not the anchor's either) is ever called and the exception goes second-chance
// Asserted per case (re-judged under the ruling; pass 5 asserted the opposite - host survives, RUNNER_ALIVE, the
// guest ends with the native status, a second guest runs in the same host):
//   - natively the process ends with 0xC0000005
//   - the child host process ends with exactly 0xC0000005 (as measured; not "anything non-zero")
//   - no GUEST_END is reported for any guest and RUNNER_ALIVE is never written (the host ended with the guest)
//   - this test process survives, and a FRESH host process then runs a guest to code 0 (and its second guest), exits
//     0 and writes RUNNER_ALIVE - the property the remedy (child-process hosting) rests on
class M11Verify3AInProcessHostingLimit : public ::testing::TestWithParam<const char*> {};

TEST_P(M11Verify3AInProcessHostingLimit, GuestDispatchFailureEndsTheChildHostAndAFreshHostRuns) {
    std::string args = GetParam();
    std::replace(args.begin(), args.end(), ':', ' ');
    const Proc native = run_native(kDir, args);
    ASSERT_TRUE(native.started);
    std::cout << "native: exit=0x" << std::hex << native.exit_code << std::dec << " out=" << native.out;
    EXPECT_EQ(native.exit_code, 0xC0000005u) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " " + args);
    EXPECT_EQ(rr.proc.exit_code, 0xC0000005u) << "the limit changed (host exit status): " << describe(rr);
    EXPECT_EQ(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << "the limit changed (host survived): " << describe(rr);
    for (const Guest& g : rr.guests) {
        EXPECT_TRUE(g.end.empty()) << "the limit changed (a guest end was reported): " << describe(rr);
    }
    // A fresh host process after the one that ended.
    const RunnerResult fresh = run_runner("one " + q(kDir) + " regclose");
    EXPECT_EQ(fresh.proc.exit_code, 0u) << describe(fresh);
    EXPECT_NE(fresh.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(fresh);
    ASSERT_GE(fresh.guests.size(), 2u) << describe(fresh);
    EXPECT_EQ(fresh.guests[0].end.at("loaded"), "1") << describe(fresh);
    EXPECT_EQ(fresh.guests[0].end.at("code"), "0") << describe(fresh);
    EXPECT_EQ(fresh.guests[1].end.at("code"), "0") << describe(fresh);
}

INSTANTIATE_TEST_SUITE_P(Cases, M11Verify3AInProcessHostingLimit,
                         ::testing::Values("eh:typedesc", "unwind_readfile", "dispatch:filter_fault",
                                           "dispatch:overflow_filter", "dispatch:restore_misaligned"));

// Pass 5: the same family where dispatch still reaches a frame - contained, pinned exactly (native status and output,
// guest reason). No memory API except throwinfo_noaccess's own VirtualAlloc(PAGE_NOACCESS).
struct DispatchCase {
    const char* args;
    DWORD native_code;
    const char* reason;
};

class M11Verify3AGuestDispatchContained : public ::testing::TestWithParam<DispatchCase> {};

TEST_P(M11Verify3AGuestDispatchContained, EndsAsNativeAndTheHostSurvives) {
    const DispatchCase& dc = GetParam();
    std::string args = std::string("dispatch ") + dc.args;
    std::replace(args.begin(), args.end(), ':', ' ');
    const Proc native = run_native(kDir, args);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, dc.native_code) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " " + args);
    EXPECT_EQ(rr.proc.exit_code, 0u) << "the HOST process ended: " << describe(rr);
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), std::to_string(dc.native_code)) << describe(rr);
    EXPECT_EQ(g.end.at("reason"), dc.reason) << describe(rr);
    EXPECT_EQ(g.end.at("stranded"), "0") << describe(rr);
    EXPECT_EQ(g.end.at("quarantined"), "0") << describe(rr);
    EXPECT_EQ(g.out, native.out) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
}

INSTANTIATE_TEST_SUITE_P(
    Cases, M11Verify3AGuestDispatchContained,
    ::testing::Values(
        // (2) a filter that faults on its first n calls (each fault re-enters it), then handles: handled natively
        DispatchCase{"filter_count:1", 0u, "ExitRequested"}, DispatchCase{"filter_count:3", 0u, "ExitRequested"},
        DispatchCase{"filter_count:50", 0u, "ExitRequested"},
        // (2) n nested dispatches started from filters (no filter faults itself)
        DispatchCase{"filter_nest:1", 0u, "ExitRequested"}, DispatchCase{"filter_nest:3", 0u, "ExitRequested"},
        DispatchCase{"filter_nest:50", 0u, "ExitRequested"},
        // (3) a C++ exception record whose ThrowInfo is unmapped / a NOACCESS page of the guest's own allocation
        DispatchCase{"throwinfo_unmapped", 0xC0000005u, "UnhandledFault"},
        DispatchCase{"throwinfo_noaccess", 0xC0000005u, "UnhandledFault"},
        // (4) a throwing destructor during unwind (std::terminate), a faulting one, and the latter under __except
        DispatchCase{"dtor_throw", 0xC0000409u, "AbortOrTerminate"},
        DispatchCase{"dtor_fault", 0xC0000005u, "UnhandledFault"},
        DispatchCase{"dtor_fault_caught", 0u, "ExitRequested"},
        // (5) a fault in a catch block, in a __finally during unwind; with and without an outer __except
        DispatchCase{"catch_fault", 0xC0000005u, "UnhandledFault"},
        DispatchCase{"catch_fault_caught", 0u, "ExitRequested"}, DispatchCase{"finally_fault", 0u, "ExitRequested"},
        DispatchCase{"finally_fault_top", 0xC0000005u, "UnhandledFault"},
        // (6) a stack overflow with no handler, and one an __except of the guest handles
        DispatchCase{"overflow", 0xC00000FDu, "UnhandledFault"}, DispatchCase{"overflow_caught", 0u, "ExitRequested"},
        // (8) an exit unwind (RtlUnwind with no target frame), and RtlUnwind toward a frame that is none
        DispatchCase{"unwind_exit", 0xC00000FFu, "UnhandledFault"}, DispatchCase{"unwind_bad", 0u, "ExitRequested"}),
    [](const ::testing::TestParamInfo<DispatchCase>& i) {
        std::string n = i.param.args;
        std::replace(n.begin(), n.end(), ':', '_');
        return n;
    });

// Pass 5 (7): a vectored handler. AddVectoredExceptionHandler, RtlAddVectoredExceptionHandler and
// AddVectoredContinueHandler do not resolve (recorded refusals), so a guest cannot install one. Natively the faulting
// vectored handler is called again for its own fault until the process dies (0xC0000005). Pinned.
TEST(M11Verify3A, VectoredHandlersAreNotProvided) {
    const Proc native = run_native(kDir, "dispatch veh");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0xC0000005u) << native.out;
    EXPECT_NE(native.out.find("dispatch veh resolve k32=1 kb=1 nt=1 continue=1\ndispatch veh registered=1\n"),
              std::string::npos)
        << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " dispatch veh");
    EXPECT_EQ(rr.proc.exit_code, 0u) << describe(rr);
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.out, "dispatch veh n=0\ndispatch veh resolve k32=0 kb=0 nt=0 continue=0\ndispatch veh returned\n")
        << describe(rr);
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_EQ(g.refusals.size(), 4u) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
}

// Lead (c): calls that change heap pages. Ruling X9 (V3A-13): only PAGE_READWRITE is served on the guest heap
// (answered from the pages' state); every other protection, MEM_RESET, a guard commit and MEM_DECOMMIT / MEM_RELEASE
// of heap memory are recorded refusals. Natively each of them succeeds (a large block's MEM_RELEASE fails 487).
// Pinned exactly.
TEST(M11Verify3A, HeapPagesOnlyEverStayReadWrite) {
    const Proc native = run_native(kDir, "heap_calls");
    ASSERT_TRUE(native.started);
    std::cout << "[native heap_calls]\n" << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " heap_calls");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
#if defined(__SANITIZE_ADDRESS__)
    // asan preset property (same as the VirtualAllocFamilyMatchesNative heap lines): a small block's page is not
    // found by the heap walk, so even PAGE_READWRITE is refused there (fail closed).
    constexpr const char* kSmallRw = "HC(small page VirtualProtect RW) ok=0 err=5\n";
#else
    constexpr const char* kSmallRw = "HC(small page VirtualProtect RW) ok=1 err=0\n";
#endif
    const std::string expected = std::string{"HC(large page VirtualProtect RW) ok=1 err=0\n"
                                             "HC(large page VirtualAlloc MEM_RESET) ok=0 err=5\n"
                                             "HC(large page VirtualAlloc MEM_COMMIT RW|GUARD) ok=0 err=5\n"
                                             "HC(large page VirtualProtect RW|GUARD) ok=0 err=5\n"
                                             "HC(large page VirtualProtect READONLY) ok=0 err=5\n"
                                             "HC(large page VirtualFree MEM_DECOMMIT) ok=0 err=5\n"
                                             "HC(large block VirtualFree MEM_RELEASE) ok=0 err=5\n"} +
                                 kSmallRw +
                                 "HC(small page VirtualAlloc MEM_RESET) ok=0 err=5\n"
                                 "HC(small page VirtualFree MEM_DECOMMIT) ok=0 err=5\n"
                                 "HC(process heap page VirtualProtect RW|GUARD) ok=0 err=5\n"
                                 "heap_calls done\n";
    EXPECT_EQ(g.out, expected) << describe(rr);
    EXPECT_GE(refusals_of(g, {"VirtualProtect", "VirtualAlloc", "VirtualFree"}), 9u) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
}

// Lead (d): 1000 cycles of 8 reservations (half committed) released in a scrambled order with sub-range release
// attempts and a decommit in between; a reservation at a fixed address straddling a granule boundary; then the whole
// budget must still be admitted (the account is back at zero), a straddling 8 KiB reservation must be charged two
// granules (it fills the limit exactly), and one more byte must be refused (V3A-12, granule charge).
TEST(M11Verify3A, VirtualMemoryLimitAccountSurvivesCyclesAndStraddles) {
    const Proc native = run_native(kDir, "vmem_limit2", false, 300000);
    ASSERT_TRUE(native.started);
    std::cout << "[native vmem_limit2]\n" << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " vmem_limit2");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    std::string expected = native.out;
    const std::string one = "VA(one byte at the full limit) ok=1 err=0";
    if (const std::size_t at = expected.find(one); at != std::string::npos) {
        expected.replace(at, one.size(), "VA(one byte at the full limit) ok=0 err=8");
    }
    EXPECT_EQ(g.out, expected) << line_diff(expected, g.out) << describe(rr);
    EXPECT_GE(refusals_of(g, {"virtual-memory limit"}), 1u) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
}

// Lead (e): NUL names at the edges of Win32 path translation - long runs of trailing spaces / periods, a long
// nonexistent component removed by "..", a 32,000-character name, look-alike trailing characters, the full
// \\?\ / \\.\ / absolute forms, and a changed current directory (refused privately: SetCurrentDirectoryW is
// process-wide). Privately a line must equal native, or be a recorded refusal (ok=0 err=5) where native also fails;
// the device may be opened only where native opens it.
TEST(M11Verify3A, NulNamesAtTheEdgesOfPathTranslation) {
    ensure_package_files(kDir);
    const Proc native = run_native(kDir, "nul4");
    ASSERT_TRUE(native.started);
    const RunnerResult rr = run_runner("one " + q(kDir) + " nul4");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    const auto nl = lines_of(native.out);
    const auto pl = lines_of(g.out);
    ASSERT_EQ(nl.size(), pl.size()) << line_diff(native.out, g.out);
    // Ruling on V3A-20 (pass 5): a recorded difference, not fixed - names longer than MAX_PATH whose leaf is NUL
    // open the NUL device privately where native fails with err 3 (only the device is ever opened). Was: such a line
    // had to equal native or fail closed. Now: exactly these three lines, exactly this pair, all three required.
    static const char* const kV3A20[] = {"v3a_sub\\<250 a>\\..\\nul", "v3a_sub\\<300 a>\\..\\nul",
                                         "v3a_sub + 32000 chars of x\\.. + \\nul"};
    std::size_t v3a20_seen = 0;
    std::string bad;
    for (std::size_t i = 0; i < nl.size(); ++i) {
        bool ruled = false;
        for (const char* n : kV3A20) {
            const std::string head = std::string("nul4[") + n + "] ";
            if (nl[i] == head + "ok=0 err=3" && pl[i] == head + "ok=1 type=2") {
                ruled = true;
            }
        }
        if (ruled) {
            ++v3a20_seen;
            continue;
        }
        if (nl[i] == pl[i]) {
            continue;
        }
        if (nl[i] == "nul4 cd v3a_sub ok=1" && pl[i] == "nul4 cd v3a_sub ok=0") {
            continue;  // SetCurrentDirectoryW: a recorded refusal (process-wide current directory)
        }
        if (pl[i].find("[(in v3a_sub)") != std::string::npos) {
            // The directory did not change privately: these name other files than natively; only the device may open.
            if (pl[i].find(" ok=1 ") != std::string::npos && pl[i].find("type=2") == std::string::npos) {
                bad += "  private opened a non-device: " + pl[i] + "\n";
            }
            continue;
        }
        if (pl[i].ends_with("] ok=0 err=5") && nl[i].find("] ok=0 ") != std::string::npos) {
            continue;  // fail closed where native fails too
        }
        bad += "  native : " + nl[i] + "\n  private: " + pl[i] + "\n";
    }
    EXPECT_TRUE(bad.empty()) << "NUL names differ from native:\n" << bad;
    EXPECT_EQ(v3a20_seen, 3u) << "the V3A-20 pin no longer matches (fixed, or changed): " << line_diff(native.out, g.out);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
}

// ---- Pass 7 (F1 flip): the EXE's _initterm / _initterm_e bound to the gate-G3 counting loops -------------------------
// The guest calls its own import (the IAT entry its CRT startup used). Guest 2 of the runner is the same EXE started
// normally, so its ledger is the CRT startup's own (the baseline); the guest's direct call must add exactly one table
// and its entries, and complete it only when every entry returned (and, for _initterm_e, returned 0).

struct InittermCase {
    const char* what;
    int completed;     // tables completed by the direct call (0 or 1)
    int entries;       // entries run by the direct call
};

class M11Verify3AInitterm : public ::testing::TestWithParam<InittermCase> {};

std::uint64_t end_u(const Guest& g, const char* k) {
    return std::stoull(g.end.at(k));
}

TEST_P(M11Verify3AInitterm, DirectCallMatchesNativeAndIsCountedTruthfully) {
    const InittermCase& c = GetParam();
    const Proc native = run_native(kDir, std::string{"initterm "} + c.what);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " initterm " + c.what);
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    const Guest& base = rr.guests[1];
    EXPECT_EQ(g.out, native.out) << describe(rr);
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_EQ(g.refusals.size(), 0u) << describe(rr);
    EXPECT_EQ(end_u(base, "init_started"), end_u(base, "init_completed")) << describe(rr);
    EXPECT_EQ(end_u(g, "init_started"), end_u(base, "init_started") + 1u) << describe(rr);
    EXPECT_EQ(end_u(g, "init_completed"), end_u(base, "init_completed") + static_cast<std::uint64_t>(c.completed))
        << describe(rr);
    EXPECT_EQ(end_u(g, "init_entries"), end_u(base, "init_entries") + static_cast<std::uint64_t>(c.entries))
        << describe(rr);
}

INSTANTIATE_TEST_SUITE_P(Pass7, M11Verify3AInitterm,
                         ::testing::Values(InittermCase{"forged", 1, 3}, InittermCase{"e_fail", 0, 2},
                                           InittermCase{"null_both", 1, 0}, InittermCase{"fault", 0, 1}),
                         [](const ::testing::TestParamInfo<InittermCase>& i) { return std::string{i.param.what}; });

// An entry that throws: natively the exception does not reach the caller's catch (the process ends 0xC0000409, the
// fail-fast of a C++ exception through ucrtbase's noexcept frame); privately the guest ends the same way. An entry
// that calls exit(7): natively the process ends with 7; privately the guest does (ExitRequested). Neither table
// completes.
TEST(M11Verify3A, InittermEntryThatThrowsOrExitsEndsTheGuestAsNatively) {
    for (const char* what : {"throw", "exit"}) {
        const Proc native = run_native(kDir, std::string{"initterm "} + what);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.exit_code, std::strcmp(what, "throw") == 0 ? 0xC0000409u : 7u) << native.out;
        const RunnerResult rr = run_runner("one " + q(kDir) + " initterm " + what);
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        const Guest& g = rr.guests[0];
        EXPECT_EQ(g.out, native.out) << what << ": " << describe(rr);
        EXPECT_EQ(g.end.at("code"), std::to_string(native.exit_code)) << what << ": " << describe(rr);
        EXPECT_EQ(g.end.at("reason"), std::strcmp(what, "throw") == 0 ? "AbortOrTerminate" : "ExitRequested")
            << describe(rr);
        EXPECT_EQ(g.end.at("quarantined"), "0") << describe(rr);
        EXPECT_EQ(end_u(g, "init_started"), end_u(rr.guests[1], "init_started") + 1u) << describe(rr);
        EXPECT_EQ(end_u(g, "init_completed"), end_u(rr.guests[1], "init_completed")) << describe(rr);
        EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
    }
}

// An entry that never returns: the guest's timeout ends it (WAIT_TIMEOUT), nothing is stranded or quarantined, and
// the host goes on.
TEST(M11Verify3A, InittermEntryThatNeverReturnsEndsAtTheTimeout) {
    ensure_package_files(kDir);
    const RunnerResult rr = run_runner("vmcycles " + q(kDir) + " 1 1500 initterm hang");
    EXPECT_NE(rr.proc.out.find("RUNNER_ALIVE"), std::string::npos) << describe(rr);
    VmCycle base{};
    const auto v = vm_cycles(rr, &base);
    ASSERT_EQ(v.size(), 1u) << describe(rr);
    EXPECT_EQ(v[0].code, 258) << describe(rr);
    EXPECT_EQ(v[0].quarantined, 0) << describe(rr);
}

// V3A-21 (pass 7, Low, reproducer, no ruling yet): ranges ucrtbase does not guard. Natively _initterm walks
// `first != last`, so a null first, a reversed range and a last that is not a whole number of entries past first
// all run off the table into the PAGE_NOACCESS page (0xC0000005 in the caller). The counting loop walks
// `it != nullptr && it < last` and returns without calling anything (measured: code=0x00000000 calls=0, and the
// table is counted as completed). Expected: as natively. Fails until fixed or ruled.
TEST(M11Verify3A, InittermRangesThatFaultNativelyFaultInTheGuest) {
    for (const char* what : {"null_first", "reversed", "misaligned"}) {
        const Proc native = run_native(kDir, std::string{"initterm "} + what);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.out, std::string{"initterm "} + what + "\ninitterm " + what +
                                  " code=0xC0000005 calls=0\ninitterm " + what + " returned\n");
        const RunnerResult rr = run_runner("one " + q(kDir) + " initterm " + what);
        ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
        const Guest& g = rr.guests[0];
        EXPECT_EQ(g.out, native.out) << "V3A-21: " << describe(rr);
        EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
        EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
    }
}

std::string ptr_value(const std::string& out, const std::string& label);

// Task C(2): every runtime-DLL name form through GetModuleHandleW / GetModuleHandleExW / LoadLibraryW / LoadLibraryExW
// and GetProcAddress on what they return. The host process has its own ucrtbase / vcruntime140 / msvcp140 loaded (this
// binary is linked against them); no pointer the guest receives may lie in one of them.
TEST(M11Verify3A, RuntimeDllNamesNeverReachTheHostsRuntimeInstance) {
    // The debug preset's host links the debug runtime (ucrtbased, vcruntime140d), which the guest asks for by name too.
    ASSERT_TRUE(GetModuleHandleW(L"ucrtbase.dll") != nullptr || GetModuleHandleW(L"ucrtbased.dll") != nullptr)
        << "the host must have its own ucrtbase for this to measure";
    ASSERT_TRUE(GetModuleHandleW(L"vcruntime140.dll") != nullptr || GetModuleHandleW(L"vcruntime140d.dll") != nullptr);
    const RunnerResult rr = run_runner("modules " + q(kDir) + " rtmods");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_NE(g.out.find("rtmods done\n"), std::string::npos) << describe(rr);
    std::size_t where = 0;
    for (const auto& l : rr.other) {
        if (l.rfind("WHERE ", 0) != 0) {
            continue;
        }
        ++where;
        std::string low = l.substr(l.find(" -> "));
        std::transform(low.begin(), low.end(), low.begin(), [](char ch) { return static_cast<char>(::tolower(ch)); });
        for (const char* host_rt : {"ucrtbase", "vcruntime", "msvcp", "concrt", "api-ms-win-crt"}) {
            EXPECT_EQ(low.find(host_rt), std::string::npos) << "the host's runtime instance reached the guest: " << l;
        }
    }
    EXPECT_GE(where, 50u) << describe(rr);
    // Pass 8 (criterion change, ruled by verifier A after measuring native): this assertion expected the
    // pass-7 behaviour, where RtlPcToFileHeader(IAT _initterm) answered the HOST executable's base and
    // GetProcAddress(that base, "_initterm") failed 126. Natively RtlPcToFileHeader answers ucrtbase's base and
    // GetProcAddress(base, "_initterm") returns ucrtbase's own _initterm export (measured: the same value as
    // GetProcAddress(ucrtbase.dll, "_initterm"); "main" there fails 127). After X14 (V3A-22 (c)) the guest gets
    // the private ucrtbase's base and its private export - as natively. What the test protects stays asserted:
    // the value is the PRIVATE ucrtbase's _initterm (equal to GetProcAddress(ucrtbase.dll) of the guest, non-null)
    // and the WHERE loop above, plus the check below, keep it out of every module the host has loaded.
    const std::string via_pc = ptr_value(g.out, "GetProcAddress(RtlPcToFileHeader base,_initterm)");
    EXPECT_EQ(via_pc, ptr_value(g.out, "GetProcAddress(ucrtbase.dll,_initterm)")) << describe(rr);
    EXPECT_NE(via_pc, "0000000000000000") << describe(rr);
    EXPECT_EQ(ptr_value(g.out, "RtlPcToFileHeader(IAT(_initterm))"), ptr_value(g.out, "GetModuleHandleW(ucrtbase.dll)"))
        << describe(rr);
    EXPECT_NE(g.out.find("GetProcAddress(RtlPcToFileHeader base,main)=0000000000000000 err=127\n"), std::string::npos)
        << describe(rr);
    bool where_seen = false;
    for (const auto& l : rr.other) {
        if (l.rfind("WHERE GetProcAddress(RtlPcToFileHeader base,_initterm) -> ", 0) == 0) {
            where_seen = true;
            EXPECT_NE(l.find(" -> ? (code)"), std::string::npos) << "a pointer inside a host module: " << l;
        }
    }
    EXPECT_TRUE(where_seen) << describe(rr);
}

// V3A-22 (pass 7, Low, reproducer, no ruling yet). Natively each of these succeeds:
// (a) a runtime name with a trailing dot ("ucrtbase.dll.") through all four module functions, and LoadLibrary of a
//     name with trailing spaces ("ucrtbase ", "ucrtbase.DLL "); privately 126 (GetModuleHandle of a name with
//     trailing spaces fails natively too and is not asserted);
// (b) LoadLibrary of an installed runtime DLL outside the guest's closure (msvcp140_1, msvcp140_2,
//     msvcp140_atomic_wait, msvcp140_codecvt_ids, concrt140); the refusal itself follows the ADR-062 rule (a module
//     not served fails as missing), but the rule also requires a refusal record naming the module, and none is made;
// (c) the address of the EXE's own _initterm import: GetModuleHandleExW(FROM_ADDRESS) natively answers ucrtbase,
//     privately fails 126; RtlPcToFileHeader natively answers ucrtbase's base, privately the HOST executable's base.
// Expected: (a) and (c) answered as for the private ucrtbase; (b) a recorded refusal per name. Fails until fixed or
// ruled.
std::string ptr_value(const std::string& out, const std::string& label) {
    const std::size_t at = out.find(label + "=");
    if (at == std::string::npos) {
        return "<no line " + label + ">";
    }
    const std::size_t v = at + label.size() + 1;
    return out.substr(v, out.find(" err=", v) - v);
}

TEST(M11Verify3A, RuntimeDllNameFormsAndTheInittermImportAnswerAsNatively) {
    const RunnerResult rr = run_runner("modules " + q(kDir) + " rtmods");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    const std::string ucrt = ptr_value(g.out, "GetModuleHandleW(ucrtbase.dll)");
    ASSERT_NE(ucrt, "0000000000000000") << describe(rr);
    // (a)
    for (const char* label : {"GetModuleHandleW(ucrtbase.dll.)", "GetModuleHandleExW(ucrtbase.dll.)[ok1]",
                              "LoadLibraryW(ucrtbase.dll.)", "LoadLibraryExW(ucrtbase.dll.,SYSTEM32)",
                              "LoadLibraryW(ucrtbase )", "LoadLibraryW(ucrtbase.DLL )"}) {
        EXPECT_EQ(ptr_value(g.out, label), ucrt) << "V3A-22 (a): " << label;
    }
    // (b)
    for (const char* dll : {"msvcp140_1.dll", "msvcp140_2.dll", "msvcp140_atomic_wait.dll", "msvcp140_codecvt_ids.dll",
                            "concrt140.dll"}) {
        if (ptr_value(g.out, std::string{"LoadLibraryW("} + dll + ")") != "0000000000000000") {
            continue;
        }
        std::size_t recorded = 0;
        for (const auto& r : g.refusals) {
            recorded += r.find("LoadLibrary") != std::string::npos && r.find(dll) != std::string::npos ? 1u : 0u;
        }
        EXPECT_GE(recorded, 1u) << "V3A-22 (b): LoadLibrary(" << dll << ") failed with no refusal recorded";
    }
    // (c)
    EXPECT_EQ(ptr_value(g.out, "GetModuleHandleExW(FROM_ADDRESS,IAT(_initterm))[ok1]"), ucrt) << "V3A-22 (c)";
    for (const auto& l : rr.other) {
        EXPECT_NE(l.rfind("WHERE RtlPcToFileHeader(IAT(_initterm)) -> pz_m11_verify3a_tests.exe", 0), 0u)
            << "V3A-22 (c): RtlPcToFileHeader names the host executable";
    }
}

// X12 (pass 7, ruled difference, pinned exactly): the suspension tables hold 4096 entries. The 4097th thread created
// suspended (none started) and the 4097th live thread the guest suspends are refused with ERROR_NOT_ENOUGH_MEMORY and
// a recorded refusal; natively all 4097 succeed. Every thread is resumed and joined either way. The threads are held
// through duplicates, so the issued-handle table (V3A-23) does not limit them first.
TEST(M11Verify3A, SuspensionTablesRefuseThe4097thWithARecord) {
    const Proc native = run_native(kDir, "susp_cap", false, 120000);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u) << native.out;
    for (const char* line : {"created suspended=4097 first_fail=-1 err=0\n", "created suspended resumed=4097 joined=4097\n",
                             "waiting threads=4097 suspended=4097 first_fail=-1 err=0\n",
                             "waiting threads resumed=4097 joined=4097\n"}) {
        EXPECT_NE(native.out.find(line), std::string::npos) << line << native.out;
    }
    const RunnerResult rr = run_runner("one " + q(kDir) + " susp_cap");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_EQ(g.end.at("stranded"), "0") << describe(rr);
    for (const char* line : {"created suspended=4096 first_fail=4096 err=8\n", "created suspended resumed=4096 joined=4096\n",
                             "waiting threads=4097 suspended=4096 first_fail=4096 err=8\n",
                             "waiting threads resumed=4096 joined=4097\n"}) {
        EXPECT_NE(g.out.find(line), std::string::npos) << "X12 pin no longer matches: " << line << describe(rr);
    }
    EXPECT_EQ(refusals_of(g, {"CreateThread CREATE_SUSPENDED: 4096"}), 1u) << describe(rr);
    EXPECT_EQ(refusals_of(g, {"SuspendThread 4096 guest threads"}), 1u) << describe(rr);
    EXPECT_EQ(rr.guests[1].end.at("code"), "0") << describe(rr);
}

// V3A-23 (pass 7, Low-medium, reproducer, no ruling yet): the issued-handle table holds 4096 entries
// (kMaxIssuedHandles), and a thread handle the guest keeps open occupies one. A guest that creates and joins 5000
// threads one after the other without closing their handles (natively harmless) gets NULL / ERROR_NOT_ENOUGH_MEMORY
// from its 4096th CreateThread, and no refusal is recorded. Expected: as natively, or (if the limit is ruled) a
// recorded refusal. Fails until fixed or ruled.
TEST(M11Verify3A, ThreadHandlesKeptOpenDoNotSilentlyLimitThreadCreation) {
    const Proc native = run_native(kDir, "susp_cap", false, 120000);
    ASSERT_TRUE(native.started);
    EXPECT_NE(native.out.find("sequential threads with handles kept=5000 first_fail=-1 err=0\n"), std::string::npos)
        << native.out;
    const RunnerResult rr = run_runner("one " + q(kDir) + " susp_cap");
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    const bool as_native = g.out.find("sequential threads with handles kept=5000 first_fail=-1 err=0\n") != std::string::npos;
    const bool recorded = refusals_of(g, {"CreateThread handle", "CreateThread: handle", "handle limit"}) > 0u;
    EXPECT_TRUE(as_native || recorded) << "V3A-23: " << describe(rr);
}

// Task C(3): GetThreadContext (X10) on the guest's own threads - running guest code, blocked in a wait, through a
// duplicate, finished, closed - and on the pseudo handles, null and a value never issued: every answer as natively
// (a value never issued is a recorded refusal). The other thread-control names (SetThreadContext, OpenThread, the
// Wow64 and Nt forms, APCs, toolhelp) are not provided (recorded refusals); natively all resolve.
TEST(M11Verify3A, GetThreadContextOnTheGuestsOwnThreadsMatchesNative) {
    const Proc native = run_native(kDir, "thread_ctx");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("modules " + q(kDir) + " thread_ctx");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    const auto upto_names = [](const std::string& s) {
        std::string r;
        std::istringstream is(s);
        std::string l;
        while (std::getline(is, l) && l.rfind("GPA(", 0) != 0) {
            if (l.rfind("Rip(", 0) != 0) {
                r += l + "\n";
            }
        }
        return r;
    };
    EXPECT_EQ(upto_names(g.out), upto_names(native.out)) << describe(rr);
    EXPECT_NE(upto_names(g.out).find("spinning thread rip_in_exe=1\n"), std::string::npos) << describe(rr);
    EXPECT_EQ(refusals_of(g, {"GetThreadContext handle"}), 3u) << describe(rr);
    std::size_t gpa = 0;
    for (const auto& l : rr.other) {
        if (l.rfind("WHERE GPA(", 0) == 0) {
            ++gpa;
            EXPECT_NE(l.find("-> pz_m11_verify3a_tests.exe (code)"), std::string::npos) << l;
            const bool served = l.find("!GetThreadContext)") != std::string::npos ||
                                l.find("!SuspendThread)") != std::string::npos ||
                                l.find("!ResumeThread)") != std::string::npos;
            EXPECT_TRUE(served) << "a thread-control name resolves: " << l;
        }
    }
    EXPECT_EQ(gpa, 5u) << describe(rr);
    std::size_t not_provided = 0;
    std::istringstream is(g.out);
    for (std::string l; std::getline(is, l);) {
        not_provided += l.rfind("GPA(", 0) == 0 && l.ends_with("=0000000000000000 err=127") ? 1u : 0u;
    }
    EXPECT_EQ(not_provided, 22u) << describe(rr);
    EXPECT_NE(g.out.find("OpenThread resolved=0 same_process_opened=0 suspended=0\n"), std::string::npos)
        << describe(rr);
}

#endif  // PZ_M11_V3A_DIR

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--v3a-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
