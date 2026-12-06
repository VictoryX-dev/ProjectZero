// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-064 console physical-page guest: the physical-page calls of xmem.dll called the way title code calls
 * them (import names, argument layouts and flag bits as ReVIctory reads them, GPL-3.0-or-later, commit
 * 22c60db, crates/victory-hle/src/modules/xmem.rs). Written for Project Zero; freestanding (no C runtime,
 * zero Project Zero headers).
 *
 * Two reservations of 64 KiB pages take physical pages; a page mapped in both is one memory; the guest's
 * VirtualQuery sees each reservation as one; the guest's VirtualAlloc / VirtualProtect / VirtualFree inside
 * one are refused but a release of the whole; pages keep their contents while unmapped; unknown pages and
 * addresses outside such a reservation are refused; a scattered mapping maps and unmaps in one call and
 * changes nothing when an address is outside; freed pages stay readable where they are still
 * mapped. Run as Series S, the pages are charged against the guest's limit with its reservations: 7 GB of
 * reservation is admitted, 1 GiB of pages more is not. A reservation and a page are left for the runtime to
 * release at exit.
 *
 * Exit code: 0 when every step worked; else 0x8xx naming the step that failed (see the returns below).
 */
#include <windows.h>

typedef struct XMemBasicInformation {
    MEMORY_BASIC_INFORMATION host;
    unsigned long long flags;
    unsigned int tag_code;
    unsigned char tag[4];
} XMemBasicInformation;

__declspec(dllimport) void* __stdcall XMemVirtualAlloc(void* base, SIZE_T size, DWORD kind, unsigned long long flags,
                                                      DWORD protect);
__declspec(dllimport) BOOL __stdcall XMemVirtualQuery(HANDLE process, const void* address, XMemBasicInformation* out);
__declspec(dllimport) BOOL __stdcall XMemAllocatePhysicalPages(unsigned long long flags, SIZE_T* count, SIZE_T* pages);
__declspec(dllimport) BOOL __stdcall XMemFreePhysicalPages(SIZE_T count, const SIZE_T* pages);
__declspec(dllimport) void* __stdcall XMemMapPhysicalPages(void* address, SIZE_T count, const SIZE_T* pages);
__declspec(dllimport) BOOL __stdcall XMemMapPhysicalPagesScatter(void* const* addresses, SIZE_T count, const SIZE_T* pages);

#define PZ_GRAPHICS 3ull         /* XMem flags: memory both processors reach */
#define PZ_PAGES_64K 0x20400000u /* allocation type: 64 KiB pages */
#define PZ_PAGE 65536u
#define PZ_SEVEN_GB 7000000000ull

static void* reserve64k(SIZE_T size) {
    return XMemVirtualAlloc(NULL, size, MEM_RESERVE | PZ_PAGES_64K, PZ_GRAPHICS, PAGE_READWRITE);
}

