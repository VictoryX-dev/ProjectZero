// SPDX-License-Identifier: GPL-3.0-or-later
// Fix package X14: differential tests (native vs private-runtime guest) of
//   V3A-21  _initterm / _initterm_e walk a range exactly as ucrtbase does (first != last): ranges ucrtbase does not
//           guard fault in the guest's handlers, an entry's exception reaches a catch through the loop, and the
//           gate G3 counters show the table started and not completed;
//   V3A-22  (a) runtime DLL name forms per function, (b) LoadLibrary of a runtime-family DLL file name the private
//           runtime does not serve is always a recorded refusal, decided from the name alone (the host's file
//           system is never probed with guest text), (c) every address-to-module answer about the EXE's
//           _initterm / _initterm_e imports names the private ucrtbase; what the guest can do to the loops' page;
//           the page's lifetime (load failure, never run, 25 sequential guests: nothing left behind);
//   V3A-23  the issued-handle table holds 1,048,576 handles; reaching it (a resource limit an embedder may lower:
//           GuestProcessConfig::issued_handle_limit) is a recorded refusal with ERROR_NOT_ENOUGH_MEMORY in every
//           function that issues such a handle; the X12 suspension cap (4096) is reached first;
//   V3A-24  (ruled) a failing _initterm_e entry after start-up, through the application gates: pinned.
// The guest is tests/exec/payloads/m11/x14/m11_x14_app.cpp (built with /EHs). Guests run in a child process of this
// executable (the runner), never inside the gtest process; each runner runs a second guest ("ok") afterwards.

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
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "pz/abi/guest_process.hpp"
#include "pz/app/app_compat_gate.hpp"
#include "pz/app/app_gate_guest_run.hpp"

namespace {

namespace fs = std::filesystem;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;

constexpr const wchar_t* kExe = L"m11_x14_app.exe";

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

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return static_cast<char>(::tolower(static_cast<unsigned char>(c))); });
    return s;
}

// Unbuffered: the guest writes to the same standard handles between these lines.
void out_line(const std::string& s) {
    DWORD n = 0;
    const std::string l = s + "\n";
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), l.data(), static_cast<DWORD>(l.size()), &n, nullptr);
}

std::uint64_t private_bytes() {
    PROCESS_MEMORY_COUNTERS_EX c{};
    c.cb = sizeof(c);
    return K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&c), sizeof(c)) != FALSE
               ? c.PrivateUsage
               : 0u;
}

// ==== Runner (child process) =================================================================================

struct InProc {
    bool loaded{false};
    std::string load_error;
    pz::abi::GuestExitStatus status{};
    pz::abi::GuestRunFacts facts{};
    std::string out;
    ULONGLONG run_ms{0};
    ULONGLONG teardown_ms{0};
    std::uint64_t mem_begin{0};
    std::uint64_t mem_run{0};
    std::uint64_t mem_end{0};
};

InProc run_inproc(const fs::path& dir, const std::vector<std::wstring>& args, unsigned timeout_s, std::size_t limit) {
    InProc g{};
    static unsigned seq = 0;
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x14_" + std::to_string(GetCurrentProcessId()) + "_" +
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
    g.mem_begin = private_bytes();
    const ULONGLONG t0 = GetTickCount64();
    {
        GuestProcessConfig cfg{};
        cfg.host_package_root = dir;
        cfg.exe_relative_path = kExe;
        cfg.arguments = args;
        cfg.timeout = std::chrono::seconds{timeout_s};
        cfg.issued_handle_limit = limit;  // 0: the default capacity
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
            g.run_ms = GetTickCount64() - t0;
            g.mem_run = private_bytes();
            const ULONGLONG t1 = GetTickCount64();
            (*gp)->teardown();
            g.teardown_ms = GetTickCount64() - t1;
            if (const std::size_t q = GuestProcess::host_quarantine_stranded_threads(); q != 0u) {
                g.status.stranded_threads = std::max(g.status.stranded_threads, q);
                g.status.quarantined = true;
            }
        }
    }
    g.mem_end = private_bytes();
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
    char buf[768];
    (void)std::snprintf(buf, sizeof(buf),
                        "GUEST_END %d loaded=%d reason=%s code=%u stranded=%zu quarantined=%d refusals=%llu started=%u "
                        "completed=%u entries=%llu run_ms=%llu teardown_ms=%llu mem_begin=%llu mem_run=%llu mem_end=%llu",
                        n, g.loaded ? 1 : 0, std::string{pz::abi::to_string(g.status.reason)}.c_str(),
                        g.status.exit_code, g.status.stranded_threads, g.status.quarantined ? 1 : 0,
                        static_cast<unsigned long long>(g.facts.refusals_total), g.facts.initializer_tables_started,
                        g.facts.initializer_tables_completed, static_cast<unsigned long long>(g.facts.initializer_entries_run),
                        static_cast<unsigned long long>(g.run_ms), static_cast<unsigned long long>(g.teardown_ms),
                        static_cast<unsigned long long>(g.mem_begin), static_cast<unsigned long long>(g.mem_run),
                        static_cast<unsigned long long>(g.mem_end));
    out_line(buf);
    if (!g.loaded) {
        out_line("GUEST_LOAD_ERROR " + g.load_error);
    }
    for (const auto& r : g.facts.refusals) {
        out_line("GUEST_REFUSAL " + r.module + " " + r.function + " " + r.detail);
    }
}

