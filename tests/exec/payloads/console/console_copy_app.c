// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console copy guest: memory the CPU writes reaches the GPU, and memory the GPU writes reaches
 * the CPU, through the console device's upload and readback heaps. Written for Project Zero; freestanding
 * (no C runtime, zero Project Zero headers), calling the console graphics objects through their function
 * tables like the other console guests (console_guest_common.h).
 *
 * Submissions on one direct queue (step 9 adds two more queues), each waited for with the queue's fence signal,
 * then every byte the GPU wrote is compared on the CPU:
 *   1. committed buffers: an upload buffer (64 KiB of a known pattern, written through its mapping) is
 *      copied into a default-heap buffer (CopyBufferRegion 0x78), which goes to copy source (0xd0) and is
 *      copied whole into a readback buffer (CopyResource 0x88) and in part, at other offsets, into a
 *      second readback buffer whose other bytes keep the guest's sentinel. The default-heap buffer has no
 *      CPU memory: its Map is refused (E_NOTIMPL, recorded) and hands out no pointer.
 *   2. a texture round trip: an upload buffer laid out at the texture's copyable footprint
 *      (GetCopyableFootprints 0x130; 60 texels a row, so rows are padded to 256 bytes) is copied into a
 *      60x40 RGBA8 default-heap texture and from there into a readback buffer at the same footprint
 *      (CopyTextureRegion 0x80, placed footprint and subresource index locations).
 *   3. placed buffers in heaps the guest makes (CreateHeap 0xe0, buffers only): a buffer placed in an
 *      upload heap (mapped, written) is copied into a default-heap buffer and from there into a buffer
 *      placed in a readback heap (CreatePlacedResource 0xe8), read through its mapping.
 *   4. buffers over the guest's own memory (device 0x428, a resource at an address the title mapped): one
 *      64 KiB into a VirtualAlloc allocation, written by the CPU, is copied by the GPU into a default-heap
 *      buffer and from there into a second one 128 KiB in, so the GPU reads and writes the title's bytes;
 *      both answer their address as GPU address and mapping. Views of that memory without a resource
 *      (0x230 / 0x238: a structured shader resource view and a raw unordered access view, and a shader
 *      resource view of a texture placed there) are made; a buffer 256 bytes past a 64 KiB boundary of the
 *      allocation answers its own address and is copied whole by the GPU (CopyResource) into the second
 *      buffer; a render target texture there is made (its contents on the host alone, a recorded limit) and released.
 *   5. a texture in the guest's own memory (device 0x428): a 128x128 RGBA8 texture with two mips in the
 *      64 KiB display layout, its texels written into a VirtualAlloc allocation by xg_xs.dll's texture
 *      computer (CopyIntoSubresource 0x40) the way titles write theirs, is copied by the GPU, both mips,
 *      into a readback buffer at its copyable footprint; then the guest writes other texels into the same
 *      memory and the next copy carries those (the runtime brings the memory over when it changed).
 *   6. that texture sampled (built with the probe's shaders only): the guest writes other texels again, makes a
 *      placed shader resource view (0x230) of its second mip alone by address, and draws a 64x64 target
 *      whose every pixel is one texel of that mip (vs_main / ps_texture of console_probe_shaders.hlsl, point
 *      sampler); every byte of the target read back is compared with the texel the guest wrote.
 *   7. a render target in the guest's own memory in the 64 KiB display layout (device 0x428, layout 2): step 6's
 *      draw renders into it; the CPU reads the draw's pixels in its memory, tiled as the console lays them out
 *      (compared with the texture computer's tiling of the expected rows); the CPU writes other texels there, a
 *      draw samples it through a view made by address (0x230) and every pixel read back carries them; reading
 *      the memory again gives what the CPU wrote.
 *   8. the title's memory as the runtime observes it: a texture in XMemVirtualAlloc memory uploaded once, not again
 *      while unchanged, once after a CPU write; a physical page as a render target read through a second view
 *      mapped while the GPU owns it; the title's VirtualQuery / VirtualProtect of a GPU-owned target; a file read
 *      into a GPU-owned target (see ObservedTitleMemory).
 *   9. a second direct queue and a copy queue: targets in the guest's memory filled by copies with no barrier (implicit
 *      promotion; a copy queue's decay), one sampled on the second queue while that queue is held behind a wait for a
 *      CPU signal and the CPU reads it (see TwoQueuesAndImplicitStates).
 *  10. queues made and released (their coherency domains come back) and more queues live at once than the coherency
 *      has domains for (see QueuesComeAndGo).
 *
 * Exit code: 0 when every step worked; 0x600E when the device was refused cleanly (as on a machine without
 * a hardware D3D12 adapter); else 0x3xx naming the step that failed (see the returns below).
 */
#include "console_guest_common.h"

typedef void(__stdcall* CopyResourceFn)(void* self, void* dst, void* src);

#define PZ_BIG_BYTES 65536u
#define PZ_SMALL_BYTES 4096u
#define PZ_STAGING_BYTES 16384u
#define PZ_REGION_FROM 10000u /* the partial copy: 1000 bytes of the default buffer from offset 10000 ... */
#define PZ_REGION_TO 256u     /* ... to offset 256 of the second readback buffer */
#define PZ_REGION_BYTES 1000u
#define PZ_TEXTURE_WIDTH 60u
#define PZ_TEXTURE_HEIGHT 40u
#define PZ_ROW_BYTES (PZ_TEXTURE_WIDTH * 4u)
#define PZ_ROW_PITCH 256u
#define PZ_PLACED_AT 65536ull /* the placed buffers' offset in their heaps */
#define PZ_SENTINEL 0xCDu
#define PZ_PADDING 0xEEu

/* Committed buffers (row-major), the RGBA8 texture, and the guest's heaps: 128 KiB, buffers only
 * (D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS). */
static const ProbeResourceDesc kBigBuffer = {1u, 0ull, PZ_BIG_BYTES, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
static const ProbeResourceDesc kSmallBuffer = {1u, 0ull, PZ_SMALL_BYTES, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
static const ProbeResourceDesc kStagingBuffer = {1u, 0ull, PZ_STAGING_BYTES, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
static const ProbeResourceDesc kTexture = {3u, 0ull, PZ_TEXTURE_WIDTH, PZ_TEXTURE_HEIGHT, 1u, 1u, 28u, 1u, 0u, 0u, 0u};
static const ProbeMemoryHeapDesc kUploadMemory = {128ull << 10, {2u, 0u, 0u, 0u, 0u}, 0ull, 0xC0u};
static const ProbeMemoryHeapDesc kReadbackMemory = {128ull << 10, {3u, 0u, 0u, 0u, 0u}, 0ull, 0xC0u};

/* Resource states: generic read (upload), copy destination, copy source. */
#define PZ_GENERIC_READ 0xac3u
#define PZ_COPY_DEST 0x400u
#define PZ_COPY_SOURCE 0x800u

typedef struct CopyObjects {
    void* fence;
    void* queue;
    void* allocator;
    void* list;
    void* upload;          /* 1 */
    void* buffer;
    void* readback;
    void* region;
    void* staging;         /* 2 */
    void* texture;
    void* texels;
    void* upload_heap;     /* 3 */
    void* readback_heap;
    void* placed_upload;
    void* placed_readback;
    void* relay;
    void* title_in;        /* 4 */
    void* title_out;
    void* title_relay;
    void* views;
    void* title_lead;
    void* title_texture;   /* 5 */
    void* title_texels;
    void* target;          /* 6 */
    void* vertices;
    void* pixels;
    void* root;
    void* pipeline;
    void* view_heap;
    void* sampler_heap;
    void* rtv_heap;
    void* title_target;    /* 7 */
    void* title_rtv_heap;
    void* title_views;
    void* plain_texture;   /* 8 */
    void* phys_target;
    void* phys_rtv_heap;
    void* promoted;        /* 9 */
    void* promoted_rtv_heap;
    void* promoted_views;
    void* second_fence;
    void* gate;
    void* second_queue;
    void* second_allocator;
    void* second_list;
    void* decayed;
    void* copy_fence;
    void* copy_queue;
    void* copy_allocator;
    void* copy_list;
} CopyObjects;
static CopyObjects g_objects;
static unsigned long long g_fence_value;

/* The byte at index `i` of a pattern: no period a copy at the wrong offset could hide behind. */
static unsigned char Pattern(unsigned int i, unsigned int seed) {
    unsigned int x = i * 2654435761u ^ seed;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    return (unsigned char)(x >> 8);
}

/* Map (0x40) of subresource 0; null if refused. */
static unsigned char* MapBytes(void* resource) {
    void* p = NULL;
    if (((MapFn)PZ_SLOT(resource, 0x40))(resource, 0u, NULL, &p) != 0) {
        return NULL;
    }
    return (unsigned char*)p;
}

static void Unmap(void* resource) {
    ((UnmapFn)PZ_SLOT(resource, 0x48))(resource, 0u, NULL);
}

/* The guest's sentinel in every byte (volatile: written byte by byte, no C runtime fill). */
static void Fill(unsigned char* p, unsigned int n) {
    volatile unsigned char* v = p;
    unsigned int i;
    for (i = 0u; i < n; ++i) {
        v[i] = (unsigned char)PZ_SENTINEL;
    }
}

/* A whole-resource transition (0xd0). */
static void Transition(void* resource, unsigned int before, unsigned int after) {
    ProbeBarrier b;
    b.type = 0u;
    b.flags = 0u;
    b.resource = resource;
    b.subresource = 0xffffffffu;
    b.before = before;
    b.after = after;
    (void)((BarrierFn)PZ_SLOT(g_objects.list, 0xd0))(g_objects.list, 1u, &b);
}

/* Closes the list, runs it, signals the next fence value and waits for it; then the allocator and the
 * list are reset for the next submission. 0, or `closing` / `running` for the step that failed. */
static DWORD Submit(DWORD closing, DWORD running) {
    CopyObjects* o = &g_objects;
    if (((MethodFn)PZ_SLOT(o->list, 0x48))(o->list) != 0) {
        return closing;
    }
    ++g_fence_value;
    if (RunAndWait(o->queue, o->list, o->fence, g_fence_value) != 0u ||
        ((FenceValueFn)PZ_SLOT(o->fence, 0x40))(o->fence) < g_fence_value) {
        return running;
    }
    if (((MethodFn)PZ_SLOT(o->allocator, 0x40))(o->allocator) != 0 ||
        ((ListResetFn)PZ_SLOT(o->list, 0x50))(o->list, o->allocator, NULL) != 0) {
        return running;
    }
    return 0u;
}

/* 1. Committed buffers: upload -> default -> readback, whole and in part (0x304-0x30B). */
static DWORD CopyBuffers(void* device) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CopyObjects* o = &g_objects;
    const unsigned int seed = 0x1u;
    void* none = (void*)(ULONG_PTR)0x1234u;
    unsigned char* bytes;
    unsigned int i;
    DWORD r;

    if (create(device, &kUploadHeap, 0u, &kBigBuffer, PZ_GENERIC_READ, NULL, &kIidResource, &o->upload) != 0 ||
        create(device, &kDefaultHeap, 0u, &kBigBuffer, PZ_COPY_DEST, NULL, &kIidResource, &o->buffer) != 0 ||
        create(device, &kReadbackHeap, 0u, &kBigBuffer, PZ_COPY_DEST, NULL, &kIidResource, &o->readback) != 0 ||
        create(device, &kReadbackHeap, 0u, &kSmallBuffer, PZ_COPY_DEST, NULL, &kIidResource, &o->region) != 0) {
        return 0x304u;
    }
    /* The upload buffer's mapping is its GPU address (GPU addresses are CPU addresses). */
    bytes = MapBytes(o->upload);
    if (bytes == NULL || ((AddressFn)PZ_SLOT(o->upload, 0x58))(o->upload) != (unsigned long long)(ULONG_PTR)bytes) {
        return 0x305u;
    }
    for (i = 0u; i < PZ_BIG_BYTES; ++i) {
        bytes[i] = Pattern(i, seed);
    }
    Unmap(o->upload);
    /* A default-heap buffer has no CPU memory: Map is refused and hands out no pointer. */
    if (((MapFn)PZ_SLOT(o->buffer, 0x40))(o->buffer, 0u, NULL, &none) != (PZ_HRESULT)0x80004001L || none != NULL) {
        return 0x306u;
    }
    bytes = MapBytes(o->region);
    if (bytes == NULL) {
        return 0x307u;
    }
    Fill(bytes, PZ_SMALL_BYTES);
    Unmap(o->region);

    ((CopyBufferFn)PZ_SLOT(o->list, 0x78))(o->list, o->buffer, 0ull, o->upload, 0ull, PZ_BIG_BYTES);
    Transition(o->buffer, PZ_COPY_DEST, PZ_COPY_SOURCE);
    ((CopyResourceFn)PZ_SLOT(o->list, 0x88))(o->list, o->readback, o->buffer);
    ((CopyBufferFn)PZ_SLOT(o->list, 0x78))(o->list, o->region, PZ_REGION_TO, o->buffer, PZ_REGION_FROM, PZ_REGION_BYTES);
    r = Submit(0x308u, 0x309u);
    if (r != 0u) {
        return r;
    }
    /* Every byte of the whole copy. */
    bytes = MapBytes(o->readback);
    if (bytes == NULL) {
        return 0x30Au;
    }
    for (i = 0u; i < PZ_BIG_BYTES; ++i) {
        if (bytes[i] != Pattern(i, seed)) {
            return 0x30Au;
        }
    }
    Unmap(o->readback);
    /* The part: its bytes where they were sent, the sentinel before and after them. */
    bytes = MapBytes(o->region);
    if (bytes == NULL) {
        return 0x30Bu;
    }
    for (i = 0u; i < PZ_SMALL_BYTES; ++i) {
        const int inside = i >= PZ_REGION_TO && i < PZ_REGION_TO + PZ_REGION_BYTES;
        const unsigned char want = inside ? Pattern(i - PZ_REGION_TO + PZ_REGION_FROM, seed) : (unsigned char)PZ_SENTINEL;
        if (bytes[i] != want) {
            return 0x30Bu;
        }
    }
    Unmap(o->region);
    return 0u;
}

/* 2. Buffer -> texture -> buffer at the texture's copyable footprint (0x30C-0x312). */
static DWORD CopyThroughTexture(void* device) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CopyObjects* o = &g_objects;
    const unsigned int seed = 0x2u;
    ProbeFootprint footprint;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned char* bytes;
    unsigned int x;
    unsigned int y;
    DWORD r;

    /* The desktop footprint: rows pitched to 256 bytes, the last row unpadded. */
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTexture, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    if (rows != PZ_TEXTURE_HEIGHT || row_size != PZ_ROW_BYTES || footprint.offset != 0ull ||
        footprint.row_pitch != PZ_ROW_PITCH || footprint.format != 28u || footprint.width != PZ_TEXTURE_WIDTH ||
        footprint.height != PZ_TEXTURE_HEIGHT || footprint.depth != 1u ||
        total != (unsigned long long)PZ_ROW_PITCH * (PZ_TEXTURE_HEIGHT - 1u) + PZ_ROW_BYTES) {
        return 0x30Cu;
    }
    if (create(device, &kDefaultHeap, 0u, &kTexture, PZ_COPY_DEST, NULL, &kIidResource, &o->texture) != 0 ||
        create(device, &kUploadHeap, 0u, &kStagingBuffer, PZ_GENERIC_READ, NULL, &kIidResource, &o->staging) != 0 ||
        create(device, &kReadbackHeap, 0u, &kStagingBuffer, PZ_COPY_DEST, NULL, &kIidResource, &o->texels) != 0) {
        return 0x30Du;
    }
    bytes = MapBytes(o->staging);
    if (bytes == NULL) {
        return 0x30Eu;
    }
    for (y = 0u; y < PZ_TEXTURE_HEIGHT; ++y) {
        for (x = 0u; x < PZ_ROW_PITCH; ++x) {
            bytes[y * PZ_ROW_PITCH + x] = x < PZ_ROW_BYTES ? Pattern(y * PZ_ROW_BYTES + x, seed) : (unsigned char)PZ_PADDING;
        }
    }
    Unmap(o->staging);
    bytes = MapBytes(o->texels);
    if (bytes == NULL) {
        return 0x30Eu;
    }
    Fill(bytes, PZ_STAGING_BYTES);
    Unmap(o->texels);

    to.resource = o->texture;
    to.type = 0u;
    to.pad = 0u;
    to.at.offset = 0ull; /* subresource 0 */
    to.at.format = 0u;
    to.at.width = 0u;
    to.at.height = 0u;
    to.at.depth = 0u;
    to.at.row_pitch = 0u;
    from.resource = o->staging;
    from.type = 1u;
    from.pad = 0u;
    from.at = footprint;
    ((CopyTextureFn)PZ_SLOT(o->list, 0x80))(o->list, &to, 0u, 0u, 0u, &from, NULL);
    Transition(o->texture, PZ_COPY_DEST, PZ_COPY_SOURCE);
    from = to;
    to.resource = o->texels;
    to.type = 1u;
    to.at = footprint;
    ((CopyTextureFn)PZ_SLOT(o->list, 0x80))(o->list, &to, 0u, 0u, 0u, &from, NULL);
    r = Submit(0x30Fu, 0x310u);
    if (r != 0u) {
        return r;
    }
    /* Every texel byte of every row came back where it was sent. */
    bytes = MapBytes(o->texels);
    if (bytes == NULL) {
        return 0x311u;
    }
    for (y = 0u; y < PZ_TEXTURE_HEIGHT; ++y) {
        for (x = 0u; x < PZ_ROW_BYTES; ++x) {
            if (bytes[y * PZ_ROW_PITCH + x] != Pattern(y * PZ_ROW_BYTES + x, seed)) {
                return 0x312u;
            }
        }
    }
    Unmap(o->texels);
    return 0u;
}

/* 3. Placed buffers in the guest's upload and readback heaps, through a default-heap buffer
 * (0x313-0x31B). */
static DWORD CopyPlaced(void* device) {
    CreateMemoryHeapFn create_heap = (CreateMemoryHeapFn)PZ_SLOT(device, 0xe0);
    CreatePlacedFn place = (CreatePlacedFn)PZ_SLOT(device, 0xe8);
    CopyObjects* o = &g_objects;
    const unsigned int seed = 0x3u;
    ProbeMemoryHeapDesc heap_desc;
    ProbeHeapProperties properties;
    unsigned int heap_flags = 0u;
    unsigned char* bytes;
    unsigned int i;
    DWORD r;

    if (create_heap(device, &kUploadMemory, &kIidHeap, &o->upload_heap) != 0 || o->upload_heap == NULL ||
        ((MemoryHeapDescFn)PZ_SLOT(o->upload_heap, 0x40))(o->upload_heap, &heap_desc) != &heap_desc ||
        heap_desc.size != kUploadMemory.size || heap_desc.properties.type != 2u || heap_desc.flags != 0xC0u) {
        return 0x313u;
    }
    if (create_heap(device, &kReadbackMemory, &kIidHeap, &o->readback_heap) != 0 || o->readback_heap == NULL) {
        return 0x314u;
    }
    if (place(device, o->upload_heap, PZ_PLACED_AT, &kSmallBuffer, PZ_GENERIC_READ, NULL, &kIidResource,
              &o->placed_upload) != 0 ||
        place(device, o->readback_heap, PZ_PLACED_AT, &kSmallBuffer, PZ_COPY_DEST, NULL, &kIidResource,
              &o->placed_readback) != 0 ||
        ((HeapPropertiesFn)PZ_SLOT(o->placed_upload, 0x70))(o->placed_upload, &properties, &heap_flags) != 0 ||
        properties.type != 2u || heap_flags != 0xC0u) {
        return 0x315u;
    }
    /* The relay through device slot 0x260, the same creation as 0xd8 on the console. */
    if (((CreateCommittedFn)PZ_SLOT(device, 0x260))(device, &kDefaultHeap, 0u, &kSmallBuffer, PZ_COPY_DEST, NULL,
                                                    &kIidResource, &o->relay) != 0) {
        return 0x316u;
    }
    /* The placed upload buffer: mapped at its GPU address, written. */
    bytes = MapBytes(o->placed_upload);
    if (bytes == NULL ||
        ((AddressFn)PZ_SLOT(o->placed_upload, 0x58))(o->placed_upload) != (unsigned long long)(ULONG_PTR)bytes) {
        return 0x317u;
    }
    for (i = 0u; i < PZ_SMALL_BYTES; ++i) {
        bytes[i] = Pattern(i, seed);
    }
    Unmap(o->placed_upload);
    bytes = MapBytes(o->placed_readback);
    if (bytes == NULL ||
        ((AddressFn)PZ_SLOT(o->placed_readback, 0x58))(o->placed_readback) != (unsigned long long)(ULONG_PTR)bytes) {
        return 0x318u;
    }
    Fill(bytes, PZ_SMALL_BYTES);
    Unmap(o->placed_readback);

    ((CopyBufferFn)PZ_SLOT(o->list, 0x78))(o->list, o->relay, 0ull, o->placed_upload, 0ull, PZ_SMALL_BYTES);
    Transition(o->relay, PZ_COPY_DEST, PZ_COPY_SOURCE);
    ((CopyBufferFn)PZ_SLOT(o->list, 0x78))(o->list, o->placed_readback, 0ull, o->relay, 0ull, PZ_SMALL_BYTES);
    r = Submit(0x319u, 0x31Au);
    if (r != 0u) {
        return r;
    }
    bytes = MapBytes(o->placed_readback);
    if (bytes == NULL) {
        return 0x31Bu;
    }
    for (i = 0u; i < PZ_SMALL_BYTES; ++i) {
        if (bytes[i] != Pattern(i, seed)) {
            return 0x31Bu;
        }
    }
    Unmap(o->placed_readback);
    return 0u;
}

/* 4. Buffers over the guest's own memory and views of it (0x320-0x32E). */
typedef struct ResourceDesc1 {
    ProbeResourceDesc desc;
    unsigned int mip_region[3];
} ResourceDesc1;
typedef struct PlacedSrv { /* D3D12_SHADER_RESOURCE_VIEW_DESC, then the address and four console words */
    unsigned int format, dimension, mapping, pad;
    unsigned long long first;
    unsigned int count, stride, flags, pad2;
    unsigned long long address;
    unsigned int console[4];
} PlacedSrv;
typedef struct PlacedUav { /* D3D12_UNORDERED_ACCESS_VIEW_DESC, then the same */
    unsigned int format, dimension;
    unsigned long long first;
    unsigned int count, stride;
    unsigned long long counter;
    unsigned int flags, pad;
    unsigned long long address;
    unsigned int console[4];
} PlacedUav;
typedef PZ_HRESULT(__stdcall* AtAddressFn)(void* self, unsigned long long address, const ResourceDesc1* desc,
                                           unsigned int layout, const void* clear, const GUID* iid, void** out);
typedef void(__stdcall* PlacedViewFn)(void* self, const ProbeResourceDesc* resource, const void* view,
                                      unsigned long long handle);
typedef unsigned long long(__stdcall* HeapStartFn)(void* self);
typedef PZ_HRESULT(__stdcall* Create3Fn)(void* self, const ProbeHeapProperties* heap, unsigned int heap_flags,
                                         const ResourceDesc1* desc, unsigned int layout, const void* clear,
                                         void* protected_session, unsigned int castable_count,
                                         const unsigned int* castable, const GUID* iid, void** out);

#define PZ_TITLE_BYTES (256u << 10)
#define PZ_TITLE_IN 65536u   /* the source buffer's place in the allocation */
#define PZ_TITLE_OUT 131072u /* the destination's */
#define PZ_UNDEFINED_LAYOUT 0xffffffffu

static DWORD CopyAtAddress(void* device) {
    AtAddressFn at_address = (AtAddressFn)PZ_SLOT(device, 0x428);
    PlacedViewFn placed_srv = (PlacedViewFn)PZ_SLOT(device, 0x230);
    PlacedViewFn placed_uav = (PlacedViewFn)PZ_SLOT(device, 0x238);
    static const ProbeDescriptorHeapDesc kViews = {0u, 4u, 0u, 0u};
    /* 4 KiB buffers that allow unordered access; a 64x64 RGBA8 texture. */
    static const ResourceDesc1 kTitleBuffer = {{1u, 0ull, PZ_SMALL_BYTES, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 4u}, {0u, 0u, 0u}};
    static const ResourceDesc1 kTitleTexture = {{3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0u}, {0u, 0u, 0u}};
    static const ResourceDesc1 kTitleTarget = {{3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 1u}, {0u, 0u, 0u}};
    CopyObjects* o = &g_objects;
    const unsigned int seed = 0x4u;
    unsigned char* title;
    unsigned long long in;
    unsigned long long handle;
    void* refused = NULL;
    PlacedSrv srv;
    PlacedUav uav;
    unsigned int i;
    DWORD r;

    title = (unsigned char*)VirtualAlloc(NULL, PZ_TITLE_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (title == NULL) {
        return 0x320u;
    }
    in = (unsigned long long)(ULONG_PTR)(title + PZ_TITLE_IN);
    for (i = 0u; i < PZ_SMALL_BYTES; ++i) {
        title[PZ_TITLE_IN + i] = Pattern(i, seed);
    }
    Fill(title + PZ_TITLE_OUT, PZ_SMALL_BYTES);
    if (at_address(device, in, &kTitleBuffer, PZ_UNDEFINED_LAYOUT, NULL, &kIidResource, &o->title_in) != 0 ||
        at_address(device, (unsigned long long)(ULONG_PTR)(title + PZ_TITLE_OUT), &kTitleBuffer, PZ_UNDEFINED_LAYOUT,
                   NULL, &kIidResource, &o->title_out) != 0) {
        return 0x321u;
    }
    /* The title's address is the GPU address and the mapping. */
    if (((AddressFn)PZ_SLOT(o->title_in, 0x58))(o->title_in) != in || MapBytes(o->title_in) != title + PZ_TITLE_IN ||
        ((AddressFn)PZ_SLOT(o->title_out, 0x58))(o->title_out) != (unsigned long long)(ULONG_PTR)(title + PZ_TITLE_OUT)) {
        return 0x322u;
    }
    /* A render target texture there: made, its contents on the host alone (a limit recorded once); released. */
    if (at_address(device, in, &kTitleTarget, 0u, NULL, &kIidResource, &refused) != 0 || refused == NULL ||
        ((RefFn)PZ_SLOT(refused, 0x10))(refused) != 0u) {
        return 0x323u;
    }
    /* The relay through device slot 0x3f8 (enhanced-barrier creation: a D3D12_RESOURCE_DESC1, the initial
     * layout; it starts in the common state, from which the copy promotes it). */
    {
        static const ResourceDesc1 kRelay = {{1u, 0ull, PZ_SMALL_BYTES, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u}, {0u, 0u, 0u}};
        if (((Create3Fn)PZ_SLOT(device, 0x3f8))(device, &kDefaultHeap, 0u, &kRelay, 0u, NULL, NULL, 0u, NULL,
                                                &kIidResource, &o->title_relay) != 0) {
            return 0x324u;
        }
    }
    ((CopyBufferFn)PZ_SLOT(o->list, 0x78))(o->list, o->title_relay, 0ull, o->title_in, 0ull, PZ_SMALL_BYTES);
    Transition(o->title_relay, PZ_COPY_DEST, PZ_COPY_SOURCE);
    ((CopyBufferFn)PZ_SLOT(o->list, 0x78))(o->list, o->title_out, 0ull, o->title_relay, 0ull, PZ_SMALL_BYTES);
    r = Submit(0x325u, 0x326u);
    if (r != 0u) {
        return r;
    }
    /* The GPU wrote the title's own memory. */
    for (i = 0u; i < PZ_SMALL_BYTES; ++i) {
        if (title[PZ_TITLE_OUT + i] != Pattern(i, seed)) {
            return 0x327u;
        }
    }

    /* A buffer 256 bytes past the 64 KiB boundary: its own address and mapping, and its own 4 KiB copied
     * whole into the second buffer (the bytes after the first buffer's are the allocation's zeros). */
    if (at_address(device, in + 256u, &kTitleBuffer, PZ_UNDEFINED_LAYOUT, NULL, &kIidResource, &o->title_lead) != 0 ||
        ((AddressFn)PZ_SLOT(o->title_lead, 0x58))(o->title_lead) != in + 256u ||
        MapBytes(o->title_lead) != title + PZ_TITLE_IN + 256u) {
        return 0x32Cu;
    }
    ((CopyResourceFn)PZ_SLOT(o->list, 0x88))(o->list, o->title_out, o->title_lead);
    r = Submit(0x32Du, 0x32Du);
    if (r != 0u) {
        return r;
    }
    for (i = 0u; i < PZ_SMALL_BYTES; ++i) {
        const unsigned char want = i + 256u < PZ_SMALL_BYTES ? Pattern(i + 256u, seed) : (unsigned char)0u;
        if (title[PZ_TITLE_OUT + i] != want) {
            return 0x32Eu;
        }
    }

    /* Views of the title's memory without a resource object: 64 structured elements of 16 bytes from the
     * fourth, and the whole buffer as raw 32-bit words. */
    if (((CreateHeapFn)PZ_SLOT(device, 0x70))(device, &kViews, &kIidDescriptorHeap, &o->views) != 0) {
        return 0x328u;
    }
    handle = ((HeapStartFn)PZ_SLOT(o->views, 0x48))(o->views);
    srv.format = 0u;
    srv.dimension = 1u; /* buffer */
    srv.mapping = 0x1688u;
    srv.pad = 0u;
    srv.first = 4ull;
    srv.count = 64u;
    srv.stride = 16u;
    srv.flags = 0u;
    srv.pad2 = 0u;
    srv.address = in;
    srv.console[0] = srv.console[1] = srv.console[2] = srv.console[3] = 0u;
    placed_srv(device, &kTitleBuffer.desc, &srv, handle);
    uav.format = 39u; /* R32_TYPELESS */
    uav.dimension = 1u;
    uav.first = 0ull;
    uav.count = PZ_SMALL_BYTES / 4u;
    uav.stride = 0u;
    uav.counter = 0ull;
    uav.flags = 1u; /* raw */
    uav.pad = 0u;
    uav.address = in;
    uav.console[0] = uav.console[1] = uav.console[2] = uav.console[3] = 0u;
    placed_uav(device, &kTitleBuffer.desc, &uav, handle + 32u);
    /* A view of a texture placed there (made for the view): every mip of the 2D texture. */
    srv.format = 28u;
    srv.dimension = 4u;           /* texture 2D */
    srv.first = 0xffffffff00000000ull; /* MostDetailedMip 0, MipLevels all */
    srv.count = 0u;               /* PlaneSlice */
    srv.stride = 0u;              /* ResourceMinLODClamp 0.0 */
    placed_srv(device, &kTitleTexture.desc, &srv, handle + 64u);
    return 0u;
}

/* 5. A texture in the guest's own memory, written through xg_xs.dll (0x330-0x33B). */
typedef PZ_HRESULT(__stdcall* XgIntoFn)(void* self, unsigned char* tiled, unsigned int plane, unsigned int subresource,
                                        const unsigned char* linear, unsigned int row, unsigned int depth);
typedef unsigned long long(__stdcall* XgSizeFn)(void* self);
__declspec(dllimport) PZ_HRESULT __stdcall XGCreateTextureComputer(const ProbeResourceDesc* desc, void** out);

#define PZ_TT_WIDTH 128u
#define PZ_TT_MIP1_AT 65536u /* the second mip's place at the desktop footprint (512-byte placement) */
#define PZ_TT_TEXELS (PZ_TT_MIP1_AT + 64u * 256u)

/* The texture's two mips written by the texture computer from linear rows of `seed`'s pattern. */
static DWORD WriteTitleTexels(void* computer, unsigned char* title, unsigned char* rows, unsigned int seed) {
    unsigned int mip;
    unsigned int i;
    for (mip = 0u; mip < 2u; ++mip) {
        const unsigned int row = (PZ_TT_WIDTH >> mip) * 4u;
        const unsigned int bytes = row * (PZ_TT_WIDTH >> mip);
        for (i = 0u; i < bytes; ++i) {
            rows[i] = Pattern(i, seed + mip);
        }
        if (((XgIntoFn)PZ_SLOT(computer, 0x40))(computer, title, 0u, mip, rows, row, 0u) != 0) {
            return 0x333u;
        }
    }
    return 0u;
}

/* Both mips copied from the title texture into the readback buffer, run, and compared with `seed`'s
 * pattern. */
static DWORD CopyTitleTexels(const ProbeFootprint* footprints, unsigned int seed, DWORD failed) {
    CopyObjects* o = &g_objects;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    unsigned char* bytes;
    unsigned int mip;
    unsigned int x;
    unsigned int y;
    DWORD r;

    bytes = MapBytes(o->title_texels);
    if (bytes == NULL) {
        return failed;
    }
    Fill(bytes, PZ_TT_TEXELS);
    Unmap(o->title_texels);
    Transition(o->title_texture, 0u, PZ_COPY_SOURCE); /* a read state: nothing for the host to do */
    for (mip = 0u; mip < 2u; ++mip) {
        from.resource = o->title_texture;
        from.type = 0u;
        from.pad = 0u;
        from.at.offset = mip; /* subresource index */
        from.at.format = 0u;
        from.at.width = 0u;
        from.at.height = 0u;
        from.at.depth = 0u;
        from.at.row_pitch = 0u;
        to.resource = o->title_texels;
        to.type = 1u;
        to.pad = 0u;
        to.at = footprints[mip];
        ((CopyTextureFn)PZ_SLOT(o->list, 0x80))(o->list, &to, 0u, 0u, 0u, &from, NULL);
    }
    r = Submit(failed, failed);
    if (r != 0u) {
        return r;
    }
    bytes = MapBytes(o->title_texels);
    if (bytes == NULL) {
        return failed;
    }
    for (mip = 0u; mip < 2u; ++mip) {
        const unsigned int width = PZ_TT_WIDTH >> mip;
        for (y = 0u; y < width; ++y) {
            for (x = 0u; x < width * 4u; ++x) {
                if (bytes[footprints[mip].offset + y * footprints[mip].row_pitch + x] !=
                    Pattern(y * width * 4u + x, seed + mip)) {
                    Unmap(o->title_texels);
                    return failed + 1u;
                }
            }
        }
    }
    Unmap(o->title_texels);
    return 0u;
}

/* 6. The title texture sampled through a placed shader resource view (0x340-0x349). */
#if defined(PZ_CONSOLE_PROBE_SHADERS)
/* DXIL of console_probe_shaders.hlsl (vs_main, ps_texture), compiled by dxc.exe at build time. */
#include "console_probe_vs.h"
#include "console_probe_ps_texture.h"

static ProbeGraphicsPipelineDesc g_sample_pipeline;

static DWORD SampleTitleTexture(void* device, void* computer, unsigned char* title, unsigned char* linear) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CreateHeapFn create_heap = (CreateHeapFn)PZ_SLOT(device, 0x70);
    PlacedViewFn placed_srv = (PlacedViewFn)PZ_SLOT(device, 0x230);
    static const ResourceDesc1 kTiled = {{3u, 0ull, PZ_TT_WIDTH, PZ_TT_WIDTH, 1u, 2u, 28u, 1u, 0u, 0x10au, 0u},
                                         {0u, 0u, 0u}};
    static const ProbeResourceDesc kTarget = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u};
    static const ProbeResourceDesc kVertexBuffer = {1u, 0ull, 256ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    static const ProbeResourceDesc kPixelsBuffer = {1u, 0ull, 16384ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kViewHeap = {0u, 1u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kSamplerHeap = {1u, 1u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
    static const ProbeInputElement kElements[1] = {{"POSITION", 0u, 16u /* R32G32_FLOAT */, 0u, 0u, 0u, 0u}};
    static const ProbeRange kTexelRange[1] = {{0u /* SRV */, 1u, 0u, 0u, 0u}};
    static const ProbeRange kSamplerRange[1] = {{3u /* sampler */, 1u, 0u, 0u, 0u}};
    /* Two triangles over the whole target. */
    static const float kScreen[12] = {-1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f, -1.0f};
    static const ProbeViewport kViewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    static const ProbeRect kScissor = {0, 0, 64, 64};
    const unsigned int seed = 0x70u;
    CopyObjects* o = &g_objects;
    void* list = o->list;
    ProbeRootParameter parameters[2];
    ProbeRootSignatureDesc root_desc;
    ProbeSamplerDesc sampler;
    ProbeFootprint footprint;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    ProbeBufferView vertices;
    PlacedSrv srv;
    void* blob = NULL;
    void* error = NULL;
    void* heaps[2];
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned long long view_table;
    unsigned long long sampler_table;
    unsigned long long rtv;
    unsigned char* bytes;
    unsigned int i;
    unsigned int x;
    unsigned int y;
    DWORD r;

    /* The title writes new texels (both mips) before the draw: the submission brings them over. */
    r = WriteTitleTexels(computer, title, linear, seed);
    if (r != 0u) {
        return 0x340u;
    }
    if (create(device, &kDefaultHeap, 0u, &kTarget, 0x4u, NULL, &kIidResource, &o->target) != 0 ||
        create(device, &kUploadHeap, 0u, &kVertexBuffer, PZ_GENERIC_READ, NULL, &kIidResource, &o->vertices) != 0 ||
        create(device, &kReadbackHeap, 0u, &kPixelsBuffer, PZ_COPY_DEST, NULL, &kIidResource, &o->pixels) != 0) {
        return 0x341u;
    }
    bytes = MapBytes(o->vertices);
    if (bytes == NULL) {
        return 0x341u;
    }
    for (i = 0u; i < 12u; ++i) {
        ((float*)bytes)[i] = kScreen[i];
    }
    Unmap(o->vertices);
    bytes = MapBytes(o->pixels);
    if (bytes == NULL) {
        return 0x341u;
    }
    Fill(bytes, 16384u);
    Unmap(o->pixels);

    /* A table of one shader resource view (t0) and a table of one sampler (s0), pixel stage. */
    for (i = 0u; i < 2u; ++i) {
        parameters[i].type = 0u;
        parameters[i].pad = 0u;
        parameters[i].u.table.count = 1u;
        parameters[i].u.table.pad = 0u;
        parameters[i].u.table.ranges = i == 0u ? kTexelRange : kSamplerRange;
        parameters[i].visibility = 5u;
        parameters[i].pad2 = 0u;
    }
    root_desc.parameter_count = 2u;
    root_desc.parameters = parameters;
    root_desc.sampler_count = 0u;
    root_desc.samplers = NULL;
    root_desc.flags = 0x1u;
    if (D3D12SerializeRootSignature(&root_desc, 1u, &blob, &error) != 0 || blob == NULL ||
        ((CreateRootSignatureFn)PZ_SLOT(device, 0x80))(device, 0u, ((BlobPointerFn)PZ_SLOT(blob, 0x18))(blob),
                                                       ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob), &kIidRootSignature,
                                                       &o->root) != 0 ||
        o->root == NULL || ((RefFn)PZ_SLOT(blob, 0x10))(blob) != 0u) {
        return 0x342u;
    }
    g_sample_pipeline.root = o->root;
    g_sample_pipeline.vs.code = kProbeVs;
    g_sample_pipeline.vs.size = sizeof(kProbeVs);
    g_sample_pipeline.ps.code = kProbePsTexture;
    g_sample_pipeline.ps.size = sizeof(kProbePsTexture);
    for (i = 0u; i < 8u; ++i) {
        g_sample_pipeline.blend[i].src = 2u;
        g_sample_pipeline.blend[i].dst = 1u;
        g_sample_pipeline.blend[i].op = 1u;
        g_sample_pipeline.blend[i].src_alpha = 2u;
        g_sample_pipeline.blend[i].dst_alpha = 1u;
        g_sample_pipeline.blend[i].op_alpha = 1u;
        g_sample_pipeline.blend[i].logic_op = 4u;
        g_sample_pipeline.blend[i].write_mask = 0xfu;
    }
    g_sample_pipeline.sample_mask = 0xffffffffu;
    SolidNoCull(&g_sample_pipeline.rasterizer);
    NoDepth(&g_sample_pipeline.depth_stencil);
    g_sample_pipeline.input_layout.elements = kElements;
    g_sample_pipeline.input_layout.count = 1u;
    g_sample_pipeline.topology_type = 3u;
    g_sample_pipeline.target_count = 1u;
    g_sample_pipeline.target_formats[0] = 28u;
    g_sample_pipeline.sample_count = 1u;
    if (((CreatePipelineFn)PZ_SLOT(device, 0x50))(device, &g_sample_pipeline, &kIidPipelineState, &o->pipeline) != 0 ||
        o->pipeline == NULL) {
        return 0x343u;
    }

    /* The view of the title texture's second mip alone (64x64), placed by address (0x230), a point sampler
     * (0xb0) and the render target view (0xa0). */
    if (create_heap(device, &kViewHeap, &kIidDescriptorHeap, &o->view_heap) != 0 ||
        create_heap(device, &kSamplerHeap, &kIidDescriptorHeap, &o->sampler_heap) != 0 ||
        create_heap(device, &kRtvHeap, &kIidDescriptorHeap, &o->rtv_heap) != 0) {
        return 0x344u;
    }
    view_table = ((AddressFn)PZ_SLOT(o->view_heap, 0x50))(o->view_heap);
    sampler_table = ((AddressFn)PZ_SLOT(o->sampler_heap, 0x50))(o->sampler_heap);
    rtv = ((AddressFn)PZ_SLOT(o->rtv_heap, 0x48))(o->rtv_heap);
    srv.format = 28u;
    srv.dimension = 4u;                /* texture 2D */
    srv.mapping = 0x1688u;
    srv.pad = 0u;
    srv.first = 0x0000000100000001ull; /* MostDetailedMip 1, MipLevels 1 */
    srv.count = 0u;                    /* PlaneSlice */
    srv.stride = 0u;                   /* ResourceMinLODClamp 0.0 */
    srv.flags = 0u;
    srv.pad2 = 0u;
    srv.address = (unsigned long long)(ULONG_PTR)title;
    srv.console[0] = srv.console[1] = srv.console[2] = srv.console[3] = 0u;
    placed_srv(device, &kTiled.desc, &srv, view_table);
    sampler.filter = 0u; /* point */
    sampler.address_u = 3u;
    sampler.address_v = 3u;
    sampler.address_w = 3u;
    sampler.mip_bias = 0.0f;
    sampler.max_anisotropy = 1u;
    sampler.comparison = 1u;
    sampler.border[0] = sampler.border[1] = sampler.border[2] = sampler.border[3] = 0.0f;
    sampler.min_lod = 0.0f;
    sampler.max_lod = 1000.0f;
    ((CreateSamplerFn)PZ_SLOT(device, 0xb0))(device, &sampler, sampler_table);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->target, NULL, rtv);
    if (*(const unsigned int*)(ULONG_PTR)view_table == 0u) {
        return 0x345u; /* the view was not made */
    }

    /* The draw: every pixel of the target is one texel of the view (point sampling at texel centres; the
     * vertex shader's v runs bottom to top). Then the target is read back. */
    heaps[0] = o->view_heap;
    heaps[1] = o->sampler_heap;
    ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 2u, heaps);
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u);
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 0u, view_table);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 1u, sampler_table);
    vertices.location = ((AddressFn)PZ_SLOT(o->vertices, 0x58))(o->vertices);
    vertices.size = 48u;
    vertices.stride_or_format = 8u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 6u, 1u, 0u, 0u);
    Transition(o->target, 0x4u, PZ_COPY_SOURCE);
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTarget, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    to.resource = o->pixels;
    to.type = 1u;
    to.pad = 0u;
    to.at = footprint;
    from.resource = o->target;
    from.type = 0u;
    from.pad = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    r = Submit(0x346u, 0x347u);
    if (r != 0u) {
        return r;
    }
    /* Every channel of every pixel: the texel (x, 63 - y) of the second mip as the title wrote it. */
    bytes = MapBytes(o->pixels);
    if (bytes == NULL || footprint.row_pitch < 256u) {
        return 0x348u;
    }
    for (y = 0u; y < 64u; ++y) {
        for (x = 0u; x < 256u; ++x) {
            if (bytes[footprint.offset + y * footprint.row_pitch + x] != Pattern((63u - y) * 256u + x, seed + 1u)) {
                Unmap(o->pixels);
                return 0x349u;
            }
        }
    }
    Unmap(o->pixels);
    return 0u;
}

