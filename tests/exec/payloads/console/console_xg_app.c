// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console texture library guest: xg_xs.dll called the way title code calls it (export names,
 * argument layouts, the texture computer's slots and the layout structure it fills, as ReVIctory reads them:
 * GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/xg.rs; the expected sizes are the ones
 * its tests check, computed with AMD's addrlib). Written for Project Zero; freestanding (no C runtime, zero
 * Project Zero headers).
 *
 * Steps: the module loaded by name is the one the imports came from; the swizzle modes the library suggests;
 * a 256x256 BC7 texture in the 64 KiB display mode (full chain): its layout, size, alignment, mip offsets,
 * every mip copied into its tiled memory and back unchanged, its 64 KiB tiling; an element offset of a
 * linear texture; and what is refused and recorded: a copy in a pipe / bank XOR mode, a computer method
 * titles are not known to call, the 64 KiB standard swizzle layout.
 *
 * Exit code: 0 when every answer was the expected one; else 0x9xx naming the step that failed.
 */
#include <windows.h>

typedef struct XgDesc { /* D3D12_RESOURCE_DESC */
    unsigned int dimension;
    unsigned long long alignment;
    unsigned long long width;
    unsigned int height;
    unsigned short depth_or_array;
    unsigned short mips;
    unsigned int format, sample_count, sample_quality, layout, flags;
} XgDesc;

typedef struct XgMip {
    unsigned long long size, offset, slice_size;
    unsigned int pitch_texels, pitch_bytes, alignment;
    unsigned int padded[3];
    unsigned int elements[2];
    unsigned int texels[2];
    unsigned int depth_or_array, samples, swizzle;
    unsigned long long bank_rotation[2];
    unsigned int slice_depth, in_tail, tail_position;
} XgMip;
typedef struct XgPlane {
    unsigned int usage;
    unsigned long long size, slice_size, offset, alignment;
    unsigned int element_bytes, standard_mips, tail_mips;
    XgMip mips[15];
} XgPlane;
typedef struct XgLayout {
    unsigned long long size, alignment;
    unsigned int mips, planes;
    XgPlane plane[4];
    unsigned int dimension;
} XgLayout;
typedef struct XgPacked {
    unsigned char standard, packed;
    unsigned int tiles, start;
} XgPacked;
typedef struct XgTiling {
    unsigned int width;
    unsigned short height, depth;
    unsigned int start;
} XgTiling;

typedef long HR;
__declspec(dllimport) HR __stdcall XGCreateTextureComputer(const XgDesc* desc, void** out);
__declspec(dllimport) HR __stdcall XGSuggestSwizzleMode(const XgDesc* desc, unsigned int flags, unsigned int* out);

typedef unsigned long(__stdcall* RefFn)(void* self);
typedef HR(__stdcall* LayoutFn)(void* self, XgLayout* out);
typedef unsigned long long(__stdcall* BytesFn)(void* self);
typedef unsigned long long(__stdcall* MipOffsetFn)(void* self, unsigned int plane, unsigned int mip);
typedef unsigned long long(__stdcall* ElementFn)(void* self, unsigned int plane, unsigned int mip, unsigned long long x,
                                                 unsigned int y, unsigned int z, unsigned int sample, unsigned int* bit);
typedef HR(__stdcall* UnusedFn)(void* self);
typedef HR(__stdcall* IntoFn)(void* self, unsigned char* tiled, unsigned int plane, unsigned int subresource,
                              const unsigned char* linear, unsigned int row, unsigned int depth);
typedef HR(__stdcall* FromFn)(void* self, unsigned char* linear, unsigned int plane, unsigned int subresource,
                              unsigned int sample, const unsigned char* tiled, unsigned int row, unsigned int depth);
typedef HR(__stdcall* TilingFn)(void* self, unsigned int* tiles, XgPacked* packed, unsigned int* shape,
                                unsigned int* count, unsigned int first, XgTiling* out);
typedef BOOL(__stdcall* TiledFn)(void* self);

#define PZ_SLOT(object, offset) ((*(void* const* const*)(object))[(offset) / 8u])
#define PZ_E_NOTIMPL ((HR)0x80004001L)
#define PZ_E_INVALIDARG ((HR)0x80070057L)

static XgDesc Desc2d(unsigned long long width, unsigned int height, unsigned short mips, unsigned int format,
                     unsigned int layout, unsigned int flags) {
    XgDesc d;
    d.dimension = 3u;
    d.alignment = 0ull;
    d.width = width;
    d.height = height;
    d.depth_or_array = 1u;
    d.mips = mips;
    d.format = format;
    d.sample_count = 1u;
    d.sample_quality = 0u;
    d.layout = layout;
    d.flags = flags;
    return d;
}

