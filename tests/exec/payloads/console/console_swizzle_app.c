// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 / ADR-064 diagnostic swizzle guest: textures in the pipe / bank XOR swizzle modes, which the console
 * runtime addresses only with explicitly supplied DIAGNOSTIC parameters (ConsoleRuntimeConfig::diagnostic_swizzle;
 * never a console's configuration). Written for Project Zero; freestanding (no C runtime, zero Project Zero
 * headers), calling the console graphics objects through their function tables like the other console guests
 * (console_guest_common.h). No shaders: the image is drawn with clears.
 *
 * Steps:
 *   1. xg_xs.dll texture computers in three XOR modes - a 64x64 RGBA8 render target of the default layout (64 KiB
 *      R_X), a 100x60 RGBA8 texture with its full chain in 4 KiB S_X (layout 0x115; its small mips in the tail) and a
 *      64x64 D32_FLOAT depth target of the default layout (64 KiB Z_X): every mip copied into tiled memory (0x40) and
 *      back (0x48) unchanged. The render target's tiling differs from the 64 KiB display mode's (0x10a) tiling of
 *      the same rows. With the parameters off the first copy is refused (E_NOTIMPL) and the guest goes on to step 2
 *      to show what happens without them. A 4 KiB copy refused while the 64 KiB ones work (a base XOR outside the
 *      4 KiB mode's mask) is noted and the rest goes on.
 *   2. a render target of the default layout in the guest's own memory (device 0x428), its memory filled with a
 *      sentinel first: cleared whole, then every row cleared in a colour of its own and every odd column in one of
 *      its own (ClearRenderTargetView with rectangles), run and waited for. The CPU then reads the memory: with the
 *      parameters it holds exactly the texture computer's tiling of that image (step 1's render target computer; the
 *      sentinel where the image does not reach) and not the display mode's tiling of it; without them it still
 *      holds the sentinel (the target's contents stay on the host).
 *
 * Exit code: 0 with the parameters when every step worked; 0x6A01 the same, except that the 4 KiB S_X copies were
 * refused (E_NOTIMPL); 0x6A0F without the parameters when the XOR copies were refused and the target's memory kept
 * the sentinel; 0x600E when the device was refused cleanly (no hardware D3D12 adapter); else 0x7xx naming the step
 * that failed (see the returns below).
 */
#include "console_guest_common.h"

typedef struct ResourceDesc1 {
    ProbeResourceDesc desc;
    unsigned int mip_region[3];
} ResourceDesc1;
typedef PZ_HRESULT(__stdcall* AtAddressFn)(void* self, unsigned long long address, const ResourceDesc1* desc,
                                           unsigned int layout, const void* clear, const GUID* iid, void** out);
typedef PZ_HRESULT(__stdcall* XgIntoFn)(void* self, unsigned char* tiled, unsigned int plane, unsigned int subresource,
                                        const unsigned char* linear, unsigned int row, unsigned int depth);
typedef PZ_HRESULT(__stdcall* XgFromFn)(void* self, unsigned char* linear, unsigned int plane, unsigned int subresource,
                                        unsigned int sample, const unsigned char* tiled, unsigned int row,
                                        unsigned int depth);
typedef unsigned long long(__stdcall* XgSizeFn)(void* self);
__declspec(dllimport) PZ_HRESULT __stdcall XGCreateTextureComputer(const ProbeResourceDesc* desc, void** out);

#define PZ_E_NOTIMPL ((PZ_HRESULT)0x80004001L)
#define PZ_SENTINEL 0xCDu
#define PZ_SIDE 64u
#define PZ_ROW_BYTES (PZ_SIDE * 4u)
#define PZ_RT_STATE 0x4u
#define PZ_SRV_STATE 0x80u

/* The render target of the default layout (0: the 64 KiB render XOR mode), the same rows in the 64 KiB display
 * mode, the 4 KiB S_X texture with its full chain, the depth target of the default layout (64 KiB Z_X). */
static const ResourceDesc1 kTarget = {{3u, 0ull, PZ_SIDE, PZ_SIDE, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u}, {0u, 0u, 0u}};
static const ProbeResourceDesc kDisplay = {3u, 0ull, PZ_SIDE, PZ_SIDE, 1u, 1u, 28u, 1u, 0u, 0x10au, 0x1u};
static const ProbeResourceDesc kStandardX = {3u, 0ull, 100ull, 60u, 1u, 0u, 28u, 1u, 0u, 0x115u, 0u};
static const ProbeResourceDesc kDepth = {3u, 0ull, PZ_SIDE, PZ_SIDE, 1u, 1u, 40u, 1u, 0u, 0u, 0x2u};

static unsigned char* Alloc(unsigned long long size) {
    return (unsigned char*)VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

/* `value` in every byte (volatile: no C runtime fill). */
static void Fill(unsigned char* p, unsigned long long n, unsigned char value) {
    volatile unsigned char* v = p;
    unsigned long long i;
    for (i = 0ull; i < n; ++i) {
        v[i] = value;
    }
}

static int SameBytes(const unsigned char* a, const unsigned char* b, unsigned long long n) {
    unsigned long long i;
    for (i = 0ull; i < n; ++i) {
        if (((const volatile unsigned char*)a)[i] != ((const volatile unsigned char*)b)[i]) {
            return 0;
        }
    }
    return 1;
}

/* The byte at index `i` of a pattern: no period a copy at the wrong offset could hide behind. */
static unsigned char Pattern(unsigned int i, unsigned int seed) {
    unsigned int x = i * 2654435761u ^ seed;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    return (unsigned char)(x >> 8);
}

/* Every mip of `desc` (one slice, 4-byte elements) copied into tiled memory and back. 0; 1 when the first copy was
 * refused with E_NOTIMPL (nothing addressable); else `failed` + a step. */
static DWORD RoundTrip(const ProbeResourceDesc* desc, unsigned int seed, DWORD failed) {
    void* computer = NULL;
    unsigned long long size;
    unsigned char* tiled;
    unsigned char* in;
    unsigned char* out;
    unsigned int mips = desc->mips;
    unsigned int mip;
    unsigned int i;
    DWORD r = 0u;
    PZ_HRESULT hr;

    if (XGCreateTextureComputer(desc, &computer) != 0 || computer == NULL) {
        return failed;
    }
    if (mips == 0u) {
        unsigned int side = desc->width > desc->height ? (unsigned int)desc->width : desc->height;
        while (side != 0u) {
            ++mips;
            side >>= 1u;
        }
    }
    size = ((XgSizeFn)PZ_SLOT(computer, 0x18))(computer);
    tiled = Alloc(size);
    in = Alloc(2u * (unsigned long long)desc->width * 4u * desc->height);
    if (size == 0ull || tiled == NULL || in == NULL) {
        (void)((RefFn)PZ_SLOT(computer, 0x08))(computer);
        return failed + 1u;
    }
    out = in + (unsigned long long)desc->width * 4u * desc->height;
    Fill(tiled, size, (unsigned char)PZ_SENTINEL);
    for (mip = 0u; mip < mips && r == 0u; ++mip) {
        const unsigned int w = (unsigned int)(desc->width >> mip) != 0u ? (unsigned int)(desc->width >> mip) : 1u;
        const unsigned int h = (desc->height >> mip) != 0u ? desc->height >> mip : 1u;
        const unsigned int bytes = w * h * 4u;
        for (i = 0u; i < bytes; ++i) {
            in[i] = Pattern(i, seed + mip);
        }
        Fill(out, bytes, 0u);
        hr = ((XgIntoFn)PZ_SLOT(computer, 0x40))(computer, tiled, 0u, mip, in, w * 4u, 0u);
        if (hr == PZ_E_NOTIMPL && mip == 0u) {
            r = 1u;
            break;
        }
        if (hr != 0 || ((XgFromFn)PZ_SLOT(computer, 0x48))(computer, out, 0u, mip, 0u, tiled, w * 4u, 0u) != 0) {
            r = failed + 2u;
            break;
        }
        if (!SameBytes(in, out, bytes)) {
            r = failed + 3u;
        }
    }
    (void)VirtualFree(in, 0u, MEM_RELEASE);
    (void)VirtualFree(tiled, 0u, MEM_RELEASE);
    (void)((RefFn)PZ_SLOT(computer, 0x08))(computer);
    return r;
}

/* The image step 2 draws: row y in (4y, 255 - 4y, 0x40, 0xff), every odd column x in (0x80, 4x, 255 - 4x, 0x7f). */
static void RowColour(unsigned int y, unsigned char* c) {
    c[0] = (unsigned char)(4u * y);
    c[1] = (unsigned char)(255u - 4u * y);
    c[2] = 0x40u;
    c[3] = 0xffu;
}
static void ColumnColour(unsigned int x, unsigned char* c) {
    c[0] = 0x80u;
    c[1] = (unsigned char)(4u * x);
    c[2] = (unsigned char)(255u - 4u * x);
    c[3] = 0x7fu;
}
static void ImageRows(unsigned char* rows) {
    unsigned int x;
    unsigned int y;
    for (y = 0u; y < PZ_SIDE; ++y) {
        for (x = 0u; x < PZ_SIDE; ++x) {
            if ((x & 1u) != 0u) {
                ColumnColour(x, rows + y * PZ_ROW_BYTES + x * 4u);
            } else {
                RowColour(y, rows + y * PZ_ROW_BYTES + x * 4u);
            }
        }
    }
}
static void AsFloats(const unsigned char* c, float* f) {
    unsigned int i;
    for (i = 0u; i < 4u; ++i) {
        f[i] = (float)c[i] / 255.0f;
    }
}

/* `rows` tiled by the computer of `desc` into `tiled` (`size` bytes, the sentinel elsewhere); 0 or `failed`. */
static DWORD Tiled(const ProbeResourceDesc* desc, unsigned char* tiled, unsigned long long size,
                   const unsigned char* rows, DWORD failed) {
    void* computer = NULL;
    PZ_HRESULT hr;
    if (XGCreateTextureComputer(desc, &computer) != 0 || computer == NULL) {
        return failed;
    }
    if (((XgSizeFn)PZ_SLOT(computer, 0x18))(computer) > size) {
        (void)((RefFn)PZ_SLOT(computer, 0x08))(computer);
        return failed;
    }
    Fill(tiled, size, (unsigned char)PZ_SENTINEL);
    hr = ((XgIntoFn)PZ_SLOT(computer, 0x40))(computer, tiled, 0u, 0u, rows, PZ_ROW_BYTES, 0u);
    (void)((RefFn)PZ_SLOT(computer, 0x08))(computer);
    return hr != 0 ? failed : 0u;
}

typedef struct SwizzleObjects {
    void* fence;
    void* queue;
    void* allocator;
    void* list;
    void* target;
    void* rtv_heap;
} SwizzleObjects;
static SwizzleObjects g_objects;

static void Transition(void* list, void* resource, unsigned int before, unsigned int after) {
    ProbeBarrier b;
    b.type = 0u;
    b.flags = 0u;
    b.resource = resource;
    b.subresource = 0xffffffffu;
    b.before = before;
    b.after = after;
    (void)((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, &b);
}

/* 2. The render target in the guest's own memory, drawn with clears and read by the CPU (0x710-0x71F). `addressable` 1 when
 * step 1 found the XOR layouts addressable. */
static DWORD DrawIntoTitleTarget(void* device, int addressable) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
    static const ProbeClearValue kClear = {28u, {0.0f, 0.0f, 0.0f, 0.0f}};
    AtAddressFn at_address = (AtAddressFn)PZ_SLOT(device, 0x428);
    SwizzleObjects* o = &g_objects;
    void* computer = NULL;
    unsigned long long size;
    unsigned long long rtv;
    unsigned char* target;
    unsigned char* expected;
    unsigned char* rows;
    unsigned char colour[4];
    float value[4];
    ProbeRect rect;
    unsigned int i;

    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &o->fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &o->queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &o->allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, o->allocator, NULL, &kIidGraphicsCommandList, &o->list) != 0) {
        return 0x710u;
    }
    if (XGCreateTextureComputer(&kTarget.desc, &computer) != 0 || computer == NULL) {
        return 0x711u;
    }
    size = ((XgSizeFn)PZ_SLOT(computer, 0x18))(computer);
    (void)((RefFn)PZ_SLOT(computer, 0x08))(computer);
    target = Alloc(size);
    expected = Alloc(size + PZ_SIDE * PZ_ROW_BYTES);
    if (size == 0ull || target == NULL || expected == NULL) {
        return 0x712u;
    }
    rows = expected + size;
    Fill(target, size, (unsigned char)PZ_SENTINEL);
    if (at_address(device, (unsigned long long)(ULONG_PTR)target, &kTarget, 0u, &kClear, &kIidResource, &o->target) != 0 ||
        ((CreateHeapFn)PZ_SLOT(device, 0x70))(device, &kRtvHeap, &kIidDescriptorHeap, &o->rtv_heap) != 0) {
        return 0x713u;
    }
    rtv = ((AddressFn)PZ_SLOT(o->rtv_heap, 0x48))(o->rtv_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->target, NULL, rtv);

    /* The image: cleared whole, every row in its colour, every odd column in its colour. */
    Transition(o->list, o->target, 0u /* common */, PZ_RT_STATE);
    RowColour(0u, colour);
    AsFloats(colour, value);
    ((ClearRtvFn)PZ_SLOT(o->list, 0x1a0))(o->list, rtv, value, 0u, NULL);
    for (i = 0u; i < PZ_SIDE; ++i) {
        RowColour(i, colour);
        AsFloats(colour, value);
        rect.left = 0;
        rect.top = (long)i;
        rect.right = (long)PZ_SIDE;
        rect.bottom = (long)i + 1;
        ((ClearRtvFn)PZ_SLOT(o->list, 0x1a0))(o->list, rtv, value, 1u, &rect);
    }
    for (i = 1u; i < PZ_SIDE; i += 2u) {
        ColumnColour(i, colour);
        AsFloats(colour, value);
        rect.left = (long)i;
        rect.top = 0;
        rect.right = (long)i + 1;
        rect.bottom = (long)PZ_SIDE;
        ((ClearRtvFn)PZ_SLOT(o->list, 0x1a0))(o->list, rtv, value, 1u, &rect);
    }
    Transition(o->list, o->target, PZ_RT_STATE, PZ_SRV_STATE);
    if (((MethodFn)PZ_SLOT(o->list, 0x48))(o->list) != 0) {
        return 0x714u;
    }
    if (RunAndWait(o->queue, o->list, o->fence, 1ull) != 0u || ((FenceValueFn)PZ_SLOT(o->fence, 0x40))(o->fence) < 1ull) {
        return 0x715u;
    }

    /* The CPU reads the target's memory. */
    if (!addressable) {
        Fill(expected, size, (unsigned char)PZ_SENTINEL);
        return SameBytes(target, expected, size) ? 0x6A0Fu : 0x716u;
    }
    ImageRows(rows);
    if (Tiled(&kTarget.desc, expected, size, rows, 0x717u) != 0u) {
        return 0x717u;
    }
    if (!SameBytes(target, expected, size)) {
        return 0x718u;
    }
    /* Not the display mode's tiling of the same rows: the readback placed the elements by the XOR addresses. */
    if (Tiled(&kDisplay, expected, size, rows, 0x719u) != 0u) {
        return 0x719u;
    }
    if (SameBytes(target, expected, size)) {
        return 0x71Au;
    }
    return 0u;
}