/* `seed`'s pattern as the rows of the 64x64 target, flipped as step 6's draw leaves them when `flipped`, tiled by
 * the target's texture computer into `tiled` (`size` bytes, zero elsewhere); 0 or `failed`. */
static DWORD ExpectedTarget(void* computer, unsigned char* tiled, unsigned long long size, unsigned char* rows,
                            unsigned int seed, int flipped, DWORD failed) {
    unsigned int x;
    unsigned int y;
    unsigned long long i;
    for (i = 0ull; i < size; ++i) {
        ((volatile unsigned char*)tiled)[i] = 0u;
    }
    for (y = 0u; y < 64u; ++y) {
        for (x = 0u; x < 256u; ++x) {
            rows[y * 256u + x] = Pattern((flipped ? 63u - y : y) * 256u + x, seed);
        }
    }
    return ((XgIntoFn)PZ_SLOT(computer, 0x40))(computer, tiled, 0u, 0u, rows, 256u, 0u) != 0 ? failed : 0u;
}

/* Whether the target's memory holds exactly `expected` (`size` bytes). */
static int SameBytes(const unsigned char* target, const unsigned char* expected, unsigned long long size) {
    unsigned long long i;
    for (i = 0ull; i < size; ++i) {
        if (((const volatile unsigned char*)target)[i] != expected[i]) {
            return 0;
        }
    }
    return 1;
}

