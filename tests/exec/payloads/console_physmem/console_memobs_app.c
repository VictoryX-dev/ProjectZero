// SPDX-License-Identifier: GPL-3.0-or-later
/* Guest of the guest memory observer tests (tests/console/console_guest_memory_observer_tests.cpp). Written for
 * Project Zero; freestanding (no C runtime, zero Project Zero headers). The test provider serves pzmemobs.dll: a
 * fake observer records what the runtime tells it, and PzObsExpect checks the oldest recorded notification
 * against what this guest expects (kind, address, size, extra) and drops it.
 *
 * Exit code: 0 when every step worked; else 0x9xx naming the step that failed (see the returns below).
 */
#include <windows.h>

/* The guest's console physical pages (src/abi/core/guest_physical_memory.hpp), reached through the test provider
 * (the routines xmem.dll calls, with xmem.dll's argument layouts): a reservation of 64 KiB pages anywhere, pages
 * allocated, mapped, mapped one per address, freed. */
__declspec(dllimport) void* __stdcall PzObsPhysReserve(SIZE_T size);
__declspec(dllimport) BOOL __stdcall PzObsPhysAllocate(SIZE_T* count, SIZE_T* pages);
__declspec(dllimport) BOOL __stdcall PzObsPhysFree(SIZE_T count, const SIZE_T* pages);
__declspec(dllimport) void* __stdcall PzObsPhysMap(void* address, SIZE_T count, const SIZE_T* pages);
__declspec(dllimport) BOOL __stdcall PzObsPhysScatter(void* const* addresses, SIZE_T count, const SIZE_T* pages);

/* Notification kinds (the test provider's). */
#define OBS_NONE 0u     /* nothing left to check */
#define OBS_READ 1u     /* prepare_cpu_access, read */
#define OBS_WRITE 2u    /* prepare_cpu_access, write */
#define OBS_RELEASED 3u /* memory_released */
#define OBS_MAPPED 4u   /* memory_mapped */
#define OBS_PROTECT 5u  /* claimed_protection_changed (extra: the protection) */
__declspec(dllimport) BOOL __stdcall PzObsExpect(DWORD kind, const void* address, SIZE_T size, DWORD extra);
__declspec(dllimport) void __stdcall PzObsClear(void);
__declspec(dllimport) WCHAR __stdcall PzObsDrive(void); /* the letter of the writable drive the provider mounted */
/* Claims the pages for the fake observer (GuestProcessServices::claim_guest_memory) and makes them no-access on the
 * host, as an observer does; ends the claims (unclaim_guest_memory); the host's protection of a page. */
__declspec(dllimport) BOOL __stdcall PzObsClaim(void* address, SIZE_T size);
__declspec(dllimport) BOOL __stdcall PzObsUnclaim(void* address, SIZE_T size);
__declspec(dllimport) DWORD __stdcall PzObsHostProtect(const void* address);
/* The backing of the page holding `address` (GuestProcessServices::guest_memory_backing); the addresses it is mapped
 * at (guest_memory_views; the count, (SIZE_T)-1 on failure); one byte written through a host-only view of the
 * physical page holding `address` (map_guest_host_view / unmap_guest_host_view; FALSE when it has none). */
__declspec(dllimport) BOOL __stdcall PzObsBacking(const void* address, ULONGLONG* backing, ULONGLONG* offset);
__declspec(dllimport) SIZE_T __stdcall PzObsViews(ULONGLONG backing, ULONGLONG offset, void** out, SIZE_T capacity);
__declspec(dllimport) BOOL __stdcall PzObsHostWrite(const void* address, DWORD value);
/* The pages of [address, address + size) written since the last harvest (harvest_guest_written_pages; the count,
 * (SIZE_T)-1 on failure). */
__declspec(dllimport) SIZE_T __stdcall PzObsHarvest(const void* address, SIZE_T size, void** out, SIZE_T capacity);

#define PZ_PAGE 65536u

