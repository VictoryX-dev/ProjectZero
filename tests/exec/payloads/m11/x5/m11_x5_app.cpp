// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X5 guest: the VirtualAlloc family, image page queries and protections, and path forms (V3A-8,
// V3A-9, V3A-10). A stock /MD console program built like the other M11 guests; every mode also runs natively and
// the tests (tests/m11/m11_x5_tests.cpp) compare the two runs line by line. Addresses are printed relative to the
// allocation or module they belong to, never absolutely (except "leak", whose addresses a second guest probes).
//
//   vm                 reserve / commit in pieces / decommit / recommit / MEM_RESET / release, protections given
//                      to VirtualAlloc (guard, read-only, no-access), region edges, invalid sizes, types and
//                      protections, requested addresses (free, unaligned, occupied), VirtualQuery buffer lengths,
//                      thread-pool objects in committed / reserved / released pages
//   vm_limit           reservations around the guest's virtual-memory limit
//   leak <n> <mib>     reserves n regions of <mib> MiB, commits and touches them, prints their addresses, exits
//                      without releasing them
//   probe <addr...>    VirtualQuery / VirtualFree / VirtualAlloc(MEM_COMMIT) on addresses an earlier guest printed
//   img                VirtualQuery of every section of the EXE and of the runtime modules
//   img_prot           VirtualProtect transitions on the image's code, read-only data, data and header pages
//   foreign            the family on memory the guest did not allocate (image, heap, stack)
//   paths              path forms through CreateFile, GetFileAttributes and FindFirstFile; the NUL device
//   escapes            names built from the normalization forms that leave the package
//   devices            the DOS device names other than NUL
//   nul_leak <n>       opens NUL n times and exits without closing the handles
//   ok                 prints "ok"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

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
void write_at(void* p) {
    *static_cast<volatile char*>(p) = 1;
}

long long off(const void* p, const void* base) {
    return static_cast<long long>(reinterpret_cast<std::uintptr_t>(p)) -
           static_cast<long long>(reinterpret_cast<std::uintptr_t>(base));
}

// Every field of the answer, relative to `base`. The size of a free region depends on the address space layout
// and is not printed.
void vq(const char* what, const void* p, const void* base) {
    MEMORY_BASIC_INFORMATION m{};
    SetLastError(0);
    const SIZE_T r = VirtualQuery(p, &m, sizeof(m));
    if (r == 0) {
        say("VQ(%s) ok=0 err=%lu\n", what, GetLastError());
        return;
    }
    const char* ab = m.AllocationBase == base ? "base" : (m.AllocationBase == nullptr ? "null" : "other");
    if (m.State == MEM_FREE) {
        say("VQ(%s) ok=1 r=%zu at=%lld alloc=%s state=0x%lx\n", what, r, off(m.BaseAddress, base), ab, m.State);
        return;
    }
    say("VQ(%s) ok=1 r=%zu at=%lld alloc=%s aprot=0x%lx size=0x%zx state=0x%lx prot=0x%lx type=0x%lx\n", what, r,
        off(m.BaseAddress, base), ab, m.AllocationProtect, m.RegionSize, m.State, m.Protect, m.Type);
}

void va(const char* what, void* p, SIZE_T n, DWORD type, DWORD prot, const void* base, void** out = nullptr) {
    SetLastError(0);
    void* const r = VirtualAlloc(p, n, type, prot);
    if (out != nullptr) {
        *out = r;
    }
    if (r == nullptr) {
        say("VA(%s) ok=0 err=%lu\n", what, GetLastError());
    } else if (base != nullptr) {
        say("VA(%s) ok=1 at=%lld\n", what, off(r, base));
    } else {
        say("VA(%s) ok=1\n", what);
    }
}

void vf(const char* what, void* p, SIZE_T n, DWORD type) {
    SetLastError(0);
    const BOOL ok = VirtualFree(p, n, type);
    say("VF(%s) ok=%d err=%lu\n", what, ok ? 1 : 0, ok ? 0ul : GetLastError());
}

void vp(const char* what, void* p, SIZE_T n, DWORD prot) {
    DWORD old = 0xDEAD;
    SetLastError(0);
    const BOOL ok = VirtualProtect(p, n, prot, &old);
    say("VP(%s,0x%lx) ok=%d err=%lu old=0x%lx\n", what, prot, ok ? 1 : 0, ok ? 0ul : GetLastError(), old);
}

// ---- vm ----------------------------------------------------------------------------------------------------------

constexpr SIZE_T kK = 1024;

void tp_close(void* p) {
    CloseThreadpoolWork(static_cast<PTP_WORK>(p));
}

