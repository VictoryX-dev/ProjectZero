// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X7 (V3B-17): a windowed D3D12 guest that ends without releasing its D3D12/DXGI objects - by the host
// timeout, an unhandled fault, exit() or ExitProcess() - leaves host graphics objects alive in the host process
// (natively the OS frees them with the process). The runtime must release everything it owns itself, report the
// objects only the dead guest's references keep alive (GuestExitStatus::unreleased_host_objects) exactly, and a
// following guest must still run and render the same frame.
//
// Every guest runs in a child process of this executable (the host: "--x7-host"), never inside the gtest process,
// because the objects a leaking guest leaves behind stay in the process that ran it.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <Psapi.h>
#include <TlHelp32.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/abi/window_provider.hpp"
#include "pz/app/app_gate_guest_run.hpp"

namespace {

namespace fs = std::filesystem;

// ==== Host (child process) ======================================================================================

struct HostState {
    std::uint32_t handles{0};
    std::uint32_t modules{0};
    std::uint32_t threads{0};
    std::uint64_t private_bytes{0};
    std::uint64_t heap_allocated{0};  // live bytes in all process heaps (HeapSummary)
    std::uint64_t heap_committed{0};
};

HostState sample_host() {
    HostState s{};
    DWORD h = 0;
    (void)GetProcessHandleCount(GetCurrentProcess(), &h);
    s.handles = h;
    std::vector<HMODULE> mods(1024);
    DWORD needed = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) {
        s.modules = needed / static_cast<DWORD>(sizeof(HMODULE));
    }
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID == GetCurrentProcessId()) {
                ++s.threads;
            }
            te.dwSize = sizeof(te);
        }
        CloseHandle(snap);
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.private_bytes = pmc.PrivateUsage;
    }
    std::vector<HANDLE> heaps(256);
    const DWORD n = GetProcessHeaps(static_cast<DWORD>(heaps.size()), heaps.data());
    for (DWORD i = 0; i < n && i < heaps.size(); ++i) {
        HEAP_SUMMARY hs{};
        hs.cb = sizeof(hs);
        if (HeapSummary(heaps[i], 0, &hs)) {
            s.heap_allocated += hs.cbAllocated;
            s.heap_committed += hs.cbCommitted;
        }
    }
    return s;
}

std::string narrow(const std::wstring& w) {
    std::string o;
    for (const wchar_t c : w) {
        o.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return o;
}

// One gate run; prints one "X7RUN" line.
void host_run(const std::string& label, std::uint32_t cycle, const fs::path& exe, const std::vector<std::wstring>& args,
              std::uint32_t timeout_ms) {
    pz::app::GuestGateRunOptions opt{};
    opt.exe = exe;
    opt.guest_arguments = args;
    opt.timeout = std::chrono::milliseconds{timeout_ms};
    const pz::app::GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    const HostState st = sample_host();
    std::string kinds;
    std::string reason = "none";
    std::uint32_t code = 0;
    std::size_t stranded = out.stranded_threads;
    bool evaluated = false;
    bool complete = false;
    std::uint64_t total = 0;
    if (out.exit.has_value()) {
        reason = std::string(pz::abi::to_string(out.exit->reason));
        code = out.exit->exit_code;
        const pz::abi::HostObjectRetention& r = out.exit->unreleased_host_objects;
        evaluated = r.evaluated;
        complete = r.d3d12_children_complete;
        total = r.total;
        for (const auto& k : r.by_kind) {
            std::string name = k.kind;  // one whitespace-free token per kind ("DXGI proxy shell" -> DXGI_proxy_shell)
            for (char& ch : name) {
                if (ch == ' ') ch = '_';
            }
            kinds += (kinds.empty() ? "" : ",") + name + "=" + std::to_string(k.count);
        }
    }
    int highest = 0;
    if (const auto g = out.report.highest_passed_gate()) {
        highest = static_cast<int>(*g) + 1;
    }
    char hash[32] = "none";
    if (!out.frames.empty() && out.frames.front().fnv1a64 != 0u) {
        std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(out.frames.front().fnv1a64));
    }
    std::printf("X7RUN label=%s cycle=%u exit=%s code=%u stranded=%zu gate=%d hash=%s handles=%u modules=%u threads=%u "
                "private=%llu heap_alloc=%llu heap_commit=%llu wp_live=%u br_live=%u evaluated=%d complete=%d total=%llu kinds=%s error=%s\n",
                label.c_str(), cycle, reason.c_str(), code, stranded, highest, hash, st.handles, st.modules, st.threads,
                static_cast<unsigned long long>(st.private_bytes), static_cast<unsigned long long>(st.heap_allocated),
                static_cast<unsigned long long>(st.heap_committed), pz::abi::WindowProvider::live_state_objects(),
                pz::abi::DxgiBridge::live_state_objects(), evaluated ? 1 : 0, complete ? 1 : 0,
                static_cast<unsigned long long>(total), kinds.empty() ? "-" : kinds.c_str(),
                out.error.empty() ? "-" : "set");
    std::fflush(stdout);
}