/* 8. The title's memory as the core observes it (0x360-0x37F; console_memory_gate.cpp):
 *   a. a texture in XMemVirtualAlloc memory (write-watched): copied out after its upload, copied again with nothing
 *      changed (no upload), then after a CPU write (one upload); both copies carry the texels;
 *   b. one physical page as a render target: the draw writes it while it is mapped at one address; mapped then at a
 *      second address too, the CPU reads the draw's pixels through that one (one readback serves both views);
 *   c. step 7's target drawn into again: while the GPU owns it the title's VirtualQuery shows its own protection and
 *      its VirtualProtect (read-only) changes what it sees without exposing the bytes from before the draw;
 *   d. the physical target drawn into again, then a file read into it through the second view (ReadFile: a host
 *      call writing the memory) gets the draw's pixels first; the bytes it did not write are the GPU's. */
__declspec(dllimport) void* __stdcall XMemVirtualAlloc(void* base, SIZE_T size, DWORD kind, unsigned long long flags,
                                                      DWORD protect);
__declspec(dllimport) BOOL __stdcall XMemAllocatePhysicalPages(unsigned long long flags, SIZE_T* count, SIZE_T* pages);
__declspec(dllimport) void* __stdcall XMemMapPhysicalPages(void* address, SIZE_T count, const SIZE_T* pages);