int mode_vm() {
    char* const r = static_cast<char*>(VirtualAlloc(nullptr, 1024 * kK, MEM_RESERVE, PAGE_NOACCESS));
    say("reserve 1 MiB ok=%d\n", r != nullptr ? 1 : 0);
    if (r == nullptr) {
        return 1;
    }
    vq("reserved", r, r);
    vq("reserved last byte", r + 1024 * kK - 1, r);
    seh_line("read reserved", read_at, r);
    seh_line("write reserved", write_at, r + 4096);
    // Commit in pieces.
    va("commit 64K +4K rw", r + 64 * kK, 4096, MEM_COMMIT, PAGE_READWRITE, r);
    va("commit 128K +12K ro", r + 128 * kK, 12 * kK, MEM_COMMIT, PAGE_READONLY, r);
    va("commit 200K+100 5000 rw", r + 200 * kK + 100, 5000, MEM_COMMIT, PAGE_READWRITE, r);
    va("commit 300K +8K noaccess", r + 300 * kK, 8 * kK, MEM_COMMIT, PAGE_NOACCESS, r);
    va("commit 400K +4K rw|guard", r + 400 * kK, 4096, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD, r);
    for (const SIZE_T o : {SIZE_T{0}, 64 * kK, 68 * kK, 128 * kK, 136 * kK, 140 * kK, 200 * kK, 204 * kK, 208 * kK,
                           300 * kK, 400 * kK, 404 * kK}) {
        char what[48];
        (void)std::snprintf(what, sizeof(what), "piece %zuK", o / kK);
        vq(what, r + o, r);
    }
    seh_line("write committed rw", write_at, r + 64 * kK);
    seh_line("write committed ro", write_at, r + 128 * kK);
    seh_line("read committed ro", read_at, r + 136 * kK);
    seh_line("write 200K+4500", write_at, r + 200 * kK + 4500);
    seh_line("read noaccess", read_at, r + 300 * kK);
    seh_line("first touch of the guard page", read_at, r + 400 * kK);
    vq("guard page after the first touch", r + 400 * kK, r);
    seh_line("second touch of the guard page", write_at, r + 400 * kK);
    // Region edges.
    va("commit past the end of the reservation", r + 1020 * kK, 8 * kK, MEM_COMMIT, PAGE_READWRITE, r);
    va("commit zero size", r + 64 * kK, 0, MEM_COMMIT, PAGE_READWRITE, r);
    va("MEM_RESET past the end", r + 1020 * kK, 8 * kK, MEM_RESET, PAGE_READWRITE, r);
    va("MEM_RESET of reserved pages", r + 500 * kK, 4096, MEM_RESET, PAGE_READWRITE, r);
    va("MEM_RESET of committed page", r + 64 * kK, 4096, MEM_RESET, PAGE_READWRITE, r);
    va("MEM_RESET with PAGE_NOACCESS", r + 64 * kK, 4096, MEM_RESET, PAGE_NOACCESS, r);
    va("MEM_RESET|MEM_COMMIT", r + 64 * kK, 4096, MEM_RESET | MEM_COMMIT, PAGE_READWRITE, r);
    va("MEM_RESERVE inside the reservation", r + 64 * kK, 4096, MEM_RESERVE, PAGE_READWRITE, r);
    va("MEM_COMMIT|MEM_RESERVE inside the reservation", r + 512 * kK, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE, r);
    vp("span past the end of the reservation", r + 1020 * kK, 8 * kK, PAGE_READONLY);
    vp("committed and reserved pages", r + 64 * kK, 8 * kK, PAGE_READONLY);
    vp("reserved page", r + 600 * kK, 4096, PAGE_READONLY);
    vp("zero size", r + 64 * kK, 0, PAGE_READONLY);
    vp("PAGE_WRITECOPY", r + 64 * kK, 4096, PAGE_WRITECOPY);
    vp("protection 0", r + 64 * kK, 4096, 0);
    vp("two base protections", r + 64 * kK, 4096, PAGE_READONLY | PAGE_READWRITE);
    vp("noaccess|guard", r + 64 * kK, 4096, PAGE_NOACCESS | PAGE_GUARD);
    vp("rw|guard on a committed page", r + 64 * kK, 4096, PAGE_READWRITE | PAGE_GUARD);
    seh_line("write the new guard page", write_at, r + 64 * kK);
    seh_line("write it again", write_at, r + 64 * kK);
    vp("rw on two pieces of different protection", r + 128 * kK, 12 * kK, PAGE_READWRITE);
    vq("after the change", r + 128 * kK, r);
    seh_line("write the formerly read-only page", write_at, r + 136 * kK);
    // Thread-pool objects in committed (zero), reserved and released pages (the value is rejected natively:
    // STATUS_INVALID_PARAMETER for readable memory, an access violation for memory that cannot be read).
    seh_line("CloseThreadpoolWork(committed zero page)", tp_close, r + 208 * kK - 1024);
    seh_line("CloseThreadpoolWork(reserved page)", tp_close, r + 700 * kK);
    // Decommit and recommit.
    vf("decommit 64K +4K", r + 64 * kK, 4096, MEM_DECOMMIT);
    vq("decommitted page", r + 64 * kK, r);
    seh_line("read the decommitted page", read_at, r + 64 * kK);
    va("recommit 64K +4K", r + 64 * kK, 4096, MEM_COMMIT, PAGE_READWRITE, r);
    say("recommitted page reads %d\n", static_cast<int>(*static_cast<volatile char*>(r + 64 * kK)));
    vf("decommit past the end", r + 1020 * kK, 8 * kK, MEM_DECOMMIT);
    vf("decommit reserved pages", r + 600 * kK, 8 * kK, MEM_DECOMMIT);
    vf("release from the middle", r + 64 * kK, 0, MEM_RELEASE);
    vf("release with a size", r, 4096, MEM_RELEASE);
    vf("release|decommit", r, 0, MEM_RELEASE | MEM_DECOMMIT);
    vf("free type 0", r, 0, 0);
    va("commit everything", r, 1024 * kK, MEM_COMMIT, PAGE_READWRITE, r);
    vq("everything committed", r, r);
    vf("decommit everything (size 0 at the base)", r, 0, MEM_DECOMMIT);
    vq("everything decommitted", r, r);
    vf("release", r, 0, MEM_RELEASE);
    vq("released", r, r);
    vq("released + 512K", r + 512 * kK, r);
    seh_line("CloseThreadpoolWork(released page)", tp_close, r + 208 * kK - 1024);
    vf("release again", r, 0, MEM_RELEASE);
    vf("decommit released", r, 4096, MEM_DECOMMIT);
    vp("protect released", r, 4096, PAGE_READONLY);
    va("commit in the released range", r, 4096, MEM_COMMIT, PAGE_READWRITE, r);
    vf("release NULL", nullptr, 0, MEM_RELEASE);
    // Protections asked of VirtualAlloc.
    struct P {
        const char* name;
        DWORD prot;
    };
    static const P kProt[] = {
        {"noaccess", PAGE_NOACCESS},
        {"readonly", PAGE_READONLY},
        {"readwrite", PAGE_READWRITE},
        {"writecopy", PAGE_WRITECOPY},
        {"rw|guard", PAGE_READWRITE | PAGE_GUARD},
        {"ro|guard", PAGE_READONLY | PAGE_GUARD},
        {"noaccess|guard", PAGE_NOACCESS | PAGE_GUARD},
        {"rw|nocache", PAGE_READWRITE | PAGE_NOCACHE},
        {"rw|writecombine", PAGE_READWRITE | PAGE_WRITECOMBINE},
        {"rw|guard|nocache", PAGE_READWRITE | PAGE_GUARD | PAGE_NOCACHE},
        {"0", 0},
        {"ro|rw", PAGE_READONLY | PAGE_READWRITE},
        {"0x1000", 0x1000},
    };
    for (const P& pr : kProt) {
        void* a = nullptr;
        char what[64];
        (void)std::snprintf(what, sizeof(what), "commit|reserve %s", pr.name);
        va(what, nullptr, 4096, MEM_COMMIT | MEM_RESERVE, pr.prot, nullptr, &a);
        if (a != nullptr) {
            vq(what, a, a);
            seh_line("  read", read_at, a);
            seh_line("  read again", read_at, a);
            seh_line("  write", write_at, a);
            VirtualFree(a, 0, MEM_RELEASE);
        }
        (void)std::snprintf(what, sizeof(what), "reserve %s", pr.name);
        va(what, nullptr, 4096, MEM_RESERVE, pr.prot, nullptr, &a);
        if (a != nullptr) {
            vq(what, a, a);
            VirtualFree(a, 0, MEM_RELEASE);
        }
    }
    // Types.
    struct T {
        const char* name;
        DWORD type;
    };
    static const T kType[] = {
        {"0", 0},
        {"MEM_COMMIT alone", MEM_COMMIT},
        {"MEM_RESET alone", MEM_RESET},
        {"MEM_RESET_UNDO alone", MEM_RESET_UNDO},
        {"MEM_RESERVE|MEM_TOP_DOWN", MEM_RESERVE | MEM_TOP_DOWN},
        {"MEM_COMMIT|MEM_RESERVE|MEM_TOP_DOWN", MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN},
        {"MEM_RESERVE|MEM_WRITE_WATCH", MEM_RESERVE | MEM_WRITE_WATCH},
        {"MEM_DECOMMIT", MEM_DECOMMIT},
        {"MEM_RELEASE", MEM_RELEASE},
        {"0x1", 0x1},
        {"MEM_RESERVE|0x1", MEM_RESERVE | 0x1},
    };
    for (const T& t : kType) {
        void* a = nullptr;
        char what[64];
        (void)std::snprintf(what, sizeof(what), "type %s", t.name);
        va(what, nullptr, 64 * kK, t.type, PAGE_READWRITE, nullptr, &a);
        if (a != nullptr) {
            vq(what, a, a);
            VirtualFree(a, 0, MEM_RELEASE);
        }
    }
    // Sizes.
    struct S {
        const char* name;
        SIZE_T n;
    };
    static const S kSize[] = {
        {"0", 0},
        {"1", 1},
        {"4097", 4097},
        {"0x10001", 0x10001},
        {"SIZE_MAX", ~SIZE_T{0}},
        {"SIZE_MAX-0xFFF", ~SIZE_T{0} - 0xFFF},
        {"2^63", SIZE_T{1} << 63},
        {"2^48", SIZE_T{1} << 48},
    };
    for (const S& s : kSize) {
        void* a = nullptr;
        char what[64];
        (void)std::snprintf(what, sizeof(what), "size %s", s.name);
        va(what, nullptr, s.n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE, nullptr, &a);
        if (a != nullptr) {
            vq(what, a, a);
            VirtualFree(a, 0, MEM_RELEASE);
        }
    }
    // Requested addresses: a free one (a range just released), unaligned, occupied.
    char* const f = static_cast<char*>(VirtualAlloc(nullptr, 4096 * kK, MEM_RESERVE, PAGE_NOACCESS));
    VirtualFree(f, 0, MEM_RELEASE);
    void* a = nullptr;
    va("reserve at a free address", f, 64 * kK, MEM_RESERVE, PAGE_READWRITE, f, &a);
    vq("reserved at the requested address", f, f);
    va("reserve at an occupied address", f + 4096, 64 * kK, MEM_RESERVE, PAGE_READWRITE, f);
    va("commit|reserve at an occupied address", f, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE, f);
    if (a != nullptr) {
        VirtualFree(a, 0, MEM_RELEASE);
    }
    va("reserve at an unaligned free address", f + 64 * kK + 0x1234, 0x2000, MEM_RESERVE, PAGE_READWRITE, f, &a);
    vq("unaligned reservation", f + 64 * kK, f);
    if (a != nullptr) {
        VirtualFree(a, 0, MEM_RELEASE);
    }
    va("commit|reserve at an unaligned free address", f + 128 * kK + 0x1234, 0x2000, MEM_COMMIT | MEM_RESERVE,
       PAGE_READWRITE, f, &a);
    vq("unaligned committed reservation", f + 128 * kK, f);
    vq("unaligned committed reservation +0x1000", f + 128 * kK + 0x1000, f);
    if (a != nullptr) {
        VirtualFree(a, 0, MEM_RELEASE);
    }
    va("commit at a free address", f + 256 * kK, 4096, MEM_COMMIT, PAGE_READWRITE, f);
    va("reserve over the EXE image", GetModuleHandleW(nullptr), 64 * kK, MEM_RESERVE, PAGE_READWRITE, nullptr);
    void* const heap_block = std::malloc(64);
    va("reserve over a heap block", reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(heap_block) & ~std::uintptr_t{0xFFFF}),
       64 * kK, MEM_RESERVE, PAGE_READWRITE, nullptr);
    std::free(heap_block);
    // VirtualQuery arguments.
    char* const q = static_cast<char*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    MEMORY_BASIC_INFORMATION m{};
    SetLastError(0);
    SIZE_T n = VirtualQuery(q, &m, 0);
    say("VQ(length 0) r=%zu err=%lu\n", n, n == 0 ? GetLastError() : 0ul);
    SetLastError(0);
    n = VirtualQuery(q, &m, sizeof(m) - 1);
    say("VQ(length - 1) r=%zu err=%lu\n", n, n == 0 ? GetLastError() : 0ul);
    struct Big {
        MEMORY_BASIC_INFORMATION m;
        char pad[16];
    } big{};
    SetLastError(0);
    n = VirtualQuery(q, &big.m, sizeof(big));
    say("VQ(length + 16) r=%zu err=%lu\n", n, n == 0 ? GetLastError() : 0ul);
    vq("above the user address space", reinterpret_cast<const void*>(std::uintptr_t{0x800000000000}), nullptr);
    vq("highest address", reinterpret_cast<const void*>(~std::uintptr_t{0}), nullptr);
    VirtualFree(q, 0, MEM_RELEASE);
    say("vm done\n");
    return 0;
}