static unsigned char Pattern(unsigned int i, unsigned int seed) {
    unsigned int x = i * 2654435761u ^ seed;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    return (unsigned char)(x >> 8);
}

static DWORD Suggestions(void) {
    XgDesc d = Desc2d(256u, 256u, 1u, 98u, 0u, 0u);
    unsigned int out = 0u;
    if (XGSuggestSwizzleMode(&d, 0u, &out) != 0 || out != 0x105u) {
        return 0x902u;
    }
    d.flags = 1u; /* render target: 64 KiB render XOR */
    if (XGSuggestSwizzleMode(&d, 0u, &out) != 0 || out != 0x11bu) {
        return 0x903u;
    }
    d.flags = 2u; /* depth: 64 KiB depth XOR */
    if (XGSuggestSwizzleMode(&d, 0u, &out) != 0 || out != 0x118u) {
        return 0x904u;
    }
    d.dimension = 2u; /* 1D: linear, whatever its use */
    if (XGSuggestSwizzleMode(&d, 0u, &out) != 0 || out != 0x100u) {
        return 0x905u;
    }
    if (XGSuggestSwizzleMode(&d, 0u, NULL) != PZ_E_INVALIDARG) {
        return 0x906u;
    }
    return 0u;
}

static DWORD Bc7(unsigned char* tiled, unsigned char* rows, unsigned char* back) {
    const XgDesc d = Desc2d(256u, 256u, 0u, 98u, 0x10au, 0u);
    void* c = NULL;
    static XgLayout l; /* 7 KiB: kept off the stack */
    const XgPlane* p;
    unsigned int tiles = 0u;
    unsigned int shape[3] = {0u, 0u, 0u};
    unsigned int n = 4u;
    XgPacked packed;
    XgTiling subs[4];
    unsigned int mip;
    unsigned int i;
    DWORD r = 0u;

    if (XGCreateTextureComputer(&d, &c) != 0 || c == NULL) {
        return 0x910u;
    }
    if (((LayoutFn)PZ_SLOT(c, 0x10))(c, &l) != 0 || l.size != 131072ull || l.alignment != 65536ull || l.mips != 9u ||
        l.planes != 1u || l.dimension != 3u) {
        r = 0x911u;
        goto done;
    }
    p = &l.plane[0];
    if (p->usage != 1u || p->standard_mips != 1u || p->tail_mips != 8u || p->element_bytes != 16u ||
        p->mips[0].offset != 65536ull || p->mips[0].pitch_bytes != 1024u || p->mips[0].swizzle != 10u ||
        p->mips[1].offset != 32768ull || p->mips[1].in_tail != 1u || p->mips[1].swizzle != 2u) {
        r = 0x912u;
        goto done;
    }
    if (((BytesFn)PZ_SLOT(c, 0x18))(c) != 131072ull || ((BytesFn)PZ_SLOT(c, 0x20))(c) != 65536ull ||
        ((MipOffsetFn)PZ_SLOT(c, 0x28))(c, 0u, 0u) != 65536ull || ((MipOffsetFn)PZ_SLOT(c, 0x28))(c, 0u, 1u) != 32768ull ||
        ((MipOffsetFn)PZ_SLOT(c, 0x28))(c, 1u, 0u) != 0ull || ((TiledFn)PZ_SLOT(c, 0x60))(c)) {
        r = 0x913u;
        goto done;
    }
    /* Every mip into the tiled memory and back. */
    for (mip = 0u; mip < 9u; ++mip) {
        const unsigned int row = p->mips[mip].elements[0] * 16u;
        const unsigned int bytes = row * p->mips[mip].elements[1];
        for (i = 0u; i < bytes; ++i) {
            rows[i] = Pattern(i, mip);
            back[i] = 0u;
        }
        if (((IntoFn)PZ_SLOT(c, 0x40))(c, tiled, 0u, mip, rows, row, 0u) != 0 ||
            ((FromFn)PZ_SLOT(c, 0x48))(c, back, 0u, mip, 0u, tiled, row, 0u) != 0) {
            r = 0x914u;
            goto done;
        }
        for (i = 0u; i < bytes; ++i) {
            if (back[i] != rows[i]) {
                r = 0x915u;
                goto done;
            }
        }
    }
    /* Mip 0's first element is the first byte of its 64 KiB block (BC7 block (0, 0) of mip 0). */
    if (tiled[65536u] != Pattern(0u, 0u) || tiled[65536u + 15u] != Pattern(15u, 0u)) {
        r = 0x916u;
        goto done;
    }
    /* The 64 KiB tiling: one tile for the tail, one for mip 0. */
    if (((TilingFn)PZ_SLOT(c, 0x50))(c, &tiles, &packed, shape, &n, 0u, subs) != 0 || tiles != 2u ||
        packed.standard != 1u || packed.packed != 8u || packed.tiles != 1u || shape[0] != 256u || shape[1] != 256u ||
        shape[2] != 1u || n != 1u || subs[0].start != 1u) {
        r = 0x917u;
        goto done;
    }
done:
    if (((RefFn)PZ_SLOT(c, 0x08))(c) != 0u && r == 0u) {
        r = 0x918u;
    }
    return r;
}

