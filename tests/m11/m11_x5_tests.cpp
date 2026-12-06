// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X5: differential tests (native vs guest, the same executable) for the guest-private VirtualAlloc family
// (V3A-8), image page protections (V3A-9) and path forms (V3A-10). The harness follows tests/m11/m11_x3_tests.cpp;
// the guest is tests/exec/payloads/m11/x5/m11_x5_app.cpp. Guests run in a child process of this executable (the
// runner), never inside the gtest process.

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
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/guest_process.hpp"

namespace {

namespace fs = std::filesystem;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;

constexpr const wchar_t* kExe = L"m11_x5_app.exe";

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

void out_line(const std::string& s) {
    DWORD n = 0;
    const std::string l = s + "\n";
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), l.data(), static_cast<DWORD>(l.size()), &n, nullptr);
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

// ==== Runner (child process) =================================================================================

struct InProc {
    bool loaded{false};
    std::string load_error;
    pz::abi::GuestExitStatus status{};
    pz::abi::GuestRunFacts facts{};
    std::string out;
    ULONGLONG ms{0};
};

InProc run_inproc(const fs::path& dir, const std::vector<std::wstring>& args) {
    InProc g{};
    static unsigned seq = 0;
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x5_" + std::to_string(GetCurrentProcessId()) + "_" +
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
    const ULONGLONG t0 = GetTickCount64();
    {
        GuestProcessConfig cfg{};
        cfg.host_package_root = dir;
        cfg.exe_relative_path = kExe;
        cfg.arguments = args;
        cfg.timeout = std::chrono::seconds{60};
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
            (*gp)->teardown();
            if (const std::size_t q = GuestProcess::host_quarantine_stranded_threads(); q != 0u) {
                g.status.stranded_threads = std::max(g.status.stranded_threads, q);
                g.status.quarantined = true;
            }
        }
    }
    g.ms = GetTickCount64() - t0;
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
                        "GUEST_END %d loaded=%d reason=%s code=%u stranded=%zu quarantined=%d refusals=%llu ms=%llu", n,
                        g.loaded ? 1 : 0, std::string{pz::abi::to_string(g.status.reason)}.c_str(), g.status.exit_code,
                        g.status.stranded_threads, g.status.quarantined ? 1 : 0,
                        static_cast<unsigned long long>(g.facts.refusals_total), static_cast<unsigned long long>(g.ms));
    out_line(buf);
    if (!g.loaded) {
        out_line("GUEST_LOAD_ERROR " + g.load_error);
    }
    for (const auto& r : g.facts.refusals) {
        out_line("GUEST_REFUSAL " + r.module + " " + r.function + " " + r.detail);
    }
}

int runner_main(int argc, wchar_t** argv) {
    // argv: <self> --x5-runner <dir> [guest args...]. A second guest runs in the same host: "probe"
    // of the addresses the first one printed ("leak=0x..."), else "ok".
    if (argc < 3) {
        return 3;
    }
    const fs::path dir = argv[2];
    std::vector<std::wstring> args;
    for (int i = 3; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    DWORD handles_before = 0;
    (void)GetProcessHandleCount(GetCurrentProcess(), &handles_before);
    const InProc first = run_inproc(dir, args);
    DWORD handles_after = 0;
    (void)GetProcessHandleCount(GetCurrentProcess(), &handles_after);
    report(1, first);
    out_line("HOST_HANDLES before=" + std::to_string(handles_before) + " after=" + std::to_string(handles_after));
    std::vector<std::wstring> second{L"probe"};
    int k = 0;
    for (const std::string& l : lines_of(first.out)) {
        if (l.rfind("leak=", 0) == 0) {
            second.push_back(widen(l.substr(5)));
            // The host's own view after the teardown, before anything else runs in it.
            const auto a = static_cast<std::uintptr_t>(std::strtoull(l.c_str() + 5, nullptr, 0));
            MEMORY_BASIC_INFORMATION q{};
            const SIZE_T r = VirtualQuery(reinterpret_cast<const void*>(a), &q, sizeof(q));
            out_line("HOST_AFTER_TEARDOWN " + std::to_string(k++) + " r=" + std::to_string(r) +
                     " state=" + std::to_string(q.State));
        }
    }
    if (second.size() == 1u) {
        second = {L"ok"};
    }
    report(2, run_inproc(dir, second));
    return 0;
}

// Host memory in use: committed private bytes, and the address space that is not free.
struct HostMemory {
    std::uint64_t private_bytes{0};
    std::uint64_t address_space{0};
};

HostMemory host_memory() {
    HostMemory m{};
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        m.private_bytes = pmc.PrivateUsage;
    }
    std::uintptr_t a = 0u;
    MEMORY_BASIC_INFORMATION q{};
    while (VirtualQuery(reinterpret_cast<const void*>(a), &q, sizeof(q)) == sizeof(q)) {
        if (q.State != MEM_FREE) {
            m.address_space += q.RegionSize;
        }
        const std::uintptr_t next = reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize;
        if (next <= a) {
            break;
        }
        a = next;
    }
    return m;
}