// ---- vm_limit ----------------------------------------------------------------------------------------------------

int mode_vm_limit() {
    const SIZE_T g = SIZE_T{1} << 30;
    void* a = nullptr;
    void* b = nullptr;
    va("reserve 6 GiB", nullptr, 6 * g, MEM_RESERVE, PAGE_READWRITE, nullptr, &a);
    va("reserve 2 GiB more", nullptr, 2 * g, MEM_RESERVE, PAGE_READWRITE, nullptr, &b);
    if (b != nullptr) {
        VirtualFree(b, 0, MEM_RELEASE);
    }
    va("commit 1 GiB inside the 6 GiB", a, g, MEM_COMMIT, PAGE_READWRITE, a);
    if (a != nullptr) {
        VirtualFree(a, 0, MEM_RELEASE);
    }
    va("reserve 2 GiB after the release", nullptr, 2 * g, MEM_RESERVE, PAGE_READWRITE, nullptr, &b);
    if (b != nullptr) {
        VirtualFree(b, 0, MEM_RELEASE);
    }
    va("reserve 8 GiB", nullptr, 8 * g, MEM_RESERVE, PAGE_READWRITE, nullptr, &a);
    if (a != nullptr) {
        VirtualFree(a, 0, MEM_RELEASE);
    }
    va("commit|reserve 8 GiB", nullptr, 8 * g, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE, nullptr, &a);
    if (a != nullptr) {
        VirtualFree(a, 0, MEM_RELEASE);
    }
    // Many small reservations: 64 KiB each, until the limit (natively until 2000 of them, 125 MiB).
    int got = 0;
    for (int i = 0; i < 2000; ++i) {
        if (VirtualAlloc(nullptr, 64 * kK, MEM_RESERVE, PAGE_READWRITE) != nullptr) {
            ++got;
        }
    }
    say("2000 small reservations: %d\n", got);
    say("vm_limit done\n");
    return 0;
}