/* (1) The memory a title VirtualFree takes away, and the physical-page unmaps and replacements: told before. */
static DWORD released_and_mapped(void) {
    unsigned char* p;
    unsigned char* a;
    SIZE_T count = 2u;
    SIZE_T pages[2];
    void* where[1];
    SIZE_T which[1];

    PzObsClear();
    p = (unsigned char*)VirtualAlloc(NULL, 4u * PZ_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p == NULL) {
        return 0x901u;
    }
    if (!VirtualFree(p + 4096u, 8192u, MEM_DECOMMIT) || !PzObsExpect(OBS_RELEASED, p + 4096u, 8192u, 0u)) {
        return 0x902u;
    }
    /* A decommit with size 0 at the base: the whole reservation. */
    if (!VirtualFree(p, 0u, MEM_DECOMMIT) || !PzObsExpect(OBS_RELEASED, p, 4u * PZ_PAGE, 0u)) {
        return 0x903u;
    }
    if (!VirtualFree(p, 0u, MEM_RELEASE) || !PzObsExpect(OBS_RELEASED, p, 4u * PZ_PAGE, 0u)) {
        return 0x904u;
    }
    /* A release that is not one (not the base) is not told; it fails as natively. */
    p = (unsigned char*)VirtualAlloc(NULL, PZ_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p == NULL || VirtualFree(p + 4096u, 0u, MEM_RELEASE) || !VirtualFree(p, 0u, MEM_RELEASE) ||
        !PzObsExpect(OBS_RELEASED, p, PZ_PAGE, 0u)) {
        return 0x905u;
    }
    a = (unsigned char*)PzObsPhysReserve(2u * PZ_PAGE);
    if (a == NULL || !PzObsPhysAllocate(&count, pages) || count != 2u) {
        return 0x906u;
    }
    if (PzObsPhysMap(a, 2u, pages) != a || !PzObsExpect(OBS_RELEASED, a, 2u * PZ_PAGE, 0u) ||
        !PzObsExpect(OBS_MAPPED, a, 2u * PZ_PAGE, 0u)) {
        return 0x907u;
    }
    if (PzObsPhysMap(a + PZ_PAGE, 1u, NULL) != a + PZ_PAGE || !PzObsExpect(OBS_RELEASED, a + PZ_PAGE, PZ_PAGE, 0u)) {
        return 0x908u;
    }
    where[0] = a;
    which[0] = pages[1];
    if (!PzObsPhysScatter(where, 1u, which) || !PzObsExpect(OBS_RELEASED, a, PZ_PAGE, 0u) ||
        !PzObsExpect(OBS_MAPPED, a, PZ_PAGE, 0u)) {
        return 0x909u;
    }
    if (!VirtualFree(a, 0u, MEM_RELEASE) || !PzObsExpect(OBS_RELEASED, a, 2u * PZ_PAGE, 0u)) {
        return 0x90Au;
    }
    if (!PzObsPhysFree(2u, pages) || !PzObsExpect(OBS_NONE, NULL, 0u, 0u)) {
        return 0x90Bu; /* freeing pages takes no memory away from an address: nothing told */
    }
    return 0u;
}

/* (2) The runtime tells the observer before a host call reads or writes a title buffer: file reads of the package
 * drive and of the writable drive, file writes, and the out-parameters of VirtualQuery and VirtualProtect. */
static DWORD host_access(void) {
    unsigned char* p;
    HANDLE h;
    DWORD got = 0u;
    DWORD old = 0u;
    LARGE_INTEGER zero;
    MEMORY_BASIC_INFORMATION q;
    WCHAR name[] = L"?:\\memobs.bin";

    p = (unsigned char*)VirtualAlloc(NULL, PZ_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p == NULL) {
        return 0x921u;
    }
    PzObsClear();
    h = CreateFileW(L"console_memobs_app.exe", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0x922u;
    }
    if (!ReadFile(h, p, 512u, &got, NULL) || got != 512u || p[0] != 'M' || p[1] != 'Z' ||
        !PzObsExpect(OBS_WRITE, p, 512u, 0u)) {
        return 0x923u;
    }
    CloseHandle(h);
    name[0] = PzObsDrive();
    h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0x924u;
    }
    if (!WriteFile(h, p, 300u, &got, NULL) || got != 300u || !PzObsExpect(OBS_READ, p, 300u, 0u)) {
        return 0x925u;
    }
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, NULL, FILE_BEGIN) || !ReadFile(h, p + 1000u, 300u, &got, NULL) || got != 300u ||
        p[1000] != 'M' || !PzObsExpect(OBS_WRITE, p + 1000u, 300u, 0u)) {
        return 0x926u;
    }
    CloseHandle(h);
    if (VirtualQuery(p, &q, sizeof(q)) != sizeof(q) || !PzObsExpect(OBS_WRITE, &q, sizeof(q), 0u)) {
        return 0x927u;
    }
    if (!VirtualProtect(p, 4096u, PAGE_READONLY, &old) || old != PAGE_READWRITE ||
        !PzObsExpect(OBS_WRITE, &old, sizeof(old), 0u)) {
        return 0x928u;
    }
    if (!PzObsExpect(OBS_NONE, NULL, 0u, 0u) || !VirtualFree(p, 0u, MEM_RELEASE)) {
        return 0x929u;
    }
    PzObsClear();
    return 0u;
}

