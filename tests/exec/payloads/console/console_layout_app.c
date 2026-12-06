// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console layout guest: the console device's resource layout answers - GetResourceAllocationInfo
 * (0xc8), GetCustomHeapProperties (0xd0), GetResourceAllocationInfo2 (0x360) - for buffers and textures
 * in console swizzle modes (sizes as AMD's addrlib computes them, the cases ReVIctory checks: GPL-3.0-
 * or-later, commit 22c60db, crates/victory-formats/src/texture.rs). Written for Project Zero;
 * freestanding (no C runtime, zero Project Zero headers), calling the device through its function table
 * like the other console guests (console_guest_common.h).
 *
 * Exit code: 0 when every answer was the expected one; 0x600E when the device was refused cleanly (as on a
 * machine without a hardware D3D12 adapter); else 0x8xx naming the step that failed.
 */
#include "console_guest_common.h"

typedef struct LayoutInfo {
    unsigned long long size, alignment;
} LayoutInfo;
typedef struct LayoutInfo1 {
    unsigned long long offset, alignment, size;
} LayoutInfo1;
typedef struct LayoutDesc1 {
    ProbeResourceDesc desc;
    unsigned int mip_region[3];
} LayoutDesc1;

typedef LayoutInfo*(__stdcall* AllocationInfoFn)(void* self, LayoutInfo* out, unsigned int visible, unsigned int count,
                                                 const ProbeResourceDesc* descs);
typedef LayoutInfo*(__stdcall* AllocationInfo2Fn)(void* self, LayoutInfo* out, unsigned int visible, unsigned int count,
                                                  const LayoutDesc1* descs, LayoutInfo1* each);
typedef ProbeHeapProperties*(__stdcall* CustomHeapFn)(void* self, ProbeHeapProperties* out, unsigned int nodes,
                                                      unsigned int type);

#define PZ_NONE 0xFFFFFFFFFFFFFFFFull

/* A 100000-byte buffer; RGBA8 (28) 100x60, 7 mips, 64 KiB D (0x10a): 131072 bytes in addrlib; a 256x256 BC7 (98)
 * chain of 9 mips in 64 KiB D: 131072; RGBA8 64x64 with the device's choice (layout 0, no flags: 4 KiB S):
 * 16384 bytes at 4 KiB (the whole answer is 64 KiB aligned at least; GetResourceAllocationInfo2 tells each
 * resource's own alignment); 64 KiB standard swizzle (layout 3) and a 96-bit format (6) have no console layout. */
static const ProbeResourceDesc kBuffer = {1u, 0ull, 100000ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
static const ProbeResourceDesc kRgba = {3u, 0ull, 100ull, 60u, 1u, 7u, 28u, 1u, 0u, 0x10au, 0u};
static const ProbeResourceDesc kBc7 = {3u, 0ull, 256ull, 256u, 1u, 9u, 98u, 1u, 0u, 0x10au, 0u};
static const ProbeResourceDesc kChosen = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0u};
static const ProbeResourceDesc kStandard64K = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 3u, 0u};
static const ProbeResourceDesc kRgb32 = {3u, 0ull, 64ull, 64u, 1u, 1u, 6u, 1u, 0u, 0x105u, 0u};

static DWORD CheckLayouts(void* device) {
    const AllocationInfoFn info = (AllocationInfoFn)PZ_SLOT(device, 0xc8);
    const AllocationInfo2Fn info2 = (AllocationInfo2Fn)PZ_SLOT(device, 0x360);
    const CustomHeapFn custom = (CustomHeapFn)PZ_SLOT(device, 0xd0);
    ProbeResourceDesc two[2];
    LayoutDesc1 three[3];
    LayoutInfo1 each[3];
    LayoutInfo r;
    ProbeHeapProperties p;
    unsigned int i;

    if (info(device, &r, 0u, 1u, &kBuffer) != &r || r.size != 131072ull || r.alignment != 65536ull) {
        return 0x801u;
    }
    if (info(device, &r, 0u, 1u, &kRgba) != &r || r.size != 131072ull || r.alignment != 65536ull) {
        return 0x802u;
    }
    if (info(device, &r, 0u, 1u, &kBc7) != &r || r.size != 131072ull || r.alignment != 65536ull) {
        return 0x803u;
    }
    if (info(device, &r, 0u, 1u, &kChosen) != &r || r.size != 16384ull || r.alignment != 65536ull) {
        return 0x804u;
    }
    /* One after the other: the 4 KiB texture at 0, the buffer at the next 64 KiB. */
    two[0] = kChosen;
    two[1] = kBuffer;
    if (info(device, &r, 0u, 2u, two) != &r || r.size != 65536ull + 131072ull || r.alignment != 65536ull) {
        return 0x805u;
    }
    /* No console layout: the documented failure, recorded. */
    if (info(device, &r, 0u, 1u, &kStandard64K) != &r || r.size != PZ_NONE) {
        return 0x806u;
    }
    if (info(device, &r, 0u, 1u, &kRgb32) != &r || r.size != PZ_NONE) {
        return 0x807u;
    }

    for (i = 0u; i < 3u; ++i) {
        three[i].mip_region[0] = three[i].mip_region[1] = three[i].mip_region[2] = 0u;
    }
    three[0].desc = kChosen;
    three[1].desc = kBc7;
    three[2].desc = kBuffer;
    if (info2(device, &r, 0u, 3u, three, each) != &r || r.size != 65536ull + 131072ull + 131072ull ||
        r.alignment != 65536ull) {
        return 0x808u;
    }
    if (each[0].offset != 0ull || each[0].size != 16384ull || each[0].alignment != 4096ull ||
        each[1].offset != 65536ull || each[1].size != 131072ull || each[2].offset != 196608ull ||
        each[2].size != 131072ull) {
        return 0x809u;
    }

    /* Unified, cache-coherent memory: upload is write-back in L0, default not CPU-visible. */
    if (custom(device, &p, 0u, 2u) != &p || p.type != 4u || p.cpu_page != 3u || p.pool != 1u || p.creation_nodes != 1u ||
        p.visible_nodes != 1u) {
        return 0x80Au;
    }
    if (custom(device, &p, 1u, 1u) != &p || p.cpu_page != 1u || p.pool != 1u) {
        return 0x80Bu;
    }
    return 0u;
}

DWORD __stdcall ConsoleLayoutEntry(void) {
    static const unsigned int kParameters[16] = {0x00020004u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    void* device = NULL;
    DWORD r;
    PZ_HRESULT hr;

    if (XGameRuntimeInitialize() != 0) {
        return 0x800u;
    }
    hr = D3D12XboxCreateDevice(NULL, kParameters, &IID_ID3D12Device, &device);
    if (hr < 0 || device == NULL) {
        XGameRuntimeUninitialize();
        return device == NULL ? 0x600Eu : 0x80Fu;
    }
    r = CheckLayouts(device);
    if (((RefFn)PZ_SLOT(device, 0x10))(device) != 0u && r == 0u) {
        r = 0x80Eu;
    }
    XGameRuntimeUninitialize();
    return r;
}
