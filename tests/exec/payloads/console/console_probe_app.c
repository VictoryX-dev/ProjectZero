// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console probe guest: a stand-in for a console title, written for Project Zero.
 *
 * It reaches the system the way a console title does and a desktop program does not: it imports from
 * modules that exist on the console only (xgameruntime.dll, d3d12_xs.dll), loads the game runtime by
 * name and looks its entry points up with GetProcAddress, as the runtime stub linked into a title
 * does. Loaded by Windows itself this program fails with "module not found".
 *
 * Freestanding (no C runtime, zero Project Zero headers). The exit code tells how far it got:
 *   0x600D  everything through console device creation succeeded, and the device and its command
 *           queue, allocator and list answered the calls of step 7 through their function tables;
 *           a list cleared a render target on the GPU and the pixels read back are the clear colour;
 *           two draws through root signatures and pipeline states rendered the expected colours; a
 *           compute dispatch wrote a buffer placed in a heap through root views, and a draw took its
 *           vertices from that buffer into a texture placed in the same heap (7e)
 *   0x600C  as 0x600D, except that the probe was built without its shaders (no dxc.exe at build time),
 *           so its draw steps (7d, 7e) did not run
 *   0x600E  everything up to console device creation succeeded; the device was refused cleanly
 *   0x1xx   the step that failed (see the returns below)
 *
 * Step 7 calls the console device the way title code does: through the function table at the start
 * of the object, by table offset (layout as ReVIctory reads it: crates/victory-gpu/src/object.rs,
 * device.rs, fence.rs).
 *
 * The idea of such a probe follows ReVIctory's tests/fixtures/hle-probe (GPL-3.0-or-later); this
 * file is an independent C program.
 */
#include "console_guest_common.h"

/* Step 7b: a command queue, allocator and list through the device table; an empty list runs on the
 * queue, the queue signals a fence, the fence completes (bounded wait) and shows the value through its
 * method and inline at its value field (+0x10). Slot offsets of the older console layouts (as ReVIctory
 * reads them: crates/victory-gpu/src/queue.rs, list.rs). 0 = passed, else the exit code. */
