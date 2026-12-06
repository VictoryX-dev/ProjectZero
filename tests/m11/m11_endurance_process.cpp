// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A endurance harness: state of the calling process (handles, GUI objects, threads,
// modules, memory) sampled with documented Win32 calls only.

#include "m11_endurance_core.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <TlHelp32.h>
#include <Psapi.h>

#include <algorithm>
#include <cstdint>
#include <format>
#include <iterator>
#include <string>
#include <limits>
#include <string_view>
#include <vector>

namespace pz::m11e {

namespace {

std::unexpected<std::string> win_error(const char* what) {
    return std::unexpected(std::format("{} failed (Win32 error {})", what, static_cast<unsigned long>(GetLastError())));
}

using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
constexpr ULONG kThreadQuerySetWin32StartAddress = 9;

NtQueryInformationThreadFn nt_query_information_thread() {
    static const NtQueryInformationThreadFn fn = [] {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll != nullptr ? reinterpret_cast<NtQueryInformationThreadFn>(
                                      reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationThread")))
                                : nullptr;
    }();
    return fn;
}

// Win32 start address of the thread behind `h` (needs THREAD_QUERY_INFORMATION); 0 if unknown.
std::uint64_t win32_start_address(HANDLE h) {
    const NtQueryInformationThreadFn nt_query = nt_query_information_thread();
    if (nt_query == nullptr) {
        return 0;
    }
    PVOID start = nullptr;
    if (nt_query(h, kThreadQuerySetWin32StartAddress, &start, static_cast<ULONG>(sizeof(start)), nullptr) < 0) {
        return 0;
    }
    return reinterpret_cast<std::uintptr_t>(start);
}

// State of the one-time pool worker measurement. Static storage: a callback that outlives a timed-out wait stays valid.
struct PoolProbe {
    HANDLE done{nullptr};
    std::uint64_t address{0};
    bool attempted{false};
    bool available{false};
};
PoolProbe g_pool_probe{};

VOID CALLBACK pool_probe_callback(PTP_CALLBACK_INSTANCE, PVOID) {
    g_pool_probe.address = win32_start_address(GetCurrentThread());
    SetEvent(g_pool_probe.done);
}

std::string class_name_of(HWND hwnd) {
    wchar_t buf[256]{};
    const int n = GetClassNameW(hwnd, buf, static_cast<int>(sizeof(buf) / sizeof(buf[0])));
    if (n <= 0) {
        return "?";
    }
    return wide_to_utf8(std::wstring_view(buf, static_cast<std::size_t>(n))).value_or(std::string("?"));
}

struct WindowRecord {
    DWORD tid{0};
    WindowInfo info{};
};

BOOL CALLBACK collect_thread_window(HWND hwnd, LPARAM lparam) {
    auto* out = reinterpret_cast<std::vector<WindowInfo>*>(lparam);
    out->push_back(WindowInfo{class_name_of(hwnd), false});
    return TRUE;
}

// Message-only windows of this process, with their owning thread.
std::vector<WindowRecord> message_only_windows() {
    std::vector<WindowRecord> out;
    const DWORD pid = GetCurrentProcessId();
    HWND prev = nullptr;
    for (int guard = 0; guard < 4096; ++guard) {
        const HWND w = FindWindowExW(HWND_MESSAGE, prev, nullptr, nullptr);
        if (w == nullptr) {
            break;
        }
        prev = w;
        DWORD owner_pid = 0;
        const DWORD owner_tid = GetWindowThreadProcessId(w, &owner_pid);
        if (owner_tid != 0 && owner_pid == pid) {
            out.push_back(WindowRecord{owner_tid, WindowInfo{class_name_of(w), true}});
        }
    }
    return out;
}

std::vector<ThreadInfo> inventory_of(const std::vector<DWORD>& tids) {
    std::vector<ThreadInfo> out;
    out.reserve(tids.size());
    const std::vector<WindowRecord> msg_windows = message_only_windows();
    for (const DWORD tid : tids) {
        ThreadInfo t{};
        t.tid = tid;
        {
            if (const HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid); h != nullptr) {
                const std::uint64_t start = win32_start_address(h);
                if (start != 0u) {
                    t.start_address = start;
                    t.pool_worker = g_pool_probe.available && start == g_pool_probe.address;
                    HMODULE mod = nullptr;
                    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           reinterpret_cast<LPCWSTR>(static_cast<std::uintptr_t>(start)), &mod) &&
                        mod != nullptr) {
                        wchar_t path[MAX_PATH]{};
                        const DWORD n = GetModuleFileNameW(mod, path, MAX_PATH);
                        if (n > 0 && n < MAX_PATH) {
                            std::wstring_view name(path, n);
                            const std::size_t slash = name.find_last_of(L"\\/");
                            if (slash != std::wstring_view::npos) {
                                name.remove_prefix(slash + 1u);
                            }
                            t.module = wide_to_utf8(name).value_or(std::string("unknown"));
                            t.module_offset = t.start_address - reinterpret_cast<std::uintptr_t>(mod);
                        }
                    }
                }
                CloseHandle(h);
            }
        }
        GUITHREADINFO gti{};
        gti.cbSize = sizeof(gti);
        t.gui = GetGUIThreadInfo(tid, &gti) != FALSE;
        EnumThreadWindows(tid, collect_thread_window, reinterpret_cast<LPARAM>(&t.windows));
        for (const WindowRecord& r : msg_windows) {
            if (r.tid == tid) {
                t.windows.push_back(r.info);
            }
        }
        out.push_back(std::move(t));
    }
    return out;
}

}  // namespace