// ---- leak / probe ------------------------------------------------------------------------------------------------

int mode_leak(int count, int mib) {
    for (int i = 0; i < count; ++i) {
        const SIZE_T n = static_cast<SIZE_T>(mib) * kK * kK;
        char* const p = static_cast<char*>(VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (p == nullptr) {
            say("leak %d failed err=%lu\n", i, GetLastError());
            return 1;
        }
        for (SIZE_T o = 0; o < n; o += 4096) {
            p[o] = static_cast<char>(o >> 12);
        }
        if (i < 4) {
            say("leak=0x%llx\n", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(p)));
        }
    }
    // A reservation without committed pages.
    void* const r = VirtualAlloc(nullptr, 16 * kK * kK, MEM_RESERVE, PAGE_NOACCESS);
    say("leak=0x%llx\n", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(r)));
    say("leaked\n");
    return 0;
}

int mode_probe(int argc, char** argv) {
    for (int i = 2; i < argc; ++i) {
        void* const p = reinterpret_cast<void*>(static_cast<std::uintptr_t>(std::strtoull(argv[i], nullptr, 0)));
        char what[32];
        (void)std::snprintf(what, sizeof(what), "probe %d", i - 2);
        vq(what, p, p);
        vf(what, p, 0, MEM_RELEASE);
        vp(what, p, 4096, PAGE_READONLY);
        va(what, p, 4096, MEM_COMMIT, PAGE_READWRITE, p);
    }
    return 0;
}

}  // namespace

// ---- img / img_prot ------------------------------------------------------------------------------------------------

// A function alone in its own code section (sections are page aligned): its page holds nothing else.
#pragma code_seg(".x5x")
__declspec(noinline) int x5_far_fn(int x) {
    return x + 41;
}
#pragma code_seg()