// --x7-host <mode> <cycles> <timeout_ms>: reference run of the stock windowed guest, <cycles> runs of the X7 guest
// ending by <mode>, then the stock guest again.
int host_main(const std::wstring& mode, std::uint32_t cycles, std::uint32_t timeout_ms) {
    const fs::path stock = fs::path(PZ_M11_WINDOWED_DIR) / "m11_md_windowed_d3d12_app.exe";
    const fs::path x7 = fs::path(PZ_M11_X7_DIR) / "m11_x7_windowed_app.exe";
    host_run("before", 0, stock, {L"--frames", L"3"}, 60000u);
    for (std::uint32_t c = 1; c <= cycles; ++c) {
        host_run(narrow(mode), c, x7, {L"--frames", L"3", L"--end", mode}, timeout_ms);
    }
    host_run("after", 0, stock, {L"--frames", L"3"}, 60000u);
    return 0;
}

// ==== Test side =================================================================================================

struct RunLine {
    std::map<std::string, std::string> f;
    [[nodiscard]] const std::string& s(const std::string& k) const {
        static const std::string empty;
        const auto it = f.find(k);
        return it == f.end() ? empty : it->second;
    }
    [[nodiscard]] std::int64_t n(const std::string& k) const { return std::strtoll(s(k).c_str(), nullptr, 10); }
};

struct HostResult {
    bool started{false};
    bool timed_out{false};
    DWORD exit_code{0};
    std::string out;
    std::vector<RunLine> runs;
    [[nodiscard]] const RunLine* find(const std::string& label) const {
        for (const auto& r : runs) {
            if (r.s("label") == label) return &r;
        }
        return nullptr;
    }
    [[nodiscard]] std::vector<const RunLine*> cycles() const {
        std::vector<const RunLine*> v;
        for (const auto& r : runs) {
            if (r.s("label") != "before" && r.s("label") != "after") v.push_back(&r);
        }
        return v;
    }
};

HostResult run_host(const std::wstring& mode, std::uint32_t cycles, std::uint32_t timeout_ms) {
    HostResult h{};
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path out_path = fs::temp_directory_path() /
                              (L"pz_x7_" + std::to_wstring(GetCurrentProcessId()) + L"_" + mode + L".txt");
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = CreateFileW(out_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        return h;
    }
    std::wstring cmd = L"\"" + std::wstring(self) + L"\" --x7-host " + mode + L" " + std::to_wstring(cycles) + L" " +
                       std::to_wstring(timeout_ms);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    h.started = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != FALSE;
    CloseHandle(out);
    if (!h.started) {
        return h;
    }
    const DWORD budget = 120000u + cycles * (timeout_ms + 30000u);
    if (WaitForSingleObject(pi.hProcess, budget) != WAIT_OBJECT_0) {
        h.timed_out = true;
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 10000);
    }
    GetExitCodeProcess(pi.hProcess, &h.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::ifstream in(out_path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    in.close();
    h.out = ss.str();
    std::error_code ec;
    fs::remove(out_path, ec);
    std::istringstream lines(h.out);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("X7RUN ", 0) != 0) continue;
        RunLine r{};
        std::istringstream tok(line.substr(6));
        std::string kv;
        while (tok >> kv) {
            const auto eq = kv.find('=');
            if (eq != std::string::npos) r.f[kv.substr(0, eq)] = kv.substr(eq + 1);
        }
        h.runs.push_back(std::move(r));
    }
    return h;
}

