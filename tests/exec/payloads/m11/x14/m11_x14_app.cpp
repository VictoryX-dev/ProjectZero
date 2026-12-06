// SPDX-License-Identifier: GPL-3.0-or-later
// Fix package X14 guest: an ordinary MSVC /MD console program (no Project Zero headers), built with /EHs
// (extern "C" functions may throw, so a try/catch around _initterm is a real one). pz_m11_x14_tests runs
// every mode natively and as a guest and compares the output.
//
// Modes (argv[1]):
//   ok                            prints "ok" (the second guest of a runner)
//   names                         every runtime-DLL name form through GetModuleHandleW/A, GetModuleHandleExW,
//                                 LoadLibraryW/A and LoadLibraryExW (0 and LOAD_LIBRARY_SEARCH_SYSTEM32):
//                                 "same" = the module the plain name answers, "null err=<n>", or "other"
//   outside                       LoadLibrary / GetModuleHandle of runtime DLLs this EXE does not import
//   thunk                         what GetModuleHandleExW(FROM_ADDRESS), RtlPcToFileHeader,
//                                 RtlLookupFunctionEntry and VirtualQuery answer for the EXE's own _initterm /
//                                 _initterm_e imports and for a return address inside _initterm
//   page                          VirtualProtect / VirtualAlloc / VirtualFree / a write on the page holding
//                                 _initterm, VirtualQuery before and after, and where the page lies
//   initterm <case>               _initterm / _initterm_e on ranges ucrtbase does not guard (null_first,
//                                 reversed, misaligned, e_null_first, e_reversed, e_misaligned), "catch" (an
//                                 entry throws through _initterm into a catch), "e_fail" (a failing entry
//                                 after start-up)
//   hlimit <kind> <n>             creates <n> objects of <kind> (thread, susp, semaphore, mutex, findfile) and
//                                 keeps every handle; prints how many were made and the first failure
//   hold <n>                      creates <n> semaphores and exits without closing them
//   threads <n>                   creates and joins <n> threads one after the other, closing each handle

#include <Windows.h>
#include <corecrt_startup.h>
#include <intrin.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

void say(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)std::vprintf(fmt, ap);
    va_end(ap);
    (void)std::fflush(stdout);
}

// ---- names ------------------------------------------------------------------------------------------------

std::string narrow(const std::wstring& w) {
    std::string s;
    for (const wchar_t c : w) {
        s.push_back(static_cast<char>(c));
    }
    return s;
}

const char* rel(HMODULE h, HMODULE want) {
    if (h == nullptr) {
        return "null";
    }
    return h == want ? "same" : "other";
}

void print_one(const char* fn, const std::wstring& name, HMODULE h, HMODULE want, DWORD err) {
    if (h == nullptr) {
        say("%s[%s]=null err=%lu\n", fn, narrow(name).c_str(), err);
    } else {
        say("%s[%s]=%s\n", fn, narrow(name).c_str(), rel(h, want));
    }
}