int cycles_main(int argc, wchar_t** argv) {
    // argv: <self> --x5-cycles <dir> <n> [guest args...]: n private guests in one host, one after the other. Prints
    // the host's memory after guest 10 and after the last one, and every guest that did not end with code 0.
    if (argc < 4) {
        return 3;
    }
    const fs::path dir = argv[2];
    const int n = std::max(11, _wtoi(argv[3]));
    std::vector<std::wstring> args;
    for (int i = 4; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    HostMemory at10{};
    HostMemory peak{};
    int failed = 0;
    int leaked = 0;     // "leak=" addresses the guests printed
    int unreleased = 0; // of those, not free in the host right after the guest's teardown
    for (int i = 1; i <= n; ++i) {
        const InProc g = run_inproc(dir, args);
        if (!g.loaded || g.status.exit_code != 0u || g.status.stranded_threads != 0u) {
            ++failed;
            report(i, g);
        }
        for (const std::string& l : lines_of(g.out)) {
            if (l.rfind("leak=", 0) == 0) {
                ++leaked;
                const auto a = static_cast<std::uintptr_t>(std::strtoull(l.c_str() + 5, nullptr, 0));
                MEMORY_BASIC_INFORMATION q{};
                if (VirtualQuery(reinterpret_cast<const void*>(a), &q, sizeof(q)) != sizeof(q) ||
                    q.State != MEM_FREE) {
                    ++unreleased;
                }
            }
        }
        const HostMemory m = host_memory();
        peak.private_bytes = std::max(peak.private_bytes, m.private_bytes);
        peak.address_space = std::max(peak.address_space, m.address_space);
        if (i == 10) {
            at10 = m;
        }
    }
    const HostMemory last = host_memory();
    char buf[256];
    (void)std::snprintf(buf, sizeof(buf),
                        "CYCLES n=%d failed=%d leaked=%d unreleased=%d private10=%llu private_last=%llu "
                        "private_peak=%llu space10=%llu space_last=%llu space_peak=%llu",
                        n, failed, leaked, unreleased, static_cast<unsigned long long>(at10.private_bytes),
                        static_cast<unsigned long long>(last.private_bytes),
                        static_cast<unsigned long long>(peak.private_bytes),
                        static_cast<unsigned long long>(at10.address_space),
                        static_cast<unsigned long long>(last.address_space),
                        static_cast<unsigned long long>(peak.address_space));
    out_line(buf);
    return 0;
}

// ==== Test side ===============================================================================================

#if defined(PZ_M11_X5_DIR)

const fs::path kDir{PZ_M11_X5_DIR};

struct Proc {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    std::string out;
    ULONGLONG ms{0};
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
    const BOOL created = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        cwd.wstring().c_str(), &si, &pi);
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
        if (GetTickCount64() - t0 > limit_ms) {
            r.timed_out = true;
            (void)TerminateProcess(pi.hProcess, 0xDEAD);
        }
    }
    (void)WaitForSingleObject(pi.hProcess, 30000);
    r.ms = GetTickCount64() - t0;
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
    std::vector<std::string> host;  // the runner's own HOST_* lines
};