static DWORD Others(unsigned char* tiled, unsigned char* rows) {
    XgDesc d = Desc2d(128u, 4u, 1u, 11u, 0x100u, 0u); /* R16G16B16A16 (8 bytes), linear */
    void* c = NULL;
    unsigned int bit = 7u;

    if (XGCreateTextureComputer(&d, &c) != 0) {
        return 0x920u;
    }
    /* Rows of 1 KiB: element (3, 1) at (128 + 3) * 8; outside: 0. */
    if (((ElementFn)PZ_SLOT(c, 0x30))(c, 0u, 0u, 3ull, 1u, 0u, 0u, &bit) != (128u + 3u) * 8u || bit != 0u ||
        ((ElementFn)PZ_SLOT(c, 0x30))(c, 0u, 0u, 128ull, 0u, 0u, 0u, NULL) != 0ull) {
        return 0x921u;
    }
    /* A method titles are not known to call: refused, recorded. */
    if (((UnusedFn)PZ_SLOT(c, 0x38))(c) != PZ_E_NOTIMPL) {
        return 0x922u;
    }
    (void)((RefFn)PZ_SLOT(c, 0x08))(c);

    /* A reserved (tiled) resource: 64 KiB display, and the computer says it is tiled. */
    d = Desc2d(256u, 256u, 1u, 28u, 2u, 0u);
    if (XGCreateTextureComputer(&d, &c) != 0 || !((TiledFn)PZ_SLOT(c, 0x60))(c)) {
        return 0x923u;
    }
    (void)((RefFn)PZ_SLOT(c, 0x08))(c);

    /* A render target in the 64 KiB render XOR mode: its layout is there, a copy into it is not. */
    d = Desc2d(64u, 64u, 1u, 28u, 0x11bu, 1u);
    if (XGCreateTextureComputer(&d, &c) != 0 || ((BytesFn)PZ_SLOT(c, 0x18))(c) != 65536ull) {
        return 0x924u;
    }
    if (((IntoFn)PZ_SLOT(c, 0x40))(c, tiled, 0u, 0u, rows, 256u, 0u) != PZ_E_NOTIMPL) {
        return 0x925u;
    }
    (void)((RefFn)PZ_SLOT(c, 0x08))(c);

    /* 64 KiB standard swizzle (layout 3) has no console layout: the library's failure, recorded. */
    d = Desc2d(64u, 64u, 1u, 28u, 3u, 0u);
    c = (void*)(ULONG_PTR)1u;
    if (XGCreateTextureComputer(&d, &c) != PZ_E_INVALIDARG || c != NULL) {
        return 0x926u;
    }
    return 0u;
}

DWORD __stdcall ConsoleXgEntry(void) {
    unsigned char* tiled;
    unsigned char* rows;
    unsigned char* back;
    HMODULE xg;
    DWORD r;

    xg = LoadLibraryW(L"xg_xs.dll");
    if (xg == NULL || GetProcAddress(xg, "XGCreateTextureComputer") != (FARPROC)XGCreateTextureComputer ||
        GetProcAddress(xg, "XGSuggestSwizzleMode") != (FARPROC)XGSuggestSwizzleMode || !FreeLibrary(xg)) {
        return 0x901u;
    }
    r = Suggestions();
    if (r != 0u) {
        return r;
    }
    tiled = (unsigned char*)VirtualAlloc(NULL, 3u * 131072u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (tiled == NULL) {
        return 0x907u;
    }
    rows = tiled + 131072u;
    back = rows + 131072u;
    r = Bc7(tiled, rows, back);
    if (r == 0u) {
        r = Others(tiled, rows);
    }
    (void)VirtualFree(tiled, 0, MEM_RELEASE);
    return r;
}