void names_of(const std::wstring& base, HMODULE want) {
    static const wchar_t* const kForms[] = {
        L"%s",         L"%s.dll",      L"%s.DLL",     L"%s.DlL",      L"%s.dll.",    L"%s.",        L"%s..",
        L"%s.dll..",   L"%s ",         L"%s  ",       L"%s.dll ",     L"%s.DLL ",    L"%s. ",       L"%s.dll. ",
        L"%s .",       L"%s.dll .",    L"%s .dll",    L" %s.dll",     L"%s.dl",      L"%s.dll.dll", L"%s.dll .dll",
        L"%s.dll/",    L"%s.dll\\",    L"%s.dll.\\",  L"%s.dll::$DATA",
        L"C:\\Windows\\System32\\%s.dll", L"C:\\Windows\\System32\\%s.dll.", L"C:\\Windows\\System32\\%s.dll ",
        L"C:\\Windows\\System32\\%s",     L"C:\\Windows\\System32\\%s.",     L"C:\\WINDOWS\\system32\\%s.DLL",
        L"C:/Windows/System32/%s.dll",    L"\\\\?\\C:\\Windows\\System32\\%s.dll",
    };
    for (const wchar_t* f : kForms) {
        std::wstring name;
        for (const wchar_t* p = f; *p != L'\0'; ++p) {
            if (p[0] == L'%' && p[1] == L's') {
                name += base;
                ++p;
            } else {
                name.push_back(*p);
            }
        }
        SetLastError(0);
        HMODULE h = GetModuleHandleW(name.c_str());
        print_one("GetModuleHandleW", name, h, want, GetLastError());
        HMODULE hx = nullptr;
        SetLastError(0);
        const BOOL ok = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, name.c_str(), &hx);
        print_one(ok ? "GetModuleHandleExW" : "GetModuleHandleExW(FALSE)", name, hx, want, GetLastError());
        const std::string a = narrow(name);
        SetLastError(0);
        h = GetModuleHandleA(a.c_str());
        print_one("GetModuleHandleA", name, h, want, GetLastError());
        SetLastError(0);
        h = LoadLibraryW(name.c_str());
        print_one("LoadLibraryW", name, h, want, GetLastError());
        SetLastError(0);
        h = LoadLibraryA(a.c_str());
        print_one("LoadLibraryA", name, h, want, GetLastError());
        SetLastError(0);
        h = LoadLibraryExW(name.c_str(), nullptr, 0);
        print_one("LoadLibraryExW", name, h, want, GetLastError());
        SetLastError(0);
        h = LoadLibraryExW(name.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        print_one("LoadLibraryExW(SYSTEM32)", name, h, want, GetLastError());
    }
}

int mode_names() {
    static const wchar_t* const kModules[] = {L"ucrtbase", L"vcruntime140", L"vcruntime140_1", L"msvcp140",
                                              L"api-ms-win-crt-runtime-l1-1-0", L"API-MS-WIN-CRT-STDIO-L1-1-0"};
    for (const wchar_t* m : kModules) {
        const std::wstring plain = std::wstring{m} + L".dll";
        HMODULE want = GetModuleHandleW(plain.c_str());
        if (want == nullptr) {
            say("module %s not loaded\n", narrow(plain).c_str());
            continue;
        }
        say("module %s\n", narrow(m).c_str());
        names_of(m, want);
    }
    say("names done\n");
    return 0;
}

// ---- outside ----------------------------------------------------------------------------------------------