bool measure_pool_worker_start_address() {
    if (g_pool_probe.attempted) {
        return g_pool_probe.available;
    }
    g_pool_probe.attempted = true;
    g_pool_probe.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_pool_probe.done == nullptr) {
        return false;
    }
    if (!TrySubmitThreadpoolCallback(pool_probe_callback, nullptr, nullptr)) {
        return false;
    }
    if (WaitForSingleObject(g_pool_probe.done, 10'000) != WAIT_OBJECT_0) {
        return false;
    }
    g_pool_probe.available = g_pool_probe.address != 0u;
    return g_pool_probe.available;
}

bool pool_worker_classification_available() noexcept {
    return g_pool_probe.available;
}

std::expected<ProcessState, std::string> sample_process_state() {
    ProcessState s{};
    const HANDLE self = GetCurrentProcess();
    std::vector<DWORD> tids;

    DWORD handles = 0;
    if (!GetProcessHandleCount(self, &handles)) {
        return win_error("GetProcessHandleCount");
    }
    s.handles = handles;

    // GetGuiResources returns 0 both for "none" and for failure; only GetLastError tells them apart.
    SetLastError(ERROR_SUCCESS);
    s.user_objects = GetGuiResources(self, GR_USEROBJECTS);
    if (s.user_objects == 0u && GetLastError() != ERROR_SUCCESS) {
        return win_error("GetGuiResources(GR_USEROBJECTS)");
    }
    SetLastError(ERROR_SUCCESS);
    s.gdi_objects = GetGuiResources(self, GR_GDIOBJECTS);
    if (s.gdi_objects == 0u && GetLastError() != ERROR_SUCCESS) {
        return win_error("GetGuiResources(GR_GDIOBJECTS)");
    }

    {
        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            return win_error("CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD)");
        }
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        const DWORD pid = GetCurrentProcessId();
        std::uint32_t count = 0;
        tids.reserve(64);
        SetLastError(ERROR_SUCCESS);
        bool ok = Thread32First(snap, &te) != FALSE;
        while (ok) {
            if (te.th32OwnerProcessID == pid) {
                ++count;
                tids.push_back(te.th32ThreadID);
            }
            te.dwSize = sizeof(te);
            ok = Thread32Next(snap, &te) != FALSE;
        }
        const DWORD end_error = GetLastError();
        CloseHandle(snap);
        if (end_error != ERROR_NO_MORE_FILES) {
            return std::unexpected(std::format("thread enumeration ended with Win32 error {}", static_cast<unsigned long>(end_error)));
        }
        s.threads = count;
    }

    {
        std::vector<HMODULE> mods(256);
        bool done = false;
        for (int attempt = 0; attempt < 8 && !done; ++attempt) {
            DWORD needed = 0;
            const DWORD bytes = static_cast<DWORD>(mods.size() * sizeof(HMODULE));
            if (!EnumProcessModules(self, mods.data(), bytes, &needed)) {
                return win_error("EnumProcessModules");
            }
            if (needed <= bytes) {
                s.modules = needed / static_cast<DWORD>(sizeof(HMODULE));
                done = true;
            } else {
                mods.resize(needed / sizeof(HMODULE) + 16u);
            }
        }
        if (!done) {
            return std::unexpected(std::string("EnumProcessModules: module list kept growing"));
        }
    }

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(self, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return win_error("GetProcessMemoryInfo");
    }
    s.private_bytes = static_cast<std::uint64_t>(pmc.PrivateUsage);
    s.working_set = static_cast<std::uint64_t>(pmc.WorkingSetSize);
    // Diagnostic inventory last, so that it cannot perturb the judged counters sampled above.
    s.thread_inventory = inventory_of(tids);
    s.pool_classified = g_pool_probe.available;
    for (const ThreadInfo& t : s.thread_inventory) {
        if (t.pool_worker) {
            ++s.pool_worker_threads;
        }
        if (t.gui) {
            (t.pool_worker ? s.gui_pool_worker_threads : s.gui_other_threads) += 1u;
        }
    }
    s.other_threads = s.threads >= s.pool_worker_threads ? s.threads - s.pool_worker_threads : 0u;
    return s;
}