// --x14-runner <timeout seconds> <issued-handle limit, 0 = default> <dir> [guest args...]: the guest, then "ok".
int runner_main(int argc, wchar_t** argv) {
    if (argc < 5) {
        return 3;
    }
    const unsigned timeout_s = static_cast<unsigned>(std::wcstoul(argv[2], nullptr, 10));
    const std::size_t limit = static_cast<std::size_t>(std::wcstoull(argv[3], nullptr, 10));
    const fs::path dir = argv[4];
    std::vector<std::wstring> args;
    for (int i = 5; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    report(1, run_inproc(dir, args, timeout_s, limit));
    report(2, run_inproc(dir, {L"ok"}, 60u, 0u));
    return 0;
}

const pz::app::GateResult& gate(const pz::app::AppGateReport& r, pz::app::GateId id) {
    return r.gates[static_cast<std::size_t>(id)];
}

std::string evidence_or(const pz::app::GateResult& g, const std::string& key) {
    for (const auto& kv : g.evidence) {
        if (kv.first == key) {
            return kv.second;
        }
    }
    return "<absent>";
}

void report_gate_run(int n, const fs::path& exe, const std::vector<std::wstring>& args) {
    out_line("GATE_BEGIN " + std::to_string(n));
    pz::app::GuestGateRunOptions o{};
    o.exe = exe;
    o.guest_arguments = args;
    o.timeout = std::chrono::seconds{60};
    o.runtime_baseline_commit = "test";
    const pz::app::GuestGateRunOutcome out = pz::app::run_application_gates(o);
    const pz::app::GateResult& g3 = gate(out.report, pz::app::GateId::G3);
    std::string diags;
    for (const auto& d : g3.diagnostics) {
        diags += (diags.empty() ? "" : ",") + d.code;
    }
    char buf[1024];
    (void)std::snprintf(buf, sizeof(buf),
                        "GATE_END %d executed=%d reason=%s code=%u stranded=%zu g3=%s g3diags=%s started=%s completed=%s "
                        "entries=%s error=%s",
                        n, out.guest_executed ? 1 : 0,
                        out.exit.has_value() ? std::string{pz::abi::to_string(out.exit->reason)}.c_str() : "none",
                        out.exit.has_value() ? out.exit->exit_code : 0u, out.stranded_threads,
                        std::string{pz::app::to_string(g3.state)}.c_str(), diags.empty() ? "none" : diags.c_str(),
                        evidence_or(g3, "initializers.tables_started").c_str(),
                        evidence_or(g3, "initializers.tables_completed").c_str(),
                        evidence_or(g3, "initializers.entries_run").c_str(), out.error.empty() ? "none" : "set");
    out_line(buf);
}

// --x14-gates <exe> [guest args...]: the gate run of <exe> <args>, then of <exe> ok, in this host process.
int runner_gates(int argc, wchar_t** argv) {
    std::vector<std::wstring> args;
    for (int i = 3; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    report_gate_run(1, fs::path{argv[2]}, args);
    report_gate_run(2, fs::path{argv[2]}, {L"ok"});
    return 0;
}

// ---- The loops' page over a guest's lifetime ----

// RtlLookupFunctionEntry for `a`, guarded: a table left registered over a freed page would fault the lookup.
bool lookup_function(std::uintptr_t a, DWORD64* image_base, bool* faulted) {
    *faulted = false;
    __try {
        return RtlLookupFunctionEntry(static_cast<DWORD64>(a), image_base, nullptr) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *faulted = true;
        return false;
    }
}

// The initializer loops' pages in this process: private committed execute-read single-page allocations with a
// function table registered relative to a base below them (the private ucrtbase).
std::vector<std::uintptr_t> loop_pages() {
    std::vector<std::uintptr_t> v;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    auto a = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
    const auto end = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);
    while (a < end) {
        MEMORY_BASIC_INFORMATION q{};
        if (VirtualQuery(reinterpret_cast<const void*>(a), &q, sizeof(q)) == 0u || q.RegionSize == 0u) {
            break;
        }
        const auto b = reinterpret_cast<std::uintptr_t>(q.BaseAddress);
        if (q.State == MEM_COMMIT && q.Type == MEM_PRIVATE && q.Protect == PAGE_EXECUTE_READ && q.RegionSize == 0x1000u &&
            q.AllocationBase == q.BaseAddress) {
            DWORD64 base = 0;
            bool faulted = false;
            if (lookup_function(b, &base, &faulted) && base != 0u && base < b) {
                v.push_back(b);
            }
        }
        a = b + q.RegionSize;
    }
    return v;
}

std::vector<std::uintptr_t> new_pages(const std::vector<std::uintptr_t>& before) {
    std::vector<std::uintptr_t> v;
    for (const std::uintptr_t p : loop_pages()) {
        if (std::find(before.begin(), before.end(), p) == before.end()) {
            v.push_back(p);
        }
    }
    return v;
}

// After teardown: is anything of the page at `p` left - the allocation, or a registered function table?
struct Left {
    unsigned pages{0};
    unsigned tables{0};
};
void count_left(std::uintptr_t p, Left& left) {
    MEMORY_BASIC_INFORMATION q{};
    if (VirtualQuery(reinterpret_cast<const void*>(p), &q, sizeof(q)) != 0u && q.State != MEM_FREE &&
        q.AllocationBase == reinterpret_cast<void*>(p) && q.Type == MEM_PRIVATE) {
        ++left.pages;
    }
    DWORD64 base = 0;
    bool faulted = false;
    if (lookup_function(p, &base, &faulted) || faulted) {
        ++left.tables;
    }
}

std::unique_ptr<GuestProcess> make_guest(const fs::path& dir, const wchar_t* exe, std::string& error) {
    GuestProcessConfig cfg{};
    cfg.host_package_root = dir;
    cfg.exe_relative_path = exe;
    cfg.arguments = {L"ok"};
    cfg.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        error = "create failed: " + std::string{gp.error().message};
        return nullptr;
    }
    return std::move(*gp);
}

