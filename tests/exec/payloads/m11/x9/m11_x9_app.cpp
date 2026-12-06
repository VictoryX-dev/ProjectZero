// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X9 guest: the protections the host's teardown and fault containment depend on (the guest heap, the
// guest thread's stack, the image's unwind data), the virtual-memory limit's charge per reservation and the NUL
// grammar (V3A-12, V3A-13, V3A-14, V3A-16). A stock /MD console program built like the other M11 guests; every mode
// also runs natively and the tests (tests/m11/m11_x9_tests.cpp) compare the two runs line by line. Addresses are
// never printed.
//
//   limit              reservations around the virtual-memory limit: one-byte, odd-sized and at-address
//                      reservations are charged whole 64 KiB granules; after releasing everything the whole limit
//                      can be reserved again
//   heap               VirtualProtect / VirtualAlloc / VirtualFree on the guest heap's pages (the heap's first
//                      page, a small block's page, a large block); each successful change is undone at once
//   stack              the same on the calling thread's stack (main thread and a created thread), on its top page
//                      and on another thread's stack
//   stkovf             a stack overflow caught by __try/__except, then _resetstkoflw, three rounds, on the main
//                      thread and a created thread
//   unwind             protections on the image's exception directory, an UNWIND_INFO page, a data page without
//                      unwind data, a code page, the whole .rdata and ucrtbase's exception directory; then a
//                      contained fault
//   nul                CreateFile of the NUL forms around the colon
//   prot_exit <case>   takes access from a page the host's teardown or the exception dispatcher reads, then exits
//   garbage_stack [n]  (characterization) overwrites the stack from a callee's local to n bytes above a local of
//                      main (default 64: the guest's own frames), then faults
//   rsp_outside        (characterization) faults with RSP outside the thread's stack
//   ok                 prints "ok"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <malloc.h>
#include <setjmp.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// A function alone in its own code section (sections are page aligned): its page holds nothing else, and no
// unwind data (a leaf without a stack frame has no RUNTIME_FUNCTION).
#pragma code_seg(".x9x")
__declspec(noinline) int x9_far_fn(int x) {
    return x + 41;
}
#pragma code_seg()

