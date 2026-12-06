// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X9: differential tests (native vs guest, the same executable) for the protections the host's
// teardown and fault containment depend on - the guest heap (V3A-13), the guest thread's stack and the image's
// unwind data (V3A-14) - the virtual-memory limit's charge per reservation (V3A-12) and the NUL grammar (V3A-16).
// The harness follows tests/m11/m11_x5_tests.cpp; the guest is tests/exec/payloads/m11/x9/m11_x9_app.cpp. Guests run
// in a child process of this executable (the runner), never inside the gtest process, and a second guest always
// runs in the same host after the first.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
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

constexpr const wchar_t* kExe = L"m11_x9_app.exe";

// A sanitizer build of the host (its AddressSanitizer runtime serves the guest heap's blocks).
bool asan_build() noexcept {
#if defined(__SANITIZE_ADDRESS__)
    return true;
#else
    return false;
#endif
}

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
    const fs::path cap_path = fs::temp_directory_path() / ("pz_x9_" + std::to_string(GetCurrentProcessId()) + "_" +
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
    // argv: <self> --x9-runner <dir> [guest args...]. A second guest ("ok") runs in the same host.
    if (argc < 3) {
        return 3;
    }
    const fs::path dir = argv[2];
    std::vector<std::wstring> args;
    for (int i = 3; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    report(1, run_inproc(dir, args));
    report(2, run_inproc(dir, {L"ok"}));
    out_line("HOST_ALIVE");
    return 0;
}

// ==== Test side ===============================================================================================

#if defined(PZ_M11_X9_DIR)

const fs::path kDir{PZ_M11_X9_DIR};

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
    bool host_alive{false};
};