/* VirtualQuery of `at` into *q (the observer is told of q, nothing else); its region and protection checked. */
static int query_is(const void* at, MEMORY_BASIC_INFORMATION* q, const void* base, SIZE_T size, DWORD protect) {
    return VirtualQuery(at, q, sizeof(*q)) == sizeof(*q) && PzObsExpect(OBS_WRITE, q, sizeof(*q), 0u) &&
           q->BaseAddress == base && q->RegionSize == size && q->Protect == protect && q->State == MEM_COMMIT;
}

/* (3) Claimed pages: no-access on the host, the title's own protection to the title. */
static DWORD claimed_pages(void) {
    unsigned char* p;
    unsigned char* a;
    MEMORY_BASIC_INFORMATION q;
    DWORD old = 0u;
    SIZE_T count = 1u;
    SIZE_T page[1];

    p = (unsigned char*)VirtualAlloc(NULL, 2u * PZ_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p == NULL) {
        return 0x941u;
    }
    p[4096] = 0x11u;
    PzObsClear();
    if (!PzObsClaim(p + 4096u, 8192u) || PzObsHostProtect(p + 4096u) != PAGE_NOACCESS ||
        PzObsHostProtect(p + 8192u) != PAGE_NOACCESS) {
        return 0x942u;
    }
    /* The claimed pages show the title's protection: one read-write run from p + 4096 to the end. */
    if (!query_is(p + 4096u, &q, p + 4096u, 2u * PZ_PAGE - 4096u, PAGE_READWRITE) || q.AllocationBase != p) {
        return 0x943u;
    }
    /* The title's VirtualProtect of a claimed page: remembered, the observer told, the host page unchanged. */
    if (!VirtualProtect(p + 4096u, 4096u, PAGE_READONLY, &old) || old != PAGE_READWRITE ||
        !PzObsExpect(OBS_WRITE, &old, sizeof(old), 0u) || !PzObsExpect(OBS_PROTECT, p + 4096u, 4096u, PAGE_READONLY) ||
        PzObsHostProtect(p + 4096u) != PAGE_NOACCESS) {
        return 0x944u;
    }
    if (!query_is(p, &q, p, 4096u, PAGE_READWRITE) || !query_is(p + 4096u, &q, p + 4096u, 4096u, PAGE_READONLY) ||
        !query_is(p + 8192u, &q, p + 8192u, 2u * PZ_PAGE - 8192u, PAGE_READWRITE)) {
        return 0x945u;
    }
    /* Across claimed and unclaimed pages: the unclaimed ones change on the host, the claimed ones in the title's
     * view only; the old protection is the first page's. */
    if (!VirtualProtect(p, 3u * 4096u, PAGE_READONLY, &old) || old != PAGE_READWRITE ||
        !PzObsExpect(OBS_WRITE, &old, sizeof(old), 0u) || !PzObsExpect(OBS_PROTECT, p, 3u * 4096u, PAGE_READONLY) ||
        PzObsHostProtect(p) != PAGE_READONLY || PzObsHostProtect(p + 8192u) != PAGE_NOACCESS ||
        PzObsHostProtect(p + 12288u) != PAGE_READWRITE) {
        return 0x946u;
    }
    if (!query_is(p, &q, p, 3u * 4096u, PAGE_READONLY)) {
        return 0x947u;
    }
    /* An invalid protection over claimed pages fails as natively (old: no access), nothing is told. */
    if (VirtualProtect(p + 4096u, 4096u, PAGE_WRITECOPY, &old) || GetLastError() != ERROR_INVALID_PARAMETER ||
        old != PAGE_NOACCESS || !PzObsExpect(OBS_WRITE, &old, sizeof(old), 0u) || !PzObsExpect(OBS_NONE, NULL, 0u, 0u)) {
        return 0x948u;
    }
    /* Unclaimed: the title's protection is the host's again, the contents are there. */
    if (!PzObsUnclaim(p + 4096u, 8192u) || PzObsHostProtect(p + 4096u) != PAGE_READONLY ||
        PzObsHostProtect(p + 8192u) != PAGE_READONLY || p[4096] != 0x11u || !query_is(p, &q, p, 3u * 4096u, PAGE_READONLY)) {
        return 0x949u;
    }
    /* A commit over a claimed page: prepared (read) first, then the claim ends with the title's protection. */
    if (!PzObsClaim(p + PZ_PAGE, 4096u) ||
        VirtualAlloc(p + PZ_PAGE, 4096u, MEM_COMMIT, PAGE_READWRITE) != p + PZ_PAGE ||
        !PzObsExpect(OBS_READ, p + PZ_PAGE, 4096u, 0u) || PzObsHostProtect(p + PZ_PAGE) != PAGE_READWRITE) {
        return 0x94Au;
    }
    /* A decommit ends the claims there: committing again is not a commit over claimed pages (nothing told). */
    if (!PzObsClaim(p + PZ_PAGE, 4096u) || !VirtualFree(p + PZ_PAGE, 4096u, MEM_DECOMMIT) ||
        !PzObsExpect(OBS_RELEASED, p + PZ_PAGE, 4096u, 0u) ||
        VirtualAlloc(p + PZ_PAGE, 4096u, MEM_COMMIT, PAGE_READONLY) != p + PZ_PAGE || !PzObsExpect(OBS_NONE, NULL, 0u, 0u) ||
        !query_is(p + PZ_PAGE, &q, p + PZ_PAGE, 4096u, PAGE_READONLY)) {
        return 0x94Bu;
    }
    /* Only committed pages of the title's own reservations are claimed: not its stack, not decommitted pages. */
    if (PzObsClaim(&q, sizeof(q)) || !VirtualFree(p + PZ_PAGE, 4096u, MEM_DECOMMIT) ||
        !PzObsExpect(OBS_RELEASED, p + PZ_PAGE, 4096u, 0u) || PzObsClaim(p + PZ_PAGE, 4096u)) {
        return 0x94Cu;
    }
    if (!PzObsClaim(p, 4096u) || !VirtualFree(p, 0u, MEM_RELEASE) || !PzObsExpect(OBS_RELEASED, p, 2u * PZ_PAGE, 0u)) {
        return 0x94Du;
    }
    /* A mapped physical page: claimed, it shows the reservation's protection. */
    a = (unsigned char*)PzObsPhysReserve(2u * PZ_PAGE);
    if (a == NULL || !PzObsPhysAllocate(&count, page) || PzObsPhysMap(a, 1u, page) != a) {
        return 0x94Eu;
    }
    PzObsClear();
    a[5] = 0x22u;
    if (!PzObsClaim(a, PZ_PAGE) || PzObsHostProtect(a + 4096u) != PAGE_NOACCESS ||
        VirtualQuery(a + 4096u, &q, sizeof(q)) != sizeof(q) || !PzObsExpect(OBS_WRITE, &q, sizeof(q), 0u) ||
        q.BaseAddress != a + 4096u || q.RegionSize != PZ_PAGE - 4096u || q.Protect != PAGE_READWRITE ||
        q.AllocationBase != a || q.Type != MEM_PRIVATE) {
        return 0x94Fu;
    }
    if (!PzObsUnclaim(a, PZ_PAGE) || PzObsHostProtect(a) != PAGE_READWRITE || a[5] != 0x22u ||
        !VirtualFree(a, 0u, MEM_RELEASE) || !PzObsExpect(OBS_RELEASED, a, 2u * PZ_PAGE, 0u) ||
        !PzObsPhysFree(1u, page) || !PzObsExpect(OBS_NONE, NULL, 0u, 0u)) {
        return 0x950u;
    }
    return 0u;
}

