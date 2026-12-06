// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console memory guest: the title-facing memory calls of xmem.dll, called the way title code
 * calls them (import names, argument layouts and flag bits as ReVIctory reads them, GPL-3.0-or-later,
 * commit 22c60db, crates/victory-hle/src/modules/xmem.rs). Written for Project Zero; freestanding (no C
 * runtime, zero Project Zero headers).
 *
 * The exe exports __XMemAllocationHooks__ (two routines that count their calls and use the system
 * allocator), so XMemAlloc / XMemFree must reach them. One XMemAllocDefault block is left for the
 * runtime to free at exit.
 *
 * Exit code: 0 when every step worked and the working-set limit is the Series X one, 1 when it is the
 * Series S one; else 0x7xx naming the step that failed (see the returns below).
 */
#include <windows.h>

typedef struct XMemBasicInformation {
    MEMORY_BASIC_INFORMATION host;
    unsigned long long flags;
    unsigned int tag_code;
    unsigned char tag[4];
} XMemBasicInformation;

typedef struct XMemWorkingSet {
    unsigned long long title_limit, title_used, tools_limit, tools_used;
    unsigned int stack_used, physical_pages;
    unsigned long long gpu_optimal_limit, gpu_optimal_used, tools_gpu_optimal_limit, tools_gpu_optimal_used;
    unsigned int kernel_pool_used, kernel_pool_limit;
} XMemWorkingSet;

__declspec(dllimport) void* __stdcall XMemAlloc(SIZE_T size, unsigned long long attributes);
__declspec(dllimport) void __stdcall XMemFree(void* address, unsigned long long attributes);
__declspec(dllimport) void* __stdcall XMemAllocDefault(SIZE_T size, unsigned long long attributes);
__declspec(dllimport) void __stdcall XMemFreeDefault(void* address, unsigned long long attributes);
__declspec(dllimport) BOOL __stdcall XMemIsToolsMemAvailable(void);
__declspec(dllimport) void* __stdcall XMemVirtualAlloc(void* base, SIZE_T size, DWORD kind, unsigned long long flags,
                                                      DWORD protect);
__declspec(dllimport) BOOL __stdcall XMemVirtualQuery(HANDLE process, const void* address, XMemBasicInformation* out);
__declspec(dllimport) BOOL __stdcall XMemGetWorkingSetStatistics(unsigned int which, XMemWorkingSet* out);
__declspec(dllimport) BOOL __stdcall XMemTransferMemory(unsigned int kind, SIZE_T size);
__declspec(dllimport) BOOL __stdcall XMemAllocatePhysicalPages(unsigned long long flags, SIZE_T* count, SIZE_T* pages);
__declspec(dllimport) BOOL __stdcall XMemFreePhysicalPages(SIZE_T count, const SIZE_T* pages);

#define PZ_GRAPHICS 3ull         /* XMem flags: memory both processors reach */
#define PZ_ADDRESS_32BIT 4ull    /* XMem flags: an address below 4 GiB */
#define PZ_PAGES_2M 0x20000000u  /* allocation type: 2 MiB pages */
#define PZ_PAGES_64K 0x20400000u /* allocation type: 64 KiB pages */
#define PZ_GPU_READWRITE 0x2000u /* protection: GPU read-write */
#define PZ_ALIGN_SHIFT 24u       /* XMemAlloc attributes: log2 of the alignment */
#define PZ_ALLOC_32BIT (1ull << 33)
#define PZ_MIB (1ull << 20)
#define PZ_SERIES_X_LIMIT 13500000000ull /* ADR-033 title-accessible budgets */
#define PZ_SERIES_S_LIMIT 7600000000ull
#define PZ_TEN_GB 10000000000ull

static volatile LONG g_hook_allocs = 0;
static volatile LONG g_hook_frees = 0;

static void* __stdcall HookAlloc(SIZE_T size, unsigned long long attributes) {
    InterlockedIncrement(&g_hook_allocs);
    return XMemAllocDefault(size, attributes);
}

static void __stdcall HookFree(void* address, unsigned long long attributes) {
    InterlockedIncrement(&g_hook_frees);
    XMemFreeDefault(address, attributes);
}