namespace {

// A read-only section of one page that holds no unwind data.
#pragma section(".x9r", read)
__declspec(allocate(".x9r")) const char x9_ro_page[4096] = {1};

HANDLE g_out = nullptr;

void say(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    DWORD w = 0;
    if (n > 0) {
        (void)WriteFile(g_out, buf, static_cast<DWORD>(n), &w, nullptr);
    }
}

using SehFn = void (*)(void*);
DWORD seh_run(SehFn f, void* a) {
    __try {
        f(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    return 0;
}

void seh_line(const char* what, SehFn f, void* a = nullptr) {
    say("%s exc=0x%08lX\n", what, seh_run(f, a));
}

void read_at(void* p) {
    (void)*static_cast<volatile char*>(p);
}

constexpr std::uintptr_t kPage = 4096;

char* page_up(const void* p) {
    return reinterpret_cast<char*>((reinterpret_cast<std::uintptr_t>(p) + kPage - 1) & ~(kPage - 1));
}
char* page_down(const void* p) {
    return reinterpret_cast<char*>(reinterpret_cast<std::uintptr_t>(p) & ~(kPage - 1));
}

// VirtualProtect; a change that succeeded is undone at once (before anything else runs).
void vpr(const char* what, void* p, SIZE_T n, DWORD prot) {
    DWORD old = 0xDEAD;
    SetLastError(0);
    const BOOL ok = VirtualProtect(p, n, prot, &old);
    const DWORD err = ok ? 0ul : GetLastError();
    if (ok) {
        DWORD t = 0;
        (void)VirtualProtect(p, n, old, &t);
    }
    say("VP(%s,0x%lx) ok=%d err=%lu old=0x%lx\n", what, prot, ok ? 1 : 0, err, old);
}

// VirtualProtect, the change kept.
void vpk(const char* what, void* p, SIZE_T n, DWORD prot) {
    DWORD old = 0xDEAD;
    SetLastError(0);
    const BOOL ok = VirtualProtect(p, n, prot, &old);
    say("VP(%s,0x%lx) ok=%d err=%lu old=0x%lx\n", what, prot, ok ? 1 : 0, ok ? 0ul : GetLastError(), old);
}

void va(const char* what, void* p, SIZE_T n, DWORD type, DWORD prot) {
    SetLastError(0);
    void* const r = VirtualAlloc(p, n, type, prot);
    say("VA(%s) ok=%d err=%lu\n", what, r != nullptr ? 1 : 0, r != nullptr ? 0ul : GetLastError());
}

void vf(const char* what, void* p, SIZE_T n, DWORD type) {
    SetLastError(0);
    const BOOL ok = VirtualFree(p, n, type);
    say("VF(%s) ok=%d err=%lu\n", what, ok ? 1 : 0, ok ? 0ul : GetLastError());
}

// ---- limit ---------------------------------------------------------------------------------------------------------

constexpr unsigned long long kG = 65536ull;
constexpr unsigned long long kHeld = 7600013312ull;    // the limit in whole granules (115,967)
constexpr unsigned long long kBudget = 7600000000ull;  // ADR-033

void* res(const char* what, void* at, unsigned long long n, DWORD type = MEM_RESERVE, DWORD prot = PAGE_NOACCESS) {
    SetLastError(0);
    void* const r = VirtualAlloc(at, static_cast<SIZE_T>(n), type, prot);
    say("VA(%s) ok=%d err=%lu\n", what, r != nullptr ? 1 : 0, r != nullptr ? 0ul : GetLastError());
    return r;
}

void rel(void*& p) {
    if (p != nullptr) {
        (void)VirtualFree(p, 0, MEM_RELEASE);
        p = nullptr;
    }
}

int mode_limit() {
    // A: what one-byte and odd-sized reservations are charged.
    void* r = res("A the limit less 2 granules", nullptr, kHeld - 2 * kG);
    void* a = res("A one byte", nullptr, 1);
    void* b = res("A commit|reserve 100 bytes", nullptr, 100, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    void* c = res("A one byte more", nullptr, 1);
    rel(a);
    rel(b);
    rel(c);
    void* d = res("A 65537 bytes", nullptr, kG + 1);
    void* e = res("A one byte after 65537 bytes", nullptr, 1);
    rel(d);
    rel(e);
    void* f = res("A 65536 bytes", nullptr, kG);
    void* g = res("A one byte after 65536 bytes", nullptr, 1);
    void* h = res("A one byte more after 65536 bytes", nullptr, 1);
    rel(f);
    rel(g);
    rel(h);
    rel(r);
    // B: a reservation at an address is charged from its granule-aligned base.
    r = res("B the limit less 4 granules", nullptr, kHeld - 4 * kG);
    void* four = res("B 4 granules", nullptr, 4 * kG);
    void* x = res("B one byte", nullptr, 1);
    rel(x);
    char* const base = static_cast<char*>(four);
    rel(four);
    void* p1 = nullptr;
    void* p2 = nullptr;
    if (base != nullptr) {
        p1 = res("B at granule 0 + 65535, 2 bytes", base + kG - 1, 2);
        p2 = res("B at granule 2 + 65535, 2 bytes", base + 3 * kG - 1, 2);
    }
    void* y = res("B one byte after them", nullptr, 1);
    rel(p1);
    rel(p2);
    rel(y);
    rel(r);
    // C: everything released - the whole limit is free again, and no more.
    void* full = res("C the limit in granules", nullptr, kHeld);
    void* z = res("C one byte", nullptr, 1);
    rel(full);
    rel(z);
    void* over = res("C the limit in granules and one byte", nullptr, kHeld + 1);
    rel(over);
    void* budget = res("C the budget", nullptr, kBudget);
    rel(budget);
    say("limit done\n");
    return 0;
}

// ---- heap ----------------------------------------------------------------------------------------------------------

void heap_protections(const char* tag, char* p) {
    static const DWORD kProt[] = {PAGE_READWRITE,
                                  PAGE_NOACCESS,
                                  PAGE_READONLY,
                                  PAGE_WRITECOPY,
                                  PAGE_READWRITE | PAGE_GUARD,
                                  PAGE_READWRITE | PAGE_NOCACHE,
                                  PAGE_READWRITE | PAGE_WRITECOMBINE,
                                  PAGE_READONLY | PAGE_GUARD,
                                  PAGE_EXECUTE_READWRITE,
                                  PAGE_EXECUTE_READ,
                                  PAGE_EXECUTE_WRITECOPY};
    for (const DWORD prot : kProt) {
        vpr(tag, p, 1, prot);
    }
}

int mode_heap() {
    HANDLE const h = GetProcessHeap();
    char* const blk = static_cast<char*>(HeapAlloc(h, 0, 100));
    char* const big = static_cast<char*>(HeapAlloc(h, 0, 4u << 20));
    char* const m = static_cast<char*>(std::malloc(64));
    say("allocated=%d\n", (blk != nullptr && big != nullptr && m != nullptr) ? 1 : 0);
    if (blk == nullptr || big == nullptr || m == nullptr) {
        return 1;
    }
    std::memset(big, 7, 4u << 20);
    char* const first = static_cast<char*>(static_cast<void*>(h));
    heap_protections("heap first page", first);
    vpr("heap first page zero size", first, 0, PAGE_READWRITE);
    {
        SetLastError(0);
        const BOOL ok = VirtualProtect(first, 1, PAGE_READWRITE, nullptr);
        say("VP(heap first page no old,0x4) ok=%d err=%lu\n", ok ? 1 : 0, ok ? 0ul : GetLastError());
    }
    heap_protections("heap block", blk);
    heap_protections("malloc block", m);
    char* const mid = page_up(big + (2u << 20));
    vpr("large block whole", big, 4u << 20, PAGE_READWRITE);
    heap_protections("large block middle", mid);
    // The rest of the family on heap pages.
    va("large block commit rw", mid, 4096, MEM_COMMIT, PAGE_READWRITE);
    va("large block commit ro", mid, 4096, MEM_COMMIT, PAGE_READONLY);
    {
        DWORD t = 0;
        (void)VirtualProtect(mid, 4096, PAGE_READWRITE, &t);
    }
    va("large block reset", mid, 4096, MEM_RESET, PAGE_READWRITE);
    va("large block reset undo", mid, 4096, MEM_RESET_UNDO, PAGE_READWRITE);
    va("heap first page commit rw", first, 4096, MEM_COMMIT, PAGE_READWRITE);
    vf("large block release", mid, 0, MEM_RELEASE);
    vf("large block decommit", mid, 4096, MEM_DECOMMIT);
    // The heap still works.
    HeapFree(h, 0, blk);
    HeapFree(h, 0, big);
    std::free(m);
    char* const again = static_cast<char*>(HeapAlloc(h, 0, 1000));
    if (again != nullptr) {
        std::memset(again, 1, 1000);
        HeapFree(h, 0, again);
    }
    say("heap works=%d\n", again != nullptr ? 1 : 0);
    return 0;
}

// ---- stack ---------------------------------------------------------------------------------------------------------

struct Other {
    HANDLE ready{nullptr};
    HANDLE done{nullptr};
    volatile char* local{nullptr};
};

DWORD WINAPI other_thread(void* a) {
    auto* o = static_cast<Other*>(a);
    volatile char buf[64] = {};
    o->local = buf;
    (void)SetEvent(o->ready);
    (void)WaitForSingleObject(o->done, INFINITE);
    return buf[0];
}

// The highest page of the calling thread's stack (the TIB's StackBase; VirtualQuery's region of a local need not
// reach it - measured: the top page can be a region of its own).
char* stack_top_page() {
    return reinterpret_cast<char*>(static_cast<std::uintptr_t>(__readgsqword(8))) - 4096;
}

__declspec(noinline) void stack_cases(const char* tag) {
    volatile char buf[6 * 4096];
    for (std::size_t i = 0; i < sizeof(buf); i += 512) {
        buf[i] = 0;
    }
    char* const pg = page_up(const_cast<char*>(buf)) + 4096;  // a page wholly inside buf, below this frame's others
    char name[96];
    const auto nm = [&](const char* s) {
        (void)std::snprintf(name, sizeof(name), "%s %s", tag, s);
        return name;
    };
    static const DWORD kProt[] = {PAGE_READWRITE,
                                  PAGE_READWRITE | PAGE_GUARD,
                                  PAGE_NOACCESS,
                                  PAGE_READONLY,
                                  PAGE_WRITECOPY,
                                  PAGE_READWRITE | PAGE_NOCACHE,
                                  PAGE_READONLY | PAGE_GUARD,
                                  PAGE_EXECUTE_READ,
                                  PAGE_EXECUTE_READWRITE};
    for (const DWORD prot : kProt) {
        vpr(nm("page"), pg, 4096, prot);
    }
    vpr(nm("page zero size"), pg, 0, PAGE_READWRITE);
    vpr(nm("two pages"), pg, 8192, PAGE_READWRITE);
    vpk(nm("page guard kept"), pg, 4096, PAGE_READWRITE | PAGE_GUARD);
    seh_line(nm("touch the guarded page"), read_at, pg);
    seh_line(nm("touch it again"), read_at, pg);
    va(nm("page commit rw"), pg, 4096, MEM_COMMIT, PAGE_READWRITE);
    va(nm("page commit rw|guard"), pg, 4096, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD);
    seh_line(nm("touch the page committed guarded"), read_at, pg);
    va(nm("page commit ro"), pg, 4096, MEM_COMMIT, PAGE_READONLY);
    {
        DWORD t = 0;
        (void)VirtualProtect(pg, 4096, PAGE_READWRITE, &t);
    }
    va(nm("page reset"), pg, 4096, MEM_RESET, PAGE_READWRITE);
    vf(nm("page decommit"), pg, 4096, MEM_DECOMMIT);
    (void)VirtualAlloc(pg, 4096, MEM_COMMIT, PAGE_READWRITE);  // natively decommitted: later frames may use it
    // The top page of the stack: the host's entry frames when the thread is a guest thread (natively the
    // thread's first frames; taking access from it ends a native process, so only read-write requests here).
    char* const top = stack_top_page();
    vpr(nm("top page"), top, 4096, PAGE_READWRITE);
    vpr(nm("top page guard"), top, 4096, PAGE_READWRITE | PAGE_GUARD);
    va(nm("top page commit rw"), top, 4096, MEM_COMMIT, PAGE_READWRITE);
}

DWORD WINAPI stack_thread(void*) {
    stack_cases("thread");
    return 0;
}

int mode_stack() {
    stack_cases("main");
    HANDLE t = CreateThread(nullptr, 0, stack_thread, nullptr, 0, nullptr);
    if (t != nullptr) {
        (void)WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
    // Another thread's stack.
    Other o{};
    o.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    o.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE ot = CreateThread(nullptr, 0, other_thread, &o, 0, nullptr);
    if (ot != nullptr && WaitForSingleObject(o.ready, 10000) == WAIT_OBJECT_0) {
        char* const p = page_down(const_cast<char*>(o.local));
        vpr("main other thread's stack", p, 4096, PAGE_READWRITE);
        vpr("main other thread's stack noaccess", p, 4096, PAGE_NOACCESS);
        va("main other thread's stack commit rw", p, 4096, MEM_COMMIT, PAGE_READWRITE);
    }
    (void)SetEvent(o.done);
    if (ot != nullptr) {
        (void)WaitForSingleObject(ot, INFINITE);
        CloseHandle(ot);
    }
    say("stack done\n");
    return 0;
}

// ---- stkovf --------------------------------------------------------------------------------------------------------

volatile int g_deep = 1;

__declspec(noinline) int recurse(int d) {
    volatile char pad[2048];
    pad[0] = static_cast<char>(d);
    if (g_deep != 0) {
        return recurse(d + 1) + pad[0];
    }
    return pad[0];
}

DWORD overflow_once() {
    __try {
        (void)recurse(0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    return 0;
}

void overflow_rounds(const char* tag) {
    for (int r = 1; r <= 3; ++r) {
        const DWORD code = overflow_once();
        const int reset = _resetstkoflw();
        say("%s round %d exc=0x%08lX reset=%d\n", tag, r, code, reset);
    }
}

DWORD WINAPI stkovf_thread(void*) {
    overflow_rounds("thread");
    return 0;
}

int mode_stkovf() {
    overflow_rounds("main");
    HANDLE t = CreateThread(nullptr, 0, stkovf_thread, nullptr, 0, nullptr);
    if (t != nullptr) {
        (void)WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
    say("stkovf done\n");
    return 0;
}

// ---- unwind --------------------------------------------------------------------------------------------------------

using VirtualProtectFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD, PDWORD);
using GetLastErrorFn = DWORD(WINAPI*)();
VirtualProtectFn volatile g_vp = nullptr;   // in .data: callable while the import table's page has no access
GetLastErrorFn volatile g_gle = nullptr;

const IMAGE_NT_HEADERS64* nt_of(HMODULE m) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
    return reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const char*>(m) + dos->e_lfanew);
}

const IMAGE_DATA_DIRECTORY& dir_of(HMODULE m, int i) {
    return nt_of(m)->OptionalHeader.DataDirectory[i];
}

bool overlaps(std::uintptr_t a, std::uintptr_t an, std::uintptr_t b, std::uintptr_t bn) {
    return a < b + bn && b < a + an;
}

// Through the pointers in .data only, the change undone before anything else runs.
void vp_far(const char* what, void* p, SIZE_T n, DWORD prot) {
    DWORD old = 0xDEAD;
    DWORD t = 0;
    const BOOL ok = g_vp(p, n, prot, &old);
    const DWORD err = ok ? 0ul : g_gle();
    if (ok) {
        (void)g_vp(p, n, old, &t);
    }
    say("VP(%s,0x%lx) ok=%d err=%lu old=0x%lx\n", what, prot, ok ? 1 : 0, err, old);
}

void call_far(void*) {
    int (*volatile fp)(int) = &x9_far_fn;
    say("x9_far_fn(1)=%d\n", fp(1));
}

int mode_unwind() {
    g_vp = &VirtualProtect;
    g_gle = &GetLastError;
    HMODULE const self = GetModuleHandleW(nullptr);
    const auto b = reinterpret_cast<std::uintptr_t>(self);
    const IMAGE_DATA_DIRECTORY& ex = dir_of(self, IMAGE_DIRECTORY_ENTRY_EXCEPTION);
    const IMAGE_DATA_DIRECTORY& iat = dir_of(self, IMAGE_DIRECTORY_ENTRY_IAT);
    const auto* rf = reinterpret_cast<const RUNTIME_FUNCTION*>(b + ex.VirtualAddress);
    const DWORD n = ex.Size / sizeof(RUNTIME_FUNCTION);
    char* const pdata = page_down(rf);
    // An UNWIND_INFO page that holds neither the import table nor the exception directory.
    char* xdata = nullptr;
    for (DWORD i = n / 2; i < n && xdata == nullptr; ++i) {
        char* const pg = page_down(reinterpret_cast<const void*>(b + (rf[i].UnwindData & ~1ul)));
        const auto a = reinterpret_cast<std::uintptr_t>(pg);
        if (!overlaps(a, kPage, b + iat.VirtualAddress, iat.Size) && !overlaps(a, kPage, b + ex.VirtualAddress, ex.Size)) {
            xdata = pg;
        }
    }
    char* const ro = const_cast<char*>(&x9_ro_page[0]);
    char* const code = reinterpret_cast<char*>(&x9_far_fn);
    say("functions=%d pdata=%d xdata=%d ro aligned=%d code aligned=%d\n", n > 10 ? 1 : 0,
        (reinterpret_cast<std::uintptr_t>(pdata) & (kPage - 1)) == 0 ? 1 : 0, xdata != nullptr ? 1 : 0,
        (reinterpret_cast<std::uintptr_t>(ro) & (kPage - 1)) == 0 ? 1 : 0,
        (reinterpret_cast<std::uintptr_t>(code) & (kPage - 1)) == 0 ? 1 : 0);
    if (xdata == nullptr) {
        return 1;
    }
    static const DWORD kData[] = {PAGE_NOACCESS, PAGE_READONLY | PAGE_GUARD, PAGE_READONLY, PAGE_EXECUTE,
                                  PAGE_EXECUTE_READ, PAGE_WRITECOPY};
    for (const DWORD p : kData) {
        vp_far("exception directory page", pdata, 1, p);
    }
    for (const DWORD p : kData) {
        vp_far("UNWIND_INFO page", xdata, 1, p);
    }
    vp_far("exception directory and the page after it", pdata, kPage + 1, PAGE_NOACCESS);
    // A read-only page without unwind data: as natively.
    vpk("ro to PAGE_NOACCESS", ro, 1, PAGE_NOACCESS);
    seh_line("read ro while no-access", read_at, ro);
    vpk("ro back", ro, 1, PAGE_READONLY);
    vpk("ro to PAGE_READONLY|PAGE_GUARD", ro, 1, PAGE_READONLY | PAGE_GUARD);
    seh_line("read guarded ro", read_at, ro);
    seh_line("read ro again", read_at, ro);
    // A code page without unwind data: no access, a contained fault, back to execute-read, the call works.
    vpk("code to PAGE_NOACCESS", code, 1, PAGE_NOACCESS);
    seh_line("call while no-access", call_far);
    vpk("code back to PAGE_EXECUTE_READ", code, 1, PAGE_EXECUTE_READ);
    seh_line("call", call_far);
    vpk("code to PAGE_EXECUTE_READ|PAGE_GUARD", code, 1, PAGE_EXECUTE_READ | PAGE_GUARD);
    seh_line("call while guarded", call_far);
    seh_line("call again", call_far);
    // The whole .rdata (import table, constants, unwind data).
    const IMAGE_NT_HEADERS64* const nt = nt_of(self);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(s[i].Name, ".rdata", 7) == 0) {
            vp_far("whole .rdata", reinterpret_cast<void*>(b + s[i].VirtualAddress), s[i].Misc.VirtualSize,
                   PAGE_NOACCESS);
        }
    }
    // The runtime's exception directory.
    if (HMODULE const u = GetModuleHandleW(L"ucrtbase.dll"); u != nullptr) {
        const IMAGE_DATA_DIRECTORY& uex = dir_of(u, IMAGE_DIRECTORY_ENTRY_EXCEPTION);
        char* const up = reinterpret_cast<char*>(u) + uex.VirtualAddress;
        vp_far("ucrtbase exception directory", up, 1, PAGE_NOACCESS);
        vp_far("ucrtbase exception directory guard", up, 1, PAGE_READONLY | PAGE_GUARD);
        vp_far("ucrtbase exception directory read-only", up, 1, PAGE_READONLY);
    } else {
        say("ucrtbase not loaded\n");
    }
    // A fault the dispatcher must still contain.
    seh_line("null read", read_at, nullptr);
    say("unwind done\n");
    return 0;
}

// ---- nul -----------------------------------------------------------------------------------------------------------

int mode_nul() {
    static const char* const kForms[] = {
        "nul",          "NUL",          "nul:",         "NUL:",         "nul :",        "nul. :",       "nul: ",
        "nul:.",        "nul :.",       "nul . :",      "nul. : .",     "nul::",        "nul: :",       "nul:x",
        "nul :x",       "nul..:",       "nul  :  ",     "nul:$DATA",    "nul::$DATA",   "nul .:",       "nul. ",
        "nul:. .",      "nul : :",      "nul:\t",       "nul\t:",       "nul :: ",      "nul.:.",       "nul.: ",
        "nul:..",       "nul :x:$DATA", "nul. :$DATA",  "nul:a.",       "nul :  .",     "nul.txt:",     "nul .txt",
        "nul. .:",      "nul.. ..: . ", "nul::.",       "nul:::",       "nul :\\",      "nul\\:",       ":nul",
        " nul",         "nul ::$DATA",  "nul:\\x",      "nul.",         "nul. .",       "nul .",        "nul.txt",
        "nulx:",        "nu l:",        "x9_sub\\nul",  "x9_sub\\nul :", "x9_sub\\nul. :", "x9_sub\\nul::",
        "x9_sub\\nul:x", "x9_sub\\nul. : .", "nosuchdir\\nul :", "nosuchdir\\nul", ".\\nul :",
        "x9_sub\\..\\nul :", "x9_sub/nul :",
    };
    for (const char* const f : kForms) {
        // Opened for reading (a form that is not the device then fails as a lookup, not as a write); a form
        // that opens is opened again for writing and written to.
        SetLastError(0);
        HANDLE const h =
            CreateFileA(f, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        const DWORD err = GetLastError();
        if (h == INVALID_HANDLE_VALUE) {
            say("nul[%s] ok=0 err=%lu\n", f, err);
            continue;
        }
        const DWORD type = GetFileType(h);
        CloseHandle(h);
        HANDLE const w =
            CreateFileA(f, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD n = 0;
        const BOOL wrote = w != INVALID_HANDLE_VALUE && WriteFile(w, "x", 1, &n, nullptr);
        say("nul[%s] ok=1 type=%lu write=%d\n", f, type, wrote ? 1 : 0);
        if (w != INVALID_HANDLE_VALUE) {
            CloseHandle(w);
        }
    }
    say("nul done\n");
    return 0;
}

// ---- prot_exit -----------------------------------------------------------------------------------------------------

int mode_prot_exit(const std::string& c) {
    HMODULE const self = GetModuleHandleW(nullptr);
    const auto b = reinterpret_cast<std::uintptr_t>(self);
    DWORD old = 0xDEAD;
    BOOL ok = FALSE;
    if (c == "heap_noaccess") {
        ok = VirtualProtect(GetProcessHeap(), 1, PAGE_NOACCESS, &old);
    } else if (c == "heap_guard") {
        ok = VirtualProtect(GetProcessHeap(), 1, PAGE_READWRITE | PAGE_GUARD, &old);
    } else if (c == "block_noaccess") {
        void* const p = std::malloc(64);
        ok = VirtualProtect(p, 1, PAGE_NOACCESS, &old);
    } else if (c == "pdata_noaccess") {
        const IMAGE_DATA_DIRECTORY& ex = dir_of(self, IMAGE_DIRECTORY_ENTRY_EXCEPTION);
        ok = VirtualProtect(reinterpret_cast<void*>(b + ex.VirtualAddress), ex.Size, PAGE_NOACCESS, &old);
    } else if (c == "pdata_guard") {
        const IMAGE_DATA_DIRECTORY& ex = dir_of(self, IMAGE_DIRECTORY_ENTRY_EXCEPTION);
        ok = VirtualProtect(reinterpret_cast<void*>(b + ex.VirtualAddress), ex.Size, PAGE_READONLY | PAGE_GUARD, &old);
    } else if (c == "stack_top_noaccess") {
        ok = VirtualProtect(stack_top_page(), 4096, PAGE_NOACCESS, &old);
    } else if (c == "stack_top_guard") {
        ok = VirtualProtect(stack_top_page(), 4096, PAGE_READWRITE | PAGE_GUARD, &old);
    } else {
        say("unknown case\n");
        return 2;
    }
    const DWORD err = ok ? 0ul : GetLastError();
    say("%s ok=%d err=%lu old=0x%lx\n", c.c_str(), ok ? 1 : 0, err, old);
    ExitProcess(0);
}

// ---- characterization ---------------------------------------------------------------------------------------------

char* volatile g_main_local = nullptr;
int* volatile g_null = nullptr;

__declspec(noinline) void smash_and_fault(int above_main) {
    volatile char here = 0;
    char* const lo = const_cast<char*>(&here);
    char* const hi = g_main_local + above_main;
    say("smashing %lld bytes\n", static_cast<long long>(hi - lo));
    std::memset(lo, 0xCC, static_cast<std::size_t>(hi - lo));
    *g_null = 1;
}

__declspec(noinline) void fault_here() {
    *g_null = 2;
}

#pragma warning(push)
#pragma warning(disable : 4611)  // setjmp and C++ objects: none live here
int rsp_outside() {
    char* const alt = static_cast<char*>(VirtualAlloc(nullptr, 1u << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (alt == nullptr) {
        return 1;
    }
    std::memset(alt, 0, 1u << 20);
    static jmp_buf jb;
    if (setjmp(jb) == 0) {
        auto* const j = reinterpret_cast<_JUMP_BUFFER*>(&jb);
        j->Frame = 0;  // a plain restore: no unwind
        j->Rsp = reinterpret_cast<unsigned __int64>(alt + (1u << 19)) - 8u;  // as if called: [rsp] = 0
        j->Rip = reinterpret_cast<unsigned __int64>(&fault_here);
        say("jumping\n");
        longjmp(jb, 1);
    }
    say("back\n");
    return 0;
}
#pragma warning(pop)

}  // namespace

int main(int argc, char** argv) {
    volatile char main_local = 0;
    g_main_local = const_cast<char*>(&main_local);
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    const std::string m = argc > 1 ? argv[1] : "";
    if (m == "limit") return mode_limit();
    if (m == "heap") return mode_heap();
    if (m == "stack") return mode_stack();
    if (m == "stkovf") return mode_stkovf();
    if (m == "unwind") return mode_unwind();
    if (m == "nul") return mode_nul();
    if (m == "prot_exit") return mode_prot_exit(argc > 2 ? argv[2] : "");
    if (m == "garbage_stack") {
        smash_and_fault(argc > 2 ? std::atoi(argv[2]) : 64);
        return 0;
    }
    if (m == "rsp_outside") return rsp_outside();
    if (m == "ok") {
        say("ok\n");
        return 0;
    }
    say("unknown mode\n");
    return 2;
}