/* The views of {backing, offset} contain exactly `want` (n addresses, ascending). */
static int views_are(ULONGLONG backing, ULONGLONG offset, void* const* want, SIZE_T n) {
    void* got[4];
    SIZE_T i;
    if (PzObsViews(backing, offset, got, 4u) != n) {
        return 0;
    }
    for (i = 0u; i < n; ++i) {
        if (got[i] != want[i]) {
            return 0;
        }
    }
    return 1;
}

/* (4) The backing of title memory: private memory is its reservation's base and the offset, one view; a physical
 * page is its section and offset, the same through every alias, and lists every address it is mapped at now - an
 * alias unmapped (told to the observer) or mapped again changes the views, not the backing. A host-only view of the
 * physical page writes what every title view sees, while the title's views stay closed (claimed, no access). */
static DWORD backing_and_views(void) {
    unsigned char* p;
    unsigned char* a;
    ULONGLONG b0 = 0u;
    ULONGLONG o0 = 0u;
    ULONGLONG b1 = 0u;
    ULONGLONG o1 = 0u;
    SIZE_T count = 2u;
    SIZE_T pages[2];
    void* where[1];
    SIZE_T which[1];
    void* want[2];

    PzObsClear();
    p = (unsigned char*)VirtualAlloc(NULL, 2u * PZ_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p == NULL || !PzObsBacking(p + 0x5010u, &b0, &o0) || b0 != (ULONGLONG)(ULONG_PTR)p || o0 != 0x5000u) {
        return 0x961u;
    }
    want[0] = p + 0x5000u;
    if (!views_are(b0, o0, want, 1u) || PzObsHostWrite(p + 0x5000u, 1u)) {
        return 0x962u; /* private memory has no host view */
    }
    if (!VirtualFree(p, 0u, MEM_RELEASE) || !views_are(b0, o0, want, 0u) ||
        !PzObsExpect(OBS_RELEASED, p, 2u * PZ_PAGE, 0u)) {
        return 0x963u;
    }
    /* Pages 0 and 1 at a and a + 64 KiB, page 0 again at a + 128 KiB. */
    a = (unsigned char*)PzObsPhysReserve(3u * PZ_PAGE);
    if (a == NULL || !PzObsPhysAllocate(&count, pages) || count != 2u || PzObsPhysMap(a, 2u, pages) != a) {
        return 0x964u;
    }
    where[0] = a + 2u * PZ_PAGE;
    which[0] = pages[0];
    if (!PzObsPhysScatter(where, 1u, which)) {
        return 0x965u;
    }
    PzObsClear();
    if (!PzObsBacking(a + 0x1000u, &b0, &o0) || (b0 >> 63) != 1u || o0 % PZ_PAGE != 0x1000u ||
        !PzObsBacking(a + 2u * PZ_PAGE + 0x1000u, &b1, &o1) || b1 != b0 || o1 != o0) {
        return 0x966u;
    }
    if (!PzObsBacking(a + PZ_PAGE + 0x1000u, &b1, &o1) || b1 != b0 || o1 != o0 + PZ_PAGE) {
        return 0x967u; /* page 1: the same allocation's section, the next page of it */
    }
    want[0] = a + 0x1000u;
    want[1] = a + 2u * PZ_PAGE + 0x1000u;
    if (!views_are(b0, o0, want, 2u)) {
        return 0x968u;
    }
    /* The alias unmapped: told before, and the views change, the backing does not. */
    which[0] = 0u;
    if (!PzObsPhysScatter(where, 1u, which) || !PzObsExpect(OBS_RELEASED, where[0], PZ_PAGE, 0u) ||
        !views_are(b0, o0, want, 1u) || !PzObsBacking(a + 0x1000u, &b1, &o1) || b1 != b0 || o1 != o0 ||
        !PzObsBacking(a + 2u * PZ_PAGE, &b1, &o1) || b1 != 0u) {
        return 0x969u;
    }
    which[0] = pages[0];
    if (!PzObsPhysScatter(where, 1u, which) || !PzObsExpect(OBS_RELEASED, where[0], PZ_PAGE, 0u) ||
        !PzObsExpect(OBS_MAPPED, where[0], PZ_PAGE, 0u) || !views_are(b0, o0, want, 2u)) {
        return 0x96Au;
    }
    /* Both views closed (claimed, no access); the host-only view writes; both views see it once opened. */
    a[0x2000u] = 0x11u;
    if (!PzObsClaim(a, PZ_PAGE) || !PzObsClaim(a + 2u * PZ_PAGE, PZ_PAGE) || !PzObsHostWrite(a + 0x2000u, 0x5Au) ||
        PzObsHostProtect(a + 0x2000u) != PAGE_NOACCESS || PzObsHostProtect(a + 2u * PZ_PAGE + 0x2000u) != PAGE_NOACCESS) {
        return 0x96Bu;
    }
    if (!PzObsUnclaim(a, 3u * PZ_PAGE) || a[0x2000u] != 0x5Au || a[2u * PZ_PAGE + 0x2000u] != 0x5Au) {
        return 0x96Cu;
    }
    /* Released: no view is left. */
    if (!VirtualFree(a, 0u, MEM_RELEASE) || !PzObsExpect(OBS_RELEASED, a, 3u * PZ_PAGE, 0u) ||
        !views_are(b0, o0, want, 0u) || !PzObsPhysFree(2u, pages) || !PzObsExpect(OBS_NONE, NULL, 0u, 0u)) {
        return 0x96Du;
    }
    return 0u;
}