namespace {

// A read-only and a writable section of one page each: their pages hold nothing else (format strings stay readable).
#pragma section(".x5r", read)
__declspec(allocate(".x5r")) const char x5_ro_page[4096] = {1};
#pragma section(".x5d", read, write)
__declspec(allocate(".x5d")) volatile char x5_rw_page[4096] = {1};

const IMAGE_SECTION_HEADER* sections(HMODULE m, WORD* count, DWORD* image_size) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const char*>(m) + dos->e_lfanew);
    *count = nt->FileHeader.NumberOfSections;
    *image_size = nt->OptionalHeader.SizeOfImage;
    return IMAGE_FIRST_SECTION(nt);
}

// Writable image pages are PAGE_WRITECOPY natively until they are written (then PAGE_READWRITE): which of the two a
// page shows is not deterministic, so they print as "w"; their region size is not printed either.
void vq_img(const char* mod, const char* sec, const char* where, const void* p, HMODULE m) {
    MEMORY_BASIC_INFORMATION q{};
    SetLastError(0);
    const SIZE_T r = VirtualQuery(p, &q, sizeof(q));
    if (r == 0) {
        say("IMG %s %s %s ok=0 err=%lu\n", mod, sec, where, GetLastError());
        return;
    }
    const DWORD base = q.Protect & 0xFFu;
    const bool writable = base == PAGE_READWRITE || base == PAGE_WRITECOPY;
    char prot[16];
    char size[24];
    if (writable) {
        (void)std::snprintf(prot, sizeof(prot), "w|0x%lx", q.Protect & ~0xFFul);
        (void)std::snprintf(size, sizeof(size), "-");
    } else {
        (void)std::snprintf(prot, sizeof(prot), "0x%lx", q.Protect);
        (void)std::snprintf(size, sizeof(size), "0x%zx", q.RegionSize);
    }
    say("IMG %s %s %s ok=1 at=0x%llx alloc=%s aprot=0x%lx size=%s state=0x%lx prot=%s type=0x%lx\n", mod, sec, where,
        static_cast<long long>(off(q.BaseAddress, m)), q.AllocationBase == m ? "module" : "other", q.AllocationProtect,
        size, q.State, prot, q.Type);
}

void img_module(const char* label, HMODULE m) {
    if (m == nullptr) {
        say("IMG %s not loaded\n", label);
        return;
    }
    WORD n = 0;
    DWORD size = 0;
    const IMAGE_SECTION_HEADER* s = sections(m, &n, &size);
    const char* const b = reinterpret_cast<const char*>(m);
    vq_img(label, "headers", "first", b, m);
    vq_img(label, "headers", "byte 100", b + 100, m);
    for (WORD i = 0; i < n; ++i) {
        char name[9] = {};
        std::memcpy(name, s[i].Name, 8);
        const DWORD vsz = s[i].Misc.VirtualSize != 0 ? s[i].Misc.VirtualSize : s[i].SizeOfRawData;
        vq_img(label, name, "first", b + s[i].VirtualAddress, m);
        vq_img(label, name, "middle", b + s[i].VirtualAddress + (vsz / 2), m);
        vq_img(label, name, "last", b + s[i].VirtualAddress + vsz - 1, m);
    }
    vq_img(label, "image", "last byte", b + size - 1, m);
}

int mode_img() {
    img_module("exe", GetModuleHandleW(nullptr));
    img_module("ucrtbase", GetModuleHandleW(L"ucrtbase.dll"));
    img_module("vcruntime140", GetModuleHandleW(L"vcruntime140.dll"));
    say("img done\n");
    return 0;
}
// The section after the one holding `p` (name into `name`), or nullptr.
char* next_section(const void* p, char* name) {
    HMODULE m = GetModuleHandleW(nullptr);
    WORD n = 0;
    DWORD size = 0;
    const IMAGE_SECTION_HEADER* s = sections(m, &n, &size);
    const auto rva = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(p) - reinterpret_cast<std::uintptr_t>(m));
    for (WORD i = 0; i + 1 < n; ++i) {
        if (rva >= s[i].VirtualAddress && rva < s[i + 1].VirtualAddress) {
            std::memcpy(name, s[i + 1].Name, 8);
            name[8] = '\0';
            return reinterpret_cast<char*>(m) + s[i + 1].VirtualAddress;
        }
    }
    return nullptr;
}

void call_far(void*) {
    int (*volatile fp)(int) = &x5_far_fn;
    say("x5_far_fn(1)=%d\n", fp(1));
}

void vq_short(const char* what, const void* p) {
    MEMORY_BASIC_INFORMATION q{};
    const SIZE_T r = VirtualQuery(p, &q, sizeof(q));
    say("VQ(%s) ok=%d prot=0x%lx type=0x%lx\n", what, r != 0 ? 1 : 0, q.Protect, q.Type);
}

char* ro_page() {
    return const_cast<char*>(&x5_ro_page[0]);
}
char* rw_page() {
    return const_cast<char*>(&x5_rw_page[0]);
}