std::map<std::string, std::int64_t> kinds_of(const RunLine& r) {
    std::map<std::string, std::int64_t> m;
    const std::string& k = r.s("kinds");
    if (k == "-") return m;
    std::istringstream ss(k);
    std::string item;
    while (std::getline(ss, item, ',')) {
        const auto eq = item.find('=');
        if (eq != std::string::npos) m[item.substr(0, eq)] = std::strtoll(item.substr(eq + 1).c_str(), nullptr, 10);
    }
    return m;
}

std::string clip(const std::string& s) {
    return s.size() > 6000 ? s.substr(s.size() - 6000) : s;
}

constexpr std::uint32_t kCycles = 5;
constexpr std::uint32_t kTimeoutMs = 2500;

// What every host must show whatever the guest's end: the run itself is clean, the runtime's own state (threads,
// modules after the first cycle, provider/bridge state) is flat, and the stock guest renders the same frame
// before and after.
void expect_clean_host(const HostResult& h, const char* expected_exit) {
    ASSERT_TRUE(h.started);
    ASSERT_FALSE(h.timed_out) << clip(h.out);
    const RunLine* before = h.find("before");
    const RunLine* after = h.find("after");
    ASSERT_NE(before, nullptr) << clip(h.out);
    ASSERT_NE(after, nullptr) << clip(h.out);
    const auto cyc = h.cycles();
    ASSERT_EQ(cyc.size(), kCycles) << clip(h.out);
    EXPECT_EQ(before->n("gate"), 7) << clip(h.out);
    EXPECT_EQ(before->s("exit"), "ExitRequested");
    EXPECT_EQ(before->n("total"), 0) << "a normal end must report nothing\n" << clip(h.out);
    EXPECT_EQ(before->n("evaluated"), 1);
    EXPECT_EQ(before->n("complete"), 1);
    for (const RunLine* r : cyc) {
        EXPECT_EQ(r->s("exit"), expected_exit) << clip(h.out);
        EXPECT_EQ(r->n("stranded"), 0) << clip(h.out);
        EXPECT_EQ(r->n("wp_live"), 0);
        EXPECT_EQ(r->n("br_live"), 0);
        EXPECT_EQ(r->n("evaluated"), 1);
        EXPECT_EQ(r->n("complete"), 1) << "the gate run observes the debug layer: children must be counted";
        EXPECT_EQ(r->s("error"), "-") << clip(h.out);
        EXPECT_GE(r->n("gate"), 4) << clip(h.out);
    }
    // Runtime-owned state: no thread and no module is added per cycle once the first cycle loaded what it loads.
    EXPECT_LE(cyc.back()->n("threads"), cyc[1]->n("threads") + 2) << "threads grow per cycle\n" << clip(h.out);
    EXPECT_EQ(cyc.back()->n("modules"), cyc[1]->n("modules")) << clip(h.out);
    // The following guest runs and renders the same frame.
    EXPECT_EQ(after->n("gate"), 7) << clip(h.out);
    EXPECT_EQ(after->s("exit"), "ExitRequested");
    EXPECT_EQ(after->n("total"), 0) << clip(h.out);
    EXPECT_NE(before->s("hash"), "none");
    EXPECT_EQ(after->s("hash"), before->s("hash")) << clip(h.out);
}