/* (5) Write-watched title memory: the pages written since the last harvest, each once, then none; memory that is not
 * write-watched (an ordinary reservation, physical pages) and a range past the reservation cannot be harvested. */
static DWORD written_pages(void) {
    unsigned char* p;
    unsigned char* q;
    unsigned char* a;
    void* got[4];

    p = (unsigned char*)VirtualAlloc(NULL, PZ_PAGE, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (p == NULL || PzObsHarvest(p, PZ_PAGE, got, 4u) != 0u) {
        return 0x981u;
    }
    p[0x1000u] = 1u;
    p[0x3005u] = 2u;
    p[0x3006u] = 3u;
    if (PzObsHarvest(p, PZ_PAGE, got, 4u) != 2u || got[0] != p + 0x1000u || got[1] != p + 0x3000u) {
        return 0x982u;
    }
    /* Reset by the harvest; a read of a page already in use is not a write. (The host's first touch of a page never
     * used, even a read, may count as a write: a harvest can report more than was written, never less.) */
    if (p[0x1000u] != 1u || p[0x3006u] != 3u || PzObsHarvest(p, PZ_PAGE, got, 4u) != 0u) {
        return 0x983u;
    }
    p[0x4000u] = 4u;
    if (PzObsHarvest(p + 0x4000u, 1u, got, 4u) != 1u || got[0] != p + 0x4000u) {
        return 0x984u; /* rounded out to the page */
    }
    q = (unsigned char*)VirtualAlloc(NULL, PZ_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (q == NULL || PzObsHarvest(q, PZ_PAGE, got, 4u) != (SIZE_T)-1 ||
        PzObsHarvest(p, 2u * PZ_PAGE, got, 4u) != (SIZE_T)-1) {
        return 0x985u;
    }
    a = (unsigned char*)PzObsPhysReserve(PZ_PAGE);
    if (a == NULL || PzObsHarvest(a, PZ_PAGE, got, 4u) != (SIZE_T)-1) {
        return 0x986u;
    }
    if (!VirtualFree(a, 0u, MEM_RELEASE) || !VirtualFree(q, 0u, MEM_RELEASE) || !VirtualFree(p, 0u, MEM_RELEASE)) {
        return 0x987u;
    }
    PzObsClear();
    return 0u;
}

DWORD __stdcall ConsoleMemobsEntry(void) {
    DWORD r = released_and_mapped();
    if (r != 0u) {
        return r;
    }
    r = host_access();
    if (r != 0u) {
        return r;
    }
    r = claimed_pages();
    if (r != 0u) {
        return r;
    }
    r = backing_and_views();
    if (r != 0u) {
        return r;
    }
    r = written_pages();
    if (r != 0u) {
        return r;
    }
    return 0u;
}