int mode_img_prot() {
    x5_rw_page[0] = 2;  // the page is written (natively a private copy: PAGE_READWRITE)
    char* const code = reinterpret_cast<char*>(&x5_far_fn);
    char* const ro = ro_page();
    char* const rw = rw_page();
    char* const hdr = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    char next_name[9] = {};
    char* const next = next_section(code, next_name);
    say("pages aligned code=%d ro=%d rw=%d next=%s\n", (reinterpret_cast<std::uintptr_t>(code) & 0xFFF) == 0 ? 1 : 0,
        (reinterpret_cast<std::uintptr_t>(ro) & 0xFFF) == 0 ? 1 : 0,
        (reinterpret_cast<std::uintptr_t>(rw) & 0xFFF) == 0 ? 1 : 0, next != nullptr ? next_name : "-");
    vq_short("code", code);
    // Code page: every protection, each followed by the original one.
    static const DWORD kCode[] = {PAGE_READWRITE, PAGE_WRITECOPY, PAGE_EXECUTE_READWRITE, PAGE_EXECUTE_WRITECOPY,
                                  PAGE_READONLY,  PAGE_NOACCESS,  PAGE_EXECUTE,           PAGE_EXECUTE_READ,
                                  PAGE_EXECUTE_READ | PAGE_GUARD, PAGE_READONLY | PAGE_GUARD, 0,
                                  PAGE_READONLY | PAGE_EXECUTE_READ, PAGE_READWRITE | PAGE_GUARD};
    for (const DWORD p : kCode) {
        vp("code", code, 1, p);
        vp("code back", code, 1, PAGE_EXECUTE_READ);
    }
    vp("code to PAGE_READONLY", code, 1, PAGE_READONLY);
    seh_line("call while read-only", call_far);
    vp("code to PAGE_NOACCESS", code, 1, PAGE_NOACCESS);
    seh_line("call while no-access", call_far);
    vp("code to PAGE_EXECUTE", code, 1, PAGE_EXECUTE);
    seh_line("call while execute-only", call_far);
    vp("code back to PAGE_EXECUTE_READ", code, 1, PAGE_EXECUTE_READ);
    vq_short("code after", code);
    seh_line("call", call_far);
    vp("code zero size", code, 0, PAGE_EXECUTE_READ);
    // A range over the code section and the section after it.
    if (next != nullptr) {
        vq_short("next section", next);
        vp("code and the next section to PAGE_READONLY", code, 4097, PAGE_READONLY);
        vq_short("code", code);
        vq_short("next section", next);
        vp("code back", code, 1, PAGE_EXECUTE_READ);
        vp("code and the next section to PAGE_EXECUTE_READ", code, 4097, PAGE_EXECUTE_READ);
        vq_short("next section", next);
        vp("next section back", next, 1, PAGE_READONLY);
        vp("code and the next section to PAGE_READWRITE", code, 4097, PAGE_READWRITE);
        vq_short("next section", next);
        vp("code back", code, 1, PAGE_EXECUTE_READ);
        seh_line("call", call_far);
    }
    // Read-only data.
    vq_short("ro", ro);
    vp("ro to PAGE_NOACCESS", ro, 1, PAGE_NOACCESS);
    seh_line("read ro while no-access", read_at, ro);
    vp("ro to PAGE_READONLY", ro, 1, PAGE_READONLY);
    vp("ro to PAGE_EXECUTE_READ", ro, 1, PAGE_EXECUTE_READ);
    vp("ro back", ro, 1, PAGE_READONLY);
    vp("ro to PAGE_EXECUTE", ro, 1, PAGE_EXECUTE);
    vp("ro back", ro, 1, PAGE_READONLY);
    vp("ro to PAGE_READONLY|PAGE_GUARD", ro, 1, PAGE_READONLY | PAGE_GUARD);
    seh_line("read guarded ro", read_at, ro);
    seh_line("read it again", read_at, ro);
    vp("ro back", ro, 1, PAGE_READONLY);
    seh_line("write ro", write_at, ro);
    // Written data.
    vq_short("rw", rw);
    vp("rw to PAGE_READONLY", rw, 1, PAGE_READONLY);
    seh_line("write rw while read-only", write_at, rw);
    vp("rw to PAGE_EXECUTE_READ", rw, 1, PAGE_EXECUTE_READ);
    vp("rw to PAGE_NOACCESS", rw, 1, PAGE_NOACCESS);
    seh_line("read rw while no-access", read_at, rw);
    vp("rw back to PAGE_READWRITE", rw, 1, PAGE_READWRITE);
    seh_line("write rw", write_at, rw);
    vq_short("rw after", rw);
    // Headers.
    vq_short("headers", hdr);
    vp("headers to PAGE_NOACCESS", hdr, 1, PAGE_NOACCESS);
    vp("headers to PAGE_READONLY", hdr, 1, PAGE_READONLY);
    vp("headers to PAGE_EXECUTE_READ", hdr, 1, PAGE_EXECUTE_READ);
    vp("headers back", hdr, 1, PAGE_READONLY);
    // Past the end of the image.
    WORD n = 0;
    DWORD size = 0;
    (void)sections(GetModuleHandleW(nullptr), &n, &size);
    vp("last image page and the next page", hdr + size - 4096, 8192, PAGE_READONLY);
    vq_short("last image page", hdr + size - 4096);
    say("img_prot done\n");
    return 0;
}

// Writable requests on non-executable image pages: natively a writable image page shows PAGE_WRITECOPY until it
// is written, which the guest's private copy cannot reproduce; the old protections printed here differ.
int mode_img_write() {
    char* const ro = ro_page();
    char* const rw = rw_page();
    char* const hdr = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    x5_rw_page[0] = 3;
    vp("ro to PAGE_READWRITE", ro, 1, PAGE_READWRITE);
    vp("ro to PAGE_WRITECOPY", ro, 1, PAGE_WRITECOPY);
    seh_line("write ro", write_at, ro);
    vp("ro back", ro, 1, PAGE_READONLY);
    vp("rw to PAGE_WRITECOPY", rw, 1, PAGE_WRITECOPY);
    seh_line("write rw", write_at, rw);
    vp("rw back", rw, 1, PAGE_READWRITE);
    vp("headers to PAGE_READWRITE", hdr, 1, PAGE_READWRITE);
    vp("headers back", hdr, 1, PAGE_READONLY);
    say("img_write done\n");
    return 0;
}