// ---- diagnostic inventory (--inventory) -----------------------------------------------------------------------

namespace {

// NtQueryObject (winternl.h): ObjectTypeInformation = 2 returns PUBLIC_OBJECT_TYPE_INFORMATION.
struct TypeNameString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};
using NtQueryObjectFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
constexpr ULONG kObjectTypeInformation = 2;

NtQueryObjectFn nt_query_object() {
    static const NtQueryObjectFn fn = [] {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll != nullptr
                   ? reinterpret_cast<NtQueryObjectFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryObject")))
                   : nullptr;
    }();
    return fn;
}

std::string handle_type_name(HANDLE h) {
    const NtQueryObjectFn query = nt_query_object();
    if (query == nullptr) {
        return "?";
    }
    alignas(8) unsigned char buf[1024]{};
    ULONG ret = 0;
    if (query(h, kObjectTypeInformation, buf, static_cast<ULONG>(sizeof(buf)), &ret) < 0) {
        return "?";
    }
    const auto* name = reinterpret_cast<const TypeNameString*>(buf);
    if (name->Buffer == nullptr || name->Length == 0u) {
        return "?";
    }
    return wide_to_utf8(std::wstring_view(name->Buffer, name->Length / sizeof(wchar_t))).value_or(std::string("?"));
}

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

std::string signed_bytes(std::int64_t v) {
    return std::format("{:+.2f} MiB", static_cast<double>(v) / (1024.0 * 1024.0));
}

}  // namespace

ProcessInventory sample_inventory() {
    ProcessInventory inv{};
    const HANDLE self = GetCurrentProcess();
    {
        // Handle values are multiples of 4; a table that once grew keeps its higher values, so the scan covers the
        // whole range a process of this size can use.
        std::vector<std::pair<std::string, std::uint32_t>> types;
        for (std::uintptr_t v = 4; v < 0x40000u; v += 4) {
            const HANDLE h = reinterpret_cast<HANDLE>(v);
            DWORD flags = 0;
            if (!GetHandleInformation(h, &flags)) {
                continue;
            }
            ++inv.handles_found;
            const std::string t = handle_type_name(h);
            auto it = std::find_if(types.begin(), types.end(), [&](const auto& p) { return p.first == t; });
            if (it == types.end()) {
                types.emplace_back(t, 1u);
            } else {
                ++it->second;
            }
        }
        std::sort(types.begin(), types.end());
        inv.handle_types = std::move(types);
    }
    {
        std::vector<HMODULE> mods(512);
        DWORD needed = 0;
        if (EnumProcessModules(self, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) {
            mods.resize(std::min<std::size_t>(mods.size(), needed / sizeof(HMODULE)));
            for (const HMODULE m : mods) {
                wchar_t name[MAX_PATH]{};
                const DWORD n = GetModuleBaseNameW(self, m, name, MAX_PATH);
                if (n > 0u) {
                    inv.modules.push_back(lower_ascii(wide_to_utf8(std::wstring_view(name, n)).value_or(std::string("?"))));
                }
            }
            std::sort(inv.modules.begin(), inv.modules.end());
        }
    }
    {
        std::vector<HANDLE> heaps(256);
        const DWORD n = GetProcessHeaps(static_cast<DWORD>(heaps.size()), heaps.data());
        heaps.resize(std::min<std::size_t>(n, heaps.size()));
        inv.heaps = n;
        const HANDLE def = GetProcessHeap();
        for (const HANDLE h : heaps) {
            HEAP_SUMMARY hs{};
            hs.cb = sizeof(hs);
            if (!HeapSummary(h, 0, &hs)) {
                continue;
            }
            inv.heap_allocated += hs.cbAllocated;
            inv.heap_committed += hs.cbCommitted;
            if (h == def) {
                inv.default_heap_allocated = hs.cbAllocated;
                inv.default_heap_committed = hs.cbCommitted;
            }
        }
    }
    {
        MEMORY_BASIC_INFORMATION mbi{};
        const auto* p = static_cast<const unsigned char*>(nullptr);
        while (VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi)) {
            if (mbi.State == MEM_COMMIT) {
                if (mbi.Type == MEM_PRIVATE) {
                    inv.vm_private_committed += mbi.RegionSize;
                    ++inv.vm_private_regions;
                } else if (mbi.Type == MEM_MAPPED) {
                    inv.vm_mapped_committed += mbi.RegionSize;
                } else if (mbi.Type == MEM_IMAGE) {
                    inv.vm_image_committed += mbi.RegionSize;
                }
            }
            const auto* next = static_cast<const unsigned char*>(mbi.BaseAddress) + mbi.RegionSize;
            if (next <= p) {
                break;
            }
            p = next;
        }
    }
    return inv;
}