// --x14-lifetime <dir>: (1) a guest loaded and never run, (2) a guest whose load fails after the private runtime was
// prepared (m11_x14_reject.exe), (3) 25 guests one after the other; for each, the loop pages it placed and what of
// them is left after its teardown. Lines "LIFETIME ...".
int runner_lifetime(int argc, wchar_t** argv) {
    if (argc < 3) {
        return 3;
    }
    const fs::path dir = argv[2];
    const std::vector<std::uintptr_t> before = loop_pages();
    char buf[512];
    {
        std::string error;
        auto gp = make_guest(dir, kExe, error);
        const bool loaded = gp != nullptr && gp->load().has_value();
        const auto placed = new_pages(before);
        if (gp != nullptr) {
            gp->teardown();
        }
        Left left{};
        for (const std::uintptr_t p : placed) {
            count_left(p, left);
        }
        (void)std::snprintf(buf, sizeof(buf), "LIFETIME never_run loaded=%d placed=%zu pages_left=%u tables_left=%u",
                            loaded ? 1 : 0, placed.size(), left.pages, left.tables);
        out_line(buf);
    }
    {
        std::string error;
        auto gp = make_guest(dir, L"m11_x14_reject.exe", error);
        std::string failed_on = "none";
        if (gp != nullptr) {
            if (auto l = gp->load(); !l.has_value()) {
                failed_on = l.error().module + "!" + l.error().symbol;
            }
        }
        const auto placed = new_pages(before);
        if (gp != nullptr) {
            gp->teardown();
        }
        Left left{};
        for (const std::uintptr_t p : placed) {
            count_left(p, left);
        }
        (void)std::snprintf(buf, sizeof(buf), "LIFETIME load_failed failed_on=%s placed=%zu pages_left=%u tables_left=%u",
                            failed_on.c_str(), placed.size(), left.pages, left.tables);
        out_line(buf);
    }
    {
        unsigned ran = 0;
        std::size_t placed_total = 0;
        Left left{};
        std::vector<std::uintptr_t> all;
        for (int i = 0; i < 25; ++i) {
            std::string error;
            auto gp = make_guest(dir, kExe, error);
            if (gp == nullptr || !gp->load().has_value()) {
                continue;
            }
            const auto placed = new_pages(before);
            placed_total += placed.size();
            all.insert(all.end(), placed.begin(), placed.end());
            if (auto st = gp->run(); st.has_value() && st->exit_code == 0u && !st->quarantined) {
                ++ran;
            }
            gp->teardown();
            for (const std::uintptr_t p : placed) {
                count_left(p, left);  // at once: a later guest may place its page at the same address
            }
        }
        std::sort(all.begin(), all.end());
        const std::size_t distinct = static_cast<std::size_t>(std::unique(all.begin(), all.end()) - all.begin());
        (void)std::snprintf(buf, sizeof(buf),
                            "LIFETIME sequential guests=25 ran=%u placed=%zu distinct_addresses=%zu pages_left=%u "
                            "tables_left=%u",
                            ran, placed_total, distinct, left.pages, left.tables);
        out_line(buf);
    }
    (void)std::snprintf(buf, sizeof(buf), "LIFETIME end loop_pages_left=%zu", new_pages(before).size());
    out_line(buf);
    return 0;
}

// ==== Test side ===============================================================================================

#if defined(PZ_M11_X14_DIR)

const fs::path kDir{PZ_M11_X14_DIR};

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
};

struct RunnerResult {
    Proc proc;
    std::vector<Guest> guests;
};