static DWORD ProbeCommandObjects(void* device) {
    /* D3D12_COMMAND_QUEUE_DESC: direct, normal priority, no flags, node 0. */
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    void* fence = NULL;
    void* queue = NULL;
    void* allocator = NULL;
    void* list = NULL;
    HANDLE done;
    DWORD waited;

    /* CreateFence (0x120) for the queue's signal. */
    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &fence) != 0 || fence == NULL) {
        return 0x118u;
    }
    /* CreateCommandQueue (0x40); title code reads the list type right after the header (+0x10). */
    if (((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &queue) != 0 || queue == NULL ||
        *(const unsigned int*)((const char*)queue + 0x10) != 0u) {
        return 0x119u;
    }
    /* CreateCommandAllocator (0x48), CreateCommandList (0x60); the list's GetType (0x40). */
    if (((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &allocator) != 0 ||
        allocator == NULL) {
        return 0x11Au;
    }
    if (((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, allocator, NULL, &kIidGraphicsCommandList, &list) != 0 ||
        list == NULL || ((NodeCountFn)PZ_SLOT(list, 0x40))(list) != 0u) {
        return 0x11Bu;
    }
    /* Close (0x48), then ExecuteCommandLists (0x50) and Signal (0x70) on the queue. */
    if (((MethodFn)PZ_SLOT(list, 0x48))(list) != 0) {
        return 0x11Cu;
    }
    ((ExecuteFn)PZ_SLOT(queue, 0x50))(queue, 1u, &list);
    if (((QueueFenceFn)PZ_SLOT(queue, 0x70))(queue, fence, 7ull) != 0) {
        return 0x11Du;
    }
    /* The fence's SetEventOnCompletion (0x48) with an event; bounded wait for the host GPU. */
    done = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (done == NULL) {
        return 0x11Eu;
    }
    if (((FenceEventFn)PZ_SLOT(fence, 0x48))(fence, 7ull, done) != 0) {
        CloseHandle(done);
        return 0x11Fu;
    }
    waited = WaitForSingleObject(done, 10000u);
    CloseHandle(done);
    if (waited != WAIT_OBJECT_0) {
        return 0x120u;
    }
    /* The completed value through GetCompletedValue (0x40) and inline at the value field. */
    if (((FenceValueFn)PZ_SLOT(fence, 0x40))(fence) != 7ull || *(const volatile unsigned long long*)((const char*)fence + 0x10) != 7ull) {
        return 0x121u;
    }
    /* A queue Wait (0x78) for a value already reached. */
    if (((QueueFenceFn)PZ_SLOT(queue, 0x78))(queue, fence, 7ull) != 0) {
        return 0x122u;
    }
    /* Reset the allocator (0x40), then the list (0x50) into it. */
    if (((MethodFn)PZ_SLOT(allocator, 0x40))(allocator) != 0 ||
        ((ListResetFn)PZ_SLOT(list, 0x50))(list, allocator, NULL) != 0) {
        return 0x123u;
    }
    /* Release (0x10) everything to zero. (Code 0x125 is retired: it was "CreateCommittedResource does
     * not fail with E_NOTIMPL" before resources existed.) */
    if (((RefFn)PZ_SLOT(list, 0x10))(list) != 0u || ((RefFn)PZ_SLOT(allocator, 0x10))(allocator) != 0u ||
        ((RefFn)PZ_SLOT(queue, 0x10))(queue) != 0u || ((RefFn)PZ_SLOT(fence, 0x10))(fence) != 0u) {
        return 0x124u;
    }
    return 0u;
}

/* ---- Step 7c: resources, descriptor heaps, views, and a list that renders into a texture ---------- */

/* A 64x64 RGBA8 render target, a 64x64 32-bit float depth texture, buffers of 16 KiB, 256 B and 64 KiB. */
static const ProbeResourceDesc kTargetDesc = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u};
static const ProbeResourceDesc kDepthDesc = {3u, 0ull, 64ull, 64u, 1u, 1u, 40u, 1u, 0u, 0u, 0x2u};
static const ProbeResourceDesc kReadbackDesc = {1u, 0ull, 16384ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
static const ProbeResourceDesc kSmallReadbackDesc = {1u, 0ull, 256ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
static const ProbeResourceDesc kUploadDesc = {1u, 0ull, 65536ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
/* The clear colour: 0.2, 0.4, 0.6, 1.0 is 0x33, 0x66, 0x99, 0xff in RGBA8. */
static const ProbeClearValue kTargetClear = {28u, {0.2f, 0.4f, 0.6f, 1.0f}};
static const ProbeClearValue kDepthClear = {40u, {1.0f, 0.0f, 0.0f, 0.0f}};
/* Descriptor heaps: render targets, depth, views (not shader-visible), views (shader-visible). */
static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
static const ProbeDescriptorHeapDesc kDsvHeap = {3u, 1u, 0u, 0u};
static const ProbeDescriptorHeapDesc kStagingHeap = {0u, 2u, 0u, 0u};
static const ProbeDescriptorHeapDesc kVisibleHeap = {0u, 2u, 1u, 0u};

/* Step 7c (0x127-0x132). Resource slots: Map 0x40, Unmap 0x48, GetDesc 0x50, GetGPUVirtualAddress 0x58;
 * descriptor heap: GetDesc 0x40, CPU / GPU start 0x48 / 0x50; device: CreateDescriptorHeap 0x70, views
 * 0x88-0xb0, CopyDescriptors 0xb8 / Simple 0xc0, CreateCommittedResource 0xd8, GetCopyableFootprints
 * 0x130; list: copies 0x78-0x88, ResourceBarrier 0xd0, SetDescriptorHeaps 0x100, index / vertex buffers
 * 0x178 / 0x180, OMSetRenderTargets 0x190, clears 0x198 / 0x1a0 (ReVIctory resource.rs, descriptor.rs,
 * device.rs, list.rs). 0 = passed, else the exit code. */
static DWORD ProbeResources(void* device) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    static const float kColor[4] = {0.2f, 0.4f, 0.6f, 1.0f};
    static const unsigned int kOne[1] = {1u};
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CreateHeapFn create_heap = (CreateHeapFn)PZ_SLOT(device, 0x70);
    void* fence = NULL;
    void* queue = NULL;
    void* allocator = NULL;
    void* list = NULL;
    void* target = NULL;
    void* depth = NULL;
    void* readback = NULL;
    void* small_readback = NULL;
    void* upload = NULL;
    void* rtv_heap = NULL;
    void* dsv_heap = NULL;
    void* staging = NULL;
    void* visible = NULL;
    void* root = (void*)(ULONG_PTR)0x1234u;
    void* mapped = NULL;
    unsigned char* bytes;
    ProbeResourceDesc desc;
    ProbeDescriptorHeapDesc heap_desc;
    ProbeFootprint footprint;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned long long rtv;
    unsigned long long dsv;
    unsigned long long staging_start;
    unsigned long long visible_start;
    unsigned long long upload_address;
    unsigned long long dst_start;
    unsigned long long src_start;
    ProbeCbvDesc cbv;
    ProbeBarrier barrier;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    ProbeBufferView vertex;
    ProbeBufferView index;
    unsigned int x;
    unsigned int y;

    /* A fence, a direct queue, an allocator and a list for the work. */
    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, allocator, NULL, &kIidGraphicsCommandList, &list) != 0) {
        return 0x127u;
    }
    /* Committed resources (0xd8): the render target (common state) and the depth texture (depth write);
     * GetDesc (0x50) gives the description back. */
    if (create(device, &kDefaultHeap, 0u, &kTargetDesc, 0u, &kTargetClear, &kIidResource, &target) != 0 ||
        create(device, &kDefaultHeap, 0u, &kDepthDesc, 0x10u, &kDepthClear, &kIidResource, &depth) != 0 ||
        ((ResourceDescFn)PZ_SLOT(target, 0x50))(target, &desc) != &desc || desc.width != 64ull || desc.height != 64u ||
        desc.format != 28u || desc.flags != 0x1u) {
        return 0x128u;
    }
    /* Buffers: two read back, one upload. GPU addresses are CPU addresses: an upload buffer's
     * GetGPUVirtualAddress (0x58) is where Map (0x40) puts it; a texture has an address of its own. */
    if (create(device, &kReadbackHeap, 0u, &kReadbackDesc, 0x400u, NULL, &kIidResource, &readback) != 0 ||
        create(device, &kReadbackHeap, 0u, &kSmallReadbackDesc, 0x400u, NULL, &kIidResource, &small_readback) != 0 ||
        create(device, &kUploadHeap, 0u, &kUploadDesc, 0xac3u, NULL, &kIidResource, &upload) != 0 ||
        ((MapFn)PZ_SLOT(upload, 0x40))(upload, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x129u;
    }
    upload_address = ((AddressFn)PZ_SLOT(upload, 0x58))(upload);
    if (upload_address != (unsigned long long)(ULONG_PTR)mapped || ((AddressFn)PZ_SLOT(target, 0x58))(target) == 0ull ||
        ((AddressFn)PZ_SLOT(target, 0x58))(target) == upload_address) {
        return 0x129u;
    }
    /* Descriptor heaps (0x70): the CPU and GPU starts (0x48 / 0x50) are one address; GetDesc (0x40). */
    if (create_heap(device, &kRtvHeap, &kIidDescriptorHeap, &rtv_heap) != 0 ||
        create_heap(device, &kDsvHeap, &kIidDescriptorHeap, &dsv_heap) != 0 ||
        create_heap(device, &kStagingHeap, &kIidDescriptorHeap, &staging) != 0 ||
        create_heap(device, &kVisibleHeap, &kIidDescriptorHeap, &visible) != 0) {
        return 0x12Au;
    }
    rtv = ((AddressFn)PZ_SLOT(rtv_heap, 0x48))(rtv_heap);
    dsv = ((AddressFn)PZ_SLOT(dsv_heap, 0x48))(dsv_heap);
    staging_start = ((AddressFn)PZ_SLOT(staging, 0x48))(staging);
    visible_start = ((AddressFn)PZ_SLOT(visible, 0x48))(visible);
    if (rtv == 0ull || dsv == 0ull || staging_start == 0ull || visible_start != ((AddressFn)PZ_SLOT(visible, 0x50))(visible) ||
        ((HeapDescFn)PZ_SLOT(visible, 0x40))(visible, &heap_desc) != &heap_desc || heap_desc.type != 0u ||
        heap_desc.count != 2u || heap_desc.flags != 1u) {
        return 0x12Au;
    }
    /* Views: render target (0xa0), depth (0xa8), a constant buffer over the upload buffer's address (0x88)
     * and the target as a shader resource (0x90) in the staging heap; both copied into the shader-visible
     * heap, the first by CopyDescriptorsSimple (0xc0), the second by CopyDescriptors (0xb8). Descriptor
     * memory is the title's: the copied descriptor reads the same as its source. */
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, target, NULL, rtv);
    ((CreateViewFn)PZ_SLOT(device, 0xa8))(device, depth, NULL, dsv);
    cbv.location = upload_address;
    cbv.size = 256u;
    ((CreateCbvFn)PZ_SLOT(device, 0x88))(device, &cbv, staging_start);
    ((CreateViewFn)PZ_SLOT(device, 0x90))(device, target, NULL, staging_start + 32ull);
    ((CopySimpleFn)PZ_SLOT(device, 0xc0))(device, 1u, visible_start, staging_start, 0u);
    dst_start = visible_start + 32ull;
    src_start = staging_start + 32ull;
    ((CopyDescriptorsFn)PZ_SLOT(device, 0xb8))(device, 1u, &dst_start, kOne, 1u, &src_start, kOne, 0u);
    bytes = (unsigned char*)(ULONG_PTR)visible_start;
    for (x = 0u; x < 64u; ++x) {
        if (bytes[x] != ((const unsigned char*)(ULONG_PTR)staging_start)[x]) {
            return 0x12Bu;
        }
    }
    if (*(const unsigned int*)(ULONG_PTR)rtv == 0u || *(const unsigned int*)(ULONG_PTR)staging_start == 0u) {
        return 0x12Bu;
    }
    /* GetCopyableFootprints (0x130): 64 rows of 256 bytes, pitched to 256. */
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTargetDesc, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    if (rows != 64u || row_size != 256ull || total != 16384ull || footprint.offset != 0ull || footprint.row_pitch != 256u ||
        footprint.format != 28u || footprint.width != 64u || footprint.height != 64u || footprint.depth != 1u) {
        return 0x12Cu;
    }
    /* The upload buffer, written through its mapping, then Unmap (0x48). */
    bytes = (unsigned char*)mapped;
    for (x = 0u; x < 256u; ++x) {
        bytes[x] = (unsigned char)(x * 7u + 3u);
    }
    ((UnmapFn)PZ_SLOT(upload, 0x48))(upload, 0u, NULL);

    /* The list: the target to render target state (0xd0), targets set (0x190) and cleared (0x1a0, 0x198),
     * to copy source, copied into the read-back buffer at its footprint (0x80); the upload buffer copied
     * into the small one (0x78); the shader-visible heap (0x100) and the upload buffer as vertex and
     * index buffer by address (0x180, 0x178). */
    barrier.type = 0u;
    barrier.flags = 0u;
    barrier.resource = target;
    barrier.subresource = 0xffffffffu;
    barrier.before = 0u;
    barrier.after = 0x4u;
    if (((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, &barrier) != 0u) {
        return 0x12Du;
    }
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, &dsv);
    ((ClearRtvFn)PZ_SLOT(list, 0x1a0))(list, rtv, kColor, 0u, NULL);
    ((ClearDsvFn)PZ_SLOT(list, 0x198))(list, dsv, 0x1u, 1.0f, 0u, 0u, NULL);
    barrier.before = 0x4u;
    barrier.after = 0x800u;
    (void)((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, &barrier);
    to.resource = readback;
    to.type = 1u;
    to.pad = 0u;
    to.at = footprint;
    from.resource = target;
    from.type = 0u;
    from.pad = 0u;
    from.at.offset = 0ull; /* subresource 0 */
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    ((CopyBufferFn)PZ_SLOT(list, 0x78))(list, small_readback, 0ull, upload, 0ull, 256ull);
    ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 1u, &visible);
    vertex.location = upload_address;
    vertex.size = 256u;
    vertex.stride_or_format = 16u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertex);
    index.location = upload_address + 256ull;
    index.size = 256u;
    index.stride_or_format = 57u; /* 16-bit indices */
    ((IndexBufferFn)PZ_SLOT(list, 0x178))(list, &index);
    if (((MethodFn)PZ_SLOT(list, 0x48))(list) != 0) {
        return 0x12Du;
    }
    /* Execute, signal, wait. */
    if (RunAndWait(queue, list, fence, 9ull) != 0u) {
        return 0x12Eu;
    }
    /* Every pixel read back is the clear colour. */
    if (((MapFn)PZ_SLOT(readback, 0x40))(readback, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x12Fu;
    }
    bytes = (unsigned char*)mapped + footprint.offset;
    for (y = 0u; y < 64u; ++y) {
        for (x = 0u; x < 64u; ++x) {
            const unsigned char* p = bytes + (unsigned long long)y * footprint.row_pitch + x * 4u;
            if (!Near(p[0], 0x33u) || !Near(p[1], 0x66u) || !Near(p[2], 0x99u) || p[3] != 0xffu) {
                return 0x12Fu;
            }
        }
    }
    ((UnmapFn)PZ_SLOT(readback, 0x48))(readback, 0u, NULL);
    /* The upload round trip: what was written is what came back. */
    if (((MapFn)PZ_SLOT(small_readback, 0x40))(small_readback, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x130u;
    }
    bytes = (unsigned char*)mapped;
    for (x = 0u; x < 256u; ++x) {
        if (bytes[x] != (unsigned char)(x * 7u + 3u)) {
            return 0x130u;
        }
    }
    ((UnmapFn)PZ_SLOT(small_readback, 0x48))(small_readback, 0u, NULL);
    /* Release (0x10) everything to zero. */
    if (((RefFn)PZ_SLOT(list, 0x10))(list) != 0u || ((RefFn)PZ_SLOT(allocator, 0x10))(allocator) != 0u ||
        ((RefFn)PZ_SLOT(queue, 0x10))(queue) != 0u || ((RefFn)PZ_SLOT(fence, 0x10))(fence) != 0u ||
        ((RefFn)PZ_SLOT(target, 0x10))(target) != 0u || ((RefFn)PZ_SLOT(depth, 0x10))(depth) != 0u ||
        ((RefFn)PZ_SLOT(readback, 0x10))(readback) != 0u ||
        ((RefFn)PZ_SLOT(small_readback, 0x10))(small_readback) != 0u ||
        ((RefFn)PZ_SLOT(upload, 0x10))(upload) != 0u || ((RefFn)PZ_SLOT(rtv_heap, 0x10))(rtv_heap) != 0u ||
        ((RefFn)PZ_SLOT(dsv_heap, 0x10))(dsv_heap) != 0u || ((RefFn)PZ_SLOT(staging, 0x10))(staging) != 0u ||
        ((RefFn)PZ_SLOT(visible, 0x10))(visible) != 0u) {
        return 0x131u;
    }
    /* CreateRootSignature (0x80) without a serialized root signature fails with E_INVALIDARG and leaves
     * the out pointer alone. */
    if (((CreateRootSignatureFn)PZ_SLOT(device, 0x80))(device, 0u, NULL, 0ull, &kIidRootSignature, &root) !=
        (PZ_HRESULT)0x80070057L ||
        root != (void*)(ULONG_PTR)0x1234u) {
        return 0x132u;
    }
    return 0u;
}

/* ---- Step 7d: root signatures, pipeline states and two draws read back --------------------------- */

#if defined(PZ_CONSOLE_PROBE_SHADERS)
/* DXIL of console_probe_shaders.hlsl, compiled by dxc.exe at build time (generated, not committed). */
#include "console_probe_vs.h"
#include "console_probe_ps_colour.h"
#include "console_probe_ps_texture.h"
#endif

#if defined(PZ_CONSOLE_PROBE_SHADERS)

/* Large descriptions live in zeroed static storage (no C runtime to clear a local). */
static ProbeGraphicsPipelineDesc g_colour_pipeline;
static unsigned long long g_texture_stream[30];

/* A 2x2 RGBA8 texture to sample, in the copy destination state. */
static const ProbeResourceDesc kTexelsDesc = {3u, 0ull, 2ull, 2u, 1u, 1u, 28u, 1u, 0u, 0u, 0u};
static const ProbeDescriptorHeapDesc kViewHeap = {0u, 1u, 1u, 0u};
static const ProbeDescriptorHeapDesc kSamplerHeap = {1u, 1u, 1u, 0u};
static const ProbeInputElement kElements[1] = {{"POSITION", 0u, 16u /* R32G32_FLOAT */, 0u, 0u, 0u, 0u}};
/* First root signature: a root constant buffer view (b0) and four root constants (b1), pixel stage. */
static const ProbeRootParameter kColourParameters[2] = {
    {2u /* CBV */, 0u, {.view = {0u, 0u}}, 5u /* pixel */, 0u},
    {1u /* 32-bit constants */, 0u, {.constants = {1u, 0u, 4u}}, 5u, 0u},
};
/* Second root signature: a table of one shader resource view (t0) and a table of one sampler (s0). */
static const ProbeRange kTexelRange[1] = {{0u /* SRV */, 1u, 0u, 0u, 0u}};
static const ProbeRange kSamplerRange[1] = {{3u /* sampler */, 1u, 0u, 0u, 0u}};

/* Writes the 32 bits `value` at byte `at` of the texture pipeline's stream. */
static void StreamPut32(unsigned int at, unsigned int value) {
    ((unsigned int*)g_texture_stream)[at / 4u] = value;
}
static void StreamPut64(unsigned int at, unsigned long long value) {
    g_texture_stream[at / 8u] = value;
}


/* Step 7d (0x133-0x13F). Exports: D3D12SerializeRootSignature, D3D12SerializeVersionedRootSignature
 * (d3d12x.rs); blob GetBufferPointer / GetBufferSize 0x18 / 0x20; device: CreateGraphicsPipelineState
 * 0x50, CreateRootSignature 0x80, CreateSampler 0xb0, CreatePipelineState (stream) 0x2b0; list:
 * DrawInstanced 0x60, DrawIndexedInstanced 0x68, IASetPrimitiveTopology 0xa0, RSSetViewports 0xa8,
 * RSSetScissorRects 0xb0, SetPipelineState 0xc8, SetGraphicsRootSignature 0x110, root descriptor table
 * 0x120, root constant 0x130, root constants 0x140, root constant buffer view 0x150 (ReVIctory root.rs,
 * pipeline.rs, device.rs, list.rs). 0 = passed, else the exit code. */
static DWORD ProbeDraws(void* device) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    static const float kColor[4] = {0.2f, 0.4f, 0.6f, 1.0f};
    /* Root constant buffer + root constants = (1.0, 0.5, 0.5, 1.0): 0xff, 0x80, 0x80, 0xff. */
    static const float kColour[4] = {0.0f, 0.5f, 0.25f, 0.5f};
    static const float kAdd[4] = {1.0f, 0.0f, 0.25f, 0.5f};
    /* A triangle in the top-left of the target; a quad over its top-right quarter (two triangles). */
    static const float kTriangle[6] = {-1.0f, 1.0f, 0.0f, 1.0f, -1.0f, -1.0f};
    static const float kQuad[8] = {0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    static const unsigned short kQuadIndices[6] = {0u, 1u, 2u, 0u, 2u, 3u};
    static const ProbeViewport kViewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    static const ProbeRect kScissor = {0, 0, 64, 64};
    static const ProbeQueryHeapDesc kQueryHeapDesc = {1u /* timestamps */, 2u, 0u};
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CreateHeapFn create_heap = (CreateHeapFn)PZ_SLOT(device, 0x70);
    CreateRootSignatureFn create_root = (CreateRootSignatureFn)PZ_SLOT(device, 0x80);
    void* fence = NULL;
    void* queue = NULL;
    void* allocator = NULL;
    void* list = NULL;
    void* target = NULL;
    void* texels = NULL;
    void* readback = NULL;
    void* upload = NULL;
    void* rtv_heap = NULL;
    void* view_heap = NULL;
    void* sampler_heap = NULL;
    void* blob = NULL;
    void* error = NULL;
    void* colour_root = NULL;
    void* texture_root = NULL;
    void* colour_pipeline = NULL;
    void* texture_pipeline = NULL;
    void* query_heap = (void*)(ULONG_PTR)0x1234u;
    void* mapped = NULL;
    unsigned char* bytes;
    ProbeRootParameter texture_parameters[2];
    ProbeRootSignatureDesc colour_desc;
    ProbeVersionedRootSignatureDesc texture_desc;
    ProbeSamplerDesc sampler;
    ProbeStreamDesc stream;
    ProbeFootprint footprint;
    ProbeBarrier barrier;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    ProbeBufferView vertices;
    ProbeBufferView indices;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned long long upload_address;
    unsigned long long rtv;
    unsigned long long view_table;
    unsigned long long sampler_table;
    unsigned int i;
    union {
        float f;
        unsigned int u;
    } last;

    /* Objects for the work: fence, queue, allocator, list; the render target (render target state), the
     * texture to sample (copy destination), a read-back and an upload buffer. */
    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, allocator, NULL, &kIidGraphicsCommandList, &list) != 0 ||
        create(device, &kDefaultHeap, 0u, &kTargetDesc, 0x4u, &kTargetClear, &kIidResource, &target) != 0 ||
        create(device, &kDefaultHeap, 0u, &kTexelsDesc, 0x400u, NULL, &kIidResource, &texels) != 0 ||
        create(device, &kReadbackHeap, 0u, &kReadbackDesc, 0x400u, NULL, &kIidResource, &readback) != 0 ||
        create(device, &kUploadHeap, 0u, &kUploadDesc, 0xac3u, NULL, &kIidResource, &upload) != 0 ||
        ((MapFn)PZ_SLOT(upload, 0x40))(upload, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x133u;
    }
    /* The upload buffer: the constant buffer at 0, the triangle at 256, the quad at 512, its indices at
     * 768, the texels at 1024 (rows pitched to 256). */
    upload_address = ((AddressFn)PZ_SLOT(upload, 0x58))(upload);
    bytes = (unsigned char*)mapped;
    for (i = 0u; i < 4u; ++i) {
        ((float*)bytes)[i] = kColour[i];
    }
    for (i = 0u; i < 6u; ++i) {
        ((float*)(bytes + 256))[i] = kTriangle[i];
    }
    for (i = 0u; i < 8u; ++i) {
        ((float*)(bytes + 512))[i] = kQuad[i];
    }
    for (i = 0u; i < 6u; ++i) {
        ((unsigned short*)(bytes + 768))[i] = kQuadIndices[i];
    }
    for (i = 0u; i < 2u; ++i) {
        unsigned int* row = (unsigned int*)(bytes + 1024 + i * 256u);
        row[0] = 0xff40c020u; /* 0x20, 0xc0, 0x40, 0xff */
        row[1] = 0xff40c020u;
    }
    ((UnmapFn)PZ_SLOT(upload, 0x48))(upload, 0u, NULL);

    /* The first root signature through D3D12SerializeRootSignature (version 1.0): the console's blob
     * gives the serialized bytes (0x18 / 0x20) to CreateRootSignature (0x80); the blob is released. */
    colour_desc.parameter_count = 2u;
    colour_desc.parameters = kColourParameters;
    colour_desc.sampler_count = 0u;
    colour_desc.samplers = NULL;
    colour_desc.flags = 0x1u; /* input assembler input layout */
    if (D3D12SerializeRootSignature(&colour_desc, 1u, &blob, &error) != 0 || blob == NULL || error != NULL ||
        ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob) == 0ull ||
        create_root(device, 0u, ((BlobPointerFn)PZ_SLOT(blob, 0x18))(blob), ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob),
                    &kIidRootSignature, &colour_root) != 0 ||
        colour_root == NULL || ((RefFn)PZ_SLOT(blob, 0x10))(blob) != 0u) {
        return 0x134u;
    }
    /* The second through D3D12SerializeVersionedRootSignature (version 1.0). */
    texture_parameters[0].type = 0u; /* descriptor table */
    texture_parameters[0].pad = 0u;
    texture_parameters[0].u.table.count = 1u;
    texture_parameters[0].u.table.pad = 0u;
    texture_parameters[0].u.table.ranges = kTexelRange;
    texture_parameters[0].visibility = 5u;
    texture_parameters[0].pad2 = 0u;
    texture_parameters[1] = texture_parameters[0];
    texture_parameters[1].u.table.ranges = kSamplerRange;
    texture_desc.version = 1u;
    texture_desc.desc.parameter_count = 2u;
    texture_desc.desc.parameters = texture_parameters;
    texture_desc.desc.sampler_count = 0u;
    texture_desc.desc.samplers = NULL;
    texture_desc.desc.flags = 0x1u;
    blob = NULL;
    if (D3D12SerializeVersionedRootSignature(&texture_desc, &blob, &error) != 0 || blob == NULL ||
        create_root(device, 0u, ((BlobPointerFn)PZ_SLOT(blob, 0x18))(blob), ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob),
                    &kIidRootSignature, &texture_root) != 0 ||
        texture_root == NULL || ((RefFn)PZ_SLOT(blob, 0x10))(blob) != 0u) {
        return 0x135u;
    }

    /* The colour pipeline from the plain description (CreateGraphicsPipelineState, 0x50). */
    g_colour_pipeline.root = colour_root;
    g_colour_pipeline.vs.code = kProbeVs;
    g_colour_pipeline.vs.size = sizeof(kProbeVs);
    g_colour_pipeline.ps.code = kProbePsColour;
    g_colour_pipeline.ps.size = sizeof(kProbePsColour);
    for (i = 0u; i < 8u; ++i) {
        g_colour_pipeline.blend[i].src = 2u;       /* one */
        g_colour_pipeline.blend[i].dst = 1u;       /* zero */
        g_colour_pipeline.blend[i].op = 1u;        /* add */
        g_colour_pipeline.blend[i].src_alpha = 2u;
        g_colour_pipeline.blend[i].dst_alpha = 1u;
        g_colour_pipeline.blend[i].op_alpha = 1u;
        g_colour_pipeline.blend[i].logic_op = 4u;  /* no-op */
        g_colour_pipeline.blend[i].write_mask = 0xfu;
    }
    g_colour_pipeline.sample_mask = 0xffffffffu;
    SolidNoCull(&g_colour_pipeline.rasterizer);
    NoDepth(&g_colour_pipeline.depth_stencil);
    g_colour_pipeline.input_layout.elements = kElements;
    g_colour_pipeline.input_layout.count = 1u;
    g_colour_pipeline.topology_type = 3u; /* triangles */
    g_colour_pipeline.target_count = 1u;
    g_colour_pipeline.target_formats[0] = 28u;
    g_colour_pipeline.sample_count = 1u;
    if (((CreatePipelineFn)PZ_SLOT(device, 0x50))(device, &g_colour_pipeline, &kIidPipelineState, &colour_pipeline) != 0 ||
        colour_pipeline == NULL) {
        return 0x136u;
    }
    /* The texture pipeline from a stream (CreatePipelineState, 0x2b0): root signature (type 0), vertex
     * and pixel shaders (1, 2), input layout (12), topology type (14), render target formats (15),
     * rasterizer (10), depth-stencil (11); each subobject a type, then its data, padded to 8 bytes. */
    StreamPut32(0u, 0u);
    StreamPut64(8u, (unsigned long long)(ULONG_PTR)texture_root);
    StreamPut32(16u, 1u);
    StreamPut64(24u, (unsigned long long)(ULONG_PTR)kProbeVs);
    StreamPut64(32u, sizeof(kProbeVs));
    StreamPut32(40u, 2u);
    StreamPut64(48u, (unsigned long long)(ULONG_PTR)kProbePsTexture);
    StreamPut64(56u, sizeof(kProbePsTexture));
    StreamPut32(64u, 12u);
    StreamPut64(72u, (unsigned long long)(ULONG_PTR)kElements);
    StreamPut32(80u, 1u);
    StreamPut32(88u, 14u);
    StreamPut32(92u, 3u);
    StreamPut32(96u, 15u);
    StreamPut32(100u, 28u);
    StreamPut32(132u, 1u);
    StreamPut32(136u, 10u);
    SolidNoCull((ProbeRasterizer*)((unsigned char*)g_texture_stream + 140));
    StreamPut32(184u, 11u);
    NoDepth((ProbeDepthStencil*)((unsigned char*)g_texture_stream + 188));
    stream.size = 240ull;
    stream.stream = g_texture_stream;
    if (((CreatePipelineFn)PZ_SLOT(device, 0x2b0))(device, &stream, &kIidPipelineState, &texture_pipeline) != 0 ||
        texture_pipeline == NULL) {
        return 0x137u;
    }

    /* Descriptors: the render target view (0xa0), the texture's view (0x90) in a shader-visible view heap
     * and a point sampler (0xb0) in a shader-visible sampler heap. */
    if (create_heap(device, &kRtvHeap, &kIidDescriptorHeap, &rtv_heap) != 0 ||
        create_heap(device, &kViewHeap, &kIidDescriptorHeap, &view_heap) != 0 ||
        create_heap(device, &kSamplerHeap, &kIidDescriptorHeap, &sampler_heap) != 0) {
        return 0x138u;
    }
    rtv = ((AddressFn)PZ_SLOT(rtv_heap, 0x48))(rtv_heap);
    view_table = ((AddressFn)PZ_SLOT(view_heap, 0x50))(view_heap);
    sampler_table = ((AddressFn)PZ_SLOT(sampler_heap, 0x50))(sampler_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, target, NULL, rtv);
    ((CreateViewFn)PZ_SLOT(device, 0x90))(device, texels, NULL, view_table);
    sampler.filter = 0u; /* point */
    sampler.address_u = 3u; /* clamp */
    sampler.address_v = 3u;
    sampler.address_w = 3u;
    sampler.mip_bias = 0.0f;
    sampler.max_anisotropy = 1u;
    sampler.comparison = 1u; /* never */
    sampler.border[0] = 0.0f;
    sampler.border[1] = 0.0f;
    sampler.border[2] = 0.0f;
    sampler.border[3] = 0.0f;
    sampler.min_lod = 0.0f;
    sampler.max_lod = 1000.0f;
    ((CreateSamplerFn)PZ_SLOT(device, 0xb0))(device, &sampler, sampler_table);
    if (*(const unsigned int*)(ULONG_PTR)view_table == 0u || *(const unsigned int*)(ULONG_PTR)sampler_table == 0u) {
        return 0x138u;
    }

    /* The list: the heaps (0x100); the texels copied in (0x80) and made readable (0xd0); the target set
     * and cleared; viewport, scissor, triangles. Draw 1: root signature, pipeline, the constant buffer as
     * a root view (0x150) and the constants (three by 0x140, the fourth by 0x130); the triangle drawn
     * (0x60). Draw 2: the other root signature and pipeline, the view and sampler tables (0x120), the
     * quad drawn by index (0x68). Then the target is copied to the read-back buffer. */
    {
        void* heaps[2];
        heaps[0] = view_heap;
        heaps[1] = sampler_heap;
        ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 2u, heaps);
    }
    to.resource = texels;
    to.type = 0u;
    to.pad = 0u;
    to.at.offset = 0ull;
    to.at.format = 0u;
    to.at.width = 0u;
    to.at.height = 0u;
    to.at.depth = 0u;
    to.at.row_pitch = 0u;
    from.resource = upload;
    from.type = 1u;
    from.pad = 0u;
    from.at.offset = 1024ull;
    from.at.format = 28u;
    from.at.width = 2u;
    from.at.height = 2u;
    from.at.depth = 1u;
    from.at.row_pitch = 256u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    barrier.type = 0u;
    barrier.flags = 0u;
    barrier.resource = texels;
    barrier.subresource = 0xffffffffu;
    barrier.before = 0x400u;
    barrier.after = 0x80u;
    if (((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, &barrier) != 0u) {
        return 0x139u;
    }
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ClearRtvFn)PZ_SLOT(list, 0x1a0))(list, rtv, kColor, 0u, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u); /* triangle list */

    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, colour_root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, colour_pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x150))(list, 0u, upload_address);
    ((RootConstantsFn)PZ_SLOT(list, 0x140))(list, 1u, 3u, kAdd, 0u);
    last.f = kAdd[3];
    ((RootConstantFn)PZ_SLOT(list, 0x130))(list, 1u, last.u, 3u);
    vertices.location = upload_address + 256ull;
    vertices.size = 24u;
    vertices.stride_or_format = 8u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 3u, 1u, 0u, 0u);

    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, texture_root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, texture_pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 0u, view_table);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 1u, sampler_table);
    vertices.location = upload_address + 512ull;
    vertices.size = 32u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    indices.location = upload_address + 768ull;
    indices.size = 12u;
    indices.stride_or_format = 57u; /* 16-bit indices */
    ((IndexBufferFn)PZ_SLOT(list, 0x178))(list, &indices);
    ((DrawIndexedFn)PZ_SLOT(list, 0x68))(list, 6u, 1u, 0u, 0, 0u);

    barrier.resource = target;
    barrier.before = 0x4u;
    barrier.after = 0x800u;
    (void)((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, &barrier);
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTargetDesc, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    to.resource = readback;
    to.type = 1u;
    to.at = footprint;
    from.resource = target;
    from.type = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    if (((MethodFn)PZ_SLOT(list, 0x48))(list) != 0) {
        return 0x139u;
    }
    if (RunAndWait(queue, list, fence, 3ull) != 0u) {
        return 0x13Au;
    }

    /* The pixels: (4, 8) is inside the triangle - the colour from the root constant buffer view plus the
     * root constants; (60, 60) and (16, 48) are outside both draws - the clear colour; (48, 16) is inside
     * the quad - the texel the descriptor tables lead to. */
    if (((MapFn)PZ_SLOT(readback, 0x40))(readback, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x13Bu;
    }
    bytes = (unsigned char*)mapped + footprint.offset;
    if (!PixelIs(bytes, footprint.row_pitch, 4u, 8u, 0xffu, 0x80u, 0x80u)) {
        return 0x13Bu;
    }
    if (!PixelIs(bytes, footprint.row_pitch, 60u, 60u, 0x33u, 0x66u, 0x99u) ||
        !PixelIs(bytes, footprint.row_pitch, 16u, 48u, 0x33u, 0x66u, 0x99u)) {
        return 0x13Cu;
    }
    if (!PixelIs(bytes, footprint.row_pitch, 48u, 16u, 0x20u, 0xc0u, 0x40u)) {
        return 0x13Du;
    }
    ((UnmapFn)PZ_SLOT(readback, 0x48))(readback, 0u, NULL);

    /* Release (0x10) everything to zero. */
    if (((RefFn)PZ_SLOT(list, 0x10))(list) != 0u || ((RefFn)PZ_SLOT(allocator, 0x10))(allocator) != 0u ||
        ((RefFn)PZ_SLOT(queue, 0x10))(queue) != 0u || ((RefFn)PZ_SLOT(fence, 0x10))(fence) != 0u ||
        ((RefFn)PZ_SLOT(target, 0x10))(target) != 0u || ((RefFn)PZ_SLOT(texels, 0x10))(texels) != 0u ||
        ((RefFn)PZ_SLOT(readback, 0x10))(readback) != 0u || ((RefFn)PZ_SLOT(upload, 0x10))(upload) != 0u ||
        ((RefFn)PZ_SLOT(rtv_heap, 0x10))(rtv_heap) != 0u || ((RefFn)PZ_SLOT(view_heap, 0x10))(view_heap) != 0u ||
        ((RefFn)PZ_SLOT(sampler_heap, 0x10))(sampler_heap) != 0u ||
        ((RefFn)PZ_SLOT(colour_pipeline, 0x10))(colour_pipeline) != 0u ||
        ((RefFn)PZ_SLOT(texture_pipeline, 0x10))(texture_pipeline) != 0u ||
        ((RefFn)PZ_SLOT(colour_root, 0x10))(colour_root) != 0u ||
        ((RefFn)PZ_SLOT(texture_root, 0x10))(texture_root) != 0u) {
        return 0x13Eu;
    }
    /* CreateQueryHeap (0x138): a timestamp heap of two queries, released to zero (the queries themselves run
     * in console_pipeline_app.c). */
    if (((CreatePipelineFn)PZ_SLOT(device, 0x138))(device, &kQueryHeapDesc, &kIidQueryHeap, &query_heap) != 0 ||
        query_heap == NULL || query_heap == (void*)(ULONG_PTR)0x1234u || ((RefFn)PZ_SLOT(query_heap, 0x10))(query_heap) != 0u) {
        return 0x13Fu;
    }
    return 0u;
}

/* ---- Step 7e: a heap, placed resources, a compute dispatch through root views, a draw into a placed
 * target ------------------------------------------------------------------------------------------ */

#include "console_frame_ps.h"
#include "console_probe_cs.h"

/* The heap and compute pipeline descriptions and their slots: console_guest_common.h. */

/* A 4 MiB default heap for every kind of resource; in it a 64 KiB buffer for unordered access at 0 and
 * the 64x64 render target (kTargetDesc) at 1 MiB. */
static const ProbeMemoryHeapDesc kMemoryHeap = {4ull << 20, {1u, 0u, 0u, 0u, 0u}, 0ull, 0u};
static const ProbeResourceDesc kPlacedBufferDesc = {1u, 0ull, 65536ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0x4u};
static ProbeComputePipelineDesc g_compute_pipeline;

/* Step 7e (0x140-0x14B). Device: CreateComputePipelineState 0x58, CreateHeap 0xe0, CreatePlacedResource
 * 0xe8; heap: GetDesc 0x40; resource: GetHeapProperties 0x70; list: Dispatch 0x70,
 * SetComputeRootSignature 0x108, SetComputeRoot32BitConstant 0x128, SetComputeRootShaderResourceView
 * 0x158, SetComputeRootUnorderedAccessView 0x168 (ReVIctory device.rs, resource.rs, list.rs). The
 * compute shader reads the upload buffer through a root view and writes the placed buffer through a
 * root unordered access view; the draw takes its vertices from the placed buffer and renders into the
 * placed texture; both are read back. 0 = passed, else the exit code. */
static DWORD ProbeHeapsAndCompute(void* device) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    static const float kColor[4] = {0.2f, 0.4f, 0.6f, 1.0f};
    /* The draw's colour: 0x40, 0xbf, 0x80, 0xff. */
    static const float kDrawColour[4] = {0.25f, 0.75f, 0.5f, 1.0f};
    /* A triangle over the target's right half, below its middle line: (32, 32), (64, 32), (64, 64). */
    static const float kTriangle[6] = {0.0f, 0.0f, 1.0f, 0.0f, 1.0f, -1.0f};
    static const ProbeViewport kViewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    static const ProbeRect kScissor = {0, 0, 64, 64};
    static const ProbeRootParameter kComputeParameters[3] = {
        {1u /* 32-bit constants */, 0u, {.constants = {2u, 0u, 1u}}, 0u /* all */, 0u},
        {3u /* SRV */, 0u, {.view = {1u, 0u}}, 0u, 0u},
        {4u /* UAV */, 0u, {.view = {0u, 0u}}, 0u, 0u},
    };
    static const ProbeRootParameter kDrawParameters[1] = {
        {1u /* 32-bit constants */, 0u, {.constants = {1u, 0u, 4u}}, 5u /* pixel */, 0u},
    };
    const unsigned int kSeed = 0x50000u;
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CreatePlacedFn place = (CreatePlacedFn)PZ_SLOT(device, 0xe8);
    CreateRootSignatureFn create_root = (CreateRootSignatureFn)PZ_SLOT(device, 0x80);
    void* fence = NULL;
    void* queue = NULL;
    void* allocator = NULL;
    void* list = NULL;
    void* upload = NULL;
    void* readback = NULL;
    void* heap = NULL;
    void* placed_buffer = NULL;
    void* placed_target = NULL;
    void* refused = (void*)(ULONG_PTR)0x1234u;
    void* rtv_heap = NULL;
    void* blob = NULL;
    void* error = NULL;
    void* compute_root = NULL;
    void* draw_root = NULL;
    void* compute_pipeline = NULL;
    void* draw_pipeline = NULL;
    void* mapped = NULL;
    unsigned char* bytes;
    const unsigned int* words;
    ProbeMemoryHeapDesc heap_desc;
    ProbeHeapProperties properties;
    unsigned int heap_flags = 0xffffffffu;
    ProbeRootSignatureDesc root_desc;
    ProbeFootprint footprint;
    ProbeBarrier barriers[2];
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    ProbeBufferView vertices;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned long long upload_address;
    unsigned long long buffer_address;
    unsigned long long target_address;
    unsigned long long rtv;
    unsigned int i;

    /* Objects for the work: fence, queue, allocator, list; an upload buffer (the compute source) and a
     * read-back buffer (the target at 0, the placed buffer's words at 32 KiB). */
    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, allocator, NULL, &kIidGraphicsCommandList, &list) != 0 ||
        create(device, &kUploadHeap, 0u, &kUploadDesc, 0xac3u, NULL, &kIidResource, &upload) != 0 ||
        create(device, &kReadbackHeap, 0u, &kUploadDesc, 0x400u, NULL, &kIidResource, &readback) != 0 ||
        ((MapFn)PZ_SLOT(upload, 0x40))(upload, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x140u;
    }
    /* The source: the triangle's six coordinates, then 0x1000 + i. */
    upload_address = ((AddressFn)PZ_SLOT(upload, 0x58))(upload);
    bytes = (unsigned char*)mapped;
    for (i = 0u; i < 6u; ++i) {
        ((float*)bytes)[i] = kTriangle[i];
    }
    for (i = 6u; i < 64u; ++i) {
        ((unsigned int*)bytes)[i] = 0x1000u + i;
    }
    ((UnmapFn)PZ_SLOT(upload, 0x48))(upload, 0u, NULL);

    /* CreateHeap (0xe0); GetDesc (0x40) gives the description back. */
    if (((CreateMemoryHeapFn)PZ_SLOT(device, 0xe0))(device, &kMemoryHeap, &kIidHeap, &heap) != 0 || heap == NULL ||
        ((MemoryHeapDescFn)PZ_SLOT(heap, 0x40))(heap, &heap_desc) != &heap_desc || heap_desc.size != (4ull << 20) ||
        heap_desc.properties.type != 1u || heap_desc.flags != 0u) {
        return 0x141u;
    }
    /* CreatePlacedResource (0xe8): the buffer at 0 (unordered access state), the target at 1 MiB (render
     * target state). GPU addresses are the heap's plus the offset; a placed resource has its heap's
     * properties (0x70). A buffer placed past the heap's end is invalid and leaves no object. */
    if (place(device, heap, 0ull, &kPlacedBufferDesc, 0x8u, NULL, &kIidResource, &placed_buffer) != 0 ||
        placed_buffer == NULL ||
        place(device, heap, 1ull << 20, &kTargetDesc, 0x4u, &kTargetClear, &kIidResource, &placed_target) != 0 ||
        placed_target == NULL) {
        return 0x142u;
    }
    buffer_address = ((AddressFn)PZ_SLOT(placed_buffer, 0x58))(placed_buffer);
    target_address = ((AddressFn)PZ_SLOT(placed_target, 0x58))(placed_target);
    if (buffer_address == 0ull || target_address != buffer_address + (1ull << 20) ||
        ((HeapPropertiesFn)PZ_SLOT(placed_buffer, 0x70))(placed_buffer, &properties, &heap_flags) != 0 ||
        properties.type != 1u || heap_flags != 0u) {
        return 0x142u;
    }
    if (place(device, heap, 4ull << 20, &kPlacedBufferDesc, 0x8u, NULL, &kIidResource, &refused) !=
            (PZ_HRESULT)0x80070057L ||
        refused != NULL) {
        return 0x143u;
    }

    /* Root signatures: the compute one (a constant at b2, a root view of t1, a root unordered access view
     * of u0, every stage) and the draw's (four constants at b1, pixel stage, input layout). */
    root_desc.parameter_count = 3u;
    root_desc.parameters = kComputeParameters;
    root_desc.sampler_count = 0u;
    root_desc.samplers = NULL;
    root_desc.flags = 0u;
    if (D3D12SerializeRootSignature(&root_desc, 1u, &blob, &error) != 0 || blob == NULL ||
        create_root(device, 0u, ((BlobPointerFn)PZ_SLOT(blob, 0x18))(blob), ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob),
                    &kIidRootSignature, &compute_root) != 0 ||
        compute_root == NULL || ((RefFn)PZ_SLOT(blob, 0x10))(blob) != 0u) {
        return 0x144u;
    }
    root_desc.parameter_count = 1u;
    root_desc.parameters = kDrawParameters;
    root_desc.flags = 0x1u;
    blob = NULL;
    if (D3D12SerializeRootSignature(&root_desc, 1u, &blob, &error) != 0 || blob == NULL ||
        create_root(device, 0u, ((BlobPointerFn)PZ_SLOT(blob, 0x18))(blob), ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob),
                    &kIidRootSignature, &draw_root) != 0 ||
        draw_root == NULL || ((RefFn)PZ_SLOT(blob, 0x10))(blob) != 0u) {
        return 0x144u;
    }
    /* The compute pipeline (CreateComputePipelineState, 0x58); the draw's from the plain description
     * (0x50): step 7d's description with this root signature and the root-constant pixel shader. */
    g_compute_pipeline.root = compute_root;
    g_compute_pipeline.cs.code = kProbeCs;
    g_compute_pipeline.cs.size = sizeof(kProbeCs);
    if (((CreatePipelineFn)PZ_SLOT(device, 0x58))(device, &g_compute_pipeline, &kIidPipelineState, &compute_pipeline) !=
            0 ||
        compute_pipeline == NULL) {
        return 0x145u;
    }
    g_colour_pipeline.root = draw_root;
    g_colour_pipeline.ps.code = kFramePs;
    g_colour_pipeline.ps.size = sizeof(kFramePs);
    if (((CreatePipelineFn)PZ_SLOT(device, 0x50))(device, &g_colour_pipeline, &kIidPipelineState, &draw_pipeline) != 0 ||
        draw_pipeline == NULL) {
        return 0x145u;
    }
    /* The placed target's render target view (0xa0). */
    if (((CreateHeapFn)PZ_SLOT(device, 0x70))(device, &kRtvHeap, &kIidDescriptorHeap, &rtv_heap) != 0) {
        return 0x146u;
    }
    rtv = ((AddressFn)PZ_SLOT(rtv_heap, 0x48))(rtv_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, placed_target, NULL, rtv);

    /* The list. Compute: root signature (0x108), pipeline (0xc8), the seed (0x128), the source as a root
     * view (0x158), the placed buffer as a root unordered access view (0x168), one group of 64 (0x70).
     * Then the placed buffer becomes a vertex buffer; the placed target is set, cleared and drawn into
     * with the triangle the dispatch wrote; both are copied to the read-back buffer. */
    ((SetObjectFn)PZ_SLOT(list, 0x108))(list, compute_root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, compute_pipeline);
    ((RootConstantFn)PZ_SLOT(list, 0x128))(list, 0u, kSeed, 0u);
    ((RootAddressFn)PZ_SLOT(list, 0x158))(list, 1u, upload_address);
    ((RootAddressFn)PZ_SLOT(list, 0x168))(list, 2u, buffer_address);
    ((DispatchFn)PZ_SLOT(list, 0x70))(list, 1u, 1u, 1u);
    barriers[0].type = 0u;
    barriers[0].flags = 0u;
    barriers[0].resource = placed_buffer;
    barriers[0].subresource = 0xffffffffu;
    barriers[0].before = 0x8u;
    barriers[0].after = 0x1u; /* vertex and constant buffer */
    if (((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, barriers) != 0u) {
        return 0x147u;
    }
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ClearRtvFn)PZ_SLOT(list, 0x1a0))(list, rtv, kColor, 0u, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u); /* triangle list */
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, draw_root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, draw_pipeline);
    ((RootConstantsFn)PZ_SLOT(list, 0x140))(list, 0u, 4u, kDrawColour, 0u);
    vertices.location = buffer_address;
    vertices.size = 24u;
    vertices.stride_or_format = 8u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 3u, 1u, 0u, 0u);
    barriers[0].before = 0x1u;
    barriers[0].after = 0x800u;
    barriers[1] = barriers[0];
    barriers[1].resource = placed_target;
    barriers[1].before = 0x4u;
    (void)((BarrierFn)PZ_SLOT(list, 0xd0))(list, 2u, barriers);
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTargetDesc, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    to.resource = readback;
    to.type = 1u;
    to.pad = 0u;
    to.at = footprint;
    from.resource = placed_target;
    from.type = 0u;
    from.pad = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    ((CopyBufferFn)PZ_SLOT(list, 0x78))(list, readback, 32768ull, placed_buffer, 0ull, 256ull);
    if (((MethodFn)PZ_SLOT(list, 0x48))(list) != 0) {
        return 0x147u;
    }
    if (RunAndWait(queue, list, fence, 5ull) != 0u) {
        return 0x148u;
    }

    /* What the dispatch wrote: the triangle as it was, every other word plus the seed. */
    if (((MapFn)PZ_SLOT(readback, 0x40))(readback, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x149u;
    }
    words = (const unsigned int*)((const unsigned char*)mapped + 32768);
    for (i = 0u; i < 6u; ++i) {
        if (((const float*)words)[i] != kTriangle[i]) {
            return 0x149u;
        }
    }
    for (i = 6u; i < 64u; ++i) {
        if (words[i] != 0x1000u + i + kSeed) {
            return 0x149u;
        }
    }
    /* The pixels: (60, 40) is inside the triangle - the root constants' colour; (40, 60) and (16, 16) are
     * outside - the clear colour. */
    bytes = (unsigned char*)mapped + footprint.offset;
    if (!PixelIs(bytes, footprint.row_pitch, 60u, 40u, 0x40u, 0xbfu, 0x80u)) {
        return 0x14Au;
    }
    if (!PixelIs(bytes, footprint.row_pitch, 40u, 60u, 0x33u, 0x66u, 0x99u) ||
        !PixelIs(bytes, footprint.row_pitch, 16u, 16u, 0x33u, 0x66u, 0x99u)) {
        return 0x14Au;
    }
    ((UnmapFn)PZ_SLOT(readback, 0x48))(readback, 0u, NULL);

    /* Release (0x10): the heap first - its placed resources still hold it (two references left) - then
     * everything else to zero; the last placed resource lets the heap go. */
    if (((RefFn)PZ_SLOT(heap, 0x10))(heap) != 2u) {
        return 0x14Bu;
    }
    if (((RefFn)PZ_SLOT(list, 0x10))(list) != 0u || ((RefFn)PZ_SLOT(allocator, 0x10))(allocator) != 0u ||
        ((RefFn)PZ_SLOT(queue, 0x10))(queue) != 0u || ((RefFn)PZ_SLOT(fence, 0x10))(fence) != 0u ||
        ((RefFn)PZ_SLOT(upload, 0x10))(upload) != 0u || ((RefFn)PZ_SLOT(readback, 0x10))(readback) != 0u ||
        ((RefFn)PZ_SLOT(placed_buffer, 0x10))(placed_buffer) != 0u ||
        ((RefFn)PZ_SLOT(placed_target, 0x10))(placed_target) != 0u ||
        ((RefFn)PZ_SLOT(rtv_heap, 0x10))(rtv_heap) != 0u ||
        ((RefFn)PZ_SLOT(compute_pipeline, 0x10))(compute_pipeline) != 0u ||
        ((RefFn)PZ_SLOT(draw_pipeline, 0x10))(draw_pipeline) != 0u ||
        ((RefFn)PZ_SLOT(compute_root, 0x10))(compute_root) != 0u ||
        ((RefFn)PZ_SLOT(draw_root, 0x10))(draw_root) != 0u) {
        return 0x14Bu;
    }
    return 0u;
}