std::string format_inventory(const ProcessInventory& inv) {
    std::string o = std::format("  inventory: handles {} [", inv.handles_found);
    for (const auto& [t, n] : inv.handle_types) {
        o += std::format(" {}={}", t, n);
    }
    o += std::format(" ] modules {} heaps {} heap alloc {} commit {} (default heap alloc {} commit {}) vm private {} ({} "
                     "regions) mapped {} image {}\n",
                     inv.modules.size(), inv.heaps, inv.heap_allocated, inv.heap_committed, inv.default_heap_allocated,
                     inv.default_heap_committed, inv.vm_private_committed, inv.vm_private_regions, inv.vm_mapped_committed,
                     inv.vm_image_committed);
    return o;
}

std::string format_inventory_delta(const ProcessInventory& before, const ProcessInventory& now) {
    std::string o = "  inventory delta: handles";
    bool any = false;
    const auto count_of = [](const ProcessInventory& inv, const std::string& t) -> std::int64_t {
        for (const auto& [name, n] : inv.handle_types) {
            if (name == t) {
                return n;
            }
        }
        return 0;
    };
    std::vector<std::string> names;
    for (const auto& p : before.handle_types) names.push_back(p.first);
    for (const auto& p : now.handle_types) names.push_back(p.first);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    for (const auto& t : names) {
        const std::int64_t d = count_of(now, t) - count_of(before, t);
        if (d != 0) {
            o += std::format(" {}{:+}", t, d);
            any = true;
        }
    }
    if (!any) {
        o += " none";
    }
    std::vector<std::string> added;
    std::vector<std::string> removed;
    std::set_difference(now.modules.begin(), now.modules.end(), before.modules.begin(), before.modules.end(),
                        std::back_inserter(added));
    std::set_difference(before.modules.begin(), before.modules.end(), now.modules.begin(), now.modules.end(),
                        std::back_inserter(removed));
    o += "; modules";
    for (const auto& m : added) o += " +" + m;
    for (const auto& m : removed) o += " -" + m;
    if (added.empty() && removed.empty()) o += " none";
    const auto d = [](std::uint64_t a, std::uint64_t b) { return static_cast<std::int64_t>(b) - static_cast<std::int64_t>(a); };
    o += std::format("; heaps {:+} alloc {} commit {} (default alloc {} commit {}); vm private {} ({:+} regions) mapped {} "
                     "image {}\n",
                     static_cast<std::int64_t>(now.heaps) - static_cast<std::int64_t>(before.heaps),
                     signed_bytes(d(before.heap_allocated, now.heap_allocated)),
                     signed_bytes(d(before.heap_committed, now.heap_committed)),
                     signed_bytes(d(before.default_heap_allocated, now.default_heap_allocated)),
                     signed_bytes(d(before.default_heap_committed, now.default_heap_committed)),
                     signed_bytes(d(before.vm_private_committed, now.vm_private_committed)),
                     static_cast<std::int64_t>(now.vm_private_regions) - static_cast<std::int64_t>(before.vm_private_regions),
                     signed_bytes(d(before.vm_mapped_committed, now.vm_mapped_committed)),
                     signed_bytes(d(before.vm_image_committed, now.vm_image_committed)));
    return o;
}

}  // namespace pz::m11e