// The objects the X7 guest holds when it is ended in the middle of its life (all still referenced). The swapchain's
// own internal D3D12 objects (allocators, lists, fences, buffers of the DXGI present path) are counted as well and
// depend on DXGI; what is checked exactly is that the report is the same in every cycle and names every object the
// guest itself created.
void expect_full_set(const HostResult& h) {
    const auto cyc = h.cycles();
    ASSERT_EQ(cyc.size(), kCycles);
    const auto first = kinds_of(*cyc[0]);
    EXPECT_EQ(first.count("ID3D12Device") ? first.at("ID3D12Device") : 0, 1) << "cycle 1 created the device\n" << clip(h.out);
    // Objects are counted in the run that created them. The D3D12 runtime hands a later guest the root signature an
    // earlier guest kept alive when the serialized blob is identical (measured: no CREATE message, same object), so
    // the root signature is reported in cycle 1 only, like the device.
    EXPECT_EQ(first.count("ID3D12RootSignature") ? first.at("ID3D12RootSignature") : 0, 1) << clip(h.out);
    const auto ref = kinds_of(*cyc[1]);
    EXPECT_EQ(ref.count("ID3D12Device"), 0u) << "later cycles reuse the device an earlier guest kept alive\n" << clip(h.out);
    EXPECT_EQ(ref.count("ID3D12RootSignature"), 0u) << "later cycles reuse the kept root signature\n" << clip(h.out);
    auto first_rest = first;
    first_rest.erase("ID3D12Device");
    first_rest.erase("ID3D12RootSignature");
    EXPECT_EQ(first_rest, ref) << "apart from the shared device and root signature, cycle 1 reports what later cycles do\n"
                               << clip(h.out);
    EXPECT_EQ(cyc[0]->n("total"), cyc[1]->n("total") + 2) << clip(h.out);
    for (const char* k : {"IDXGIFactory", "IDXGISwapChain", "ID3D12PipelineState", "ID3D12DescriptorHeap", "DXGI_proxy_shell"}) {
        EXPECT_EQ(ref.count(k) ? ref.at(k) : 0, 1) << k << "\n" << clip(h.out);
    }
    for (const char* k : {"ID3D12CommandQueue", "ID3D12CommandAllocator", "ID3D12GraphicsCommandList", "ID3D12Fence"}) {
        EXPECT_GE(ref.count(k) ? ref.at(k) : 0, 1) << k << "\n" << clip(h.out);
    }
    EXPECT_GE(ref.count("ID3D12Resource") ? ref.at("ID3D12Resource") : 0, 3) << "2 swapchain buffers + vertex buffer\n"
                                                                              << clip(h.out);
    std::int64_t sum = 0;
    for (const auto& [k, v] : ref) sum += v;
    EXPECT_EQ(sum, cyc[1]->n("total"));
    for (std::size_t i = 2; i < cyc.size(); ++i) {
        EXPECT_EQ(kinds_of(*cyc[i]), ref) << "cycle " << i + 1 << " reports a different set\n" << clip(h.out);
    }
}

TEST(X7End, ReleasedBeforeTheTimeoutLeavesNothingBehind) {
    // The guest releases every D3D12/DXGI object, then waits until the host's timeout ends it: the timeout path
    // itself must leave nothing (no handle, module or report entry per cycle).
    const HostResult h = run_host(L"release-wait", kCycles, kTimeoutMs);
    expect_clean_host(h, "Timeout");
    const auto cyc = h.cycles();
    ASSERT_EQ(cyc.size(), kCycles);
    for (const RunLine* r : cyc) {
        EXPECT_EQ(r->n("total"), 0) << clip(h.out);
    }
    EXPECT_LE(cyc.back()->n("handles"), cyc[1]->n("handles") + 2) << clip(h.out);
    EXPECT_EQ(h.find("after")->n("modules"), h.find("before")->n("modules")) << clip(h.out);
}