/* Releases (0x10) `object` if it is there; 0 if that was the last reference (or there was none). */
static unsigned long ReleaseObject(void* object) {
    return object != NULL ? ((RefFn)PZ_SLOT(object, 0x10))(object) : 0u;
}

static DWORD ReleaseObjects(void) {
    SwizzleObjects* o = &g_objects;
    return ReleaseObject(o->list) != 0u || ReleaseObject(o->allocator) != 0u || ReleaseObject(o->queue) != 0u ||
                   ReleaseObject(o->fence) != 0u || ReleaseObject(o->target) != 0u || ReleaseObject(o->rtv_heap) != 0u
               ? 0x71Fu
               : 0u;
}

DWORD __stdcall ConsoleSwizzleEntry(void) {
    /* The creation parameters begin with the interface version (2.4), as in the other console guests. */
    static const unsigned int kParameters[16] = {0x00020004u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    void* device = NULL;
    DWORD target;
    DWORD standard;
    DWORD released;
    DWORD r;
    int addressable;
    PZ_HRESULT hr;
    ProbeVirtualMemory virtual_memory;

    /* 1. Texture computers in three XOR modes (0x700-0x70F). */
    r = RoundTrip(&kTarget.desc, 0x11u, 0x700u);
    if (r > 1u) {
        return r;
    }
    addressable = r == 0u;
    if (addressable) {
        /* The render target's tiling is not the display mode's (checked on a whole image in step 2 as well). */
        unsigned char* rows = Alloc(PZ_SIDE * PZ_ROW_BYTES + 2u * 65536u);
        if (rows == NULL) {
            return 0x704u;
        }
        ImageRows(rows);
        if (Tiled(&kTarget.desc, rows + PZ_SIDE * PZ_ROW_BYTES, 65536u, rows, 0x705u) != 0u ||
            Tiled(&kDisplay, rows + PZ_SIDE * PZ_ROW_BYTES + 65536u, 65536u, rows, 0x705u) != 0u) {
            return 0x705u;
        }
        if (SameBytes(rows + PZ_SIDE * PZ_ROW_BYTES, rows + PZ_SIDE * PZ_ROW_BYTES + 65536u, 65536u)) {
            return 0x706u;
        }
        (void)VirtualFree(rows, 0u, MEM_RELEASE);
        r = RoundTrip(&kDepth, 0x33u, 0x708u);
        if (r != 0u) {
            return r == 1u ? 0x70Bu : r;
        }
    }
    standard = RoundTrip(&kStandardX, 0x22u, 0x70Cu);
    if (standard > 1u || (!addressable && standard != 1u)) {
        return standard > 1u ? standard : 0x70Fu;
    }

    /* 2. The render target in the guest's own memory. */
    if (XGameRuntimeInitialize() != 0) {
        return 0x701u;
    }
    virtual_memory.flags = 0u;
    virtual_memory.page_table_pages = 7u;
    virtual_memory.preserved_bytes = 0u;
    virtual_memory.lowest = 0ull;
    virtual_memory.highest = 0ull;
    if (D3D12ConfigureVirtualMemoryX(&virtual_memory) != 0) {
        return 0x702u;
    }
    hr = D3D12XboxCreateDevice(NULL, kParameters, &IID_ID3D12Device, &device);
    if (hr < 0 || device == NULL) {
        XGameRuntimeUninitialize();
        return device == NULL ? 0x600Eu : 0x703u;
    }
    target = DrawIntoTitleTarget(device, addressable);
    released = ReleaseObjects();
    if (((RefFn)PZ_SLOT(device, 0x10))(device) != 0u && released == 0u) {
        released = 0x71Fu;
    }
    XGameRuntimeUninitialize();
    if (target == 0u && released == 0u && standard == 1u) {
        return 0x6A01u;
    }
    return target != 0u ? target : released;
}