#define PZ_XMEM_GRAPHICS 3ull        /* XMem flags: memory both processors reach */
#define PZ_XMEM_PAGES_64K 0x20400000u /* allocation type: 64 KiB pages */

/* Step 6's draw into the render target view `rtv`, sampling the view table of `views` (one view, t0). */
static void DrawInto(unsigned long long rtv, void* views) {
    static const ProbeViewport kViewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    static const ProbeRect kScissor = {0, 0, 64, 64};
    CopyObjects* o = &g_objects;
    void* list = o->list;
    void* heaps[2];
    ProbeBufferView vertices;
    heaps[0] = views;
    heaps[1] = o->sampler_heap;
    vertices.location = ((AddressFn)PZ_SLOT(o->vertices, 0x58))(o->vertices);
    vertices.size = 48u;
    vertices.stride_or_format = 8u;
    ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 2u, heaps);
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u);
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 0u, ((AddressFn)PZ_SLOT(views, 0x50))(views));
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 1u, ((AddressFn)PZ_SLOT(o->sampler_heap, 0x50))(o->sampler_heap));
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 6u, 1u, 0u, 0u);
}

/* The 64x64 texture `resource` copied into the pixels buffer, run, and compared with `seed`'s rows (unflipped). */
static DWORD CopyOutAndCompare(void* device, void* resource, unsigned int seed, DWORD failed) {
    static const ProbeResourceDesc kFootprintOf = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u};
    CopyObjects* o = &g_objects;
    ProbeFootprint footprint;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned char* bytes;
    unsigned int x;
    unsigned int y;
    DWORD r;

    bytes = MapBytes(o->pixels);
    if (bytes == NULL) {
        return failed;
    }
    Fill(bytes, 16384u);
    Unmap(o->pixels);
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kFootprintOf, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    to.resource = o->pixels;
    to.type = 1u;
    to.pad = 0u;
    to.at = footprint;
    from.resource = resource;
    from.type = 0u;
    from.pad = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(o->list, 0x80))(o->list, &to, 0u, 0u, 0u, &from, NULL);
    r = Submit(failed, failed);
    if (r != 0u) {
        return r;
    }
    bytes = MapBytes(o->pixels);
    if (bytes == NULL || footprint.row_pitch < 256u) {
        return failed;
    }
    for (y = 0u; y < 64u && r == 0u; ++y) {
        for (x = 0u; x < 256u; ++x) {
            if (bytes[footprint.offset + y * footprint.row_pitch + x] != Pattern(y * 256u + x, seed)) {
                r = failed + 1u;
                break;
            }
        }
    }
    Unmap(o->pixels);
    return r;
}