TEST(X7End, AKnownSetKeptByTheGuestIsReportedExactly) {
    // The guest keeps exactly 2 command allocators, 3 fences, 1 descriptor heap and 1 root signature (and so the
    // device) and is ended by the timeout. The report names exactly those, each in the run that created it: the
    // device and the root signature in cycle 1 only, because later guests get the same objects back (the device
    // is a per-adapter singleton; an identical root signature blob yields the existing root signature).
    const HostResult h = run_host(L"leak-known-wait", kCycles, kTimeoutMs);
    expect_clean_host(h, "Timeout");
    const auto cyc = h.cycles();
    ASSERT_EQ(cyc.size(), kCycles);
    const std::map<std::string, std::int64_t> kept{{"ID3D12CommandAllocator", 2},
                                                   {"ID3D12Fence", 3},
                                                   {"ID3D12DescriptorHeap", 1}};
    auto first = kept;
    first["ID3D12Device"] = 1;
    first["ID3D12RootSignature"] = 1;
    EXPECT_EQ(kinds_of(*cyc[0]), first) << clip(h.out);
    EXPECT_EQ(cyc[0]->n("total"), 8);
    for (std::size_t i = 1; i < cyc.size(); ++i) {
        EXPECT_EQ(kinds_of(*cyc[i]), kept) << "cycle " << i + 1 << "\n" << clip(h.out);
        EXPECT_EQ(cyc[i]->n("total"), 6);
    }
    // Only the kept objects stay: once the device exists, no handle is added per cycle.
    EXPECT_LE(cyc.back()->n("handles"), cyc[1]->n("handles") + 2) << clip(h.out);
}

TEST(X7End, ATimeoutWhileRenderingIsReportedTheSameInEveryCycle) {
    const HostResult h = run_host(L"render-forever", kCycles, kTimeoutMs);
    expect_clean_host(h, "Timeout");
    expect_full_set(h);
}

TEST(X7End, AFaultWithEverythingHeldIsReportedTheSameInEveryCycle) {
    const HostResult h = run_host(L"fault", kCycles, kTimeoutMs);
    expect_clean_host(h, "UnhandledFault");
    expect_full_set(h);
}

TEST(X7End, ExitWithoutReleaseIsReportedTheSameInEveryCycle) {
    const HostResult h = run_host(L"exit", kCycles, kTimeoutMs);
    expect_clean_host(h, "ExitRequested");
    expect_full_set(h);
}

TEST(X7End, ExitProcessWithoutReleaseIsReportedTheSameInEveryCycle) {
    const HostResult h = run_host(L"exitprocess", kCycles, kTimeoutMs);
    expect_clean_host(h, "ExitRequested");
    expect_full_set(h);
}

TEST(X7End, ANormalEndReportsNothing) {
    const HostResult h = run_host(L"return", kCycles, kTimeoutMs);
    expect_clean_host(h, "ExitRequested");
    for (const RunLine* r : h.cycles()) {
        EXPECT_EQ(r->n("total"), 0) << clip(h.out);
        EXPECT_EQ(r->s("hash"), h.find("before")->s("hash")) << "the X7 guest draws the stock frame";
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 5 && std::wstring(argv[1]) == L"--x7-host") {
        return host_main(argv[2], static_cast<std::uint32_t>(std::wcstoul(argv[3], nullptr, 10)),
                         static_cast<std::uint32_t>(std::wcstoul(argv[4], nullptr, 10)));
    }
    std::vector<std::string> args8;
    for (int i = 0; i < argc; ++i) {
        std::string a;
        for (const wchar_t* p = argv[i]; *p != L'\0'; ++p) a.push_back(static_cast<char>(*p));
        args8.push_back(a);
    }
    std::vector<char*> ptrs;
    for (auto& a : args8) ptrs.push_back(a.data());
    int n = static_cast<int>(ptrs.size());
    ::testing::InitGoogleTest(&n, ptrs.data());
    return RUN_ALL_TESTS();
}