#else

/* Built without shaders: the draw steps do not run, and the exit code says so (0x600C). */
static DWORD ProbeDraws(void* device) {
    (void)device;
    return 0u;
}
static DWORD ProbeHeapsAndCompute(void* device) {
    (void)device;
    return 0u;
}

#endif

/* Step 7: the console device answers through its function table. 0 = passed, else the exit code. */
static DWORD ProbeConsoleDevice(void* device) {
    static const unsigned int kLevels[4] = {0xb000u, 0xc000u, 0xc100u, 0xd000u};
    void* same = NULL;
    void* fence = NULL;
    ProbeFeatureLevels levels;
    DWORD commands;

    /* QueryInterface / AddRef / Release (0x00, 0x08, 0x10). */
    if (((QueryFn)PZ_SLOT(device, 0x00))(device, &IID_ID3D12Device, &same) != 0 || same != device) {
        return 0x10Bu;
    }
    if (((RefFn)PZ_SLOT(device, 0x10))(device) != 1u) {
        return 0x10Cu;
    }
    same = NULL;
    if (((QueryFn)PZ_SLOT(device, 0x00))(device, &kIidUnknown, &same) != 0 || same != device) {
        return 0x10Du;
    }
    if (((RefFn)PZ_SLOT(device, 0x08))(device) != 3u || ((RefFn)PZ_SLOT(device, 0x10))(device) != 2u ||
        ((RefFn)PZ_SLOT(device, 0x10))(device) != 1u) {
        return 0x10Eu;
    }
    /* GetNodeCount (0x38), GetDescriptorHandleIncrementSize (0x78), CheckFeatureSupport (0x68),
     * GetDeviceRemovedReason (0x128). */
    if (((NodeCountFn)PZ_SLOT(device, 0x38))(device) != 1u) {
        return 0x10Fu;
    }
    if (((IncrementFn)PZ_SLOT(device, 0x78))(device, 0u) != 32u || ((IncrementFn)PZ_SLOT(device, 0x78))(device, 2u) != 128u) {
        return 0x110u;
    }
    levels.count = 4u;
    levels.requested = kLevels;
    levels.highest = 0u;
    if (((FeatureFn)PZ_SLOT(device, 0x68))(device, 2u, &levels, (unsigned int)sizeof(levels)) != 0 ||
        levels.highest != 0xc100u) {
        return 0x111u;
    }
    if (((RemovedFn)PZ_SLOT(device, 0x128))(device) != 0) {
        return 0x112u;
    }
    /* CreateFence (0x120), then the fence's Signal (0x50), GetCompletedValue (0x40), its value at its
     * GPU address (console slot 0x60) and Release (0x10). */
    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 1ull, 0u, &kIidFence, &fence) != 0 || fence == NULL) {
        return 0x113u;
    }
    if (((FenceSignalFn)PZ_SLOT(fence, 0x50))(fence, 5ull) != 0 || ((FenceValueFn)PZ_SLOT(fence, 0x40))(fence) != 5ull ||
        *(const unsigned long long*)(ULONG_PTR)((FenceValueFn)PZ_SLOT(fence, 0x60))(fence) != 5ull) {
        return 0x114u;
    }
    if (((RefFn)PZ_SLOT(fence, 0x10))(fence) != 0u) {
        return 0x115u;
    }
    /* Command queue, allocator and list (0x118-0x125). (Code 0x116 is retired: it was "CreateCommandQueue
     * does not fail with E_NOTIMPL" before the queue existed.) */
    commands = ProbeCommandObjects(device);
    if (commands != 0u) {
        return commands;
    }
    /* Resources, descriptor heaps, views; a list renders into a texture that is read back (0x127-0x132). */
    commands = ProbeResources(device);
    if (commands != 0u) {
        return commands;
    }
    /* Root signatures, pipeline states and two draws that are read back (0x133-0x13F). */
    commands = ProbeDraws(device);
    if (commands != 0u) {
        return commands;
    }
    /* A heap and placed resources, a compute dispatch through root views and a draw into a placed target,
     * read back (0x140-0x14B). */
    commands = ProbeHeapsAndCompute(device);
    if (commands != 0u) {
        return commands;
    }
    /* The creation reference. */
    if (((RefFn)PZ_SLOT(device, 0x10))(device) != 0u) {
        return 0x117u;
    }
    return 0u;
}