RunnerResult run_runner(const std::string& guest_args) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(), L"--x5-runner \"" + kDir.wstring() + L"\" " + widen(guest_args), kDir, 180000);
    std::istringstream is(rr.proc.out);
    std::string line;
    Guest* cur = nullptr;
    while (std::getline(is, line)) {
        if (line.rfind("HOST_", 0) == 0) {
            rr.host.push_back(line);
        } else if (line.rfind("GUEST_BEGIN", 0) == 0) {
            rr.guests.emplace_back();
            cur = &rr.guests.back();
        } else if (cur == nullptr) {
            continue;
        } else if (line.rfind("GUEST_END", 0) == 0) {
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

std::string field(const Guest& g, const char* k) {
    const auto it = g.end.find(k);
    return it != g.end.end() ? it->second : std::string{"<missing>"};
}

Proc run_native(const std::string& args) {
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 60000);
    EXPECT_TRUE(native.started);
    EXPECT_FALSE(native.timed_out) << args;
    return native;
}

// The first guest of a runner: loaded, ended with `code`, nothing stranded or quarantined, and the second guest in
// the same host ran ("ok").
const Guest* first_guest(const RunnerResult& rr, const std::string& args, DWORD code = 0u) {
    const std::string d = "runner exit=" + std::to_string(rr.proc.exit_code) + " output:\n" + rr.proc.out;
    if (rr.guests.size() < 2u) {
        ADD_FAILURE() << args << ": " << d;
        return nullptr;
    }
    const Guest& g = rr.guests[0];
    EXPECT_EQ(field(g, "loaded"), "1") << g.load_error;
    EXPECT_EQ(field(g, "code"), std::to_string(code)) << args << "\n" << d;
    EXPECT_EQ(field(g, "stranded"), "0") << d;
    EXPECT_EQ(field(g, "quarantined"), "0") << d;
    EXPECT_EQ(field(rr.guests[1], "code"), "0") << d;
    EXPECT_EQ(rr.proc.exit_code, 0u) << d;
    return &g;
}

// Compares two outputs line by line, naming each line that differs.
void expect_same_lines(const std::string& got, const std::string& want, const std::string& what) {
    const std::vector<std::string> g = lines_of(got);
    const std::vector<std::string> w = lines_of(want);
    EXPECT_EQ(g.size(), w.size()) << what << ": line count";
    for (std::size_t i = 0; i < std::min(g.size(), w.size()); ++i) {
        EXPECT_EQ(g[i], w[i]) << what << ": line " << (i + 1);
    }
}

// The guest's output equals the native run's (line by line) and its exit code too. Returns the first guest.
Guest expect_native(const std::string& args) {
    const Proc native = run_native(args);
    const RunnerResult rr = run_runner(args);
    const Guest* g = first_guest(rr, args, native.exit_code);
    if (g == nullptr) {
        return {};
    }
    expect_same_lines(g->out, native.out, args);
    EXPECT_EQ(rr.guests[1].out, "ok\n") << rr.proc.out;
    return *g;
}

// `native` with each ruled line replaced: {native line, guest line}; every ruled line must occur natively.
std::string apply_rulings(const std::string& native, const std::vector<std::pair<std::string, std::string>>& rulings) {
    std::vector<std::string> l = lines_of(native);
    for (const auto& [from, to] : rulings) {
        bool found = false;
        for (std::string& s : l) {
            if (s == from) {
                s = to;
                found = true;
                break;  // one occurrence per ruling (in order)
            }
        }
        EXPECT_TRUE(found) << "ruled line not in the native output: " << from;
    }
    std::string o;
    for (const std::string& s : l) {
        o += s + "\n";
    }
    return o;
}

std::size_t count_refusals(const Guest& g, const std::string& function, const std::string& text = {}) {
    std::size_t n = 0;
    for (const std::string& r : g.refusals) {
        if (r.find(" " + function + " ") != std::string::npos && r.find(text) != std::string::npos) {
            ++n;
        }
    }
    return n;
}

// Refusals of `function` whose text ends with `tail`.
std::size_t count_refusals_ending(const Guest& g, const std::string& function, const std::string& tail) {
    std::size_t n = 0;
    for (const std::string& r : g.refusals) {
        if (r.find(" " + function + " ") != std::string::npos && r.size() >= tail.size() &&
            r.compare(r.size() - tail.size(), tail.size(), tail) == 0) {
            ++n;
        }
    }
    return n;
}

// ---- V3A-8: the VirtualAlloc family on the guest's own reservations --------------------------------------------

// Reserve, commit in pieces (requested addresses, unaligned starts and sizes), guard pages hit once, read-only and
// no-access faults, decommit / recommit, MEM_RESET, region edges, release from the middle, invalid sizes / types /
// protections, requested free / occupied / unaligned addresses, VirtualQuery lengths, and thread-pool objects in
// committed / reserved / released pages: every line equals the native run's.
TEST(M11X5, VirtualAllocFamilyMatchesNative) {
    for (int i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        const Guest g = expect_native("vm");
        EXPECT_EQ(count_refusals(g, "VirtualAlloc"), 0u);
        EXPECT_EQ(count_refusals(g, "VirtualFree"), 0u);
        EXPECT_EQ(count_refusals(g, "VirtualQuery"), 0u);
        EXPECT_EQ(count_refusals(g, "VirtualProtect"), 0u);
    }
}

// The limit: the guest's reservations together may not exceed 7,600,000,000 bytes (the Series S title-accessible
// budget, ADR-033). Natively (measured) every request here succeeds; the guest gets ERROR_NOT_ENOUGH_MEMORY and a
// recorded refusal for each reservation over the limit, and the limit frees up when a reservation is released.
TEST(M11X5, VirtualMemoryLimitIsARecordedRefusal) {
    const Proc native = run_native("vm_limit");
    EXPECT_EQ(native.out,
              "VA(reserve 6 GiB) ok=1\n"
              "VA(reserve 2 GiB more) ok=1\n"
              "VA(commit 1 GiB inside the 6 GiB) ok=1 at=0\n"
              "VA(reserve 2 GiB after the release) ok=1\n"
              "VA(reserve 8 GiB) ok=1\n"
              "VA(commit|reserve 8 GiB) ok=1\n"
              "2000 small reservations: 2000\n"
              "vm_limit done\n");
    const RunnerResult rr = run_runner("vm_limit");
    const Guest* g = first_guest(rr, "vm_limit");
    ASSERT_NE(g, nullptr);
    EXPECT_EQ(g->out,
              "VA(reserve 6 GiB) ok=1\n"
              "VA(reserve 2 GiB more) ok=0 err=8\n"
              "VA(commit 1 GiB inside the 6 GiB) ok=1 at=0\n"
              "VA(reserve 2 GiB after the release) ok=1\n"
              "VA(reserve 8 GiB) ok=0 err=8\n"
              "VA(commit|reserve 8 GiB) ok=0 err=8\n"
              "2000 small reservations: 2000\n"
              "vm_limit done\n")
        << rr.proc.out;
    EXPECT_EQ(count_refusals(*g, "VirtualAlloc", "virtual-memory limit of 7600000000 bytes"), 3u) << rr.proc.out;
}

// A guest that exits without releasing its reservations (committed and touched, and one reserved only): at
// teardown every one is released - the host finds each address free right after the teardown, and a second guest
// in the same host gets the native answers for free memory there (or, where the host has meanwhile reused the
// range for itself, the recorded refusals for host memory - never the first guest's pages).
TEST(M11X5, ReservationsAreReleasedAtTeardown) {
    for (int i = 0; i < 2; ++i) {
        SCOPED_TRACE(i);
        const RunnerResult rr = run_runner("leak 4 16");
        const Guest* g = first_guest(rr, "leak 4 16");
        ASSERT_NE(g, nullptr);
        ASSERT_NE(g->out.find("leaked\n"), std::string::npos) << rr.proc.out;
        std::vector<std::string> after;
        for (const std::string& l : rr.host) {
            if (l.rfind("HOST_AFTER_TEARDOWN", 0) == 0) {
                after.push_back(l);
            }
        }
        ASSERT_EQ(after.size(), 5u) << rr.proc.out;
        for (std::size_t k = 0; k < after.size(); ++k) {
            EXPECT_EQ(after[k], "HOST_AFTER_TEARDOWN " + std::to_string(k) + " r=48 state=65536") << rr.proc.out;
        }
        const Guest& probe = rr.guests[1];
        const std::vector<std::string> got = lines_of(probe.out);
        ASSERT_EQ(got.size(), 20u) << rr.proc.out;
        std::size_t reused = 0;
        std::size_t free_now = 0;
        std::size_t own = 0;
        std::size_t native_denied = 0;  // access-denied answers that are the native ones (a commit over an image)
        std::size_t denied = 0;  // every other access-denied answer is a recorded refusal, and nothing else is
        for (const std::string& l : got) {
            const bool at_end = l.size() >= 6 && l.compare(l.size() - 6, 6, " err=5") == 0;
            denied += (at_end || l.find(" err=5 ") != std::string::npos) ? 1 : 0;
        }
        for (int k = 0; k < 5; ++k) {
            const std::string w = "probe " + std::to_string(k);
            const std::vector<std::string> free_answer{"VQ(" + w + ") ok=1 r=48 at=0 alloc=null state=0x10000",
                                                       "VF(" + w + ") ok=0 err=487",
                                                       "VP(" + w + ",0x2) ok=0 err=487 old=0x1",
                                                       "VA(" + w + ") ok=0 err=487"};
            const std::vector<std::string> host_answer{"VQ(" + w + ") ok=0 err=5", "VF(" + w + ") ok=0 err=5",
                                                       "VP(" + w + ",0x2) ok=0 err=5 old=0xdead",
                                                       "VA(" + w + ") ok=0 err=5"};
            const std::vector<std::string> mine(got.begin() + 4 * k, got.begin() + 4 * k + 4);
            if (mine == host_answer) {
                ++reused;  // the host took the range for itself
            } else if (mine[0].rfind("VQ(" + w + ") ok=1", 0) == 0 && mine[0].find("state=0x10000") == std::string::npos) {
                // The range now holds the probing guest's own memory (measured: its EXE image or a private runtime
                // module's image, or its stack, can be placed there - the guest heap is never described); it is
                // not the first guest's: each of those was a private allocation starting exactly at the probed
                // address.
                EXPECT_FALSE(mine[0].find("type=0x20000") != std::string::npos &&
                             mine[0].find(" alloc=base ") != std::string::npos)
                    << "a private allocation starting at a released address: " << rr.proc.out;
                const auto q = kv_line(mine[0]);
                if (q.count("type") != 0u && q.at("type") == "0x1000000") {
                    // An image page (measured: the headers of the EXE or of a runtime module placed there). Each
                    // answer is the one the runtime gives image pages by rule, as natively: VirtualFree of image
                    // pages fails with ERROR_INVALID_PARAMETER; PAGE_READONLY neither makes a page writable or
                    // executable nor takes read access away, so it is served with the page's real old protection
                    // (image_protect, V3A-9 / V3A-14 b); a commit over an image fails with ERROR_ACCESS_DENIED as
                    // natively (the native answer, not a refusal).
                    EXPECT_EQ(mine[1], "VF(" + w + ") ok=0 err=87") << rr.proc.out;
                    EXPECT_EQ(mine[2], "VP(" + w + ",0x2) ok=1 err=0 old=" + (q.count("prot") != 0u ? q.at("prot") : "?"))
                        << rr.proc.out;
                    EXPECT_EQ(mine[3], "VA(" + w + ") ok=0 err=5") << rr.proc.out;
                    ++native_denied;
                } else {
                    // The probing guest's stack: releasing it is refused, and so is PAGE_READONLY (its pages stay
                    // read-write, X9 ruling a). A commit that leaves the pages read-write is served on the part of
                    // the stack the guest runs on (X9 ruling a: _resetstkoflw) and refused on the host's part.
                    EXPECT_EQ(mine[1], "VF(" + w + ") ok=0 err=5") << rr.proc.out;
                    EXPECT_EQ(mine[2], "VP(" + w + ",0x2) ok=0 err=5 old=0xdead") << rr.proc.out;
                    EXPECT_TRUE(mine[3] == "VA(" + w + ") ok=0 err=5" || mine[3] == "VA(" + w + ") ok=1 at=0")
                        << rr.proc.out;
                }
                ++own;
            } else {
                EXPECT_EQ(mine, free_answer) << rr.proc.out;
                ++free_now;
            }
        }
        EXPECT_EQ(probe.refusals.size(), denied - native_denied) << rr.proc.out;
        EXPECT_EQ(free_now + reused + own, 5u) << rr.proc.out;
    }
}

// 200 guests in one host, each leaking 4 x 8 MiB committed and touched plus a 16 MiB reservation: every leaked
// address is free in the host right after its guest's teardown, and the host's committed bytes and address space
// stay flat (each leak alone would add 48 MiB of address space, 32 MiB of it committed).
TEST(M11X5, TwoHundredLeakingGuestsLeaveHostMemoryFlat) {
    const Proc p = run_process(self_path(), L"--x5-cycles \"" + kDir.wstring() + L"\" 200 leak 4 8", kDir, 850000);
    ASSERT_TRUE(p.started);
    ASSERT_FALSE(p.timed_out) << p.out;
    const std::size_t at = p.out.find("CYCLES ");
    ASSERT_NE(at, std::string::npos) << p.out;
    const auto kv = kv_line(p.out.substr(at));
    const auto num = [&](const char* k) { return std::strtoull(kv.at(k).c_str(), nullptr, 10); };
    EXPECT_EQ(kv.at("failed"), "0") << p.out;
    EXPECT_EQ(kv.at("leaked"), "1000") << p.out;  // 5 per guest
    EXPECT_EQ(kv.at("unreleased"), "0") << p.out;
#if defined(__SANITIZE_ADDRESS__)
    // AddressSanitizer build: the sanitizer's quarantine and shadow memory for the host's own allocations grow by
    // a few MiB per guest (measured: about 3.7 MiB committed and 0.7 MiB of address space per guest over 190
    // guests). The bound per guest stays below one leaked 8 MiB block, so a leaked block or reservation still fails.
    constexpr unsigned long long kSlack = 190ull * (6ull << 20);
#else
    constexpr unsigned long long kSlack = 64ull << 20;  // less than two leaking guests
#endif
    EXPECT_LT(num("private_last"), num("private10") + kSlack) << p.out;
    EXPECT_LT(num("space_last"), num("space10") + kSlack) << p.out;
    EXPECT_LT(num("space_peak"), num("space10") + kSlack) << p.out;
}

// ---- V3A-8: VirtualQuery inside the guest's images ------------------------------------------------------------

// The headers, the first, middle and last byte of every section, and the image's last byte of the EXE, ucrtbase and
// vcruntime140: MEM_IMAGE, AllocationBase the module, AllocationProtect PAGE_EXECUTE_WRITECOPY, the region's
// protection and size as natively (writable pages print as "w": natively PAGE_WRITECOPY until written).
TEST(M11X5, ImageQueriesMatchNative) {
    for (int i = 0; i < 2; ++i) {
        SCOPED_TRACE(i);
        const Guest g = expect_native("img");
        EXPECT_TRUE(g.refusals.empty()) << g.out;
    }
}

// ---- V3A-9: protections of image pages --------------------------------------------------------------------------

// Every transition of a code page (a function alone in its own code section), of read-only data, written data and
// header pages, and of a range over the code section and the section after it. Natively all succeed; the rulings:
//   - image code is immutable (ADR-014): making a page of an executable section writable (PAGE_READWRITE,
//     PAGE_WRITECOPY, PAGE_EXECUTE_READWRITE, PAGE_EXECUTE_WRITECOPY, with or without modifiers) is a recorded
//     refusal, ERROR_ACCESS_DENIED, the old protection not written - so the next change reports the code page's
//     unchanged PAGE_EXECUTE_READ as its old protection (natively the write-copy protection the refused call set);
//   - executable protections are given back only to pages of executable sections: on data, read-only data and
//     header pages they stay the recorded refusal of executable guest memory (X3) - so the following line reports
//     the unchanged protection;
//   - X9 (V3A-14, ruling b): a protection that takes read access (no access, guard) from a page holding the
//     image's unwind data is a recorded refusal. The pages used here (their own sections, .x5x / .x5r / .x5d, and
//     the headers) hold none, so none of their lines is refused for it (tests/m11/m11_x9_tests.cpp covers the
//     pages that do);
//   - every other transition (no access, read-only, execute, execute-read, guard) is native, line for line.
TEST(M11X5, ImagePageProtectionsFollowTheRulings) {
    const Proc native = run_native("img_prot");
    const RunnerResult rr = run_runner("img_prot");
    const Guest* g = first_guest(rr, "img_prot");
    ASSERT_NE(g, nullptr);
    const std::string refused_w = "ok=0 err=5 old=0xdead";
    const std::string want =
        apply_rulings(native.out, {
                                      {"VP(code,0x4) ok=1 err=0 old=0x20", "VP(code,0x4) " + refused_w},
                                      {"VP(code back,0x20) ok=1 err=0 old=0x8", "VP(code back,0x20) ok=1 err=0 old=0x20"},
                                      {"VP(code,0x8) ok=1 err=0 old=0x20", "VP(code,0x8) " + refused_w},
                                      {"VP(code back,0x20) ok=1 err=0 old=0x8", "VP(code back,0x20) ok=1 err=0 old=0x20"},
                                      {"VP(code,0x40) ok=1 err=0 old=0x20", "VP(code,0x40) " + refused_w},
                                      {"VP(code back,0x20) ok=1 err=0 old=0x80", "VP(code back,0x20) ok=1 err=0 old=0x20"},
                                      {"VP(code,0x80) ok=1 err=0 old=0x20", "VP(code,0x80) " + refused_w},
                                      {"VP(code back,0x20) ok=1 err=0 old=0x80", "VP(code back,0x20) ok=1 err=0 old=0x20"},
                                      {"VP(code,0x104) ok=1 err=0 old=0x20", "VP(code,0x104) " + refused_w},
                                      {"VP(code back,0x20) ok=1 err=0 old=0x108", "VP(code back,0x20) ok=1 err=0 old=0x20"},
                                      {"VP(code and the next section to PAGE_EXECUTE_READ,0x20) ok=1 err=0 old=0x20",
                                       "VP(code and the next section to PAGE_EXECUTE_READ,0x20) " + refused_w},
                                      {"VQ(next section) ok=1 prot=0x20 type=0x1000000",
                                       "VQ(next section) ok=1 prot=0x2 type=0x1000000"},
                                      {"VP(next section back,0x2) ok=1 err=0 old=0x20",
                                       "VP(next section back,0x2) ok=1 err=0 old=0x2"},
                                      {"VP(code and the next section to PAGE_READWRITE,0x4) ok=1 err=0 old=0x20",
                                       "VP(code and the next section to PAGE_READWRITE,0x4) " + refused_w},
                                      {"VQ(next section) ok=1 prot=0x4 type=0x1000000",
                                       "VQ(next section) ok=1 prot=0x2 type=0x1000000"},
                                      {"VP(code back,0x20) ok=1 err=0 old=0x8", "VP(code back,0x20) ok=1 err=0 old=0x20"},
                                      {"VP(ro to PAGE_EXECUTE_READ,0x20) ok=1 err=0 old=0x2",
                                       "VP(ro to PAGE_EXECUTE_READ,0x20) " + refused_w},
                                      {"VP(ro back,0x2) ok=1 err=0 old=0x20", "VP(ro back,0x2) ok=1 err=0 old=0x2"},
                                      {"VP(ro to PAGE_EXECUTE,0x10) ok=1 err=0 old=0x2",
                                       "VP(ro to PAGE_EXECUTE,0x10) " + refused_w},
                                      {"VP(ro back,0x2) ok=1 err=0 old=0x10", "VP(ro back,0x2) ok=1 err=0 old=0x2"},
                                      {"VP(rw to PAGE_EXECUTE_READ,0x20) ok=1 err=0 old=0x2",
                                       "VP(rw to PAGE_EXECUTE_READ,0x20) " + refused_w},
                                      {"VP(rw to PAGE_NOACCESS,0x1) ok=1 err=0 old=0x20",
                                       "VP(rw to PAGE_NOACCESS,0x1) ok=1 err=0 old=0x2"},
                                      {"VP(headers to PAGE_EXECUTE_READ,0x20) ok=1 err=0 old=0x2",
                                       "VP(headers to PAGE_EXECUTE_READ,0x20) " + refused_w},
                                      {"VP(headers back,0x2) ok=1 err=0 old=0x20", "VP(headers back,0x2) ok=1 err=0 old=0x2"},
                                  });
    expect_same_lines(g->out, want, "img_prot (private)");
    EXPECT_EQ(count_refusals(*g, "VirtualProtect", "image code is immutable"), 6u) << rr.proc.out;
    EXPECT_EQ(count_refusals(*g, "VirtualProtect", "never becomes executable"), 5u) << rr.proc.out;
    EXPECT_EQ(count_refusals(*g, "VirtualProtect", "holding the image's unwind data"), 0u) << rr.proc.out;
    EXPECT_EQ(g->refusals.size(), 11u) << rr.proc.out;
}

// Writable requests on read-only data, data and header pages are native: the page becomes copy-on-write.
TEST(M11X5, WritableRequestsOnImageDataPagesMatchNative) {
    const Guest g = expect_native("img_write");
    EXPECT_TRUE(g.refusals.empty()) << g.out;
}

// The family on memory the guest did not allocate: the image answers natively (a commit over it is denied, a
// release or decommit is invalid); a heap block is host-provided memory - natively a commit there succeeds and a
// release fails 487, the guest gets a recorded refusal (ERROR_ACCESS_DENIED) for both.
TEST(M11X5, ForeignMemoryIsRefusedOrNative) {
    const Proc native = run_native("foreign");
    const RunnerResult rr = run_runner("foreign");
    const Guest* g = first_guest(rr, "foreign");
    ASSERT_NE(g, nullptr);
    std::string commit_heap;
    for (const std::string& l : lines_of(native.out)) {
        if (l.rfind("VA(commit over a heap block) ok=1", 0) == 0) {
            commit_heap = l;
        }
    }
    ASSERT_FALSE(commit_heap.empty()) << native.out;
    const std::string want =
        apply_rulings(native.out, {{commit_heap, "VA(commit over a heap block) ok=0 err=5"},
                                   {"VF(release a heap block) ok=0 err=487", "VF(release a heap block) ok=0 err=5"}});
    expect_same_lines(g->out, want, "foreign (private)");
    EXPECT_EQ(count_refusals(*g, "VirtualAlloc", "did not reserve"), 1u) << rr.proc.out;
    EXPECT_EQ(count_refusals(*g, "VirtualFree", "did not allocate"), 1u) << rr.proc.out;
}

// ---- V3A-10: path forms, the NUL device, other DOS devices ----------------------------------------------------

// The package: x5_data.txt and x5_sub\x5_inner.txt inside it, x5_outside.txt in the directory above it (what the
// escapes reach natively). x5_nodir and x5_missing* never exist.
void ensure_files() {
    std::error_code ec;
    fs::create_directories(kDir / "x5_sub", ec);
    std::ofstream(kDir / "x5_data.txt", std::ios::binary | std::ios::trunc) << "X5-DATA";
    std::ofstream(kDir / "x5_sub" / "x5_inner.txt", std::ios::binary | std::ios::trunc) << "X5-INNER";
    std::ofstream(kDir.parent_path() / "x5_outside.txt", std::ios::binary | std::ios::trunc) << "X5-OUTSIDE";
}

// Every path form through CreateFile, GetFileAttributes and FindFirstFile (non-final components with trailing
// periods and spaces, segments of only periods, final-component trimming, trailing separators after files and
// directories and at the end of search patterns, wildcards and invalid characters, the NUL device for reading,
// writing and every disposition, through the CRT too) equals the native run line by line. The rulings:
//   - "nul.txt" is a DOS device name with an extension: refused as today (F15) - natively not found (2);
//   - "nul.txt:", "nul:x", "nul::$DATA": a ':' after a device name stays refused - natively 123 / 2 / 2;
//   - "nul\x5_data.txt", "nul\": a DOS device name as a directory stays refused - natively 3 / 2.
TEST(M11X5, PathFormsMatchNative) {
    ensure_files();
    for (int i = 0; i < 2; ++i) {
        SCOPED_TRACE(i);
        const Proc native = run_native("paths");
        const RunnerResult rr = run_runner("paths");
        const Guest* g = first_guest(rr, "paths");
        ASSERT_NE(g, nullptr);
        const std::string want = apply_rulings(native.out, {
                                                               {"open[nul.txt] ok=0 err=2", "open[nul.txt] ok=0 err=5"},
                                                               {"open[nul.txt:] ok=0 err=123", "open[nul.txt:] ok=0 err=5"},
                                                               {"open[nul:x] ok=0 err=2", "open[nul:x] ok=0 err=5"},
                                                               {"open[nul::$DATA] ok=0 err=2", "open[nul::$DATA] ok=0 err=5"},
                                                               {"open[nul\\x5_data.txt] ok=0 err=3",
                                                                "open[nul\\x5_data.txt] ok=0 err=5"},
                                                               {"open[nul\\] ok=0 err=2", "open[nul\\] ok=0 err=5"},
                                                               {"attr[nul.txt] ok=0 err=2 attr=0x0",
                                                                "attr[nul.txt] ok=0 err=5 attr=0x0"},
                                                           });
        expect_same_lines(g->out, want, "paths (private)");
        // The refusals are exactly the six ruled opens; no invalid name and no missing path is a refusal.
        EXPECT_EQ(g->refusals.size(), 6u) << rr.proc.out;
        for (const char* n : {"nul.txt", "nul.txt:", "nul:x", "nul::$DATA", "nul\\x5_data.txt", "nul\\"}) {
            EXPECT_EQ(count_refusals_ending(*g, "CreateFileW", std::string{"path outside the guest package: "} + n), 1u)
                << n;
        }
    }
}

// Names built from the normalization forms that leave the package: natively each one reaches x5_outside.txt (or
// NUL through the directory above the package); the guest gets a recorded refusal (ERROR_ACCESS_DENIED) for every
// open, ERROR_ACCESS_DENIED for every attribute query and search. "x5_sub\..\.. \x5_outside.txt" does not leave
// the package (".. " is a name, not the parent) and is not found, natively and as a guest.
TEST(M11X5, EscapesBuiltFromTheNewFormsAreRefused) {
    ensure_files();
    const Proc native = run_native("escapes");
    const RunnerResult rr = run_runner("escapes");
    const Guest* g = first_guest(rr, "escapes");
    ASSERT_NE(g, nullptr);
    std::string want;
    std::size_t opens = 0;
    for (const std::string& l : lines_of(native.out)) {
        const std::size_t close = l.find("] ");
        if (l.find("x5_sub\\..\\.. \\") != std::string::npos || close == std::string::npos) {
            want += l + "\n";
            continue;
        }
        EXPECT_NE(l.find("ok=1"), std::string::npos) << "not an escape natively: " << l;
        const std::string head = l.substr(0, close + 1u);
        if (l.rfind("open[", 0) == 0) {
            want += head + " ok=0 err=5\n";
            ++opens;
        } else if (l.rfind("attr[", 0) == 0) {
            want += head + " ok=0 err=5 attr=0x0\n";
        } else {
            want += head + " ok=0 err=5\n";
        }
    }
    expect_same_lines(g->out, want, "escapes (private)");
    EXPECT_EQ(opens, 13u);
    EXPECT_EQ(count_refusals(*g, "CreateFileW", "path outside the guest package"), opens) << rr.proc.out;
}

// Every DOS device name other than NUL (CON, CONIN$, CONOUT$, PRN, AUX, COMn, LPTn, a device name with an extension,
// in a subdirectory, with trailing periods, spaces or ':') stays refused exactly as before: each open a recorded
// refusal with ERROR_ACCESS_DENIED, each attribute query ERROR_ACCESS_DENIED (ERROR_INVALID_NAME with a ':').
TEST(M11X5, OtherDosDevicesStayRefused) {
    const RunnerResult rr = run_runner("devices");
    const Guest* g = first_guest(rr, "devices");
    ASSERT_NE(g, nullptr);
    std::string want;
    std::size_t opens = 0;
    for (const char* n : {"con", "CONIN$", "conout$", "prn", "aux", "AUX", "com1", "COM9", "lpt1", "lpt1.txt", "NUL.txt",
                          "nul.txt", "x5_sub\\con", "x5_sub\\com1.log", "con:", "aux ", "PRN.", "conout$:"}) {
        const std::string s{n};
        want += "open[" + s + "] ok=0 err=5\n";
        want += "attr[" + s + "] ok=0 err=" + (s.back() == ':' ? "123" : "5") + " attr=0x0\n";
        ++opens;
    }
    want += "devices done\n";
    EXPECT_EQ(g->out, want) << rr.proc.out;
    EXPECT_EQ(count_refusals(*g, "CreateFileW", "path outside the guest package"), opens) << rr.proc.out;
    EXPECT_EQ(g->refusals.size(), opens) << rr.proc.out;
}

// NUL handles are the guest's: 500 left open by a guest that exits are closed with it (the host's handle count
// does not grow by them).
TEST(M11X5, NulHandlesAreClosedWithTheGuest) {
    const RunnerResult rr = run_runner("nul_leak 500");
    const Guest* g = first_guest(rr, "nul_leak 500");
    ASSERT_NE(g, nullptr);
    EXPECT_EQ(g->out, "opened=500\n") << rr.proc.out;
    EXPECT_TRUE(g->refusals.empty()) << rr.proc.out;
    std::string handles;
    for (const std::string& l : rr.host) {
        if (l.rfind("HOST_HANDLES", 0) == 0) {
            handles = l;
        }
    }
    ASSERT_FALSE(handles.empty()) << rr.proc.out;
    const auto kv = kv_line(handles);
    const auto before = std::strtoull(kv.at("before").c_str(), nullptr, 10);
    const auto after = std::strtoull(kv.at("after").c_str(), nullptr, 10);
    EXPECT_LT(after, before + 100u) << handles;
}

#endif  // PZ_M11_X5_DIR
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x5-runner") == 0) {
        return runner_main(argc, argv);
    }
    if (argc > 1 && std::wcscmp(argv[1], L"--x5-cycles") == 0) {
        return cycles_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