__declspec(dllexport) void* __XMemAllocationHooks__[2] = {(void*)HookAlloc, (void*)HookFree};

static int touch(volatile unsigned char* p, SIZE_T size) {
    p[0] = 0x5A;
    p[size - 1u] = 0xA5;
    return p[0] == 0x5A && p[size - 1u] == 0xA5;
}

DWORD __stdcall ConsoleMemoryEntry(void) {
    XMemBasicInformation info;
    XMemWorkingSet ws;
    XMemWorkingSet after;
    unsigned char* p;
    unsigned char* q;
    SIZE_T count;
    SIZE_T pages[4];
    unsigned long long limit_x_or_s;

    if (XMemIsToolsMemAvailable()) {
        return 0x701u; /* a retail console has no tools memory */
    }

    /* Graphics memory anywhere the flags allow: from 4 GiB, below 2^40. */
    p = (unsigned char*)XMemVirtualAlloc(NULL, 3u * PZ_MIB, MEM_RESERVE | MEM_COMMIT, PZ_GRAPHICS, PAGE_READWRITE);
    if (p == NULL) {
        return 0x702u;
    }
    if ((ULONG_PTR)p < (1ull << 32) || (ULONG_PTR)p + 3u * PZ_MIB > (1ull << 40)) {
        return 0x703u;
    }
    if (!touch(p, 3u * PZ_MIB)) {
        return 0x704u;
    }
    if (!XMemVirtualQuery(GetCurrentProcess(), p + 4096, &info) || info.flags != PZ_GRAPHICS ||
        info.host.State != MEM_COMMIT || info.host.AllocationBase != p || info.tag_code != 0u) {
        return 0x705u;
    }
    /* The title's own VirtualFree releases it. */
    if (!VirtualFree(p, 0, MEM_RELEASE)) {
        return 0x706u;
    }

    /* 32-bit memory. */
    p = (unsigned char*)XMemVirtualAlloc(NULL, 65536u, MEM_RESERVE | MEM_COMMIT, PZ_GRAPHICS | PZ_ADDRESS_32BIT,
                                         PAGE_READWRITE);
    if (p == NULL || (ULONG_PTR)p + 65536u > (1ull << 32) || !touch(p, 65536u) || !VirtualFree(p, 0, MEM_RELEASE)) {
        return 0x707u;
    }

    /* 2 MiB pages: 2 MiB aligned. */
    p = (unsigned char*)XMemVirtualAlloc(NULL, 4u * PZ_MIB, MEM_RESERVE | MEM_COMMIT | PZ_PAGES_2M, PZ_GRAPHICS,
                                         PAGE_READWRITE);
    if (p == NULL || ((ULONG_PTR)p & (2u * PZ_MIB - 1u)) != 0u || !touch(p, 4u * PZ_MIB) ||
        !VirtualFree(p, 0, MEM_RELEASE)) {
        return 0x708u;
    }

    /* A reservation, then a commit inside it with a GPU access bit (taken off the host call). */
    p = (unsigned char*)XMemVirtualAlloc(NULL, PZ_MIB, MEM_RESERVE, PZ_GRAPHICS, PAGE_NOACCESS);
    if (p == NULL) {
        return 0x709u;
    }
    q = (unsigned char*)XMemVirtualAlloc(p + 65536u, 65536u, MEM_COMMIT, PZ_GRAPHICS, PAGE_READWRITE | PZ_GPU_READWRITE);
    if (q != p + 65536u || !touch(q, 65536u)) {
        return 0x70Au;
    }
    if (!XMemVirtualQuery(GetCurrentProcess(), q, &info) || info.flags != PZ_GRAPHICS || info.host.AllocationBase != p ||
        !VirtualFree(p, 0, MEM_RELEASE)) {
        return 0x70Bu;
    }

    /* A reservation of 64 KiB pages takes physical pages later (console_physmem_app maps them); the title's own
     * VirtualFree releases it. */
    p = (unsigned char*)XMemVirtualAlloc(NULL, 4u * 65536u, MEM_RESERVE | PZ_PAGES_64K, PZ_GRAPHICS, PAGE_READWRITE);
    if (p == NULL || ((ULONG_PTR)p & 65535u) != 0u || !VirtualFree(p, 0, MEM_RELEASE)) {
        return 0x70Cu;
    }
    /* The 64 KiB bit alone (0x00400000 without 0x20000000) is the host's AWE memory, which the console
     * does not give a title: refused with ERROR_NOT_SUPPORTED and recorded as a gap. */
    SetLastError(0u);
    if (XMemVirtualAlloc(NULL, 65536u, MEM_RESERVE | 0x00400000u, PZ_GRAPHICS, PAGE_READWRITE) != NULL ||
        GetLastError() != ERROR_NOT_SUPPORTED) {
        return 0x71Au;
    }

    /* The system allocator: aligned blocks, and 32-bit blocks. */
    p = (unsigned char*)XMemAllocDefault(1000u, 12ull << PZ_ALIGN_SHIFT);
    if (p == NULL || ((ULONG_PTR)p & 4095u) != 0u || !touch(p, 1000u)) {
        return 0x70Du;
    }
    XMemFreeDefault(p, 12ull << PZ_ALIGN_SHIFT);
    p = (unsigned char*)XMemAllocDefault(100u, PZ_ALLOC_32BIT);
    if (p == NULL || (ULONG_PTR)p >= (1ull << 32) || !touch(p, 100u)) {
        return 0x70Eu;
    }
    XMemFreeDefault(p, PZ_ALLOC_32BIT);
    /* Left for the runtime to free at exit. */
    if (XMemAllocDefault(64u, 0u) == NULL) {
        return 0x70Fu;
    }

    /* XMemAlloc / XMemFree go to the title's hooks. */
    p = (unsigned char*)XMemAlloc(256u, 0u);
    if (p == NULL || !touch(p, 256u) || g_hook_allocs != 1) {
        return 0x710u;
    }
    XMemFree(p, 0u);
    if (g_hook_frees != 1) {
        return 0x711u;
    }

    /* The working set: the limit of the configured console. */
    if (!XMemGetWorkingSetStatistics(0u, &ws) || ws.title_used == 0u || ws.tools_limit != 0u) {
        return 0x712u;
    }
    if (ws.title_limit == PZ_SERIES_X_LIMIT && ws.gpu_optimal_limit == (10ull << 30)) {
        limit_x_or_s = 0u;
    } else if (ws.title_limit == PZ_SERIES_S_LIMIT && ws.gpu_optimal_limit == 0u) {
        limit_x_or_s = 1u;
    } else {
        return 0x713u;
    }
    /* The guest's virtual-memory limit is the same budget: 10 GB of address space fits Series X's 13.5 GB and
     * not Series S's 7.6 GB (refused natively, ERROR_NOT_ENOUGH_MEMORY). */
    p = (unsigned char*)VirtualAlloc(NULL, (SIZE_T)PZ_TEN_GB, MEM_RESERVE, PAGE_NOACCESS);
    if (limit_x_or_s == 0u) {
        if (p == NULL || !VirtualFree(p, 0, MEM_RELEASE)) {
            return 0x717u;
        }
    } else if (p != NULL || GetLastError() != ERROR_NOT_ENOUGH_MEMORY) {
        return 0x718u;
    }
    /* xmem.dll loaded by name is the module the imports came from. */
    {
        HMODULE xmem = LoadLibraryW(L"xmem.dll");
        if (xmem == NULL || GetProcAddress(xmem, "XMemAlloc") != (FARPROC)XMemAlloc ||
            GetModuleHandleW(L"XMEM") != xmem || !FreeLibrary(xmem)) {
            return 0x719u;
        }
    }
    /* Standard memory handed to the system, in 2 MiB pages; tools memory there is none of. */
    if (!XMemTransferMemory(0u, 1u) || !XMemGetWorkingSetStatistics(0u, &after) ||
        after.title_limit != ws.title_limit - 2u * PZ_MIB) {
        return 0x714u;
    }
    if (XMemTransferMemory(1u, 2u * PZ_MIB)) {
        return 0x715u;
    }

    /* Physical pages, all of them or none, given back (console_physmem_app maps them). */
    count = 4u;
    if (!XMemAllocatePhysicalPages(0u, &count, pages) || count != 4u || !XMemFreePhysicalPages(count, pages)) {
        return 0x716u;
    }
    return (DWORD)limit_x_or_s;
}