RunnerResult parse_runs(Proc p, const char* begin, const char* end) {
    RunnerResult rr{};
    rr.proc = std::move(p);
    std::istringstream is(rr.proc.out);
    std::string line;
    Guest* cur = nullptr;
    while (std::getline(is, line)) {
        if (line.rfind(begin, 0) == 0) {
            rr.guests.emplace_back();
            cur = &rr.guests.back();
        } else if (cur == nullptr) {
            continue;
        } else if (line.rfind(end, 0) == 0) {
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

RunnerResult run_runner(const std::string& guest_args, std::size_t limit = 0u, unsigned timeout_s = 120u) {
    return parse_runs(run_process(self_path(),
                                  L"--x14-runner " + std::to_wstring(timeout_s) + L" " + std::to_wstring(limit) + L" \"" +
                                      kDir.wstring() + L"\" " + widen(guest_args),
                                  kDir, 600000),
                      "GUEST_BEGIN", "GUEST_END");
}

RunnerResult run_gates(const std::string& guest_args) {
    return parse_runs(
        run_process(self_path(), L"--x14-gates \"" + (kDir / kExe).wstring() + L"\" " + widen(guest_args), kDir, 300000),
        "GATE_BEGIN", "GATE_END");
}

Proc run_native(const std::string& args, DWORD limit_ms = 120000) {
    return run_process((kDir / kExe).wstring(), widen(args), kDir, limit_ms);
}

std::string field(const Guest& g, const char* k) {
    const auto it = g.end.find(k);
    return it != g.end.end() ? it->second : std::string{"<missing>"};
}

std::string describe(const RunnerResult& rr) {
    return "runner exit=" + std::to_string(rr.proc.exit_code) + " output:\n" + rr.proc.out;
}

std::size_t refusals_with(const Guest& g, std::initializer_list<const char*> all_of) {
    std::size_t n = 0;
    for (const std::string& r : g.refusals) {
        bool ok = true;
        for (const char* s : all_of) {
            ok = ok && r.find(s) != std::string::npos;
        }
        n += ok ? 1u : 0u;
    }
    return n;
}

std::vector<std::string> lines_of(const std::string& s) {
    std::vector<std::string> v;
    std::istringstream is(s);
    std::string l;
    while (std::getline(is, l)) {
        v.push_back(l);
    }
    return v;
}

// The host survived the guest: nothing stranded or quarantined, the second guest ("ok") ran normally.
void expect_host_survived(const RunnerResult& rr) {
    const std::string d = describe(rr);
    ASSERT_EQ(rr.guests.size(), 2u) << d;
    for (const Guest& g : rr.guests) {
        EXPECT_EQ(field(g, "stranded"), "0") << d;
        EXPECT_EQ(field(g, "quarantined"), "0") << d;
    }
    const Guest& last = rr.guests.back();
    EXPECT_EQ(field(last, "loaded"), "1") << d;
    EXPECT_EQ(field(last, "code"), "0") << d;
    EXPECT_EQ(last.out, "ok\n") << d;
    EXPECT_EQ(field(last, "started"), "2") << d;
    EXPECT_EQ(field(last, "completed"), "2") << d;
    EXPECT_EQ(rr.proc.exit_code, 0u) << d;
}

// ---- V3A-22 (a): name forms ----------------------------------------------------------------------------------

// The measured native rule (private_win32.cpp, "Runtime DLL names"), pinned per function for one runtime DLL and one
// api-set contract name: GetModuleHandle* removes trailing dots only; LoadLibrary* first removes trailing spaces and
// then trailing dots and spaces, and opens "<file>::$DATA"; an api-set contract name has at most one '.' and
// ignores what follows it.
struct Pinned {
    const char* line;
};
constexpr Pinned kPinned[] = {
    {"GetModuleHandleW[ucrtbase.dll.]=same"},           {"GetModuleHandleExW[ucrtbase.dll..]=same"},
    {"GetModuleHandleA[ucrtbase.]=null err=126"},       {"GetModuleHandleW[ucrtbase ]=null err=126"},
    {"GetModuleHandleW[ucrtbase.dll ]=null err=126"},   {"GetModuleHandleW[ucrtbase.dll::$DATA]=null err=126"},
    {"LoadLibraryW[ucrtbase ]=same"},                   {"LoadLibraryA[ucrtbase.DLL ]=same"},
    {"LoadLibraryExW[ucrtbase.dll .]=same"},            {"LoadLibraryExW(SYSTEM32)[ucrtbase.dll. ]=same"},
    {"LoadLibraryW[ucrtbase. ]=null err=126"},          {"LoadLibraryW[ucrtbase .]=null err=126"},
    {"LoadLibraryW[ucrtbase.dll::$DATA]=same"},         {"LoadLibraryW[ucrtbase.dl]=null err=126"},
    {"LoadLibraryW[ucrtbase.dll.dll]=null err=126"},    {"LoadLibraryW[ ucrtbase.dll]=null err=126"},
    {"LoadLibraryW[ucrtbase.dll/]=null err=126"},       {"GetModuleHandleW[C:\\Windows\\System32\\ucrtbase.dll ]=same"},
    {"GetModuleHandleW[C:\\Windows\\System32\\ucrtbase]=same"},
    {"GetModuleHandleW[C:\\Windows\\System32\\ucrtbase.]=null err=126"},
    {"LoadLibraryW[msvcp140 ]=same"},                   {"GetModuleHandleW[vcruntime140_1.dll.]=same"},
    {"GetModuleHandleW[api-ms-win-crt-runtime-l1-1-0.]=same"},
    {"GetModuleHandleW[api-ms-win-crt-runtime-l1-1-0.dll ]=same"},
    {"GetModuleHandleW[api-ms-win-crt-runtime-l1-1-0 ]=null err=126"},
    {"LoadLibraryW[api-ms-win-crt-runtime-l1-1-0 ]=same"},
    {"GetModuleHandleW[api-ms-win-crt-runtime-l1-1-0.dl]=same"},
    {"GetModuleHandleW[api-ms-win-crt-runtime-l1-1-0.dll/]=same"},
    {"LoadLibraryW[api-ms-win-crt-runtime-l1-1-0..]=null err=126"},
    {"LoadLibraryW[api-ms-win-crt-runtime-l1-1-0 .dll]=null err=126"},
    {"GetModuleHandleW[C:\\Windows\\System32\\api-ms-win-crt-runtime-l1-1-0.dll]=null err=126"},
};

// Every form of every runtime DLL name the EXE uses, through GetModuleHandleW/A, GetModuleHandleExW, LoadLibraryW/A,
// LoadLibraryExW (0 and LOAD_LIBRARY_SEARCH_SYSTEM32), answers as natively. The one allowed difference: a form of an
// api-set contract name that is no contract name ("api-ms-win-crt-runtime-l1-1-0.dll.") is the contract's forwarder
// DLL file, which natively loads from the DLL search path when a directory on PATH holds one ("other"); the private
// runtime never serves it (null, 126) and records the refusal.
TEST(M11X14Names, EveryRuntimeDllNameFormAnswersAsNativelyPerFunction) {
    const Proc native = run_native("names");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("names");
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "code"), "0") << d;
    const auto nl = lines_of(native.out);
    const auto gl = lines_of(g.out);
    ASSERT_EQ(gl.size(), nl.size()) << d;
    ASSERT_GT(gl.size(), 1300u) << d;
    std::size_t forwarder_lines = 0;
    for (std::size_t i = 0; i < nl.size(); ++i) {
        if (gl[i] == nl[i]) {
            continue;
        }
        // GetModuleHandleExW labels a failure "GetModuleHandleExW(FALSE)[...]".
        std::string expected = nl[i].substr(0, nl[i].size() - 5u) + "null err=126";
        if (expected.rfind("GetModuleHandleExW[", 0) == 0) {
            expected.insert(18u, "(FALSE)");
        }
        const bool forwarder = lower(nl[i]).find("api-ms-win-crt-") != std::string::npos && nl[i].ends_with("]=other") &&
                               gl[i] == expected;
        EXPECT_TRUE(forwarder) << "native: " << nl[i] << "\nguest:  " << gl[i];
        forwarder_lines += forwarder ? 1u : 0u;
    }
    for (const Pinned& p : kPinned) {
        EXPECT_NE(g.out.find(std::string{p.line} + "\n"), std::string::npos) << p.line;
    }
    // Every runtime DLL the EXE uses is served, so the only LoadLibrary refusals are of forwarder DLL file names - each
    // one, whether or not this host has such a file (decided from the name alone); at least every form native loaded
    // from the search path ("other") is among them. The first 64 records are kept.
    for (const std::string& r : g.refusals) {
        EXPECT_NE(r.find("api-set forwarder DLL"), std::string::npos) << r;
        EXPECT_NE(r.find("natively the load succeeds only where a file of this name is found"), std::string::npos) << r;
    }
    const auto total = std::strtoull(field(g, "refusals").c_str(), nullptr, 10);
    EXPECT_GE(total, forwarder_lines) << d;
    EXPECT_EQ(g.refusals.size(), std::min<std::size_t>(64u, total)) << d;
    std::cout << "[ names ] lines=" << gl.size() << " forwarder lines (native other, guest 126)=" << forwarder_lines
              << " refusals=" << total << "\n";
    expect_host_survived(rr);
}

// ---- V3A-22 (b): runtime DLLs outside the closure ---------------------------------------------------------------

std::string canonical_file(std::string n) {
    n = lower(n);
    while (!n.empty() && (n.back() == '.' || n.back() == ' ')) {
        n.pop_back();
    }
    return n.find('.') == std::string::npos ? n + ".dll" : n;
}

// LoadLibrary of a runtime-family DLL the EXE does not import - runtime DLLs outside the closure (msvcp140_1,
// msvcp140_2, msvcp140_atomic_wait, msvcp140_codecvt_ids, concrt140, in several forms) and other DLLs of the families
// (msvcp140_9.dll, concrt141.dll) - fails as missing (ERROR_MOD_NOT_FOUND), and each such call is a recorded refusal
// naming the module, the caller and the rule, whatever this host has installed (decided from the name alone: natively
// the first ones load where the VC++ redistributable is installed, the last two are found nowhere). GetModuleHandle of
// them fails (natively it finds a form loaded by an earlier line). Where native does not load the name, the guest's
// answers equal native's.
TEST(M11X14Outside, RuntimeDllsOutsideTheClosureAreRecordedRefusals) {
    const Proc native = run_native("outside");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("outside");
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    const auto nl = lines_of(native.out);
    const auto gl = lines_of(g.out);
    ASSERT_EQ(gl.size(), nl.size()) << d;
    std::size_t names = 0;
    std::size_t native_loaded = 0;
    for (std::size_t i = 0; i + 1 < nl.size(); ++i) {
        const std::string& n = nl[i];
        const std::string name = n.substr(8u, n.find(']') - 8u);  // "outside[<name>] ..."
        const std::string file = canonical_file(name);
        ++names;
        EXPECT_EQ(gl[i], "outside[" + name + "] GetModuleHandleW=null err=126 LoadLibraryW=null err=126 "
                                             "LoadLibraryExW(SYSTEM32)=null err=126")
            << n;
        if (kv_line(n).at("LoadLibraryW") == "ok") {
            ++native_loaded;
        } else {
            EXPECT_EQ(gl[i], n);
        }
        const bool family_only = file == "msvcp140_9.dll" || file == "concrt141.dll";
        const std::string given = name == file ? std::string{} : " (as \"" + name + "\")";
        EXPECT_EQ(refusals_with(g, {"LoadLibrary", (file + given + " from <exe>m11_x14_app.exe:").c_str(),
                                    family_only ? "a DLL of the C/C++ runtime's families that the private runtime does "
                                                  "not serve"
                                                : "outside the guest's private runtime closure",
                                    "natively the load succeeds only where a file of this name is found"}),
                  2u)
            << name << "\n" << d;
    }
    EXPECT_EQ(names, 10u) << native.out;
    EXPECT_EQ(g.refusals.size(), 2u * names) << d;
    std::cout << "[ outside ] names=" << names << " loaded natively on this host=" << native_loaded
              << " refusals=" << g.refusals.size() << "\n";
    expect_host_survived(rr);
}

// ---- V3A-22 (c): the initializer imports answer as the private ucrtbase ----------------------------------------

// For &_initterm, &_initterm_e (the EXE's imports, bound to the gate G3 loops) and a return address inside _initterm
// seen by an entry: GetModuleHandleExW/A(FROM_ADDRESS), RtlPcToFileHeader (result and base),
// RtlLookupFunctionEntry (found, image base), VirtualQuery (allocation base) and GetModuleFileNameW all answer the
// (private) ucrtbase, as natively; no host module is named.
TEST(M11X14Thunk, InitializerImportsAnswerAsTheRuntimeModuleInEveryAddressFunction) {
    const Proc native = run_native("thunk");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("thunk");
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.out, native.out) << "native:\n" << native.out << d;
    for (const char* label : {"_initterm ", "_initterm_e ", "return-address-in-_initterm "}) {
        EXPECT_NE(g.out.find(std::string{label} +
                             "GetModuleHandleExW(FROM_ADDRESS)=same err=0 GetModuleHandleExA(FROM_ADDRESS)=same "
                             "RtlPcToFileHeader=same base=same RtlLookupFunctionEntry=found image_base=same "
                             "VirtualQuery=ok allocation_base=same file=ucrtbase.dll\n"),
                  std::string::npos)
            << label << d;
    }
    EXPECT_TRUE(g.refusals.empty()) << d;
    expect_host_survived(rr);
}

