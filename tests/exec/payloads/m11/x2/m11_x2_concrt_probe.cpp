// SPDX-License-Identifier: GPL-3.0-or-later
// X2 (V3B-4) native measurement: which combase.dll exports concrt140.dll resolves at run time, and
// which of them it actually calls, on which threads, for the four PPL cases of the V3-B verifier
// (scheduler create/detach, parallel_invoke, parallel_for). A stock /MD console program; argv[1]
// names the case. Public means only: concrt140's own import address table entries for the
// library-loader functions are redirected to logging wrappers in this process; every combase
// export it resolves is handed back as a counting thunk that jumps to the real function.
//
// Output (standard output): the case's own line, then
//   LOAD <module>                          a LoadLibrary* call made by concrt140
//   RESOLVE <module>!<name> <found|null>   a GetProcAddress call made by concrt140
//   CALL combase!<name> calls=<n> last_thread=<main|other>
#include <windows.h>
#include <ppl.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

DWORD g_main_tid = 0;
std::mutex g_log_mutex;
std::vector<std::string> g_log;

void log_line(std::string s) {
    std::lock_guard lock{g_log_mutex};
    g_log.push_back(std::move(s));
}

struct Slot {
    volatile LONG64 count;
    volatile DWORD last_tid;
    DWORD pad;
};

struct Thunked {
    std::string name;
    Slot* slot;
};

std::vector<Thunked> g_thunks;
unsigned char* g_code = nullptr;
std::size_t g_code_used = 0;
Slot g_slots[256] = {};
std::size_t g_slots_used = 0;

// mov r11, slot; lock inc qword [r11]; mov eax, gs:[0x48]; mov [r11+8], eax; mov rax, real; jmp rax
void* make_counting_thunk(void* real, Slot* slot) {
    unsigned char code[] = {
        0x49, 0xBB, 0, 0, 0, 0, 0, 0, 0, 0,            // mov r11, imm64
        0xF0, 0x49, 0xFF, 0x03,                        // lock inc qword ptr [r11]
        0x65, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00,  // mov eax, dword ptr gs:[0x48] (thread id)
        0x41, 0x89, 0x43, 0x08,                        // mov dword ptr [r11+8], eax
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,            // mov rax, imm64
        0xFF, 0xE0,                                    // jmp rax
    };
    const auto s = reinterpret_cast<unsigned long long>(slot);
    const auto r = reinterpret_cast<unsigned long long>(real);
    std::memcpy(code + 2, &s, 8);
    std::memcpy(code + 28, &r, 8);
    if (g_code_used + 64 > 65536) {
        return real;
    }
    unsigned char* const at = g_code + g_code_used;
    std::memcpy(at, code, sizeof code);
    g_code_used += 64;
    return at;
}

std::string module_name(HMODULE h) {
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(h, path, MAX_PATH);
    std::wstring w{path, n};
    const auto slash = w.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        w = w.substr(slash + 1);
    }
    return std::string(w.begin(), w.end());
}

using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using LoadLibraryWFn = HMODULE(WINAPI*)(LPCWSTR);
GetProcAddressFn g_real_gpa = nullptr;
LoadLibraryExWFn g_real_llexw = nullptr;
LoadLibraryWFn g_real_llw = nullptr;

FARPROC WINAPI hook_GetProcAddress(HMODULE h, LPCSTR name) {
    FARPROC out = g_real_gpa(h, name);
    const bool by_ordinal = reinterpret_cast<ULONG_PTR>(name) <= 0xFFFF;
    const std::string mod = module_name(h);
    const std::string sym = by_ordinal ? "#" + std::to_string(reinterpret_cast<ULONG_PTR>(name)) : std::string{name};
    log_line("RESOLVE " + mod + "!" + sym + (out != nullptr ? " found" : " null"));
    if (out != nullptr && _stricmp(mod.c_str(), "combase.dll") == 0) {
        std::lock_guard lock{g_log_mutex};
        if (g_slots_used < 256) {
            Slot* const slot = &g_slots[g_slots_used++];
            g_thunks.push_back(Thunked{sym, slot});
            out = reinterpret_cast<FARPROC>(make_counting_thunk(reinterpret_cast<void*>(out), slot));
        }
    }
    return out;
}