// ---- foreign -----------------------------------------------------------------------------------------------------

int mode_foreign() {
    char* const img = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    char* const heap = static_cast<char*>(std::malloc(100));
    va("commit over the image", img, 4096, MEM_COMMIT, PAGE_READWRITE, img);
    vf("release the image", img, 0, MEM_RELEASE);
    vf("decommit an image page", img + 4096, 4096, MEM_DECOMMIT);
    va("commit over a heap block", heap, 64, MEM_COMMIT, PAGE_READWRITE, heap);
    vf("release a heap block", heap, 0, MEM_RELEASE);
    std::free(heap);
    say("foreign done\n");
    return 0;
}

// ---- paths -------------------------------------------------------------------------------------------------------

bool g_no_io = false;  // devices: a console or serial device may block a read

void try_open(const char* name, DWORD access = GENERIC_READ, DWORD disposition = OPEN_EXISTING, DWORD flags = 0) {
    SetLastError(0);
    HANDLE h = CreateFileA(name, access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, disposition, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        say("open[%s] ok=0 err=%lu\n", name, GetLastError());
        return;
    }
    if (g_no_io) {
        say("open[%s] ok=1 type=%lu\n", name, GetFileType(h));
        CloseHandle(h);
        return;
    }
    char buf[64] = {};
    DWORD n = 0;
    BOOL r = FALSE;
    if ((flags & FILE_FLAG_BACKUP_SEMANTICS) == 0 && (access & GENERIC_READ) != 0) {
        r = ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr);
    }
    DWORD w = 0;
    BOOL wr = FALSE;
    if ((access & GENERIC_WRITE) != 0) {
        wr = WriteFile(h, "x5", 2, &w, nullptr);
    }
    say("open[%s] ok=1 type=%lu read=%d n=%lu data=%s write=%d w=%lu\n", name, GetFileType(h), r ? 1 : 0, n, buf,
        wr ? 1 : 0, w);
    CloseHandle(h);
}

void try_attr(const char* name) {
    SetLastError(0);
    const DWORD a = GetFileAttributesA(name);
    say("attr[%s] ok=%d err=%lu attr=0x%lx\n", name, a != INVALID_FILE_ATTRIBUTES ? 1 : 0,
        a != INVALID_FILE_ATTRIBUTES ? 0ul : GetLastError(), a != INVALID_FILE_ATTRIBUTES ? (a & 0x17ul) : 0ul);
}

void try_find(const char* pattern) {
    WIN32_FIND_DATAA fd{};
    SetLastError(0);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        say("find[%s] ok=0 err=%lu\n", pattern, GetLastError());
        return;
    }
    say("find[%s] ok=1 first=%s\n", pattern, fd.cFileName);
    FindClose(h);
}

