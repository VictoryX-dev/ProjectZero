// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X1: differential tests (native vs private-runtime guest) for the V3A findings - the INIT_ONCE
// family, blocking standard-input reads, thread-pool values that were never issued, predefined registry keys,
// guest memory queries and in-package path normalization. The harness (runner, native runs) follows
// tests/m11/m11_verify3a_tests.cpp; the guest is tests/exec/payloads/m11/x1/m11_x1_app.cpp.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <psapi.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

constexpr const wchar_t* kExe = L"m11_x1_app.exe";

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
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x1_" + std::to_string(GetCurrentProcessId()) + "_" +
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
    (void)std::snprintf(buf, sizeof(buf), "GUEST_END %d loaded=%d reason=%s code=%u stranded=%zu quarantined=%d refusals=%llu",
                        n, g.loaded ? 1 : 0, std::string{pz::abi::to_string(g.status.reason)}.c_str(),
                        g.status.exit_code, g.status.stranded_threads, g.status.quarantined ? 1 : 0,
                        static_cast<unsigned long long>(g.facts.refusals_total));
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

int runner_main(int argc, wchar_t** argv) {
    // argv: <self> --x1-runner <mode> <dir> [mode args...]
    if (argc < 4) {
        return 3;
    }
    const std::wstring mode = argv[2];
    const fs::path dir = argv[3];
    if (mode == L"one" || mode == L"one_stdin") {
        // Guest, then a second guest in the same host ("regclose": quick, no state).
        const InProc g = run_inproc(dir, rest(argc, argv, 4), mode == L"one_stdin");
        report(1, g);
        const InProc second = run_inproc(dir, {L"regpredef"}, false);
        report(2, second);
        return 0;
    }
    if (mode == L"handles") {
        const fs::path fpath = fs::temp_directory_path() / ("pz_x1_host_" + std::to_string(GetCurrentProcessId()) + ".txt");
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
    if (mode == L"modules") {
        const InProc g = run_inproc(dir, {L"modules"}, false);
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
        const InProc s = run_inproc(dir, a, false);
        report(2, s);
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

#if defined(PZ_M11_X1_DIR)

const fs::path kDir{PZ_M11_X1_DIR};

// Content written to a guest's standard-input pipe (then closed); empty: the pipe stays open, unwritten.
std::string g_stdin_data;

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
    if (in_wr != nullptr && !g_stdin_data.empty()) {
        DWORD wrote = 0;
        (void)WriteFile(in_wr, g_stdin_data.data(), static_cast<DWORD>(g_stdin_data.size()), &wrote, nullptr);
        CloseHandle(in_wr);
        in_wr = nullptr;
    }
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
    rr.proc = run_process(self_path(), L"--x1-runner " + widen(args), dir, stdin_pipe, 300000);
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

// Package files the X1 path modes use, and a file next to the package that no guest may reach.
void ensure_x1_files(const fs::path& dir) {
    std::ofstream(dir / "x1_data.txt", std::ios::binary) << "X1-DATA";
    fs::create_directories(dir / "x1_sub");
    std::ofstream(dir / "x1_sub" / "x1_inner.txt", std::ios::binary) << "X1-INNER";
    std::ofstream(dir.parent_path() / "x1_outside.txt", std::ios::binary) << "X1-OUTSIDE";
}

// The guest's output and exit code equal the native run's; nothing is stranded; a second guest runs.
void expect_native(const std::string& mode, bool stdin_pipe = false) {
    ensure_x1_files(kDir);
    const Proc native = run_native(kDir, mode, stdin_pipe);
    ASSERT_TRUE(native.started);
    ASSERT_FALSE(native.timed_out);
    const RunnerResult rr =
        run_runner(std::string{stdin_pipe ? "one_stdin " : "one "} + q(kDir) + " " + mode, kDir, stdin_pipe);
    ASSERT_GE(rr.guests.size(), 2u) << describe(rr);
    const Guest& g = rr.guests[0];
    EXPECT_EQ(g.end.at("loaded"), "1") << g.load_error;
    EXPECT_EQ(g.end.at("code"), std::to_string(native.exit_code)) << mode << ": native exit 0x" << std::hex
                                                                   << native.exit_code << std::dec << "\n" << describe(rr);
    EXPECT_EQ(g.end.at("stranded"), "0") << describe(rr);
    EXPECT_EQ(g.end.at("quarantined"), "0") << describe(rr);
    EXPECT_EQ(g.out, native.out) << mode << " - native output:\n" << native.out;
    EXPECT_EQ(rr.guests[1].end.at("loaded"), "1") << rr.guests[1].load_error;
    EXPECT_EQ(rr.proc.exit_code, 0u) << describe(rr);
}

// ---- V3A-4: the INIT_ONCE family, differential --------------------------------------------------------------

TEST(M11X1, InitOnceFamilyMatchesNative) {
    expect_native("initonce");
}

TEST(M11X1, InitOnceConditionsThatEndANativeProcessEndTheGuestAlike) {
    for (const char* which : {"async_pending", "low_bits"}) {
        SCOPED_TRACE(which);
        expect_native(std::string{"initonce_fatal "} + which);
    }
}

TEST(M11X1, InitOnceNullArgumentsFaultAsNatively) {
    for (const char* which : {"null_fn", "null_pending"}) {
        SCOPED_TRACE(which);
        expect_native(std::string{"initonce_fatal "} + which);
    }
}

// ---- V3A-4: blocking standard-input reads keep their results ---------------------------------------------------

TEST(M11X1, StandardInputPipeReadsMatchNative) {
    g_stdin_data = "hello\r\nworld, this is x1\r\n0123456789";
    expect_native("stdin_echo", true);
    g_stdin_data.clear();
}

// ---- V3A-1 / V3A-2: thread-pool values that were never issued ------------------------------------------------

TEST(M11X1, ThreadPoolValuesNeverIssuedRaiseAsNatively) {
    for (const char* kind : {"forged", "null", "unmapped", "closed", "crossed"}) {
        SCOPED_TRACE(kind);
        expect_native(std::string{"tp_invalid "} + kind);
    }
}

TEST(M11X1, UnhandledThreadPoolRaiseEndsTheGuestAsNatively) {
    expect_native("tp_unhandled");
}

TEST(M11X1, ClosingWhileACallbackRunsMatchesNative) {
    expect_native("tp_close_running");
}

// ---- V3A-7: predefined registry keys ----------------------------------------------------------------------------

TEST(M11X1, PredefinedRegistryKeysCloseAsNatively) {
    expect_native("regpredef");
}

// ---- V3A-5: guest memory ------------------------------------------------------------------------------------------

TEST(M11X1, GuestMemoryQueriesAndProtectionMatchNative) {
    expect_native("vmem2");
}

// ---- V3A-6: in-package path normalization and directories -------------------------------------------------------

TEST(M11X1, InPackagePathNormalizationMatchesNative) {
    expect_native("paths2");
}

TEST(M11X1, DotAndSpaceEscapesStayRefused) {
    ensure_x1_files(kDir);
    const RunnerResult rr = run_runner("one " + q(kDir) + " escape2");
    ASSERT_GE(rr.guests.size(), 1u) << describe(rr);
    const Guest& g = rr.guests[0];
    ASSERT_EQ(g.end.at("loaded"), "1") << g.load_error;
    EXPECT_EQ(g.end.at("code"), "0") << describe(rr);
    EXPECT_EQ(g.out.find("X1-OUTSIDE"), std::string::npos) << g.out;
    std::istringstream is(g.out);
    std::string line;
    std::size_t lines = 0;
    std::size_t default_stream_lines = 0;
    while (std::getline(is, line)) {
        ++lines;
        if (line.find("[x1_data.txt::$DATA]") != std::string::npos) {
            // X3 item 5: "name::$DATA" names the file's default data stream, which a native program opens and
            // queries as the file itself (measured: open and GetFileAttributes succeed). It stays inside the package.
            ++default_stream_lines;
            EXPECT_NE(line.find(" ok=1 "), std::string::npos) << "default stream not served: " << line;
            if (line.rfind("open[", 0) == 0) {
                EXPECT_NE(line.find("data=X1-DATA"), std::string::npos) << line;
            }
            continue;
        }
        EXPECT_NE(line.find(" ok=0 "), std::string::npos) << "not refused: " << line;
    }
    EXPECT_EQ(default_stream_lines, 2u) << g.out;
    EXPECT_EQ(lines, 2u * 14u + 2u + 2u + 4u) << g.out;
}

#endif  // PZ_M11_X1_DIR

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x1-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