int mode_outside() {
    static const wchar_t* const kNames[] = {
        L"msvcp140_1.dll", L"msvcp140_2.dll", L"msvcp140_atomic_wait.dll", L"msvcp140_codecvt_ids.dll",
        L"concrt140.dll",  L"msvcp140_1",     L"MSVCP140_2.DLL",           L"concrt140.dll.",
        L"msvcp140_9.dll", L"concrt141.dll"};
    for (const wchar_t* n : kNames) {
        SetLastError(0);
        HMODULE g = GetModuleHandleW(n);
        const DWORD ge = GetLastError();
        SetLastError(0);
        HMODULE h = LoadLibraryW(n);
        const DWORD he = GetLastError();
        SetLastError(0);
        HMODULE x = LoadLibraryExW(n, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const DWORD xe = GetLastError();
        say("outside[%s] GetModuleHandleW=%s err=%lu LoadLibraryW=%s err=%lu LoadLibraryExW(SYSTEM32)=%s err=%lu\n",
            narrow(n).c_str(), g != nullptr ? "ok" : "null", g != nullptr ? 0ul : ge, h != nullptr ? "ok" : "null",
            h != nullptr ? 0ul : he, x != nullptr ? "ok" : "null", x != nullptr ? 0ul : xe);
    }
    say("outside done\n");
    return 0;
}

// ---- thunk ------------------------------------------------------------------------------------------------

void* volatile g_ret_in_initterm = nullptr;
__declspec(noinline) void __cdecl entry_capture() { g_ret_in_initterm = _ReturnAddress(); }

void answer(const char* label, const void* p, HMODULE ucrt) {
    HMODULE from = nullptr;
    SetLastError(0);
    const BOOL fx = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       static_cast<LPCWSTR>(p), &from);
    const DWORD fe = GetLastError();
    HMODULE froma = nullptr;
    const BOOL fxa = GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                        static_cast<LPCSTR>(p), &froma);
    PVOID pc_base = nullptr;
    const PVOID pc_ret = RtlPcToFileHeader(const_cast<void*>(p), &pc_base);
    DWORD64 image_base = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(p), &image_base, nullptr);
    MEMORY_BASIC_INFORMATION q{};
    const SIZE_T vq = VirtualQuery(p, &q, sizeof(q));
    wchar_t file[MAX_PATH]{};
    const DWORD fl = (from != nullptr) ? GetModuleFileNameW(from, file, MAX_PATH) : 0u;
    const wchar_t* leaf = std::wcsrchr(file, L'\\');
    say("%s GetModuleHandleExW(FROM_ADDRESS)=%s err=%lu GetModuleHandleExA(FROM_ADDRESS)=%s "
        "RtlPcToFileHeader=%s base=%s RtlLookupFunctionEntry=%s image_base=%s VirtualQuery=%s allocation_base=%s "
        "file=%s\n",
        label, fx ? rel(from, ucrt) : "null", fx ? 0ul : fe, fxa ? rel(froma, ucrt) : "null",
        rel(static_cast<HMODULE>(pc_ret), ucrt), rel(static_cast<HMODULE>(pc_base), ucrt), rf != nullptr ? "found" : "null",
        rel(reinterpret_cast<HMODULE>(image_base), ucrt), vq != 0u ? "ok" : "null",
        rel(static_cast<HMODULE>(q.AllocationBase), ucrt), fl != 0u ? narrow(leaf != nullptr ? leaf + 1 : file).c_str() : "none");
}

int mode_thunk() {
    HMODULE ucrt = GetModuleHandleW(L"ucrtbase.dll");
    static _PVFV t[] = {entry_capture};
    _initterm(t, t + 1);
    answer("_initterm", reinterpret_cast<const void*>(&_initterm), ucrt);
    answer("_initterm_e", reinterpret_cast<const void*>(&_initterm_e), ucrt);
    answer("return-address-in-_initterm", g_ret_in_initterm, ucrt);
    say("thunk done\n");
    return 0;
}

// ---- page -------------------------------------------------------------------------------------------------