// The guest acting on the page holding _initterm (natively ucrtbase's code; in the guest the loops' page): the guest
// can neither change nor free it. VirtualAlloc (commit; reserve and commit), VirtualFree (release; decommit), a write
// and VirtualQuery before and after answer as natively, and _initterm still runs. Known differences, pinned:
// VirtualProtect, which natively succeeds on ucrtbase's code, is refused (ERROR_ACCESS_DENIED, recorded); the page
// lies outside the image's SizeOfImage and a walk of the image allocation's regions does not reach it ("page layout"
// lines, printed; what lies between belongs to the host and is answered as such).
TEST(M11X14Thunk, TheLoopsPageCannotBeChangedOrFreedByTheGuest) {
    const Proc native = run_native("page");
    ASSERT_TRUE(native.started);
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    EXPECT_NE(native.out.find("page VirtualProtect(EXECUTE_READ)=ok err=0 old=0x20\n"), std::string::npos) << native.out;
    EXPECT_NE(native.out.find("page layout in_image=1 walk_reaches_page=1 "), std::string::npos) << native.out;
    const RunnerResult rr = run_runner("page");
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "code"), "0") << d;
    const auto nl = lines_of(native.out);
    const auto gl = lines_of(g.out);
    ASSERT_EQ(gl.size(), nl.size()) << "native:\n" << native.out << d;
    for (std::size_t i = 0; i < nl.size(); ++i) {
        if (nl[i].rfind("page VirtualProtect(", 0) == 0) {
            EXPECT_EQ(gl[i], nl[i].substr(0, nl[i].find('=')) + "=fail err=5 old=0x0") << nl[i];
        } else if (nl[i].rfind("page layout in_image=", 0) == 0) {
            EXPECT_EQ(gl[i].rfind("page layout in_image=0 walk_reaches_page=", 0), 0u) << gl[i];
        } else if (nl[i].rfind("page layout ", 0) != 0) {
            EXPECT_EQ(gl[i], nl[i]);
        }
    }
    EXPECT_NE(g.out.find("page after VirtualQuery=ok state=0x1000 type=0x1000000 protect=0x20 allocation_base=same\n"),
              std::string::npos)
        << d;
    EXPECT_NE(g.out.find("page _initterm calls=2\n"), std::string::npos) << d;
    EXPECT_EQ(refusals_with(g, {"VirtualProtect", "it stays execute-read"}), 2u) << d;
    // Besides those, only the layout probe's queries past the image end, where the host has memory (the loops' page
    // lies above it): refused as host memory, as any.
    EXPECT_EQ(g.refusals.size(), 2u + refusals_with(g, {"VirtualQuery", "memory the guest does not own"})) << d;
    std::cout << "[ page ] native:\n" << native.out << "[ page ] guest:\n" << g.out;
    expect_host_survived(rr);
}