RunnerResult run_runner(const std::string& guest_args) {
    RunnerResult rr{};
    rr.proc = run_process(self_path(), L"--x9-runner \"" + kDir.wstring() + L"\" " + widen(guest_args), kDir, 240000);
    std::istringstream is(rr.proc.out);
    std::string line;
    Guest* cur = nullptr;
    while (std::getline(is, line)) {
        if (line == "HOST_ALIVE") {
            rr.host_alive = true;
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
    const Proc native = run_process((kDir / kExe).wstring(), widen(args), kDir, 120000);
    EXPECT_TRUE(native.started);
    EXPECT_FALSE(native.timed_out) << args;
    return native;
}

// The first guest of a runner: loaded, ended with `code`, nothing stranded or quarantined; the second guest in the
// same host ran ("ok") and the host lived on.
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
    EXPECT_EQ(rr.guests[1].out, "ok\n") << d;
    EXPECT_TRUE(rr.host_alive) << d;
    EXPECT_EQ(rr.proc.exit_code, 0u) << d;
    return &g;
}

// Compares two outputs line by line, naming each line that differs.
void expect_same_lines(const std::string& got, const std::string& want, const std::string& what) {
    const std::vector<std::string> g = lines_of(got);
    const std::vector<std::string> w = lines_of(want);
    EXPECT_EQ(g.size(), w.size()) << what << ": line count\n--- got\n" << got << "--- want\n" << want;
    for (std::size_t i = 0; i < std::min(g.size(), w.size()); ++i) {
        EXPECT_EQ(g[i], w[i]) << what << ": line " << (i + 1);
    }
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

// A line "VP(<name>,0x<prot>) ..." / "VA(<name>) ..." / "VF(<name>) ...": its kind, name and protection.
struct Call {
    std::string kind;  // "VP", "VA", "VF" or "" (another line)
    std::string name;
    unsigned long prot{0};
};

Call parse_call(const std::string& l) {
    Call c{};
    if (l.size() < 4 || l[2] != '(' || (l.rfind("VP", 0) != 0 && l.rfind("VA", 0) != 0 && l.rfind("VF", 0) != 0)) {
        return c;
    }
    const std::size_t close = l.find(") ");
    if (close == std::string::npos) {
        return c;
    }
    c.kind = l.substr(0, 2);
    c.name = l.substr(3, close - 3);
    if (c.kind == "VP") {
        const std::size_t comma = c.name.rfind(",0x");
        if (comma != std::string::npos) {
            c.prot = std::strtoul(c.name.c_str() + comma + 3, nullptr, 16);
            c.name.resize(comma);
        }
    }
    return c;
}

std::string refused_line(const Call& c) {
    if (c.kind == "VP") {
        char p[16];
        (void)std::snprintf(p, sizeof(p), "%lx", c.prot);
        return "VP(" + c.name + ",0x" + p + ") ok=0 err=5 old=0xdead";
    }
    return c.kind + "(" + c.name + ") ok=0 err=5";
}

bool exec_prot(unsigned long p) {
    return (p & 0xF0ul) != 0u;
}

// A ruled expectation: the guest's line for each native line, and the refusal text each refused line records.
struct Ruled {
    std::string want;
    std::map<std::string, std::size_t> texts;  // refusal text -> count
    std::size_t refused{0};
};

using Rule = std::pair<bool, std::string> (*)(const Call&);  // {refused, refusal text}

Ruled apply_rule(const std::string& native, Rule rule) {
    Ruled r{};
    for (const std::string& l : lines_of(native)) {
        const Call c = parse_call(l);
        const auto [refused, text] = c.kind.empty() ? std::pair<bool, std::string>{false, {}} : rule(c);
        if (refused) {
            r.want += refused_line(c) + "\n";
            ++r.texts[text];
            ++r.refused;
        } else {
            r.want += l + "\n";
        }
    }
    return r;
}

constexpr const char* kExecText = "guest memory never becomes executable";
constexpr const char* kNotReserved = "commit or reset of memory the guest did not reserve";
constexpr const char* kNotAllocated = "memory the guest did not allocate with VirtualAlloc";
constexpr const char* kHeapText = "the guest heap's pages stay read-write (the runtime releases the heap in-process)";
constexpr const char* kStackText = "requested on the guest thread's stack: its pages stay read-write";
constexpr const char* kStackAllocText =
    "request on the guest thread's stack other than a commit that leaves its pages read-write";
constexpr const char* kHostFrames = "pages of the guest thread's stack that hold the host's entry frames";
constexpr const char* kOutside = "address range outside one region of the guest's memory";
constexpr const char* kUnwindText = "would take read access from a page holding the image's unwind data";
constexpr const char* kLimitText = "virtual-memory limit of 7600000000 bytes";

void expect_refusals(const Guest& g, const Ruled& r, const std::string& out, const char* fn_vp = "VirtualProtect") {
    std::size_t total = 0;
    for (const auto& [text, n] : r.texts) {
        std::size_t got = 0;
        for (const std::string& l : g.refusals) {
            if (l.find(text) != std::string::npos) {
                ++got;
            }
        }
        EXPECT_EQ(got, n) << "refusals with \"" << text << "\" (" << fn_vp << ")\n" << out;
        total += n;
    }
    EXPECT_EQ(g.refusals.size(), total) << out;
}

// ---- V3A-12: the limit charges whole granules ------------------------------------------------------------------

// A reservation holds its span from its granule-aligned base to its end rounded up to the 64 KiB granularity:
// one-byte, 100-byte (commit|reserve), 65537-byte and at-address reservations are charged that much, and when
// everything is released the charge is exactly 0 again - the whole limit in granules (115,967 granules,
// 7,600,013,312 bytes) can be reserved, one byte more cannot, and the budget itself (7,600,000,000) can. Natively
// every request succeeds; the guest gets ERROR_NOT_ENOUGH_MEMORY and a recorded refusal for each one over the limit.
TEST(M11X9, VirtualMemoryLimitChargesWholeGranules) {
    const char* const kLines[] = {"A the limit less 2 granules",
                                  "A one byte",
                                  "A commit|reserve 100 bytes",
                                  "A one byte more",
                                  "A 65537 bytes",
                                  "A one byte after 65537 bytes",
                                  "A 65536 bytes",
                                  "A one byte after 65536 bytes",
                                  "A one byte more after 65536 bytes",
                                  "B the limit less 4 granules",
                                  "B 4 granules",
                                  "B one byte",
                                  "B at granule 0 + 65535, 2 bytes",
                                  "B at granule 2 + 65535, 2 bytes",
                                  "B one byte after them",
                                  "C the limit in granules",
                                  "C one byte",
                                  "C the limit in granules and one byte",
                                  "C the budget"};
    const std::vector<std::string> over{"A one byte more",
                                        "A one byte after 65537 bytes",
                                        "A one byte more after 65536 bytes",
                                        "B one byte",
                                        "B one byte after them",
                                        "C one byte",
                                        "C the limit in granules and one byte"};
    std::string native_want;
    std::string guest_want;
    for (const char* const l : kLines) {
        native_want += std::string{"VA("} + l + ") ok=1 err=0\n";
        const bool refused = std::find(over.begin(), over.end(), l) != over.end();
        guest_want += std::string{"VA("} + l + (refused ? ") ok=0 err=8\n" : ") ok=1 err=0\n");
    }
    native_want += "limit done\n";
    guest_want += "limit done\n";
    const Proc native = run_native("limit");
    EXPECT_EQ(native.out, native_want);
    for (int i = 0; i < 2; ++i) {
        SCOPED_TRACE(i);
        const RunnerResult rr = run_runner("limit");
        const Guest* g = first_guest(rr, "limit");
        ASSERT_NE(g, nullptr);
        EXPECT_EQ(g->out, guest_want) << rr.proc.out;
        EXPECT_EQ(count_refusals(*g, "VirtualAlloc", kLimitText), over.size()) << rr.proc.out;
        EXPECT_EQ(g->refusals.size(), over.size()) << rr.proc.out;
    }
}

// ---- V3A-13: the guest heap's pages stay read-write -----------------------------------------------------------

// On every page of the guest heap (its first page, a small block's, a malloc block's, a large block's) a request
// that leaves the pages read-write (PAGE_READWRITE, no modifier) is answered as natively - the old protection, a
// zero size (87), no place for the old protection (998) - and every other protection is a recorded refusal
// (ERROR_ACCESS_DENIED, the old protection not written): no access, read-only, write-copy, guard, no-cache,
// write-combine; executable ones are the X3 refusal and PAGE_EXECUTE_WRITECOPY stays invalid (87). Commit, reset,
// decommit and release of heap pages are refused as memory the guest did not reserve / allocate. The heap works
// afterwards. In a sanitizer build the host's AddressSanitizer serves the blocks from its own allocator, outside
// the guest heap: a request on pages a block does not wholly cover is refused there (memory outside the guest's
// regions); a page wholly inside a block (the large block's middle) follows the heap rule.
std::pair<bool, std::string> heap_rule(const Call& c) {
    if (c.kind == "VA") {
        return {true, kNotReserved};
    }
    if (c.kind == "VF") {
        return {true, kNotAllocated};
    }
    // In a sanitizer build only whole pages inside a live block's own bytes are the guest's (the large block's
    // middle page); the pages of a small block, and the large block's first and last pages, hold other data.
    const bool partial_block = c.name.rfind("heap block", 0) == 0 || c.name.rfind("malloc block", 0) == 0 ||
                               c.name.rfind("large block whole", 0) == 0;
    if (asan_build() && partial_block) {
        return {true, kOutside};
    }
    if (c.prot == PAGE_READWRITE || c.prot == PAGE_EXECUTE_WRITECOPY) {
        return {false, {}};
    }
    return {true, exec_prot(c.prot) ? kExecText : kHeapText};
}

TEST(M11X9, HeapPagesStayReadWrite) {
    const Proc native = run_native("heap");
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    // Measured natively: every protection but write-copy (87) succeeds on heap pages.
    EXPECT_NE(native.out.find("VP(heap first page,0x1) ok=1 err=0 old=0x4\n"), std::string::npos) << native.out;
    EXPECT_NE(native.out.find("VP(heap first page no old,0x4) ok=0 err=998\n"), std::string::npos) << native.out;
    const Ruled r = apply_rule(native.out, heap_rule);
    for (int i = 0; i < 2; ++i) {
        SCOPED_TRACE(i);
        const RunnerResult rr = run_runner("heap");
        const Guest* g = first_guest(rr, "heap");
        ASSERT_NE(g, nullptr);
        expect_same_lines(g->out, r.want, "heap");
        expect_refusals(*g, r, rr.proc.out);
    }
}

// ---- V3A-14 a: the calling guest thread's stack ----------------------------------------------------------------

// On the part of its own stack the guest runs on, PAGE_READWRITE with or without PAGE_GUARD is served as natively
// (a guard page there is the thread's stack guard: touching it raises nothing, natively too), and so is a commit
// that leaves the pages read-write (with or without guard); write-copy stays invalid (87). Every other protection
// (no access, read-only, no-cache, read-only guard, executable) is a recorded refusal, and so are a commit to
// another protection, a reset and a decommit. On the top page - the host's entry frames - every request is
// refused, read-write ones included; on another thread's stack too (memory outside the calling thread's regions).
std::pair<bool, std::string> stack_rule(const Call& c) {
    const bool host = c.name.find(" top page") != std::string::npos;
    const bool other = c.name.find("other thread's stack") != std::string::npos;
    if (c.kind == "VF") {
        return {true, kNotAllocated};
    }
    if (c.kind == "VA") {
        if (host) {
            return {true, kHostFrames};
        }
        if (other) {
            return {true, kNotReserved};
        }
        return {c.name.find("commit rw") == std::string::npos, kStackAllocText};
    }
    if (other) {
        return {true, kOutside};
    }
    if (exec_prot(c.prot)) {
        return {true, kExecText};
    }
    if (host) {
        return {true, kHostFrames};
    }
    if (c.prot == PAGE_READWRITE || c.prot == (PAGE_READWRITE | PAGE_GUARD) || c.prot == PAGE_WRITECOPY) {
        return {false, {}};
    }
    return {true, kStackText};
}

TEST(M11X9, StackProtectionsKeepThePagesReadWrite) {
    const Proc native = run_native("stack");
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const Ruled r = apply_rule(native.out, stack_rule);
    for (int i = 0; i < 2; ++i) {
        SCOPED_TRACE(i);
        const RunnerResult rr = run_runner("stack");
        const Guest* g = first_guest(rr, "stack");
        ASSERT_NE(g, nullptr);
        expect_same_lines(g->out, r.want, "stack");
        expect_refusals(*g, r, rr.proc.out);
    }
}

// The CRT's stack-overflow recovery: a stack overflow caught by a guest __try/__except, then _resetstkoflw, three
// rounds on the main thread and on a created thread - each overflow is caught again (the guard page was re-armed),
// as natively, and nothing is refused.
TEST(M11X9, ResetStkOflwAfterAContainedOverflowMatchesNative) {
    const Proc native = run_native("stkovf");
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    EXPECT_NE(native.out.find("thread round 3 exc=0xC00000FD reset=1\n"), std::string::npos) << native.out;
    for (int i = 0; i < 2; ++i) {
        SCOPED_TRACE(i);
        const RunnerResult rr = run_runner("stkovf");
        const Guest* g = first_guest(rr, "stkovf");
        ASSERT_NE(g, nullptr);
        expect_same_lines(g->out, native.out, "stkovf");
        EXPECT_TRUE(g->refusals.empty()) << rr.proc.out;
    }
}

// ---- V3A-14 b: pages holding the image's unwind data keep read access -------------------------------------------

// On the EXE's exception directory page, a page holding an UNWIND_INFO, a range over the exception directory and
// the page after it, the whole .rdata and ucrtbase's exception directory, a protection that takes read access
// away (no access, guard) is a recorded refusal; read-only and write-copy are served as natively, executable ones
// stay the X3 refusal. On a read-only page and a code page without unwind data everything is native: no access, a
// contained fault, back to the original protection; a guard page fires once. A fault after all of it is contained.
std::pair<bool, std::string> unwind_rule(const Call& c) {
    static const char* const kUnwind[] = {"exception directory page", "UNWIND_INFO page",
                                          "exception directory and the page after it", "whole .rdata",
                                          "ucrtbase exception directory", "ucrtbase exception directory guard",
                                          "ucrtbase exception directory read-only"};
    const bool unwind = std::find_if(std::begin(kUnwind), std::end(kUnwind),
                                     [&](const char* n) { return c.name == n; }) != std::end(kUnwind);
    if (!unwind) {
        return {false, {}};
    }
    if (exec_prot(c.prot)) {
        return {true, kExecText};
    }
    if ((c.prot & 0xFFu) == PAGE_NOACCESS || (c.prot & PAGE_GUARD) != 0u) {
        return {true, kUnwindText};
    }
    return {false, {}};
}

TEST(M11X9, UnwindDataPagesKeepReadAccess) {
    const Proc native = run_native("unwind");
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    EXPECT_NE(native.out.find("functions=1 pdata=1 xdata=1 ro aligned=1 code aligned=1\n"), std::string::npos)
        << native.out;
    const Ruled r = apply_rule(native.out, unwind_rule);
    for (int i = 0; i < 2; ++i) {
        SCOPED_TRACE(i);
        const RunnerResult rr = run_runner("unwind");
        const Guest* g = first_guest(rr, "unwind");
        ASSERT_NE(g, nullptr);
        expect_same_lines(g->out, r.want, "unwind");
        expect_refusals(*g, r, rr.proc.out);
    }
}

// ---- protections the host's teardown or the dispatcher depend on: the host survives ---------------------------

// The guest takes access from the heap's first page or a heap block, its exception directory, or the top page of
// its stack, then exits (natively such a process ends with 0xC0000005 or exits). Each request is one recorded
// refusal (ERROR_ACCESS_DENIED, the old protection not written); the guest ends with code 0, a second guest runs
// in the same host and the host lives on.
class M11X9ProtExit : public ::testing::TestWithParam<const char*> {};

TEST_P(M11X9ProtExit, RefusedAndTheHostRunsAnotherGuest) {
    const std::string c = GetParam();
    const RunnerResult rr = run_runner("prot_exit " + c);
    const Guest* g = first_guest(rr, "prot_exit " + c);
    ASSERT_NE(g, nullptr);
    EXPECT_EQ(g->out, c + " ok=0 err=5 old=0xdead\n") << rr.proc.out;
    EXPECT_EQ(g->refusals.size(), 1u) << rr.proc.out;
    const char* text = c.rfind("heap", 0) == 0                                    ? kHeapText
                       : c.rfind("block", 0) == 0                                 ? (asan_build() ? kOutside : kHeapText)
                       : c.rfind("pdata", 0) == 0                                 ? kUnwindText
                                                                                  : kHostFrames;
    EXPECT_EQ(count_refusals(*g, "VirtualProtect", text), 1u) << rr.proc.out;
}

INSTANTIATE_TEST_SUITE_P(Cases, M11X9ProtExit,
                         ::testing::Values("heap_noaccess", "heap_guard", "block_noaccess", "pdata_noaccess",
                                           "pdata_guard", "stack_top_noaccess", "stack_top_guard"));

// ---- V3A-16: the NUL forms around the colon ----------------------------------------------------------------------

// Over 60 forms around the colon (spaces, periods, a second colon, streams, tabs, a directory before it): every form
// that natively opens the NUL device opens it in the guest (a character device, writable), and no other form opens
// anything: it fails as natively, or is a recorded refusal (ERROR_ACCESS_DENIED), or fails with another lookup
// error (V3A-17's ruled path-form differences, printed).
TEST(M11X9, NulFormsMatchNative) {
    std::error_code ec;
    fs::create_directories(kDir / "x9_sub", ec);
    const Proc native = run_native("nul");
    ASSERT_EQ(native.exit_code, 0u) << native.out;
    const RunnerResult rr = run_runner("nul");
    const Guest* g = first_guest(rr, "nul");
    ASSERT_NE(g, nullptr);
    const std::vector<std::string> nl = lines_of(native.out);
    const std::vector<std::string> gl = lines_of(g->out);
    ASSERT_EQ(nl.size(), gl.size()) << rr.proc.out;
    ASSERT_GE(nl.size(), 21u);
    std::size_t opened = 0;
    std::size_t refused = 0;
    for (std::size_t i = 0; i < nl.size(); ++i) {
        if (nl[i].find("] ok=1 ") != std::string::npos) {
            ++opened;
            EXPECT_EQ(gl[i], nl[i]) << "a form that natively opens NUL";
            continue;
        }
        if (gl[i] == nl[i]) {
            continue;
        }
        // A form that natively does not open the device is not served either: a recorded refusal (a name the
        // package's path rules do not admit) or a failure with another lookup error (the path-form differences
        // ruled in V3A-17, not this test's subject).
        const std::size_t rb = nl[i].rfind("] ");
        ASSERT_NE(rb, std::string::npos) << nl[i];
        const std::string head = nl[i].substr(0, rb + 1) + " ok=0 err=";
        EXPECT_EQ(gl[i].rfind(head, 0), 0u) << "native: " << nl[i] << "\nguest: " << gl[i];
        if (gl[i] == head + "5") {
            ++refused;
        } else {
            std::cout << "differs from native (V3A-17): native " << nl[i] << " / guest " << gl[i] << "\n";
        }
    }
    EXPECT_GE(opened, 20u) << native.out;
    std::size_t create_file = 0;
    for (const std::string& l : g->refusals) {
        create_file += l.find(" CreateFile") != std::string::npos ? 1u : 0u;
    }
    EXPECT_EQ(create_file, refused) << rr.proc.out;
    EXPECT_EQ(g->refusals.size(), refused) << rr.proc.out;
}

#endif  // PZ_M11_X9_DIR
}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && std::wcscmp(argv[1], L"--x9-runner") == 0) {
        return runner_main(argc, argv);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