static DWORD ObservedTitleMemory(void* device, void* computer, unsigned char* target, unsigned char* expected,
                                 unsigned char* linear, unsigned long long size, unsigned long long title_rtv) {
    AtAddressFn at_address = (AtAddressFn)PZ_SLOT(device, 0x428);
    CreateHeapFn create_heap = (CreateHeapFn)PZ_SLOT(device, 0x70);
    static const ResourceDesc1 kTarget = {{3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 2u, 0x1u}, {0u, 0u, 0u}};
    static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
    static const ProbeClearValue kClear = {28u, {0.0f, 0.0f, 0.0f, 0.0f}};
    CopyObjects* o = &g_objects;
    unsigned char* plain;
    unsigned char* phys;
    unsigned long long phys_rtv;
    SIZE_T count = 1u;
    SIZE_T page = 0u;
    MEMORY_BASIC_INFORMATION q;
    DWORD old = 0u;
    DWORD got = 0u;
    HANDLE h;
    unsigned int x;
    unsigned int y;
    DWORD r;

    if (size != 65536ull) {
        return 0x360u;
    }
    /* a. XMemVirtualAlloc memory (its reservations are write-watched). */
    plain = (unsigned char*)XMemVirtualAlloc(NULL, 65536u, MEM_RESERVE | MEM_COMMIT, PZ_XMEM_GRAPHICS, PAGE_READWRITE);
    if (plain == NULL) {
        return 0x361u;
    }
    for (y = 0u; y < 64u; ++y) {
        for (x = 0u; x < 256u; ++x) {
            linear[y * 256u + x] = Pattern(y * 256u + x, 0xA0u);
        }
    }
    if (((XgIntoFn)PZ_SLOT(computer, 0x40))(computer, plain, 0u, 0u, linear, 256u, 0u) != 0 ||
        at_address(device, (unsigned long long)(ULONG_PTR)plain, &kTarget, 0u, &kClear, &kIidResource,
                   &o->plain_texture) != 0) {
        return 0x362u;
    }
    Transition(o->plain_texture, 0u, PZ_COPY_SOURCE);
    r = CopyOutAndCompare(device, o->plain_texture, 0xA0u, 0x363u); /* uploaded once */
    if (r == 0u) {
        r = CopyOutAndCompare(device, o->plain_texture, 0xA0u, 0x365u); /* nothing changed: not uploaded */
    }
    if (r != 0u) {
        return r;
    }
    for (y = 0u; y < 64u; ++y) {
        for (x = 0u; x < 256u; ++x) {
            linear[y * 256u + x] = Pattern(y * 256u + x, 0xA1u);
        }
    }
    if (((XgIntoFn)PZ_SLOT(computer, 0x40))(computer, plain, 0u, 0u, linear, 256u, 0u) != 0) {
        return 0x367u;
    }
    r = CopyOutAndCompare(device, o->plain_texture, 0xA1u, 0x368u); /* the CPU wrote it: uploaded once more */
    if (r != 0u) {
        return r;
    }

    /* b. One physical page, mapped at the start of a reservation of two 64 KiB pages, as a render target. */
    phys = (unsigned char*)XMemVirtualAlloc(NULL, 2u * 65536u, MEM_RESERVE | PZ_XMEM_PAGES_64K, PZ_XMEM_GRAPHICS,
                                            PAGE_READWRITE);
    if (phys == NULL || !XMemAllocatePhysicalPages(0u, &count, &page) || count != 1u ||
        XMemMapPhysicalPages(phys, 1u, &page) != phys) {
        return 0x36Au;
    }
    if (at_address(device, (unsigned long long)(ULONG_PTR)phys, &kTarget, 0u, &kClear, &kIidResource,
                   &o->phys_target) != 0 ||
        create_heap(device, &kRtvHeap, &kIidDescriptorHeap, &o->phys_rtv_heap) != 0) {
        return 0x36Bu;
    }
    phys_rtv = ((AddressFn)PZ_SLOT(o->phys_rtv_heap, 0x48))(o->phys_rtv_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->phys_target, NULL, phys_rtv);
    Transition(o->phys_target, 0u, 0x4u);
    DrawInto(phys_rtv, o->view_heap); /* the title texture's second mip, seed 0x71: rows flipped */
    Transition(o->phys_target, 0x4u, 0x80u);
    r = Submit(0x36Cu, 0x36Du);
    if (r != 0u) {
        return r;
    }
    /* The page mapped at a second address while the GPU owns it; read through that one, then the first. */
    if (XMemMapPhysicalPages(phys + 65536u, 1u, &page) != phys + 65536u) {
        return 0x36Eu;
    }
    r = ExpectedTarget(computer, expected, size, linear, 0x71u, 1, 0x36Fu);
    if (r == 0u && (!SameBytes(phys + 65536u, expected, size) || !SameBytes(phys, expected, size))) {
        r = 0x370u;
    }
    if (r != 0u) {
        return r;
    }

    /* c. Step 7's target drawn into again; while the GPU owns it, the title's protection is its own. */
    Transition(o->title_target, 0x80u, 0x4u);
    DrawInto(title_rtv, o->view_heap);
    Transition(o->title_target, 0x4u, 0x80u);
    r = Submit(0x371u, 0x372u);
    if (r != 0u) {
        return r;
    }
    if (VirtualQuery(target, &q, sizeof(q)) != sizeof(q) || q.Protect != PAGE_READWRITE || q.State != MEM_COMMIT) {
        return 0x373u;
    }
    if (!VirtualProtect(target, (SIZE_T)size, PAGE_READONLY, &old) || old != PAGE_READWRITE ||
        VirtualQuery(target, &q, sizeof(q)) != sizeof(q) || q.Protect != PAGE_READONLY) {
        return 0x374u;
    }
    /* Read-only to the title now, and what it reads is the draw's (seed 0x71, flipped), not what was there. */
    r = ExpectedTarget(computer, expected, size, linear, 0x71u, 1, 0x375u);
    if (r == 0u && !SameBytes(target, expected, size)) {
        r = 0x376u;
    }
    if (r != 0u) {
        return r;
    }
    if (VirtualQuery(target, &q, sizeof(q)) != sizeof(q) || q.Protect != PAGE_READONLY ||
        !VirtualProtect(target, (SIZE_T)size, PAGE_READWRITE, &old) || old != PAGE_READONLY) {
        return 0x377u;
    }

    /* d. The physical target drawn into again, sampling step 7's target (the rows flipped back: seed 0x71 as
     * written); a file read into it through the second view gets those pixels first. */
    Transition(o->phys_target, 0x80u, 0x4u);
    DrawInto(phys_rtv, o->title_views);
    Transition(o->phys_target, 0x4u, 0x80u);
    r = Submit(0x378u, 0x379u);
    if (r != 0u) {
        return r;
    }
    r = ExpectedTarget(computer, expected, size, linear, 0x71u, 0, 0x37Au);
    if (r != 0u) {
        return r;
    }
    h = CreateFileW(L"console_copy_app.exe", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0x37Bu;
    }
    if (!ReadFile(h, phys + 65536u, 512u, &got, NULL) || got != 512u) {
        CloseHandle(h);
        return 0x37Cu;
    }
    CloseHandle(h);
    if (phys[0] != 'M' || phys[1] != 'Z' || !SameBytes(phys + 512u, expected + 512u, size - 512u)) {
        return 0x37Du;
    }
    return 0u;
}