void log_load(LPCWSTR name) {
    if (name == nullptr) {
        return;
    }
    std::wstring w{name};
    log_line("LOAD " + std::string(w.begin(), w.end()));
}

HMODULE WINAPI hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    log_load(name);
    return g_real_llexw(name, file, flags);
}

HMODULE WINAPI hook_LoadLibraryW(LPCWSTR name) {
    log_load(name);
    return g_real_llw(name);
}

// Redirects concrt140's import address table entries named `name` (any importing DLL name).
int patch_iat(HMODULE mod, const char* name, void* hook, void** real) {
    auto* const base = reinterpret_cast<unsigned char*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int patched = 0;
    for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dd.VirtualAddress); d->Name != 0; ++d) {
        auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + (d->OriginalFirstThunk != 0 ? d->OriginalFirstThunk : d->FirstThunk));
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData != 0; ++names, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) {
                continue;
            }
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), name) != 0) {
                continue;
            }
            DWORD old = 0;
            VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), PAGE_READWRITE, &old);
            if (*real == nullptr) {
                *real = reinterpret_cast<void*>(iat->u1.Function);
            }
            iat->u1.Function = reinterpret_cast<ULONGLONG>(hook);
            VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), old, &old);
            ++patched;
        }
    }
    return patched;
}

void say(const char* s) { std::printf("%s\n", s); }

}  // namespace

int main(int argc, char** argv) {
    g_main_tid = GetCurrentThreadId();
    const char* m = argc > 1 ? argv[1] : "";
    g_code = static_cast<unsigned char*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    HMODULE concrt = GetModuleHandleW(L"concrt140.dll");
    if (concrt == nullptr || g_code == nullptr) {
        say("concrt140.dll not loaded");
        return 2;
    }
    const int p1 = patch_iat(concrt, "GetProcAddress", reinterpret_cast<void*>(&hook_GetProcAddress), reinterpret_cast<void**>(&g_real_gpa));
    const int p2 = patch_iat(concrt, "LoadLibraryExW", reinterpret_cast<void*>(&hook_LoadLibraryExW), reinterpret_cast<void**>(&g_real_llexw));
    const int p3 = patch_iat(concrt, "LoadLibraryW", reinterpret_cast<void*>(&hook_LoadLibraryW), reinterpret_cast<void**>(&g_real_llw));
    std::printf("PATCHED GetProcAddress=%d LoadLibraryExW=%d LoadLibraryW=%d\n", p1, p2, p3);
    char line[200];
    if (std::strcmp(m, "ppl_for") == 0) {
        std::atomic<long long> sum{0};
        concurrency::parallel_for(0, 10000, [&sum](int i) { sum.fetch_add(i); });
        std::snprintf(line, sizeof line, "parallel_for sum=%lld", sum.load());
        say(line);
    } else if (std::strcmp(m, "ppl_invoke") == 0) {
        int a = 0, b = 0;
        concurrency::parallel_invoke([&a] { a = 1; }, [&b] { b = 2; });
        std::snprintf(line, sizeof line, "parallel_invoke %d %d", a, b);
        say(line);
    } else if (std::strcmp(m, "ppl_cr") == 0 || std::strcmp(m, "ppl_cr_catch") == 0) {
        try {
            concurrency::CurrentScheduler::Create(concurrency::SchedulerPolicy());
            say("scheduler created");
            concurrency::CurrentScheduler::Detach();
            say("scheduler detached");
        } catch (const concurrency::scheduler_resource_allocation_error& e) {
            std::snprintf(line, sizeof line, "scheduler_resource_allocation_error hr=0x%08lX",
                          static_cast<unsigned long>(e.get_error_code()));
            say(line);
        }
    } else {
        say("unknown case");
        return 100;
    }
    Sleep(200);  // let scheduler threads that were started settle
    std::lock_guard lock{g_log_mutex};
    for (const auto& l : g_log) {
        std::printf("%s\n", l.c_str());
    }
    for (const auto& t : g_thunks) {
        std::printf("CALL combase!%s calls=%lld last_thread=%s\n", t.name.c_str(), static_cast<long long>(t.slot->count),
                    t.slot->count == 0 ? "-" : (t.slot->last_tid == g_main_tid ? "main" : "other"));
    }
    std::fflush(stdout);
    return 0;
}