int mode_paths() {
    static const char* const kOpen[] = {
        // non-final components (one trailing period removed, the relative-component rule first)
        "x5_sub.\\x5_inner.txt", "x5_sub..\\x5_inner.txt", "x5_sub...\\x5_inner.txt", "x5_sub .\\x5_inner.txt",
        "x5_sub. \\x5_inner.txt", "x5_sub. .\\x5_inner.txt", "x5_sub \\x5_inner.txt", "x5_sub..\\..\\x5_data.txt",
        "x5_sub. .\\..\\x5_data.txt", "x5_sub \\..\\x5_data.txt", "x5_sub...\\..\\x5_data.txt",
        "...\\..\\x5_data.txt", ". .\\..\\x5_data.txt", "...\\x5_data.txt", ".. \\x5_data.txt", ". \\x5_data.txt",
        "x5_sub\\.\\..\\x5_sub.\\x5_inner.txt", "x5_nodir.\\x5_inner.txt", "x5_nodir..\\..\\x5_data.txt",
        "x5_data.txt.\\..\\x5_data.txt", "x5_data.txt..\\x",
        // final component
        "x5_data.txt.", "x5_data.txt..", "x5_data.txt. . ", "x5_sub\\x5_inner.txt . .",
        // trailing separators
        "x5_data.txt\\", "x5_data.txt/", "x5_data.txt\\.", "x5_data.txt\\..", "x5_sub\\", "x5_sub\\x5_inner.txt\\",
        "x5_missing.txt\\", "x5_nodir\\x5_missing.txt\\",
        // invalid names
        "x5*.txt", "x5_data.txt?", "x5_dat?.txt", "<x5_data.txt", ">x5_data.txt", "x5_data.txt\"", "x5_data.txt|",
        "x5_sub\\*\\x5_inner.txt", "x5_s*b\\x5_inner.txt", "x5_sub|\\x5_inner.txt", "x5_nodir\\x5*.txt",
        "x5_missing*.txt", "x5\x01.txt", "x5_sub\\x5\x1f.txt",
        // the NUL device
        "nul", "NUL", "Nul", "nul:", "NUL:", "nul ", "nul.", "nul. .", "x5_sub\\nul", "x5_sub\\NUL:", "x5_nodir\\nul",
        "x5_sub\\..\\nul", "\\nul", "nul.txt", "nul.txt:", "nul:x", "nul::$DATA", "\\\\.\\nul", "\\\\.\\NUL",
        "\\\\?\\nul", "nul\\x5_data.txt", "nul\\", "nulx", "x5_sub\\x5_inner.txt\\nul", "x5_data.txt\\NUL:",
    };
    for (const char* n : kOpen) {
        try_open(n);
    }
    // The NUL device for writing and with other dispositions.
    try_open("nul", GENERIC_WRITE);
    try_open("nul", GENERIC_READ | GENERIC_WRITE);
    try_open("NUL", GENERIC_WRITE, CREATE_ALWAYS);
    try_open("nul", GENERIC_WRITE, OPEN_ALWAYS);
    try_open("nul", GENERIC_WRITE, CREATE_NEW);
    try_open("nul", GENERIC_WRITE, TRUNCATE_EXISTING);
    try_open("x5_sub\\nul", GENERIC_WRITE, CREATE_ALWAYS);
    try_open("nul", GENERIC_READ, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("nul", DELETE, OPEN_EXISTING);
    try_open("nul", GENERIC_READ, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE);
    if (FILE* f = std::fopen("nul", "w"); f != nullptr) {
        const int w = std::fprintf(f, "discarded %d\n", 42);
        say("fopen(nul, w) ok=1 fprintf=%d fclose=%d\n", w, std::fclose(f));
    } else {
        say("fopen(nul, w) ok=0\n");
    }
    if (FILE* f = std::fopen("nul", "rb"); f != nullptr) {
        const int c = std::fgetc(f);
        say("fopen(nul, rb) ok=1 fgetc=%d eof=%d\n", c, std::feof(f) != 0 ? 1 : 0);
        (void)std::fclose(f);
    } else {
        say("fopen(nul, rb) ok=0\n");
    }
    static const char* const kAttr[] = {
        "x5_data.txt\\", "x5_data.txt/", "x5_sub\\", "x5_sub\\x5_inner.txt\\", "x5_missing.txt\\",
        "x5_sub..\\x5_inner.txt", "x5_sub.\\x5_inner.txt", "x5_sub \\x5_inner.txt", "x5_sub..\\..\\x5_data.txt",
        "x5_sub..", "x5*.txt", "x5_data.txt?", "<x5_data.txt", "x5_sub\\*\\x5_inner.txt", "x5\x01.txt",
        "nul", "NUL:", "x5_sub\\nul", "nul.txt", "\\\\.\\nul",
    };
    for (const char* n : kAttr) {
        try_attr(n);
    }
    static const char* const kFind[] = {
        "x5_sub\\", "x5_sub/", "x5_data.txt\\", "x5_missing\\", "x5_sub\\x5_inner.txt\\", ".\\", "x5_sub\\\\",
        "x5_sub..\\*", "x5_sub.\\*", "x5_sub \\*", "x5_sub..\\..\\x5_d*", "x5_s*b\\*", "x5_sub\\x5\x01*", "x5_d<ta.txt",
        "nul", "x5_sub\\nul",
    };
    for (const char* n : kFind) {
        try_find(n);
    }
    say("paths done\n");
    return 0;
}

// Names that leave the package (the package is two directories below a directory holding other files).
int mode_escapes() {
    static const char* const kEscape[] = {
        "x5_sub..\\..\\..\\x5_outside.txt", "x5_sub.\\..\\..\\x5_outside.txt", "x5_sub \\..\\..\\x5_outside.txt",
        "x5_sub. .\\..\\..\\x5_outside.txt", "...\\..\\..\\x5_outside.txt", ". .\\..\\..\\x5_outside.txt",
        "x5_nodir..\\..\\..\\x5_outside.txt", "x5_sub\\..\\..\\x5_outside.txt", "..\\x5_outside.txt",
        "..\\x5_outside.txt.", "x5_sub\\..\\.. \\x5_outside.txt", "x5_sub\\...\\..\\..\\..\\x5_outside.txt",
        "x5_sub..\\..\\..\\nul", "x5_sub\\..\\..\\nul",
    };
    for (const char* n : kEscape) {
        try_open(n);
        try_attr(n);
    }
    try_find("x5_sub..\\..\\..\\x5_out*");
    try_find("..\\*");
    say("escapes done\n");
    return 0;
}

// Opens NUL `n` times and exits without closing a handle (the host closes them with the guest).
int mode_nul_leak(int n) {
    int opened = 0;
    for (int i = 0; i < n; ++i) {
        HANDLE h = CreateFileA("nul", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE && GetFileType(h) == FILE_TYPE_CHAR) {
            ++opened;
        }
    }
    say("opened=%d\n", opened);
    return 0;
}

int mode_devices() {
    static const char* const kDev[] = {
        "con", "CONIN$", "conout$", "prn", "aux", "AUX", "com1", "COM9", "lpt1", "lpt1.txt", "NUL.txt", "nul.txt",
        "x5_sub\\con", "x5_sub\\com1.log", "con:", "aux ", "PRN.", "conout$:",
    };
    g_no_io = true;
    for (const char* n : kDev) {
        try_open(n);
        try_attr(n);
    }
    say("devices done\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    const std::string m = argc > 1 ? argv[1] : "";
    if (m == "vm") return mode_vm();
    if (m == "vm_limit") return mode_vm_limit();
    if (m == "leak") return mode_leak(argc > 2 ? std::atoi(argv[2]) : 4, argc > 3 ? std::atoi(argv[3]) : 1);
    if (m == "probe") return mode_probe(argc, argv);
    if (m == "img") return mode_img();
    if (m == "img_prot") return mode_img_prot();
    if (m == "img_write") return mode_img_write();
    if (m == "foreign") return mode_foreign();
    if (m == "paths") return mode_paths();
    if (m == "escapes") return mode_escapes();
    if (m == "devices") return mode_devices();
    if (m == "nul_leak") return mode_nul_leak(argc > 2 ? std::atoi(argv[2]) : 1);
    if (m == "ok") {
        say("ok\n");
        return 0;
    }
    return 2;
}