/* The pixels buffer at `footprint` holds `seed`'s rows (unflipped): 0, else `failed`. */
static DWORD ComparePixels(const ProbeFootprint* footprint, unsigned int seed, DWORD failed) {
    unsigned char* bytes = MapBytes(g_objects.pixels);
    unsigned int x;
    unsigned int y;
    DWORD r = 0u;
    if (bytes == NULL || footprint->row_pitch < 256u) {
        return failed;
    }
    for (y = 0u; y < 64u && r == 0u; ++y) {
        for (x = 0u; x < 256u; ++x) {
            if (bytes[footprint->offset + y * footprint->row_pitch + x] != Pattern(y * 256u + x, seed)) {
                r = failed;
                break;
            }
        }
    }
    Unmap(g_objects.pixels);
    return r;
}

/* A fresh 64x64 render target in the display layout over `size` bytes of new memory of the guest's; 0 or `failed`. */
static DWORD FreshTitleTarget(void* device, unsigned long long size, unsigned char** memory, void** target,
                              DWORD failed) {
    static const ResourceDesc1 kTarget = {{3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 2u, 0x1u}, {0u, 0u, 0u}};
    static const ProbeClearValue kClear = {28u, {0.0f, 0.0f, 0.0f, 0.0f}};
    *memory = (unsigned char*)VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (*memory == NULL || ((AtAddressFn)PZ_SLOT(device, 0x428))(device, (unsigned long long)(ULONG_PTR)*memory,
                                                                  &kTarget, 0u, &kClear, &kIidResource, target) != 0) {
        return failed;
    }
    return 0u;
}

/* 10. Queues come and go (0x3A0-0x3AF; console_commands.cpp create_queue / queue_release): 70 queues made and released
 * one after the other give their coherency domains back, so a queue made after them still tracks its writes - a copy
 * on it of step 8a's texture into step 9's second target (promoting it to copy destination) is read back by the CPU;
 * then 64 queues live at once use up the domains, and on the last, which has none, a copy of step 6's target into
 * that target is not run (recorded): the target keeps what it had. */
static unsigned long ReleaseObject(void* object);

static DWORD QueuesComeAndGo(void* device, void* computer, unsigned char* expected, unsigned char* linear,
                             unsigned long long size, unsigned char* decayed) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    CreateQueueFn create_queue = (CreateQueueFn)PZ_SLOT(device, 0x40);
    CopyObjects* o = &g_objects;
    void* queue = NULL;
    void* reused = NULL;
    void* live[64];
    unsigned int n = 0u;
    unsigned int i;
    DWORD r = 0u;

    for (i = 0u; i < 70u; ++i) {
        if (create_queue(device, kQueueDesc, &kIidCommandQueue, &queue) != 0) {
            return 0x3A0u;
        }
        if (ReleaseObject(queue) != 0u) {
            return 0x3A1u;
        }
    }
    if (create_queue(device, kQueueDesc, &kIidCommandQueue, &reused) != 0) {
        return 0x3A2u;
    }
    ((CopyResourceFn)PZ_SLOT(o->list, 0x88))(o->list, o->decayed, o->plain_texture);
    if (((MethodFn)PZ_SLOT(o->list, 0x48))(o->list) != 0 || RunAndWait(reused, o->list, o->second_fence, 2ull) != 0u ||
        ((MethodFn)PZ_SLOT(o->allocator, 0x40))(o->allocator) != 0 ||
        ((ListResetFn)PZ_SLOT(o->list, 0x50))(o->list, o->allocator, NULL) != 0) {
        r = 0x3A3u;
        goto done;
    }
    r = ExpectedTarget(computer, expected, size, linear, 0xA1u, 0, 0x3A4u); /* step 8a's texels */
    if (r == 0u && !SameBytes(decayed, expected, size)) {
        r = 0x3A5u;
    }
    if (r != 0u) {
        goto done;
    }
    for (n = 0u; n < 64u; ++n) {
        if (create_queue(device, kQueueDesc, &kIidCommandQueue, &live[n]) != 0) {
            r = 0x3A6u;
            goto done;
        }
    }
    ((CopyResourceFn)PZ_SLOT(o->list, 0x88))(o->list, o->decayed, o->target);
    if (((MethodFn)PZ_SLOT(o->list, 0x48))(o->list) != 0 || RunAndWait(live[63], o->list, o->second_fence, 3ull) != 0u ||
        ((MethodFn)PZ_SLOT(o->allocator, 0x40))(o->allocator) != 0 ||
        ((ListResetFn)PZ_SLOT(o->list, 0x50))(o->list, o->allocator, NULL) != 0) {
        r = 0x3A7u;
        goto done;
    }
    if (!SameBytes(decayed, expected, size)) {
        r = 0x3A8u; /* the copy ran, or the memory changed */
    }
done:
    while (n > 0u) {
        if (ReleaseObject(live[--n]) != 0u && r == 0u) {
            r = 0x3A9u;
        }
    }
    if (ReleaseObject(reused) != 0u && r == 0u) {
        r = 0x3AAu;
    }
    return r;
}

/* 9. Two queues and the host's implicit state changes (0x380-0x39F; console_resources.cpp
 * read_back_title_subresource):
 *   a. a fresh target in the guest's memory (in COMMON) filled from step 6's target (step 7's pixels) by a copy on the
 *      direct queue with no barrier: the copy promotes it to copy destination, where it stays (D3D12 implicit
 *      promotion); the CPU reads it, so it is read back from there;
 *   b. that target drawn into on the first queue and left as pixel shader resource; a second direct queue, held behind
 *      a wait for a fence only the CPU signals, samples it into step 6's target and copies that out; the CPU reads the
 *      target while the second queue still holds that work (read back in its read state: no transition, no wait for
 *      the held queue); then the CPU signals and the sampled pixels are compared;
 *   c. a second fresh target filled from step 6's target (b's pixels) by a copy on a copy queue: everything it touched
 *      decays to COMMON once it ran; the CPU reads it (read back from COMMON, by promotion). Step 6's target goes to
 *      COMMON on the direct queue first (a copy queue takes a resource over from the others only in COMMON).
 * The host's debug layer checks every transition (UploadAndReadbackCopiesCarryEveryByte). */