/* Identifiers of a runtime area nobody implements (made up for this probe). */
static const GUID kProbeProvider = {0x70726f62u, 0x0001u, 0x4000u, {0x80u, 0x00u, 0x50u, 0x5au, 0x70u, 0x72u, 0x6fu, 0x62u}};
static const GUID kProbeInterface = {0x70726f62u, 0x0002u, 0x4000u, {0x80u, 0x00u, 0x50u, 0x5au, 0x70u, 0x72u, 0x6fu, 0x62u}};

DWORD __stdcall ConsoleProbeEntry(void) {
    HMODULE runtime;
    InitializeApiImplEx2Fn initialize;
    QueryApiImplFn query;
    XErrorReportFn report;
    UninitializeApiImplFn uninitialize;
    void* object = (void*)(ULONG_PTR)0x1234u;
    void* device = (void*)(ULONG_PTR)0x1234u;
    /* The creation parameters begin with the interface version (2.4, as ReVIctory's device.rs
     * checked its layouts against); the rest is not read yet. */
    static const unsigned int kParameters[16] = {0x00020004u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    DWORD step7;
    PZ_HRESULT hr;
    ProbeVirtualMemory virtual_memory;

    /* 1. Static import of a console-only module. */
    if (XGameRuntimeInitialize() != 0) {
        return 0x101u;
    }

    /* 2. The runtime stub's way in: load by name, look the entry points up. */
    runtime = LoadLibraryExA("xgameruntime.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (runtime == NULL) {
        return 0x102u;
    }
    if (GetModuleHandleA("xgameruntime.dll") != runtime) {
        return 0x103u;
    }
    initialize = (InitializeApiImplEx2Fn)GetProcAddress(runtime, "InitializeApiImplEx2");
    query = (QueryApiImplFn)GetProcAddress(runtime, "QueryApiImpl");
    report = (XErrorReportFn)GetProcAddress(runtime, "XErrorReport");
    uninitialize = (UninitializeApiImplFn)GetProcAddress(runtime, "UninitializeApiImpl");
    if (initialize == NULL || query == NULL || report == NULL || uninitialize == NULL) {
        return 0x104u;
    }
    if (initialize(1ull, 2ull, 0ull, NULL) != 0) {
        return 0x105u;
    }

    /* 3. An area that is not implemented fails and leaves the object untouched. */
    hr = query(&kProbeProvider, &kProbeInterface, &object);
    if (hr >= 0 || object != (void*)(ULONG_PTR)0x1234u) {
        return 0x106u;
    }
    report(hr, "console probe: runtime area not available");

    /* 4. An entry point the module does not have is not found. */
    if (GetProcAddress(runtime, "ConsoleProbeNoSuchEntry") != NULL) {
        return 0x107u;
    }

    /* 5. Data import from the console graphics module. */
    if (IID_ID3D12Device.Data1 != 0x189819f1u || IID_ID3D12Device.Data4[7] != 0xf7u) {
        return 0x108u;
    }

    /* 6. Graphics virtual memory, configured before any graphics allocation as titles do: the range
     * graphics addresses fall in. Then console device creation: either a device, or a clean failure
     * with a null device. */
    virtual_memory.flags = 0u;
    virtual_memory.page_table_pages = 7u;
    virtual_memory.preserved_bytes = 0u;
    virtual_memory.lowest = 0ull;
    virtual_memory.highest = 0ull;
    if (D3D12ConfigureVirtualMemoryX(&virtual_memory) != 0 || virtual_memory.lowest == 0ull ||
        virtual_memory.highest <= virtual_memory.lowest ||
        (unsigned long long)(ULONG_PTR)&virtual_memory < virtual_memory.lowest ||
        (unsigned long long)(ULONG_PTR)&virtual_memory > virtual_memory.highest) {
        return 0x126u;
    }
    hr = D3D12XboxCreateDevice(NULL, kParameters, &IID_ID3D12Device, &device);
    /* 7. The device answers through its function table. */
    step7 = (hr >= 0 && device != NULL) ? ProbeConsoleDevice(device) : 0u;
    uninitialize();
    XGameRuntimeUninitialize();
    if (hr >= 0) {
        if (device == NULL) {
            return 0x109u;
        }
#if defined(PZ_CONSOLE_PROBE_SHADERS)
        return step7 != 0u ? step7 : 0x600Du;
#else
        return step7 != 0u ? step7 : 0x600Cu;
#endif
    }
    return device == NULL ? 0x600Eu : 0x10Au;
}