// The loops' page lives exactly as long as the guest's private runtime: placed while it is prepared, released (page
// freed, function table deleted) by teardown - after a load that failed later (a Rejected import), for a guest loaded
// and never run, and after each of 25 guests run one after the other in one host process. (Quarantine keeps it, as
// it keeps every private module: a stranded thread may still execute there.)
TEST(M11X14Thunk, TheLoopsPageLivesAsLongAsTheGuestsPrivateRuntime) {
    const Proc p = run_process(self_path(), L"--x14-lifetime \"" + kDir.wstring() + L"\"", kDir, 600000);
    ASSERT_TRUE(p.started);
    EXPECT_EQ(p.exit_code, 0u) << p.out;
    EXPECT_NE(p.out.find("LIFETIME never_run loaded=1 placed=1 pages_left=0 tables_left=0\n"), std::string::npos) << p.out;
    EXPECT_NE(p.out.find("LIFETIME load_failed failed_on=KERNEL32.dll!GetComputerNameW placed=1 pages_left=0 "
                         "tables_left=0\n"),
              std::string::npos)
        << p.out;
    EXPECT_NE(p.out.find("LIFETIME sequential guests=25 ran=25 placed=25 "), std::string::npos) << p.out;
    EXPECT_NE(p.out.find(" pages_left=0 tables_left=0\nLIFETIME end loop_pages_left=0\n"), std::string::npos) << p.out;
    std::cout << p.out;
}