static DWORD TwoQueuesAndImplicitStates(void* device, void* computer, unsigned char* expected, unsigned char* linear,
                                        unsigned long long size) {
    static const unsigned int kCopyQueueDesc[4] = {3u, 0u, 0u, 0u};
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    static const ResourceDesc1 kTarget = {{3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 2u, 0x1u}, {0u, 0u, 0u}};
    static const ProbeResourceDesc kFootprintOf = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u};
    static const ProbeDescriptorHeapDesc kViewHeap = {0u, 1u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
    CreateHeapFn create_heap = (CreateHeapFn)PZ_SLOT(device, 0x70);
    PlacedViewFn placed_srv = (PlacedViewFn)PZ_SLOT(device, 0x230);
    CopyObjects* o = &g_objects;
    void* first_list = o->list;
    unsigned char* promoted;
    unsigned char* decayed;
    unsigned char* bytes;
    unsigned long long promoted_rtv;
    unsigned long long rtv;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    ProbeFootprint footprint;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    PlacedSrv srv;
    HANDLE done;
    DWORD waited;
    DWORD r;

    /* a. Filled by a copy with no barrier: promoted to copy destination, and read back from there. */
    r = FreshTitleTarget(device, size, &promoted, &o->promoted, 0x380u);
    if (r != 0u) {
        return r;
    }
    ((CopyResourceFn)PZ_SLOT(o->list, 0x88))(o->list, o->promoted, o->target);
    r = Submit(0x381u, 0x382u);
    if (r == 0u) {
        r = ExpectedTarget(computer, expected, size, linear, 0x90u, 1, 0x383u); /* step 7's pixels */
    }
    if (r == 0u && !SameBytes(promoted, expected, size)) {
        r = 0x384u;
    }
    if (r != 0u) {
        return r;
    }

    /* b. Drawn into on the first queue (still copy destination: the title's barrier starts there). */
    if (create_heap(device, &kRtvHeap, &kIidDescriptorHeap, &o->promoted_rtv_heap) != 0 ||
        create_heap(device, &kViewHeap, &kIidDescriptorHeap, &o->promoted_views) != 0 ||
        ((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &o->second_fence) != 0 ||
        ((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &o->gate) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &o->second_queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &o->second_allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, o->second_allocator, NULL, &kIidGraphicsCommandList,
                                              &o->second_list) != 0) {
        return 0x385u;
    }
    promoted_rtv = ((AddressFn)PZ_SLOT(o->promoted_rtv_heap, 0x48))(o->promoted_rtv_heap);
    rtv = ((AddressFn)PZ_SLOT(o->rtv_heap, 0x48))(o->rtv_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->promoted, NULL, promoted_rtv);
    Transition(o->promoted, PZ_COPY_DEST, 0x4u);
    DrawInto(promoted_rtv, o->view_heap); /* the title texture's second mip, seed 0x71: rows flipped */
    Transition(o->promoted, 0x4u, 0x80u);
    r = Submit(0x386u, 0x387u);
    if (r != 0u) {
        return r;
    }
    /* The second queue samples it into step 6's target (recorded through the helpers, on the second list). */
    srv.format = 28u;
    srv.dimension = 4u;                /* texture 2D */
    srv.mapping = 0x1688u;
    srv.pad = 0u;
    srv.first = 0x0000000100000000ull; /* MostDetailedMip 0, MipLevels 1 */
    srv.count = 0u;
    srv.stride = 0u;
    srv.flags = 0u;
    srv.pad2 = 0u;
    srv.address = (unsigned long long)(ULONG_PTR)promoted;
    srv.console[0] = srv.console[1] = srv.console[2] = srv.console[3] = 0u;
    placed_srv(device, &kTarget.desc, &srv, ((AddressFn)PZ_SLOT(o->promoted_views, 0x50))(o->promoted_views));
    bytes = MapBytes(o->pixels);
    if (bytes == NULL) {
        return 0x388u;
    }
    Fill(bytes, 16384u);
    Unmap(o->pixels);
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kFootprintOf, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    o->list = o->second_list;
    Transition(o->target, PZ_COPY_SOURCE, 0x4u);
    DrawInto(rtv, o->promoted_views);
    Transition(o->target, 0x4u, PZ_COPY_SOURCE);
    to.resource = o->pixels;
    to.type = 1u;
    to.pad = 0u;
    to.at = footprint;
    from.resource = o->target;
    from.type = 0u;
    from.pad = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(o->list, 0x80))(o->list, &to, 0u, 0u, 0u, &from, NULL);
    o->list = first_list;
    if (((MethodFn)PZ_SLOT(o->second_list, 0x48))(o->second_list) != 0 ||
        ((QueueFenceFn)PZ_SLOT(o->second_queue, 0x78))(o->second_queue, o->gate, 1ull) != 0) {
        return 0x389u;
    }
    ((ExecuteFn)PZ_SLOT(o->second_queue, 0x50))(o->second_queue, 1u, &o->second_list);
    if (((QueueFenceFn)PZ_SLOT(o->second_queue, PZ_QUEUE_SIGNAL))(o->second_queue, o->second_fence, 1ull) != 0) {
        return 0x38Au;
    }
    /* The CPU reads the target while the second queue holds its sampling: the draw's pixels. */
    r = ExpectedTarget(computer, expected, size, linear, 0x71u, 1, 0x38Bu);
    if (r == 0u && (!SameBytes(promoted, expected, size) ||
                    ((FenceValueFn)PZ_SLOT(o->second_fence, 0x40))(o->second_fence) != 0ull)) {
        r = 0x38Cu; /* wrong bytes, or the second queue ran before the CPU let it */
    }
    /* Let it run (also when the comparison failed: the queue must not stay held), and wait for it. */
    if (((FenceSignalFn)PZ_SLOT(o->gate, 0x50))(o->gate, 1ull) != 0) {
        return 0x38Du;
    }
    done = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (done == NULL || ((FenceEventFn)PZ_SLOT(o->second_fence, 0x48))(o->second_fence, 1ull, done) != 0) {
        return 0x38Eu;
    }
    waited = WaitForSingleObject(done, 10000u);
    CloseHandle(done);
    if (waited != WAIT_OBJECT_0) {
        return 0x38Fu;
    }
    if (r != 0u) {
        return r;
    }
    r = ComparePixels(&footprint, 0x71u, 0x390u); /* sampled: the rows flipped back */
    if (r != 0u) {
        return r;
    }

    /* c. Filled by a copy on a copy queue: COMMON once it ran, and read back from there. */
    r = FreshTitleTarget(device, size, &decayed, &o->decayed, 0x391u);
    if (r != 0u) {
        return r;
    }
    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &o->copy_fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kCopyQueueDesc, &kIidCommandQueue, &o->copy_queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 3u, &kIidCommandAllocator, &o->copy_allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 3u, o->copy_allocator, NULL, &kIidGraphicsCommandList,
                                              &o->copy_list) != 0) {
        return 0x392u;
    }
    /* A copy queue takes over a resource the direct queues used only from COMMON. */
    Transition(o->target, PZ_COPY_SOURCE, 0u);
    r = Submit(0x396u, 0x397u);
    if (r != 0u) {
        return r;
    }
    ((CopyResourceFn)PZ_SLOT(o->copy_list, 0x88))(o->copy_list, o->decayed, o->target);
    if (((MethodFn)PZ_SLOT(o->copy_list, 0x48))(o->copy_list) != 0 ||
        RunAndWait(o->copy_queue, o->copy_list, o->copy_fence, 1ull) != 0u) {
        return 0x393u;
    }
    r = ExpectedTarget(computer, expected, size, linear, 0x71u, 0, 0x394u); /* b's sampled pixels */
    if (r == 0u && !SameBytes(decayed, expected, size)) {
        r = 0x395u;
    }
    if (r == 0u) {
        r = QueuesComeAndGo(device, computer, expected, linear, size, decayed);
    }
    return r;
}

/* 7. A render target in the guest's own memory in the 64 KiB display layout (layout 2: no pipe / bank XOR), drawn
 * into by step 6's draw (0x34A-0x35F): the CPU then reads the draw's pixels in the target's memory, tiled as the
 * console lays them out (the runtime reads them back when the memory is touched). The CPU writes other texels there;
 * a draw sampling the target through a view made by address (0x230) carries them; reading the memory again gives
 * what the CPU wrote (nothing read back: the GPU did not write it since). */
static DWORD RenderIntoTitleTarget(void* device) {
    AtAddressFn at_address = (AtAddressFn)PZ_SLOT(device, 0x428);
    CreateHeapFn create_heap = (CreateHeapFn)PZ_SLOT(device, 0x70);
    PlacedViewFn placed_srv = (PlacedViewFn)PZ_SLOT(device, 0x230);
    static const ResourceDesc1 kTarget = {{3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 2u, 0x1u}, {0u, 0u, 0u}};
    static const ProbeResourceDesc kTargetFootprint = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u};
    static const ProbeDescriptorHeapDesc kViewHeap = {0u, 1u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
    static const ProbeViewport kViewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    static const ProbeRect kScissor = {0, 0, 64, 64};
    static const ProbeClearValue kClear = {28u, {0.0f, 0.0f, 0.0f, 0.0f}};
    const unsigned int seed = 0x90u;
    CopyObjects* o = &g_objects;
    void* list = o->list;
    void* computer = NULL;
    void* heaps[2];
    ProbeFootprint footprint;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    ProbeBufferView vertices;
    PlacedSrv srv;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned long long size;
    unsigned long long view_table;
    unsigned long long sampler_table;
    unsigned long long title_rtv;
    unsigned long long rtv;
    unsigned char* target;
    unsigned char* expected;
    unsigned char* linear;
    unsigned char* bytes;
    unsigned int x;
    unsigned int y;
    DWORD r;

    if (XGCreateTextureComputer(&kTarget.desc, &computer) != 0) {
        return 0x34Au;
    }
    size = ((XgSizeFn)PZ_SLOT(computer, 0x18))(computer);
    target = (unsigned char*)VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    expected = (unsigned char*)VirtualAlloc(NULL, (SIZE_T)size + 16384u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (size == 0ull || target == NULL || expected == NULL) {
        return 0x34Bu;
    }
    linear = expected + size;
    if (at_address(device, (unsigned long long)(ULONG_PTR)target, &kTarget, 0u, &kClear, &kIidResource,
                   &o->title_target) != 0 ||
        create_heap(device, &kRtvHeap, &kIidDescriptorHeap, &o->title_rtv_heap) != 0 ||
        create_heap(device, &kViewHeap, &kIidDescriptorHeap, &o->title_views) != 0) {
        return 0x34Cu;
    }
    title_rtv = ((AddressFn)PZ_SLOT(o->title_rtv_heap, 0x48))(o->title_rtv_heap);
    rtv = ((AddressFn)PZ_SLOT(o->rtv_heap, 0x48))(o->rtv_heap);
    view_table = ((AddressFn)PZ_SLOT(o->view_heap, 0x50))(o->view_heap);
    sampler_table = ((AddressFn)PZ_SLOT(o->sampler_heap, 0x50))(o->sampler_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->title_target, NULL, title_rtv);
    vertices.location = ((AddressFn)PZ_SLOT(o->vertices, 0x58))(o->vertices);
    vertices.size = 48u;
    vertices.stride_or_format = 8u;

    /* Step 6's draw (the title texture's second mip, written with seed 0x70 + 1) into the target. */
    Transition(o->title_target, 0u /* common */, 0x4u /* render target */);
    heaps[0] = o->view_heap;
    heaps[1] = o->sampler_heap;
    ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 2u, heaps);
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &title_rtv, TRUE, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u);
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 0u, view_table);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 1u, sampler_table);
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 6u, 1u, 0u, 0u);
    Transition(o->title_target, 0x4u, 0x80u /* pixel shader resource */);
    r = Submit(0x34Du, 0x34Eu);
    if (r != 0u) {
        goto done;
    }
    /* The CPU reads the draw's pixels in the target's memory, tiled. */
    r = ExpectedTarget(computer, expected, size, linear, 0x71u, 1, 0x34Fu);
    if (r == 0u && !SameBytes(target, expected, size)) {
        r = 0x350u;
    }
    if (r != 0u) {
        goto done;
    }

    /* The CPU writes other texels; a draw samples the target into step 6's target, which is read back. */
    for (y = 0u; y < 64u; ++y) {
        for (x = 0u; x < 256u; ++x) {
            linear[y * 256u + x] = Pattern(y * 256u + x, seed);
        }
    }
    if (((XgIntoFn)PZ_SLOT(computer, 0x40))(computer, target, 0u, 0u, linear, 256u, 0u) != 0) {
        r = 0x351u;
        goto done;
    }
    srv.format = 28u;
    srv.dimension = 4u;                /* texture 2D */
    srv.mapping = 0x1688u;
    srv.pad = 0u;
    srv.first = 0x0000000100000000ull; /* MostDetailedMip 0, MipLevels 1 */
    srv.count = 0u;
    srv.stride = 0u;
    srv.flags = 0u;
    srv.pad2 = 0u;
    srv.address = (unsigned long long)(ULONG_PTR)target;
    srv.console[0] = srv.console[1] = srv.console[2] = srv.console[3] = 0u;
    view_table = ((AddressFn)PZ_SLOT(o->title_views, 0x50))(o->title_views);
    placed_srv(device, &kTarget.desc, &srv, view_table);
    if (*(const unsigned int*)(ULONG_PTR)view_table == 0u) {
        r = 0x352u; /* the view was not made */
        goto done;
    }
    bytes = MapBytes(o->pixels);
    if (bytes == NULL) {
        r = 0x353u;
        goto done;
    }
    Fill(bytes, 16384u);
    Unmap(o->pixels);
    Transition(o->target, PZ_COPY_SOURCE, 0x4u);
    heaps[0] = o->title_views;
    ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 2u, heaps);
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u);
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 0u, view_table);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 1u, sampler_table);
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 6u, 1u, 0u, 0u);
    Transition(o->target, 0x4u, PZ_COPY_SOURCE);
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTargetFootprint, 0u, 1u, 0ull, &footprint, &rows, &row_size,
                                            &total);
    to.resource = o->pixels;
    to.type = 1u;
    to.pad = 0u;
    to.at = footprint;
    from.resource = o->target;
    from.type = 0u;
    from.pad = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    r = Submit(0x354u, 0x355u);
    if (r != 0u) {
        goto done;
    }
    bytes = MapBytes(o->pixels);
    if (bytes == NULL || footprint.row_pitch < 256u) {
        r = 0x356u;
        goto done;
    }
    for (y = 0u; y < 64u && r == 0u; ++y) {
        for (x = 0u; x < 256u; ++x) {
            if (bytes[footprint.offset + y * footprint.row_pitch + x] != Pattern((63u - y) * 256u + x, seed)) {
                r = 0x357u;
                break;
            }
        }
    }
    Unmap(o->pixels);
    if (r != 0u) {
        goto done;
    }
    /* Read again: what the CPU wrote (the GPU wrote nothing there since). */
    r = ExpectedTarget(computer, expected, size, linear, seed, 0, 0x358u);
    if (r == 0u && !SameBytes(target, expected, size)) {
        r = 0x359u;
    }
    if (r == 0u) {
        r = ObservedTitleMemory(device, computer, target, expected, linear, size, title_rtv);
    }
    if (r == 0u) {
        r = TwoQueuesAndImplicitStates(device, computer, expected, linear, size);
    }