DWORD __stdcall ConsolePhysmemEntry(void) {
    volatile unsigned char* a;
    volatile unsigned char* b;
    unsigned char* big;
    SIZE_T count;
    SIZE_T pages[3];
    SIZE_T unknown = 0x12345u;
    SIZE_T lots[1];
    void* where[3];
    SIZE_T which[3];
    MEMORY_BASIC_INFORMATION q;
    XMemBasicInformation info;
    DWORD old;
    int i;

    a = (volatile unsigned char*)reserve64k(4u * PZ_PAGE);
    b = (volatile unsigned char*)reserve64k(2u * PZ_PAGE);
    if (a == NULL || b == NULL || ((ULONG_PTR)a & (PZ_PAGE - 1u)) != 0u || ((ULONG_PTR)b & (PZ_PAGE - 1u)) != 0u) {
        return 0x801u;
    }
    /* Three pages: numbers of 4 KiB frames, so multiples of 16, distinct. */
    count = 3u;
    if (!XMemAllocatePhysicalPages(0u, &count, pages) || count != 3u) {
        return 0x802u;
    }
    for (i = 0; i < 3; ++i) {
        if (pages[i] == 0u || (pages[i] & 15u) != 0u || pages[i] == pages[(i + 1) % 3]) {
            return 0x803u;
        }
    }
    /* Mapped at a (pages 0, 1, 2) and page 0 at b as well: one memory, zero-filled. */
    if (XMemMapPhysicalPages((void*)a, 3u, pages) != (void*)a || XMemMapPhysicalPages((void*)b, 1u, pages) != (void*)b) {
        return 0x804u;
    }
    if (a[0] != 0u || a[PZ_PAGE - 1u] != 0u || a[2u * PZ_PAGE] != 0u) {
        return 0x805u;
    }
    a[16] = 0x5Au;
    b[PZ_PAGE - 1u] = 0xA5u;
    if (b[16] != 0x5Au || a[PZ_PAGE - 1u] != 0xA5u) {
        return 0x806u;
    }
    a[PZ_PAGE + 7u] = 0x11u; /* page 1 */
    /* One reservation to the guest's VirtualQuery: its base, the mapped pages joined, the rest reserved. */
    if (VirtualQuery((const void*)(a + PZ_PAGE), &q, sizeof(q)) != sizeof(q) || q.AllocationBase != (void*)a ||
        q.BaseAddress != (void*)(a + PZ_PAGE) || q.RegionSize != 2u * PZ_PAGE || q.State != MEM_COMMIT ||
        q.Protect != PAGE_READWRITE || q.Type != MEM_PRIVATE || q.AllocationProtect != PAGE_READWRITE) {
        return 0x807u;
    }
    if (VirtualQuery((const void*)(a + 3u * PZ_PAGE), &q, sizeof(q)) != sizeof(q) || q.AllocationBase != (void*)a ||
        q.RegionSize != PZ_PAGE || q.State != MEM_RESERVE) {
        return 0x808u;
    }
    if (!XMemVirtualQuery(GetCurrentProcess(), (const void*)(a + 2u * PZ_PAGE), &info) || info.flags != PZ_GRAPHICS ||
        info.host.AllocationBase != (void*)a) {
        return 0x809u;
    }
    /* Inside a reservation of 64 KiB pages the guest's own calls are refused, but a release of the whole. */
    if (VirtualProtect((void*)a, PZ_PAGE, PAGE_READONLY, &old) || GetLastError() != ERROR_ACCESS_DENIED) {
        return 0x80Au;
    }
    if (VirtualAlloc((void*)(a + 3u * PZ_PAGE), PZ_PAGE, MEM_COMMIT, PAGE_READWRITE) != NULL ||
        GetLastError() != ERROR_ACCESS_DENIED) {
        return 0x80Bu;
    }
    if (VirtualFree((void*)(a + PZ_PAGE), 0, MEM_RELEASE) || VirtualFree((void*)a, PZ_PAGE, MEM_DECOMMIT)) {
        return 0x80Cu;
    }
    if (a[16] != 0x5Au) {
        return 0x80Du;
    }
    /* Unmapped, page 1 keeps its contents: mapped again in place of page 2. */
    if (XMemMapPhysicalPages((void*)(a + PZ_PAGE), 1u, NULL) != (void*)(a + PZ_PAGE) ||
        VirtualQuery((const void*)(a + PZ_PAGE), &q, sizeof(q)) != sizeof(q) || q.State != MEM_RESERVE) {
        return 0x80Eu;
    }
    if (XMemMapPhysicalPages((void*)(a + 2u * PZ_PAGE), 1u, &pages[1]) != (void*)(a + 2u * PZ_PAGE) ||
        a[2u * PZ_PAGE + 7u] != 0x11u) {
        return 0x80Fu;
    }
    /* Unknown pages and addresses outside such a reservation. */
    if (XMemMapPhysicalPages((void*)a, 1u, &unknown) != NULL || GetLastError() != ERROR_INVALID_PARAMETER ||
        a[16] != 0x5Au) {
        return 0x810u;
    }
    if (XMemMapPhysicalPages((void*)(a + 3u * PZ_PAGE), 2u, pages) != NULL || GetLastError() != ERROR_INVALID_ADDRESS) {
        return 0x811u;
    }
    if (XMemMapPhysicalPages((void*)&q, 1u, pages) != NULL || GetLastError() != ERROR_INVALID_PARAMETER) {
        return 0x812u; /* not 64 KiB aligned */
    }
    /* Scattered in one call: page 2 at b + 64 KiB and at the last page of a, a's first page unmapped (0). An
     * address outside a reservation of 64 KiB pages changes nothing. */
    where[0] = (void*)(b + PZ_PAGE);
    where[1] = (void*)(a + 3u * PZ_PAGE);
    where[2] = (void*)a;
    which[0] = pages[2];
    which[1] = pages[2];
    which[2] = 0u;
    if (!XMemMapPhysicalPagesScatter(where, 3u, which)) {
        return 0x819u;
    }
    b[PZ_PAGE + 3u] = 0x77u;
    if (a[3u * PZ_PAGE + 3u] != 0x77u || VirtualQuery((const void*)a, &q, sizeof(q)) != sizeof(q) ||
        q.State != MEM_RESERVE) {
        return 0x81Au;
    }
    where[0] = (void*)(b + PZ_PAGE);
    where[1] = (void*)(ULONG_PTR)PZ_PAGE;
    if (XMemMapPhysicalPagesScatter(where, 2u, NULL) || GetLastError() != ERROR_INVALID_ADDRESS ||
        b[PZ_PAGE + 3u] != 0x77u) {
        return 0x81Bu;
    }
    /* Freed pages stay readable where they are mapped; a page freed twice is refused. */
    if (!XMemFreePhysicalPages(2u, pages) || b[16] != 0x5Au) {
        return 0x813u;
    }
    if (XMemFreePhysicalPages(1u, pages) || GetLastError() != ERROR_INVALID_PARAMETER) {
        return 0x814u;
    }
    if (!VirtualFree((void*)a, 0, MEM_RELEASE) || VirtualQuery((const void*)a, &q, sizeof(q)) != sizeof(q) ||
        q.State != MEM_FREE) {
        return 0x815u;
    }
    /* The limit (Series S, 7.6 GB): 7 GB of reservation fits, 1 GiB of pages more does not (refused before
     * the host commits anything). */
    big = (unsigned char*)reserve64k((SIZE_T)PZ_SEVEN_GB);
    if (big == NULL) {
        return 0x816u;
    }
    count = 16384u;
    if (XMemAllocatePhysicalPages(0u, &count, lots) || count != 0u || GetLastError() != ERROR_NOT_ENOUGH_MEMORY) {
        return 0x817u;
    }
    if (!VirtualFree(big, 0, MEM_RELEASE)) {
        return 0x818u;
    }
    /* Left for the runtime: b with page 0 mapped, and page 2. */
    return 0u;
}