// ---- V3A-21: ranges and exceptions through the loops -------------------------------------------------------------

// _initterm / _initterm_e called by the guest after start-up on a range ucrtbase does not guard - a null first, a
// reversed range, a last that is not a whole number of entries past first - run off the table and fault reading it;
// the access violation reaches the guest's __except as natively. The table counts as started (3: the CRT startup's
// two tables and this one) and not completed (2). The host and a second guest are unaffected.
TEST(M11X14Initterm, RangesUcrtbaseDoesNotGuardFaultInTheGuestsHandler) {
    for (const char* c : {"null_first", "reversed", "misaligned", "e_null_first", "e_reversed", "e_misaligned"}) {
        SCOPED_TRACE(c);
        const std::string args = std::string{"initterm "} + c;
        const Proc native = run_native(args);
        ASSERT_TRUE(native.started);
        EXPECT_EQ(native.exit_code, 0u) << native.out;
        EXPECT_NE(native.out.find(std::string{"initterm "} + c + " code=0xC0000005 calls=0\n"), std::string::npos)
            << native.out;
        const RunnerResult rr = run_runner(args);
        const std::string d = describe(rr);
        ASSERT_GE(rr.guests.size(), 1u) << d;
        const Guest& g = rr.guests[0];
        EXPECT_EQ(g.out, native.out) << d;
        EXPECT_EQ(field(g, "code"), "0") << d;
        EXPECT_EQ(field(g, "started"), "3") << d;
        EXPECT_EQ(field(g, "completed"), "2") << d;
        expect_host_survived(rr);
    }
}

// An entry throws an int through _initterm into the caller's catch (the payload is built with /EHs: natively the
// catch receives it through ucrtbase's _initterm, whose unwind data has no handler). The generated loop has unwind
// data and no handler either: the guest's catch receives 5 after two entries; the table started and did not complete.
TEST(M11X14Initterm, AnEntrysExceptionReachesTheCallersCatchThroughTheLoop) {
    const Proc native = run_native("initterm catch");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u) << native.out;
    EXPECT_NE(native.out.find("initterm catch caught=5 calls=2\n"), std::string::npos) << native.out;
    const RunnerResult rr = run_runner("initterm catch");
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.out, native.out) << d;
    EXPECT_EQ(field(g, "code"), "0") << d;
    EXPECT_EQ(field(g, "started"), "3") << d;
    EXPECT_EQ(field(g, "completed"), "2") << d;
    expect_host_survived(rr);
}

// ---- V3A-24 (ruled): a failing _initterm_e entry after start-up, through the gates --------------------------------

// The guest calls _initterm_e itself after its CRT start-up, on a table whose second entry returns 42: natively the
// call returns 42 after two entries and the program goes on (exit 0). Through the application gates the guest ends as
// natively; G3 counts that table as started and not completed (3 / 2), so G3 reports the initializers incomplete
// although start-up's own tables completed - the ruled V3A-24 behaviour, pinned here.
TEST(M11X14Gates, FailingInittermEAfterStartupIsPinned) {
    const Proc native = run_native("initterm e_fail");
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, 0u) << native.out;
    EXPECT_EQ(native.out, "initterm e_fail\ninitterm e_fail r=42 calls=2\ninitterm e_fail returned\n") << native.out;
    const RunnerResult rr = run_gates("initterm e_fail");
    const std::string d = describe(rr);
    ASSERT_EQ(rr.guests.size(), 2u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.out, native.out) << d;
    EXPECT_EQ(field(g, "executed"), "1") << d;
    EXPECT_EQ(field(g, "code"), "0") << d;
    EXPECT_EQ(field(g, "stranded"), "0") << d;
    EXPECT_EQ(field(g, "started"), "3") << d;
    EXPECT_EQ(field(g, "completed"), "2") << d;
    EXPECT_EQ(field(g, "g3"), "Failed") << d;
    EXPECT_EQ(field(g, "g3diags"), "G3_INITIALIZERS_INCOMPLETE") << d;
    const Guest& ok = rr.guests[1];
    EXPECT_EQ(ok.out, "ok\n") << d;
    EXPECT_EQ(field(ok, "g3"), "Passed") << d;
    EXPECT_EQ(field(ok, "started"), "2") << d;
    EXPECT_EQ(field(ok, "completed"), "2") << d;
}

// ---- V3A-23: the issued-handle table ---------------------------------------------------------------------------------

// With the table's capacity lowered to 64 (test knob GuestProcessConfig::issued_handle_limit; the guest main thread
// holds one entry), every function that issues a handle the table holds refuses the next one with NULL /
// INVALID_HANDLE_VALUE and ERROR_NOT_ENOUGH_MEMORY, and records a refusal naming itself and the limit; once the guest
// closed its handles, the same function issues again. Natively all 80 succeed (not limited at this size).
TEST(M11X14Handles, ReachingTheLimitIsARecordedRefusalInEveryIssuingFunction) {
    struct Kind {
        const char* kind;
        const char* function;
    };
    for (const Kind k : {Kind{"thread", "CreateThread"}, Kind{"susp", "CreateThread"}, Kind{"semaphore", "CreateSemaphore"},
                         Kind{"mutex", "CreateMutex"}, Kind{"findfile", "FindFirstFile"}}) {
        SCOPED_TRACE(k.kind);
        const RunnerResult rr = run_runner(std::string{"hlimit "} + k.kind + " 80", 64u);
        const std::string d = describe(rr);
        ASSERT_GE(rr.guests.size(), 1u) << d;
        const Guest& g = rr.guests[0];
        EXPECT_EQ(field(g, "code"), "0") << d;
        EXPECT_NE(g.out.find(std::string{"hlimit "} + k.kind + " n=80 made=63 first_fail=63 err=8\n"), std::string::npos)
            << d;
        EXPECT_NE(g.out.find(std::string{"hlimit "} + k.kind + " closed=63 again=ok\n"), std::string::npos) << d;
        EXPECT_EQ(refusals_with(g, {k.function, "handle limit reached - the guest holds 64 issued handles"}), 17u) << d;
        expect_host_survived(rr);
    }
}