done:
    (void)((RefFn)PZ_SLOT(computer, 0x08))(computer);
    return r;
}
#else
/* Built without shaders (no dxc.exe): the draws do not run. */
static DWORD SampleTitleTexture(void* device, void* computer, unsigned char* title, unsigned char* linear) {
    (void)device;
    (void)computer;
    (void)title;
    (void)linear;
    return 0u;
}
static DWORD RenderIntoTitleTarget(void* device) {
    (void)device;
    return 0u;
}
#endif

static DWORD CopyTitleTexture(void* device) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    AtAddressFn at_address = (AtAddressFn)PZ_SLOT(device, 0x428);
    /* 64 KiB display layout (0x10a); the same texture in the device's layout for its desktop footprint. */
    static const ResourceDesc1 kTiled = {{3u, 0ull, PZ_TT_WIDTH, PZ_TT_WIDTH, 1u, 2u, 28u, 1u, 0u, 0x10au, 0u},
                                         {0u, 0u, 0u}};
    static const ProbeResourceDesc kFootprintOf = {3u, 0ull, PZ_TT_WIDTH, PZ_TT_WIDTH, 1u, 2u, 28u, 1u, 0u, 0u, 0u};
    static const ProbeResourceDesc kTexelsBuffer = {1u, 0ull, PZ_TT_TEXELS, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    CopyObjects* o = &g_objects;
    ProbeFootprint footprints[2];
    unsigned int rows[2];
    unsigned long long row_sizes[2];
    unsigned long long total = 0ull;
    void* computer = NULL;
    unsigned char* title;
    unsigned char* linear;
    unsigned long long size;
    DWORD r;

    if (XGCreateTextureComputer(&kTiled.desc, &computer) != 0) {
        return 0x330u;
    }
    size = ((XgSizeFn)PZ_SLOT(computer, 0x18))(computer);
    title = (unsigned char*)VirtualAlloc(NULL, (SIZE_T)size + 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (size != 131072ull || title == NULL) {
        return 0x331u;
    }
    linear = title + size;
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kFootprintOf, 0u, 2u, 0ull, footprints, rows, row_sizes, &total);
    if (footprints[0].offset != 0ull || footprints[0].row_pitch != 512u || footprints[1].offset != PZ_TT_MIP1_AT ||
        footprints[1].row_pitch != 256u || total != PZ_TT_TEXELS) {
        return 0x332u;
    }
    r = WriteTitleTexels(computer, title, linear, 0x50u);
    if (r != 0u) {
        return r;
    }
    if (at_address(device, (unsigned long long)(ULONG_PTR)title, &kTiled, 0u, NULL, &kIidResource, &o->title_texture) != 0 ||
        create(device, &kReadbackHeap, 0u, &kTexelsBuffer, PZ_COPY_DEST, NULL, &kIidResource, &o->title_texels) != 0) {
        return 0x334u;
    }
    r = CopyTitleTexels(footprints, 0x50u, 0x335u);
    if (r != 0u) {
        return r;
    }
    /* The title writes other texels into the same memory: the next copy carries them. */
    r = WriteTitleTexels(computer, title, linear, 0x60u);
    if (r == 0u) {
        r = CopyTitleTexels(footprints, 0x60u, 0x337u);
    }
    if (r == 0u) {
        r = SampleTitleTexture(device, computer, title, linear);
    }
    if (r == 0u) {
        r = RenderIntoTitleTarget(device);
    }
    (void)((RefFn)PZ_SLOT(computer, 0x08))(computer);
    return r;
}

/* Releases (0x10) `object` if it is there; 0 if that was the last reference (or there was none). */
static unsigned long ReleaseObject(void* object) {
    return object != NULL ? ((RefFn)PZ_SLOT(object, 0x10))(object) : 0u;
}

/* Everything to zero; the placed buffers before their heaps (each holds its heap). 0 or 0x31C. */
static DWORD ReleaseObjects(void) {
    CopyObjects* o = &g_objects;
    return ReleaseObject(o->list) != 0u || ReleaseObject(o->allocator) != 0u || ReleaseObject(o->queue) != 0u ||
                   ReleaseObject(o->fence) != 0u || ReleaseObject(o->upload) != 0u || ReleaseObject(o->buffer) != 0u ||
                   ReleaseObject(o->readback) != 0u || ReleaseObject(o->region) != 0u ||
                   ReleaseObject(o->staging) != 0u || ReleaseObject(o->texture) != 0u ||
                   ReleaseObject(o->texels) != 0u || ReleaseObject(o->placed_upload) != 0u ||
                   ReleaseObject(o->placed_readback) != 0u || ReleaseObject(o->upload_heap) != 0u ||
                   ReleaseObject(o->readback_heap) != 0u || ReleaseObject(o->relay) != 0u ||
                   ReleaseObject(o->title_in) != 0u || ReleaseObject(o->title_out) != 0u ||
                   ReleaseObject(o->title_relay) != 0u || ReleaseObject(o->views) != 0u ||
                   ReleaseObject(o->title_lead) != 0u || ReleaseObject(o->title_texture) != 0u || ReleaseObject(o->title_texels) != 0u ||
                   ReleaseObject(o->target) != 0u || ReleaseObject(o->vertices) != 0u || ReleaseObject(o->pixels) != 0u ||
                   ReleaseObject(o->pipeline) != 0u || ReleaseObject(o->root) != 0u || ReleaseObject(o->view_heap) != 0u ||
                   ReleaseObject(o->sampler_heap) != 0u || ReleaseObject(o->rtv_heap) != 0u ||
                   ReleaseObject(o->title_target) != 0u || ReleaseObject(o->title_rtv_heap) != 0u ||
                   ReleaseObject(o->title_views) != 0u || ReleaseObject(o->plain_texture) != 0u ||
                   ReleaseObject(o->phys_target) != 0u || ReleaseObject(o->phys_rtv_heap) != 0u ||
                   ReleaseObject(o->second_list) != 0u || ReleaseObject(o->second_allocator) != 0u ||
                   ReleaseObject(o->second_queue) != 0u || ReleaseObject(o->second_fence) != 0u ||
                   ReleaseObject(o->gate) != 0u || ReleaseObject(o->copy_list) != 0u ||
                   ReleaseObject(o->copy_allocator) != 0u || ReleaseObject(o->copy_queue) != 0u ||
                   ReleaseObject(o->copy_fence) != 0u || ReleaseObject(o->promoted) != 0u ||
                   ReleaseObject(o->promoted_rtv_heap) != 0u || ReleaseObject(o->promoted_views) != 0u ||
                   ReleaseObject(o->decayed) != 0u
               ? 0x31Cu
               : 0u;
}

static DWORD RunCopies(void* device) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    CopyObjects* o = &g_objects;
    DWORD r;

    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &o->fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &o->queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &o->allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, o->allocator, NULL, &kIidGraphicsCommandList, &o->list) != 0) {
        return 0x303u;
    }
    r = CopyBuffers(device);
    if (r == 0u) {
        r = CopyThroughTexture(device);
    }
    if (r == 0u) {
        r = CopyPlaced(device);
    }
    if (r == 0u) {
        r = CopyAtAddress(device);
    }
    if (r == 0u) {
        r = CopyTitleTexture(device);
    }
    return r;
}

DWORD __stdcall ConsoleCopyEntry(void) {
    /* The creation parameters begin with the interface version (2.4), as in the other console guests. */
    static const unsigned int kParameters[16] = {0x00020004u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    void* device = NULL;
    DWORD copies;
    DWORD released;
    PZ_HRESULT hr;
    ProbeVirtualMemory virtual_memory;

    if (XGameRuntimeInitialize() != 0) {
        return 0x301u;
    }
    virtual_memory.flags = 0u;
    virtual_memory.page_table_pages = 7u;
    virtual_memory.preserved_bytes = 0u;
    virtual_memory.lowest = 0ull;
    virtual_memory.highest = 0ull;
    if (D3D12ConfigureVirtualMemoryX(&virtual_memory) != 0) {
        return 0x302u;
    }
    hr = D3D12XboxCreateDevice(NULL, kParameters, &IID_ID3D12Device, &device);
    if (hr < 0 || device == NULL) {
        XGameRuntimeUninitialize();
        return device == NULL ? 0x600Eu : 0x302u;
    }
    copies = RunCopies(device);
    released = ReleaseObjects();
    if (((RefFn)PZ_SLOT(device, 0x10))(device) != 0u && released == 0u) {
        released = 0x31Cu;
    }
    XGameRuntimeUninitialize();
    return copies != 0u ? copies : released;
}