DWORD write_probe(volatile unsigned char* p) {
    __try {
        const unsigned char v = *p;
        *p = v;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    return 0;
}

void query_line(const char* label, const void* p, HMODULE ucrt) {
    MEMORY_BASIC_INFORMATION q{};
    SetLastError(0);
    const SIZE_T r = VirtualQuery(p, &q, sizeof(q));
    say("page %s VirtualQuery=%s state=0x%lX type=0x%lX protect=0x%lX allocation_base=%s\n", label, r != 0u ? "ok" : "null",
        q.State, q.Type, q.Protect, rel(static_cast<HMODULE>(q.AllocationBase), ucrt));
}

volatile LONG g_page_calls = 0;
void __cdecl page_entry() { InterlockedIncrement(&g_page_calls); }

// What the guest can do to the page holding _initterm (natively ucrtbase's code): VirtualProtect, VirtualAlloc,
// VirtualFree, a write; then the page is queried again and _initterm still runs. "page layout" lines describe where
// the page lies relative to the ucrtbase image (SizeOfImage) and whether a walk of the image's regions reaches it.
int mode_page() {
    HMODULE ucrt = GetModuleHandleW(L"ucrtbase.dll");
    auto* const code = reinterpret_cast<unsigned char*>(&_initterm);
    auto* const page = reinterpret_cast<unsigned char*>(reinterpret_cast<std::uintptr_t>(code) & ~std::uintptr_t{0xFFF});
    query_line("before", page, ucrt);
    DWORD old = 0;
    SetLastError(0);
    BOOL ok = VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old);
    say("page VirtualProtect(EXECUTE_READ)=%s err=%lu old=0x%lX\n", ok ? "ok" : "fail", ok ? 0ul : GetLastError(),
        ok ? old : 0ul);
    old = 0;
    SetLastError(0);
    ok = VirtualProtect(page, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    const DWORD pe = ok ? 0ul : GetLastError();
    if (ok) {
        DWORD back = 0;
        (void)VirtualProtect(page, 0x1000, old, &back);
    }
    say("page VirtualProtect(EXECUTE_READWRITE)=%s err=%lu old=0x%lX\n", ok ? "ok" : "fail", pe, ok ? old : 0ul);
    SetLastError(0);
    void* v = VirtualAlloc(page, 0x1000, MEM_COMMIT, PAGE_READWRITE);
    say("page VirtualAlloc(COMMIT)=%s err=%lu\n", v == nullptr ? "null" : (v == page ? "same" : "other"),
        v == nullptr ? GetLastError() : 0ul);
    SetLastError(0);
    v = VirtualAlloc(page, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    say("page VirtualAlloc(RESERVE|COMMIT)=%s err=%lu\n", v == nullptr ? "null" : (v == page ? "same" : "other"),
        v == nullptr ? GetLastError() : 0ul);
    SetLastError(0);
    ok = VirtualFree(page, 0, MEM_RELEASE);
    say("page VirtualFree(RELEASE)=%s err=%lu\n", ok ? "ok" : "fail", ok ? 0ul : GetLastError());
    SetLastError(0);
    ok = VirtualFree(page, 0x1000, MEM_DECOMMIT);
    say("page VirtualFree(DECOMMIT)=%s err=%lu\n", ok ? "ok" : "fail", ok ? 0ul : GetLastError());
    say("page write code=0x%08lX\n", write_probe(code));
    query_line("after", page, ucrt);
    static _PVFV t[] = {page_entry, page_entry};
    _initterm(t, t + 2);
    say("page _initterm calls=%ld\n", g_page_calls);
    // Layout: inside ucrtbase's SizeOfImage? reached by a walk of the regions of ucrtbase's allocation? What is at
    // the first page after the image?
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(ucrt);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const char*>(ucrt) + dos->e_lfanew);
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(ucrt);
    const std::uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
    const std::uintptr_t pa = reinterpret_cast<std::uintptr_t>(page);
    bool reaches = false;
    for (std::uintptr_t a = base; !reaches;) {
        MEMORY_BASIC_INFORMATION q{};
        if (VirtualQuery(reinterpret_cast<const void*>(a), &q, sizeof(q)) == 0u || q.AllocationBase != ucrt ||
            q.RegionSize == 0u) {
            break;
        }
        const auto b = reinterpret_cast<std::uintptr_t>(q.BaseAddress);
        reaches = pa >= b && pa - b < q.RegionSize;
        a = b + q.RegionSize;
    }
    MEMORY_BASIC_INFORMATION g{};
    const SIZE_T gr = VirtualQuery(reinterpret_cast<const void*>(end), &g, sizeof(g));
    say("page layout in_image=%d walk_reaches_page=%d after_image: VirtualQuery=%s state=0x%lX allocation_base=%s\n",
        pa >= base && pa < end ? 1 : 0, reaches ? 1 : 0, gr != 0u ? "ok" : "null", g.State,
        rel(static_cast<HMODULE>(g.AllocationBase), ucrt));
    say("page layout page_minus_image_end=%lld\n", static_cast<long long>(pa) - static_cast<long long>(end));
    say("page done\n");
    return 0;
}

// ---- initterm -----------------------------------------------------------------------------------------------

volatile LONG g_calls = 0;
void __cdecl it_count() { InterlockedIncrement(&g_calls); }
int __cdecl it_e_ok() { InterlockedIncrement(&g_calls); return 0; }
int __cdecl it_e_fail() { InterlockedIncrement(&g_calls); return 42; }
void __cdecl it_throw() { InterlockedIncrement(&g_calls); throw 5; }

struct Range {
    void* first;
    void* last;
    bool e;
};

DWORD run_range(const Range& r) {
    __try {
        if (r.e) {
            (void)_initterm_e(static_cast<_PIFV*>(r.first), static_cast<_PIFV*>(r.last));
        } else {
            _initterm(static_cast<_PVFV*>(r.first), static_cast<_PVFV*>(r.last));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    return 0;
}

__declspec(noinline) int catch_through(_PVFV* first, _PVFV* last) {
    try {
        _initterm(first, last);
        return 0;
    } catch (int x) {
        return x;
    }
}

int mode_initterm(const char* what) {
    say("initterm %s\n", what);
    auto* const page = static_cast<char*>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    DWORD old = 0;
    if (page == nullptr || VirtualProtect(page + 0x1000, 0x1000, PAGE_NOACCESS, &old) == FALSE) {
        say("initterm setup failed\n");
        return 1;
    }
    void** const end = reinterpret_cast<void**>(page + 0x1000);
    end[-1] = nullptr;
    end[-2] = nullptr;
    const bool e = what[0] == 'e' && what[1] == '_';
    const char* const c = e ? what + 2 : what;
    if (std::strcmp(c, "null_first") == 0) {
        const DWORD code = run_range(Range{nullptr, end - 2, e});
        say("initterm %s code=0x%08lX calls=%ld\n", what, code, g_calls);
    } else if (std::strcmp(c, "reversed") == 0) {
        const DWORD code = run_range(Range{end - 1, end - 2, e});
        say("initterm %s code=0x%08lX calls=%ld\n", what, code, g_calls);
    } else if (std::strcmp(c, "misaligned") == 0) {
        const DWORD code = run_range(Range{end - 2, reinterpret_cast<char*>(end - 2) + 4, e});
        say("initterm %s code=0x%08lX calls=%ld\n", what, code, g_calls);
    } else if (std::strcmp(what, "catch") == 0) {
        static _PVFV t[] = {it_count, it_throw, it_count};
        const int caught = catch_through(t, t + 3);
        say("initterm catch caught=%d calls=%ld\n", caught, g_calls);
    } else if (std::strcmp(what, "e_fail") == 0) {
        static _PIFV t[] = {it_e_ok, it_e_fail, it_e_ok};
        const int r = _initterm_e(t, t + 3);
        say("initterm e_fail r=%d calls=%ld\n", r, g_calls);
    } else {
        say("initterm unknown case\n");
        return 2;
    }
    say("initterm %s returned\n", what);
    return 0;
}

// ---- handles ------------------------------------------------------------------------------------------------

DWORD WINAPI ret0(void*) { return 0; }

int mode_hlimit(const char* kind, unsigned n) {
    std::vector<HANDLE> hs;
    hs.reserve(n);
    int first_fail = -1;
    DWORD err = 0;
    for (unsigned i = 0; i < n; ++i) {
        HANDLE h = nullptr;
        SetLastError(0);
        if (std::strcmp(kind, "thread") == 0) {
            h = CreateThread(nullptr, 64 * 1024, ret0, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
            if (h != nullptr) {
                (void)WaitForSingleObject(h, 30000);
            }
        } else if (std::strcmp(kind, "susp") == 0) {
            h = CreateThread(nullptr, 64 * 1024, ret0, nullptr, CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION,
                             nullptr);
        } else if (std::strcmp(kind, "semaphore") == 0) {
            h = CreateSemaphoreW(nullptr, 0, 1, nullptr);
        } else if (std::strcmp(kind, "mutex") == 0) {
            h = CreateMutexW(nullptr, FALSE, nullptr);
        } else if (std::strcmp(kind, "findfile") == 0) {
            WIN32_FIND_DATAW d{};
            h = FindFirstFileW(L"*", &d);
            if (h == INVALID_HANDLE_VALUE) {
                h = nullptr;
            }
        }
        if (h == nullptr) {
            if (first_fail < 0) {
                first_fail = static_cast<int>(i);
                err = GetLastError();
            }
            continue;
        }
        hs.push_back(h);
    }
    say("hlimit %s n=%u made=%zu first_fail=%d err=%lu\n", kind, n, hs.size(), first_fail, err);
    if (std::strcmp(kind, "susp") == 0) {
        unsigned resumed = 0;
        for (HANDLE h : hs) {
            resumed += ResumeThread(h) == 1u ? 1u : 0u;
        }
        unsigned joined = 0;
        for (HANDLE h : hs) {
            joined += WaitForSingleObject(h, 30000) == WAIT_OBJECT_0 ? 1u : 0u;
        }
        say("hlimit susp resumed=%u joined=%u\n", resumed, joined);
    }
    unsigned closed = 0;
    for (HANDLE h : hs) {
        closed += (std::strcmp(kind, "findfile") == 0 ? FindClose(h) : CloseHandle(h)) != FALSE ? 1u : 0u;
    }
    // After closing, one more of the same kind is issued again.
    HANDLE again = nullptr;
    if (std::strcmp(kind, "semaphore") == 0) {
        again = CreateSemaphoreW(nullptr, 0, 1, nullptr);
    } else if (std::strcmp(kind, "mutex") == 0) {
        again = CreateMutexW(nullptr, FALSE, nullptr);
    } else if (std::strcmp(kind, "thread") == 0 || std::strcmp(kind, "susp") == 0) {
        again = CreateThread(nullptr, 64 * 1024, ret0, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (again != nullptr) {
            (void)WaitForSingleObject(again, 30000);
        }
    } else {
        WIN32_FIND_DATAW d{};
        again = FindFirstFileW(L"*", &d);
        if (again == INVALID_HANDLE_VALUE) {
            again = nullptr;
        } else {
            (void)FindClose(again);
            again = reinterpret_cast<HANDLE>(1);
        }
    }
    say("hlimit %s closed=%u again=%s\n", kind, closed, again != nullptr ? "ok" : "null");
    if (again != nullptr && again != reinterpret_cast<HANDLE>(1)) {
        (void)CloseHandle(again);
    }
    return 0;
}

int mode_hold(unsigned n) {
    unsigned made = 0;
    for (unsigned i = 0; i < n; ++i) {
        made += CreateSemaphoreW(nullptr, 0, 1, nullptr) != nullptr ? 1u : 0u;
    }
    say("hold made=%u\n", made);
    return 0;
}

int mode_threads(unsigned n) {
    unsigned ok = 0;
    int first_fail = -1;
    DWORD err = 0;
    for (unsigned i = 0; i < n; ++i) {
        HANDLE h = CreateThread(nullptr, 64 * 1024, ret0, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (h == nullptr) {
            if (first_fail < 0) {
                first_fail = static_cast<int>(i);
                err = GetLastError();
            }
            continue;
        }
        (void)WaitForSingleObject(h, 30000);
        (void)CloseHandle(h);
        ++ok;
    }
    say("threads n=%u ok=%u first_fail=%d err=%lu\n", n, ok, first_fail, err);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        return 98;
    }
    const char* const m = argv[1];
    if (std::strcmp(m, "ok") == 0) {
        std::cout << "ok\n" << std::flush;
        return 0;
    }
    if (std::strcmp(m, "names") == 0) return mode_names();
    if (std::strcmp(m, "outside") == 0) return mode_outside();
    if (std::strcmp(m, "thunk") == 0) return mode_thunk();
    if (std::strcmp(m, "page") == 0) return mode_page();
    if (std::strcmp(m, "initterm") == 0 && argc >= 3) return mode_initterm(argv[2]);
    if (std::strcmp(m, "hlimit") == 0 && argc >= 4) {
        return mode_hlimit(argv[2], static_cast<unsigned>(std::strtoul(argv[3], nullptr, 10)));
    }
    if (std::strcmp(m, "hold") == 0 && argc >= 3) return mode_hold(static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10)));
    if (std::strcmp(m, "threads") == 0 && argc >= 3) {
        return mode_threads(static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10)));
    }
    return 99;
}