// At the default capacity (1,048,576) the table never limits what the verifier's reproducers do: 5000 threads created
// and joined with their handles kept succeed as natively, and the 4097th thread created suspended with its handle
// kept gets X12's suspension-table refusal (4096 entries) - not a handle-limit one.
TEST(M11X14Handles, DefaultCapacityLeavesTheX12SuspensionCapFirst) {
    {
        const Proc native = run_native("hlimit thread 5000", 300000);
        ASSERT_TRUE(native.started);
        EXPECT_NE(native.out.find("hlimit thread n=5000 made=5000 first_fail=-1 err=0\n"), std::string::npos) << native.out;
        const RunnerResult rr = run_runner("hlimit thread 5000");
        const std::string d = describe(rr);
        ASSERT_GE(rr.guests.size(), 1u) << d;
        EXPECT_EQ(rr.guests[0].out, native.out) << d;
        EXPECT_TRUE(rr.guests[0].refusals.empty()) << d;
        expect_host_survived(rr);
    }
    {
        const RunnerResult rr = run_runner("hlimit susp 4097");
        const std::string d = describe(rr);
        ASSERT_GE(rr.guests.size(), 1u) << d;
        const Guest& g = rr.guests[0];
        EXPECT_NE(g.out.find("hlimit susp n=4097 made=4096 first_fail=4096 err=8\n"), std::string::npos) << d;
        EXPECT_NE(g.out.find("hlimit susp resumed=4096 joined=4096\n"), std::string::npos) << d;
        EXPECT_EQ(refusals_with(g, {"CreateThread", "CREATE_SUSPENDED: 4096"}), 1u) << d;
        EXPECT_EQ(refusals_with(g, {"handle limit"}), 0u) << d;
        expect_host_survived(rr);
    }
}

// A guest that leaves 100,000 semaphore handles open (natively harmless) is torn down: teardown closes every one.
// Measured and printed: run and teardown time, private bytes of the host process before the guest, at its end and
// after teardown. The bound asserted is generous (60 s); the measured values are in the output.
TEST(M11X14Handles, AGuestLeaving100000HandlesOpenIsTornDown) {
    const RunnerResult rr = run_runner("hold 100000", 0u, 300u);
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.out, "hold made=100000\n") << d;
    EXPECT_EQ(field(g, "code"), "0") << d;
    EXPECT_TRUE(g.refusals.empty()) << d;
    const auto num = [&](const char* k) { return std::strtoull(field(g, k).c_str(), nullptr, 10); };
    EXPECT_LT(num("teardown_ms"), 60000u) << d;
    std::cout << "[ hold 100000 ] run_ms=" << num("run_ms") << " teardown_ms=" << num("teardown_ms")
              << " private bytes: before=" << num("mem_begin") << " at end of run=" << num("mem_run")
              << " after teardown=" << num("mem_end") << "\n";
    expect_host_survived(rr);
}

// Measured (not part of V3A-23, which is the issued-handle table): every thread a guest creates keeps an entry in the
// kernel's guest handle table (65536 entries) until the guest process ends, even after the thread ended and the guest
// closed its handle. A guest that creates, joins and closes 70000 threads one after the other (natively harmless)
// gets NULL / ERROR_NOT_ENOUGH_MEMORY from its 65536th CreateThread (the main thread holds one entry). Pinned as a
// remaining difference; the failure is a recorded refusal (it was silent).
TEST(M11X14Handles, ThreadsOverAGuestsLifetimeAreLimitedByTheKernelHandleTableWithARecord) {
    const RunnerResult rr = run_runner("threads 70000", 0u, 600u);
    const std::string d = describe(rr);
    ASSERT_GE(rr.guests.size(), 1u) << d;
    const Guest& g = rr.guests[0];
    EXPECT_NE(g.out.find("threads n=70000 ok=65535 first_fail=65535 err=8\n"), std::string::npos) << d;
    // Every failure is counted; the first 64 are kept as records (kMaxRefusalRecords).
    EXPECT_EQ(field(g, "refusals"), std::to_string(70000u - 65535u)) << d;
    EXPECT_EQ(refusals_with(g, {"CreateThread", "guest CreateThread: the guest thread could not be created",
                                "max_handles limit reached"}),
              64u)
        << d;
    expect_host_survived(rr);
}

#endif  // PZ_M11_X14_DIR

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 5 && std::wcscmp(argv[1], L"--x14-runner") == 0) {
        return runner_main(argc, argv);
    }
    if (argc >= 3 && std::wcscmp(argv[1], L"--x14-gates") == 0) {
        return runner_gates(argc, argv);
    }
    if (argc >= 3 && std::wcscmp(argv[1], L"--x14-lifetime") == 0) {
        return runner_lifetime(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
