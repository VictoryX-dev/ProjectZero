// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console pipeline guest: pipeline states and the device slots around them that a title's renderer
 * uses, each checked by what the GPU wrote. Written for Project Zero; freestanding (no C runtime, zero Project
 * Zero headers), calling the console graphics objects through their function tables like the other console
 * guests (console_guest_common.h). Built only with the probe's shaders (console_probe_shaders.hlsl).
 *
 * Submissions on one direct queue, each waited for with the queue's fence signal:
 *   1. integer render targets with blending on: a 64x64 R8G8B8A8_UINT target cleared to (1, 2, 3, 4) is drawn
 *      over by a pipeline from the plain description (0x50, words (10, 20, 30, 40)) and its left half by one
 *      from a stream (0x2b0, words (5, 6, 7, 8)), both with additive blending on every target. The console
 *      does not blend integer targets: every pixel must be the words of the last draw over it, as they are.
 *   2. a compute pipeline X (0x1f0) without console extensions: cs_fill (a root constant, a root shader
 *      resource view, a root unordered access view) run over 64 words, which are read back and compared.
 *      With one extension it is refused (E_NOTIMPL, no object): what extensions set is not known.
 *   3. a console sampler (0x1e8: magnification bilinear, minification and mips point, clamped): a 2x2 texture
 *      (red 0 in its left column, 255 in its right) magnified over a 64x64 target through ps_texture; red rises
 *      from 0 at the left edge through the middle to 255 at the right edge, as bilinear filtering does. A
 *      sampler with a comparison function is refused and its descriptor stays empty.
 *   4. queries (0x138, list 0xe0 / 0xe8 / 0xf0): a timestamp before and after, and an occlusion query around,
 *      a draw over the left half of step 1's 64x64 target; resolved into a readback buffer: 2048 samples
 *      passed, the second timestamp after the first. A pipeline statistics heap is refused.
 *   5. indirect execution (0x148, list 0x1d8): a command signature of a root constant and a dispatch runs
 *      cs_fill from records in a buffer, the count (1 of at most 2) read from the same buffer; the words read
 *      back carry the first record's seed. A signature of a vertex buffer view is refused.
 *   6. a render target in the guest's own memory (0x428 with the render target flag): step 3's draw renders
 *      into it, it is read back, then sampled through a view made by its address (0x230); both carry the
 *      draw's pixels. Its contents exist on the host alone (a limit recorded once).
 *   7. page pools (0x250 / 0x258): registered with distinct handles, unaligned or empty ones refused,
 *      unregistered once.
 *   8. the queue's own slots past Signal: GetTimestampFrequency is nonzero and GetDesc gives the direct type
 *      the queue was created with.
 *
 * Built twice. console_pipeline_app creates its device as ID3D12Device and runs on the older queue and list
 * layouts. console_pipeline_newer_app (PZ_NEWER_LAYOUTS) creates it as ID3D12Device11 and runs the same steps
 * on the newer layouts (ReVIctory device.rs `NEWER`, queue.rs / list.rs `newer_slot`): queue methods from
 * Signal on two slots later (Signal 0x80, GetTimestampFrequency 0x90, GetDesc 0xe0), list methods from 0x1d8
 * on two slots later (ExecuteIndirect 0x1e8); the slots before them are the same. It also runs
 *   9. the methods only the newer layouts have: the queue's two markers (0x70 / 0x78), then an empty
 *      submission; the list's sample mask (0x470), barrier groups (0x490) and upload allocation (0x4a0, null).
 *
 * Exit code: 0 when every step worked; 0x600E when the device was refused cleanly (as on a machine without
 * a hardware D3D12 adapter); else 0x5xx naming the step that failed (see the returns below).
 */
#if defined(PZ_NEWER_LAYOUTS)
#define PZ_QUEUE_SIGNAL 0x80u
#define PZ_QUEUE_FREQUENCY 0x90u
#define PZ_QUEUE_DESC 0xe0u
#define PZ_LIST_EXECUTE_INDIRECT 0x1e8u
#else
#define PZ_QUEUE_FREQUENCY 0x80u
#define PZ_QUEUE_DESC 0xd0u
#define PZ_LIST_EXECUTE_INDIRECT 0x1d8u
#endif
#include "console_guest_common.h"

/* DXIL of console_probe_shaders.hlsl, compiled by dxc.exe at build time (generated, not committed). */
#include "console_probe_vs.h"
#include "console_pipeline_ps_uint.h"
#include "console_probe_cs.h"
#include "console_probe_ps_texture.h"

#define PZ_GENERIC_READ 0xac3u
#define PZ_COPY_DEST 0x400u
#define PZ_COPY_SOURCE 0x800u
#define PZ_RENDER_TARGET 0x4u
#define PZ_UINT_FORMAT 30u /* R8G8B8A8_UINT */

typedef struct PipelineObjects {
    void* fence;
    void* queue;
    void* allocator;
    void* list;
    void* vertices;     /* shared: two triangles over the whole target */
    void* uint_root;    /* 1 */
    void* uint_plain;
    void* uint_stream;
    void* uint_target;
    void* uint_pixels;
    void* rtv_heap;
    void* fill_root;    /* 2 */
    void* fill_pipeline;
    void* words;
    void* written;
    void* words_back;
    void* texels;       /* 3 */
    void* texels_upload;
    void* sample_root;
    void* sample_pipeline;
    void* sample_target;
    void* sample_pixels;
    void* view_heap;
    void* sampler_heap;
    void* sample_rtv_heap;
    void* occlusion;    /* 4 */
    void* timestamps;
    void* results;
    void* signature;    /* 5 */
    void* records;
    void* title_target; /* 6 */
    void* title_pixels;
    void* title_rtv_heap;
    void* title_views;
} PipelineObjects;
static PipelineObjects g_objects;
static unsigned long long g_fence_value;

static const ProbeInputElement kElements[1] = {{"POSITION", 0u, 16u /* R32G32_FLOAT */, 0u, 0u, 0u, 0u}};
static const ProbeViewport kViewport = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
static const ProbeRect kScissor = {0, 0, 64, 64};
static const ProbeRect kLeftHalf = {0, 0, 32, 64};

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

/* Closes the list, runs it, waits for it; the allocator and list are reset for the next submission. */
static DWORD Submit(DWORD failed) {
    PipelineObjects* o = &g_objects;
    if (((MethodFn)PZ_SLOT(o->list, 0x48))(o->list) != 0) {
        return failed;
    }
    ++g_fence_value;
    if (RunAndWait(o->queue, o->list, o->fence, g_fence_value) != 0u ||
        ((MethodFn)PZ_SLOT(o->allocator, 0x40))(o->allocator) != 0 ||
        ((ListResetFn)PZ_SLOT(o->list, 0x50))(o->list, o->allocator, NULL) != 0) {
        return failed + 1u;
    }
    return 0u;
}

/* A root signature from a 1.0 description (D3D12SerializeRootSignature, then 0x80); 0 if refused. */
static void* MakeRoot(void* device, const ProbeRootParameter* parameters, unsigned int count, unsigned int flags) {
    ProbeRootSignatureDesc desc;
    void* blob = NULL;
    void* error = NULL;
    void* root = NULL;
    desc.parameter_count = count;
    desc.parameters = parameters;
    desc.sampler_count = 0u;
    desc.samplers = NULL;
    desc.flags = flags;
    if (D3D12SerializeRootSignature(&desc, 1u, &blob, &error) != 0 || blob == NULL) {
        return NULL;
    }
    if (((CreateRootSignatureFn)PZ_SLOT(device, 0x80))(device, 0u, ((BlobPointerFn)PZ_SLOT(blob, 0x18))(blob),
                                                       ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob), &kIidRootSignature,
                                                       &root) != 0) {
        root = NULL;
    }
    (void)((RefFn)PZ_SLOT(blob, 0x10))(blob);
    return root;
}

/* Additive blending (one + one) on every target. */
static void AddingBlend(ProbeTargetBlend* blend) {
    unsigned int i;
    for (i = 0u; i < 8u; ++i) {
        blend[i].enable = 1u;
        blend[i].src = 2u;  /* one */
        blend[i].dst = 2u;  /* one */
        blend[i].op = 1u;   /* add */
        blend[i].src_alpha = 2u;
        blend[i].dst_alpha = 2u;
        blend[i].op_alpha = 1u;
        blend[i].logic_op = 4u;
        blend[i].write_mask = 0xfu;
    }
}

/* ---- 1. integer render targets with blending on (0x501-0x50A) ----------------------------------------- */

static ProbeGraphicsPipelineDesc g_uint_pipeline;
static unsigned long long g_uint_stream[72];

static void StreamPut32(unsigned int at, unsigned int value) {
    ((unsigned int*)g_uint_stream)[at / 4u] = value;
}
static void StreamPut64(unsigned int at, unsigned long long value) {
    g_uint_stream[at / 8u] = value;
}

/* Root constants (b3, four words), then the draw over the whole viewport within the scissor. */
static void DrawWords(void* pipeline, const unsigned int* words, const ProbeRect* scissor) {
    void* list = g_objects.list;
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, pipeline);
    ((RootConstantsFn)PZ_SLOT(list, 0x140))(list, 0u, 4u, words, 0u);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, scissor);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 6u, 1u, 0u, 0u);
}

static DWORD IntegerTargets(void* device) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    static const ProbeResourceDesc kTarget = {3u, 0ull, 64ull, 64u, 1u, 1u, PZ_UINT_FORMAT, 1u, 0u, 0u, 0x1u};
    static const ProbeResourceDesc kPixels = {1u, 0ull, 16384ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    static const ProbeClearValue kClear = {PZ_UINT_FORMAT, {1.0f, 2.0f, 3.0f, 4.0f}};
    static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
    static const ProbeRootParameter kWords[1] = {{1u /* 32-bit constants */, 0u, {.constants = {3u, 0u, 4u}}, 5u, 0u}};
    static const unsigned int kAll[4] = {10u, 20u, 30u, 40u};
    static const unsigned int kLeft[4] = {5u, 6u, 7u, 8u};
    static const float kClearColour[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    PipelineObjects* o = &g_objects;
    void* list = o->list;
    ProbeStreamDesc stream;
    ProbeFootprint footprint;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    ProbeBufferView vertices;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned long long rtv;
    unsigned char* bytes;
    unsigned int i;
    unsigned int x;
    unsigned int y;
    DWORD r;

    o->uint_root = MakeRoot(device, kWords, 1u, 0x1u);
    if (o->uint_root == NULL) {
        return 0x501u;
    }
    /* The plain description (0x50). */
    g_uint_pipeline.root = o->uint_root;
    g_uint_pipeline.vs.code = kProbeVs;
    g_uint_pipeline.vs.size = sizeof(kProbeVs);
    g_uint_pipeline.ps.code = kPipelinePsUint;
    g_uint_pipeline.ps.size = sizeof(kPipelinePsUint);
    AddingBlend(g_uint_pipeline.blend);
    g_uint_pipeline.sample_mask = 0xffffffffu;
    SolidNoCull(&g_uint_pipeline.rasterizer);
    NoDepth(&g_uint_pipeline.depth_stencil);
    g_uint_pipeline.input_layout.elements = kElements;
    g_uint_pipeline.input_layout.count = 1u;
    g_uint_pipeline.topology_type = 3u;
    g_uint_pipeline.target_count = 1u;
    g_uint_pipeline.target_formats[0] = PZ_UINT_FORMAT;
    g_uint_pipeline.sample_count = 1u;
    if (((CreatePipelineFn)PZ_SLOT(device, 0x50))(device, &g_uint_pipeline, &kIidPipelineState, &o->uint_plain) != 0 ||
        o->uint_plain == NULL) {
        return 0x502u;
    }
    /* The stream (0x2b0): root signature (0), vertex and pixel shaders (1, 2), input layout (12), topology
     * type (14), render target formats (15), rasterizer (10), depth-stencil (11), blend (8). */
    StreamPut32(0u, 0u);
    StreamPut64(8u, (unsigned long long)(ULONG_PTR)o->uint_root);
    StreamPut32(16u, 1u);
    StreamPut64(24u, (unsigned long long)(ULONG_PTR)kProbeVs);
    StreamPut64(32u, sizeof(kProbeVs));
    StreamPut32(40u, 2u);
    StreamPut64(48u, (unsigned long long)(ULONG_PTR)kPipelinePsUint);
    StreamPut64(56u, sizeof(kPipelinePsUint));
    StreamPut32(64u, 12u);
    StreamPut64(72u, (unsigned long long)(ULONG_PTR)kElements);
    StreamPut32(80u, 1u);
    StreamPut32(88u, 14u);
    StreamPut32(92u, 3u);
    StreamPut32(96u, 15u);
    StreamPut32(100u, PZ_UINT_FORMAT);
    StreamPut32(132u, 1u);
    StreamPut32(136u, 10u);
    SolidNoCull((ProbeRasterizer*)((unsigned char*)g_uint_stream + 140));
    StreamPut32(184u, 11u);
    NoDepth((ProbeDepthStencil*)((unsigned char*)g_uint_stream + 188));
    StreamPut32(240u, 8u);
    /* D3D12_BLEND_DESC at +4: alpha to coverage, independent blend, then the eight targets. */
    AddingBlend((ProbeTargetBlend*)((unsigned char*)g_uint_stream + 252));
    stream.size = 576ull;
    stream.stream = g_uint_stream;
    if (((CreatePipelineFn)PZ_SLOT(device, 0x2b0))(device, &stream, &kIidPipelineState, &o->uint_stream) != 0 ||
        o->uint_stream == NULL) {
        return 0x503u;
    }

    if (create(device, &kDefaultHeap, 0u, &kTarget, PZ_RENDER_TARGET, &kClear, &kIidResource, &o->uint_target) != 0 ||
        create(device, &kReadbackHeap, 0u, &kPixels, PZ_COPY_DEST, NULL, &kIidResource, &o->uint_pixels) != 0 ||
        ((CreateHeapFn)PZ_SLOT(device, 0x70))(device, &kRtvHeap, &kIidDescriptorHeap, &o->rtv_heap) != 0) {
        return 0x504u;
    }
    rtv = ((AddressFn)PZ_SLOT(o->rtv_heap, 0x48))(o->rtv_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->uint_target, NULL, rtv);

    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ClearRtvFn)PZ_SLOT(list, 0x1a0))(list, rtv, kClearColour, 0u, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u);
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->uint_root);
    vertices.location = ((AddressFn)PZ_SLOT(o->vertices, 0x58))(o->vertices);
    vertices.size = 48u;
    vertices.stride_or_format = 8u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    DrawWords(o->uint_plain, kAll, &kScissor);
    DrawWords(o->uint_stream, kLeft, &kLeftHalf);
    Transition(o->uint_target, PZ_RENDER_TARGET, PZ_COPY_SOURCE);
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTarget, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    to.resource = o->uint_pixels;
    to.type = 1u;
    to.pad = 0u;
    to.at = footprint;
    from.resource = o->uint_target;
    from.type = 0u;
    from.pad = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    r = Submit(0x505u);
    if (r != 0u) {
        return r;
    }
    bytes = MapBytes(o->uint_pixels);
    if (bytes == NULL) {
        return 0x507u;
    }
    for (y = 0u; y < 64u; ++y) {
        for (x = 0u; x < 64u; ++x) {
            const unsigned int* want = x < 32u ? kLeft : kAll;
            const unsigned char* p = bytes + footprint.offset + y * footprint.row_pitch + x * 4u;
            for (i = 0u; i < 4u; ++i) {
                if (p[i] != want[i]) {
                    Unmap(o->uint_pixels);
                    return x < 32u ? 0x508u : 0x509u;
                }
            }
        }
    }
    Unmap(o->uint_pixels);
    return 0u;
}

/* ---- 2. a compute pipeline X (0x510-0x516) --------------------------------------------------------- */

#define PZ_WORDS 64u
#define PZ_SEED 0x50000u

typedef PZ_HRESULT(__stdcall* CreateComputeXFn)(void* self, const ProbeComputePipelineDesc* desc, unsigned int count,
                                                const void* extensions, const GUID* iid, void** out);
static ProbeComputePipelineDesc g_fill_pipeline;

static DWORD ComputePipelineX(void* device) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CreateComputeXFn create_x = (CreateComputeXFn)PZ_SLOT(device, 0x1f0);
    static const ProbeRootParameter kParameters[3] = {
        {1u /* 32-bit constants */, 0u, {.constants = {2u, 0u, 1u}}, 0u /* all */, 0u},
        {3u /* SRV */, 0u, {.view = {1u, 0u}}, 0u, 0u},
        {4u /* UAV */, 0u, {.view = {0u, 0u}}, 0u, 0u},
    };
    static const ProbeResourceDesc kWordsBuffer = {1u, 0ull, PZ_WORDS * 4ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    static const ProbeResourceDesc kWrittenBuffer = {1u, 0ull, PZ_WORDS * 4ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0x4u};
    static const unsigned int kExtension[16] = {0u};
    PipelineObjects* o = &g_objects;
    void* list = o->list;
    void* refused = (void*)(ULONG_PTR)0x1234u;
    unsigned int* words;
    unsigned int i;
    DWORD r;

    o->fill_root = MakeRoot(device, kParameters, 3u, 0u);
    if (o->fill_root == NULL) {
        return 0x510u;
    }
    g_fill_pipeline.root = o->fill_root;
    g_fill_pipeline.cs.code = kProbeCs;
    g_fill_pipeline.cs.size = sizeof(kProbeCs);
    if (create_x(device, &g_fill_pipeline, 0u, NULL, &kIidPipelineState, &o->fill_pipeline) != 0 ||
        o->fill_pipeline == NULL) {
        return 0x511u;
    }
    /* With a console extension: refused, no object. */
    if (create_x(device, &g_fill_pipeline, 1u, kExtension, &kIidPipelineState, &refused) != (PZ_HRESULT)0x80004001L ||
        refused != NULL) {
        return 0x512u;
    }
    if (create(device, &kUploadHeap, 0u, &kWordsBuffer, PZ_GENERIC_READ, NULL, &kIidResource, &o->words) != 0 ||
        create(device, &kDefaultHeap, 0u, &kWrittenBuffer, 0x8u, NULL, &kIidResource, &o->written) != 0 ||
        create(device, &kReadbackHeap, 0u, &kWordsBuffer, PZ_COPY_DEST, NULL, &kIidResource, &o->words_back) != 0) {
        return 0x513u;
    }
    words = (unsigned int*)MapBytes(o->words);
    if (words == NULL) {
        return 0x513u;
    }
    for (i = 0u; i < PZ_WORDS; ++i) {
        words[i] = 0x7000u + i * 3u;
    }
    Unmap(o->words);
    ((SetObjectFn)PZ_SLOT(list, 0x108))(list, o->fill_root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->fill_pipeline);
    ((RootConstantFn)PZ_SLOT(list, 0x128))(list, 0u, PZ_SEED, 0u);
    ((RootAddressFn)PZ_SLOT(list, 0x158))(list, 1u, ((AddressFn)PZ_SLOT(o->words, 0x58))(o->words));
    ((RootAddressFn)PZ_SLOT(list, 0x168))(list, 2u, ((AddressFn)PZ_SLOT(o->written, 0x58))(o->written));
    ((DispatchFn)PZ_SLOT(list, 0x70))(list, 1u, 1u, 1u);
    Transition(o->written, 0x8u, PZ_COPY_SOURCE);
    ((CopyBufferFn)PZ_SLOT(list, 0x78))(list, o->words_back, 0ull, o->written, 0ull, PZ_WORDS * 4ull);
    r = Submit(0x514u);
    if (r != 0u) {
        return r;
    }
    words = (unsigned int*)MapBytes(o->words_back);
    if (words == NULL) {
        return 0x516u;
    }
    for (i = 0u; i < PZ_WORDS; ++i) {
        const unsigned int v = 0x7000u + i * 3u;
        if (words[i] != (i < 6u ? v : v + PZ_SEED)) {
            Unmap(o->words_back);
            return 0x516u;
        }
    }
    Unmap(o->words_back);
    return 0u;
}

/* ---- 3. a console sampler (0x520-0x52A) ---------------------------------------------------------------- */

typedef void(__stdcall* CreateSamplerXFn)(void* self, const unsigned int* desc, unsigned long long handle);
static ProbeGraphicsPipelineDesc g_sample_pipeline;

/* The red channel of pixel (x, y) of the read-back footprint; the other channels must be the texels'. */
static int RedAt(const unsigned char* base, unsigned int pitch, unsigned int x, unsigned int y, unsigned int* red) {
    const unsigned char* p = base + (unsigned long long)y * pitch + x * 4u;
    *red = p[0];
    return p[1] == 0x40u && p[2] == 0x80u && p[3] == 0xffu;
}

static DWORD ConsoleSampler(void* device) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CreateHeapFn create_heap = (CreateHeapFn)PZ_SLOT(device, 0x70);
    CreateSamplerXFn sampler_x = (CreateSamplerXFn)PZ_SLOT(device, 0x1e8);
    static const ProbeResourceDesc kTexels = {3u, 0ull, 2ull, 2u, 1u, 1u, 28u, 1u, 0u, 0u, 0u};
    static const ProbeResourceDesc kUpload = {1u, 0ull, 1024ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    static const ProbeResourceDesc kTarget = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u};
    static const ProbeResourceDesc kPixels = {1u, 0ull, 16384ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kViewHeap = {0u, 1u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kSamplerHeap = {1u, 2u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
    static const ProbeRange kTexelRange[1] = {{0u /* SRV */, 1u, 0u, 0u, 0u}};
    static const ProbeRange kSamplerRange[1] = {{3u /* sampler */, 1u, 0u, 0u, 0u}};
    /* The console's sampler: flags, magnification (bilinear), minification (point), mip (point), depth filter,
     * filter mode, address modes (clamp), minimum and maximum LOD, bias, secondary bias, anisotropy, its bias
     * and threshold, comparison (none), border colour, tuning. */
    static const unsigned int kBilinear[27] = {0u, 1u, 0u, 1u, 0u, 0u, 3u, 3u, 3u, 0u, 0x447a0000u /* 1000.0 */,
                                               0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    static const unsigned int kComparing[27] = {0u, 1u, 0u, 1u, 0u, 0u, 3u, 3u, 3u, 0u, 0x447a0000u,
                                                0u, 0u, 1u, 0u, 0u, 4u /* less or equal */, 0u, 0u, 0u, 0u,
                                                0u, 0u, 0u, 0u, 0u, 0u};
    PipelineObjects* o = &g_objects;
    void* list = o->list;
    ProbeRootParameter parameters[2];
    ProbeFootprint footprint;
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    ProbeBufferView vertices;
    void* heaps[2];
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    unsigned long long view_table;
    unsigned long long sampler_table;
    unsigned long long rtv;
    unsigned char* bytes;
    unsigned int red;
    unsigned int i;
    unsigned int y;
    DWORD r;

    for (i = 0u; i < 2u; ++i) {
        parameters[i].type = 0u;
        parameters[i].pad = 0u;
        parameters[i].u.table.count = 1u;
        parameters[i].u.table.pad = 0u;
        parameters[i].u.table.ranges = i == 0u ? kTexelRange : kSamplerRange;
        parameters[i].visibility = 5u;
        parameters[i].pad2 = 0u;
    }
    o->sample_root = MakeRoot(device, parameters, 2u, 0x1u);
    if (o->sample_root == NULL) {
        return 0x520u;
    }
    g_sample_pipeline.root = o->sample_root;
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
    if (((CreatePipelineFn)PZ_SLOT(device, 0x50))(device, &g_sample_pipeline, &kIidPipelineState, &o->sample_pipeline) != 0 ||
        o->sample_pipeline == NULL) {
        return 0x521u;
    }
    if (create(device, &kDefaultHeap, 0u, &kTexels, PZ_COPY_DEST, NULL, &kIidResource, &o->texels) != 0 ||
        create(device, &kUploadHeap, 0u, &kUpload, PZ_GENERIC_READ, NULL, &kIidResource, &o->texels_upload) != 0 ||
        create(device, &kDefaultHeap, 0u, &kTarget, PZ_RENDER_TARGET, NULL, &kIidResource, &o->sample_target) != 0 ||
        create(device, &kReadbackHeap, 0u, &kPixels, PZ_COPY_DEST, NULL, &kIidResource, &o->sample_pixels) != 0 ||
        create_heap(device, &kViewHeap, &kIidDescriptorHeap, &o->view_heap) != 0 ||
        create_heap(device, &kSamplerHeap, &kIidDescriptorHeap, &o->sampler_heap) != 0 ||
        create_heap(device, &kRtvHeap, &kIidDescriptorHeap, &o->sample_rtv_heap) != 0) {
        return 0x522u;
    }
    /* Two rows of two texels, pitched to 256 bytes: red 0 on the left, 255 on the right. */
    bytes = MapBytes(o->texels_upload);
    if (bytes == NULL) {
        return 0x522u;
    }
    for (y = 0u; y < 2u; ++y) {
        ((unsigned int*)(bytes + y * 256u))[0] = 0xff804000u;
        ((unsigned int*)(bytes + y * 256u))[1] = 0xff8040ffu;
    }
    Unmap(o->texels_upload);
    view_table = ((AddressFn)PZ_SLOT(o->view_heap, 0x50))(o->view_heap);
    sampler_table = ((AddressFn)PZ_SLOT(o->sampler_heap, 0x50))(o->sampler_heap);
    rtv = ((AddressFn)PZ_SLOT(o->sample_rtv_heap, 0x48))(o->sample_rtv_heap);
    ((CreateViewFn)PZ_SLOT(device, 0x90))(device, o->texels, NULL, view_table);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->sample_target, NULL, rtv);
    sampler_x(device, kBilinear, sampler_table);
    sampler_x(device, kComparing, sampler_table + 16u);
    if (*(const unsigned int*)(ULONG_PTR)sampler_table == 0u) {
        return 0x523u; /* the console sampler was not made */
    }
    for (i = 0u; i < 4u; ++i) {
        if (((const unsigned int*)(ULONG_PTR)(sampler_table + 16u))[i] != 0u) {
            return 0x524u; /* the refused sampler's descriptor was written */
        }
    }

    heaps[0] = o->view_heap;
    heaps[1] = o->sampler_heap;
    ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 2u, heaps);
    to.resource = o->texels;
    to.type = 0u;
    to.pad = 0u;
    to.at.offset = 0ull;
    to.at.format = 0u;
    to.at.width = 0u;
    to.at.height = 0u;
    to.at.depth = 0u;
    to.at.row_pitch = 0u;
    from.resource = o->texels_upload;
    from.type = 1u;
    from.pad = 0u;
    from.at.offset = 0ull;
    from.at.format = 28u;
    from.at.width = 2u;
    from.at.height = 2u;
    from.at.depth = 1u;
    from.at.row_pitch = 256u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    Transition(o->texels, PZ_COPY_DEST, 0x80u /* pixel shader resource */);
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u);
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->sample_root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->sample_pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 0u, view_table);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 1u, sampler_table);
    vertices.location = ((AddressFn)PZ_SLOT(o->vertices, 0x58))(o->vertices);
    vertices.size = 48u;
    vertices.stride_or_format = 8u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 6u, 1u, 0u, 0u);
    Transition(o->sample_target, PZ_RENDER_TARGET, PZ_COPY_SOURCE);
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTarget, 0u, 1u, 0ull, &footprint, &rows, &row_size, &total);
    to.resource = o->sample_pixels;
    to.type = 1u;
    to.at = footprint;
    from.resource = o->sample_target;
    from.type = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(list, 0x80))(list, &to, 0u, 0u, 0u, &from, NULL);
    r = Submit(0x525u);
    if (r != 0u) {
        return r;
    }
    /* Bilinear magnification of two texels over 64 pixels: red 0 up to the first texel's centre (pixel 16),
     * 255 from the second's (pixel 48), between them the blend; 127 or 128 halfway. Point sampling would give
     * 0 or 255 everywhere. */
    bytes = MapBytes(o->sample_pixels);
    if (bytes == NULL) {
        return 0x527u;
    }
    bytes += footprint.offset;
    for (y = 0u; y < 64u; ++y) {
        if (!RedAt(bytes, footprint.row_pitch, 0u, y, &red) || red != 0u ||
            !RedAt(bytes, footprint.row_pitch, 63u, y, &red) || red != 255u) {
            Unmap(o->sample_pixels);
            return 0x528u;
        }
        if (!RedAt(bytes, footprint.row_pitch, 32u, y, &red) || red < 128u || red > 136u) {
            Unmap(o->sample_pixels);
            return 0x529u;
        }
        if (!RedAt(bytes, footprint.row_pitch, 24u, y, &red) || red < 60u || red > 72u) {
            Unmap(o->sample_pixels);
            return 0x52Au;
        }
    }
    Unmap(o->sample_pixels);
    return 0u;
}

/* ---- 4. queries (0x530-0x536) ----------------------------------------------------------------------- */

typedef void(__stdcall* QueryMarkFn)(void* self, void* heap, unsigned int type, unsigned int index);
typedef void(__stdcall* ResolveFn)(void* self, void* heap, unsigned int type, unsigned int first, unsigned int count,
                                   void* buffer, unsigned long long offset);

static DWORD Queries(void* device) {
    CreatePipelineFn create_query_heap = (CreatePipelineFn)PZ_SLOT(device, 0x138);
    static const ProbeQueryHeapDesc kOcclusion = {0u, 1u, 0u};
    static const ProbeQueryHeapDesc kTimestamps = {1u, 2u, 0u};
    static const ProbeQueryHeapDesc kStatistics = {2u, 1u, 0u};
    static const ProbeResourceDesc kResults = {1u, 0ull, 256ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    static const unsigned int kWords[4] = {1u, 1u, 1u, 1u};
    PipelineObjects* o = &g_objects;
    void* list = o->list;
    void* refused = (void*)(ULONG_PTR)0x1234u;
    QueryMarkFn begin = (QueryMarkFn)PZ_SLOT(list, 0xe0);
    QueryMarkFn end = (QueryMarkFn)PZ_SLOT(list, 0xe8);
    ResolveFn resolve = (ResolveFn)PZ_SLOT(list, 0xf0);
    ProbeBufferView vertices;
    unsigned long long rtv;
    unsigned long long* results;
    DWORD r;

    if (create_query_heap(device, &kOcclusion, &kIidQueryHeap, &o->occlusion) != 0 || o->occlusion == NULL ||
        create_query_heap(device, &kTimestamps, &kIidQueryHeap, &o->timestamps) != 0 || o->timestamps == NULL) {
        return 0x530u;
    }
    if (create_query_heap(device, &kStatistics, &kIidQueryHeap, &refused) != (PZ_HRESULT)0x80004001L || refused != NULL) {
        return 0x531u;
    }
    if (((CreateCommittedFn)PZ_SLOT(device, 0xd8))(device, &kReadbackHeap, 0u, &kResults, PZ_COPY_DEST, NULL,
                                                   &kIidResource, &o->results) != 0) {
        return 0x532u;
    }
    rtv = ((AddressFn)PZ_SLOT(o->rtv_heap, 0x48))(o->rtv_heap);
    Transition(o->uint_target, PZ_COPY_SOURCE, PZ_RENDER_TARGET);
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u);
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->uint_root);
    vertices.location = ((AddressFn)PZ_SLOT(o->vertices, 0x58))(o->vertices);
    vertices.size = 48u;
    vertices.stride_or_format = 8u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    end(list, o->timestamps, 2u /* timestamp */, 0u);
    begin(list, o->occlusion, 0u /* occlusion */, 0u);
    DrawWords(o->uint_plain, kWords, &kLeftHalf);
    end(list, o->occlusion, 0u, 0u);
    end(list, o->timestamps, 2u, 1u);
    resolve(list, o->occlusion, 0u, 0u, 1u, o->results, 0ull);
    resolve(list, o->timestamps, 2u, 0u, 2u, o->results, 8ull);
    r = Submit(0x533u);
    if (r != 0u) {
        return r;
    }
    results = (unsigned long long*)MapBytes(o->results);
    if (results == NULL) {
        return 0x535u;
    }
    if (results[0] != 2048ull) {
        Unmap(o->results);
        return 0x535u; /* samples passed: 32x64 pixels, one sample each */
    }
    if (results[1] == 0ull || results[2] < results[1]) {
        Unmap(o->results);
        return 0x536u;
    }
    Unmap(o->results);
    return 0u;
}

/* ---- 5. indirect execution (0x540-0x547) ------------------------------------------------------------- */

/* D3D12_INDIRECT_ARGUMENT_DESC (type, then up to three fields) and D3D12_COMMAND_SIGNATURE_DESC. */
typedef struct ProbeIndirectArgument {
    unsigned int type;
    unsigned int fields[3];
} ProbeIndirectArgument;
typedef struct ProbeCommandSignatureDesc {
    unsigned int stride;
    unsigned int count;
    const ProbeIndirectArgument* arguments;
    unsigned int node_mask;
} ProbeCommandSignatureDesc;
typedef PZ_HRESULT(__stdcall* CreateSignatureFn)(void* self, const ProbeCommandSignatureDesc* desc, void* root,
                                                 const GUID* iid, void** out);
typedef void(__stdcall* ExecuteIndirectFn)(void* self, void* signature, unsigned int max, void* arguments,
                                           unsigned long long offset, void* count, unsigned long long count_offset);
static const GUID kIidCommandSignature = {0xc36a797cu, 0xec80u, 0x4f0au, {0x89u, 0x85u, 0xa7u, 0xb2u, 0x47u, 0x50u, 0x82u, 0xd1u}};

#define PZ_INDIRECT_SEED_A 0x60000u
#define PZ_INDIRECT_SEED_B 0x90000u

/* A signature of a root constant (cs_fill's seed) and a dispatch, 16-byte records. Two records (seeds A and
 * B) with a count of 1 in the same buffer: cs_fill runs once, with seed A, over step 2's words. A signature
 * of a vertex buffer view (whose records hold a GPU address) is refused. */
static DWORD Indirect(void* device) {
    CreateSignatureFn create_signature = (CreateSignatureFn)PZ_SLOT(device, 0x148);
    static const ProbeIndirectArgument kArguments[2] = {
        {5u /* constant */, {0u /* root parameter */, 0u /* first value */, 1u /* values */}},
        {2u /* dispatch */, {0u, 0u, 0u}},
    };
    static const ProbeIndirectArgument kVertexBufferView[2] = {
        {3u /* vertex buffer view */, {0u, 0u, 0u}},
        {0u /* draw */, {0u, 0u, 0u}},
    };
    static const ProbeResourceDesc kRecords = {1u, 0ull, 256ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    ProbeCommandSignatureDesc desc;
    PipelineObjects* o = &g_objects;
    void* list = o->list;
    void* refused = (void*)(ULONG_PTR)0x1234u;
    unsigned int* records;
    unsigned int* words;
    unsigned int i;
    DWORD r;

    desc.stride = 16u;
    desc.count = 2u;
    desc.arguments = kArguments;
    desc.node_mask = 0u;
    if (create_signature(device, &desc, o->fill_root, &kIidCommandSignature, &o->signature) != 0 ||
        o->signature == NULL) {
        return 0x540u;
    }
    desc.stride = 32u;
    desc.arguments = kVertexBufferView;
    if (create_signature(device, &desc, NULL, &kIidCommandSignature, &refused) != (PZ_HRESULT)0x80004001L ||
        refused != NULL) {
        return 0x541u;
    }
    if (((CreateCommittedFn)PZ_SLOT(device, 0xd8))(device, &kUploadHeap, 0u, &kRecords, PZ_GENERIC_READ, NULL,
                                                   &kIidResource, &o->records) != 0) {
        return 0x542u;
    }
    records = (unsigned int*)MapBytes(o->records);
    if (records == NULL) {
        return 0x542u;
    }
    records[0] = PZ_INDIRECT_SEED_A; /* record 0: seed, then one group */
    records[1] = 1u;
    records[2] = 1u;
    records[3] = 1u;
    records[4] = PZ_INDIRECT_SEED_B; /* record 1: not run */
    records[5] = 1u;
    records[6] = 1u;
    records[7] = 1u;
    records[16] = 1u; /* the count, at byte 64 */
    Unmap(o->records);
    Transition(o->written, PZ_COPY_SOURCE, 0x8u);
    ((SetObjectFn)PZ_SLOT(list, 0x108))(list, o->fill_root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->fill_pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x158))(list, 1u, ((AddressFn)PZ_SLOT(o->words, 0x58))(o->words));
    ((RootAddressFn)PZ_SLOT(list, 0x168))(list, 2u, ((AddressFn)PZ_SLOT(o->written, 0x58))(o->written));
    ((ExecuteIndirectFn)PZ_SLOT(list, PZ_LIST_EXECUTE_INDIRECT))(list, o->signature, 2u, o->records, 0ull, o->records,
                                                                 64ull);
    Transition(o->written, 0x8u, PZ_COPY_SOURCE);
    ((CopyBufferFn)PZ_SLOT(list, 0x78))(list, o->words_back, 0ull, o->written, 0ull, PZ_WORDS * 4ull);
    r = Submit(0x543u);
    if (r != 0u) {
        return r;
    }
    words = (unsigned int*)MapBytes(o->words_back);
    if (words == NULL) {
        return 0x545u;
    }
    for (i = 0u; i < PZ_WORDS; ++i) {
        const unsigned int v = 0x7000u + i * 3u;
        if (words[i] != (i < 6u ? v : v + PZ_INDIRECT_SEED_A)) {
            Unmap(o->words_back);
            return i < 6u ? 0x546u : 0x547u;
        }
    }
    Unmap(o->words_back);
    return 0u;
}

/* ---- 6. a render target in the title's own memory (0x550-0x55A) ------------------------------------------ */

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
typedef PZ_HRESULT(__stdcall* AtAddressFn)(void* self, unsigned long long address, const ResourceDesc1* desc,
                                           unsigned int layout, const void* clear, const GUID* iid, void** out);
typedef void(__stdcall* PlacedViewFn)(void* self, const ProbeResourceDesc* resource, const void* view,
                                      unsigned long long handle);

#define PZ_TITLE_TARGET_BYTES (256u << 10)

/* Copies the 64x64 RGBA8 texture `from` (in the copy source state) into the readback buffer `to`. */
static void CopyTarget(void* device, void* to_buffer, void* from_texture, ProbeFootprint* footprint) {
    static const ProbeResourceDesc kTarget = {3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u};
    ProbeCopyLocation to;
    ProbeCopyLocation from;
    unsigned int rows = 0u;
    unsigned long long row_size = 0ull;
    unsigned long long total = 0ull;
    ((FootprintsFn)PZ_SLOT(device, 0x130))(device, &kTarget, 0u, 1u, 0ull, footprint, &rows, &row_size, &total);
    to.resource = to_buffer;
    to.type = 1u;
    to.pad = 0u;
    to.at = *footprint;
    from.resource = from_texture;
    from.type = 0u;
    from.pad = 0u;
    from.at.offset = 0ull;
    from.at.format = 0u;
    from.at.width = 0u;
    from.at.height = 0u;
    from.at.depth = 0u;
    from.at.row_pitch = 0u;
    ((CopyTextureFn)PZ_SLOT(g_objects.list, 0x80))(g_objects.list, &to, 0u, 0u, 0u, &from, NULL);
}

/* A 64x64 RGBA8 render target created at an address of the guest's own memory (0x428), its memory first
 * written by the CPU (which the host does not take: the texture's contents exist on the host alone). Step 3's
 * bilinear draw renders into it; it is copied to a readback buffer and must hold step 3's gradient. Then it is
 * sampled, point by point, through a view made by address (0x230), into step 3's target, which must hold the
 * same pixels (flipped vertically, as vs_main's texture coordinates run). */
static DWORD TitleRenderTarget(void* device) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    CreateHeapFn create_heap = (CreateHeapFn)PZ_SLOT(device, 0x70);
    static const ResourceDesc1 kTitleTarget = {{3u, 0ull, 64ull, 64u, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u}, {0u, 0u, 0u}};
    static const ProbeResourceDesc kPixels = {1u, 0ull, 16384ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    static const ProbeClearValue kClear = {28u, {0.0f, 0.0f, 0.0f, 0.0f}};
    static const ProbeDescriptorHeapDesc kViewHeap = {0u, 1u, 1u, 0u};
    static const ProbeDescriptorHeapDesc kRtvHeap = {2u, 1u, 0u, 0u};
    static const ProbeSamplerDesc kPoint = {0u /* point */, 3u, 3u, 3u, 0.0f, 1u, 0u, {0.0f, 0.0f, 0.0f, 0.0f},
                                            0.0f, 1000.0f};
    PipelineObjects* o = &g_objects;
    void* list = o->list;
    unsigned char* title;
    void* heaps[2];
    PlacedSrv srv;
    ProbeFootprint drawn;
    ProbeFootprint sampled;
    ProbeBufferView vertices;
    unsigned long long title_rtv;
    unsigned long long sample_rtv;
    unsigned long long view_table;
    unsigned long long title_table;
    unsigned long long sampler_table;
    const unsigned char* a;
    const unsigned char* b;
    unsigned int red;
    unsigned int i;
    unsigned int x;
    unsigned int y;
    DWORD r;

    title = (unsigned char*)VirtualAlloc(NULL, PZ_TITLE_TARGET_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (title == NULL) {
        return 0x550u;
    }
    for (i = 0u; i < PZ_TITLE_TARGET_BYTES; ++i) {
        ((volatile unsigned char*)title)[i] = 0xabu; /* volatile: no memset call (no C runtime) */
    }
    if (((AtAddressFn)PZ_SLOT(device, 0x428))(device, (unsigned long long)(ULONG_PTR)title, &kTitleTarget, 0u, &kClear,
                                              &kIidResource, &o->title_target) != 0 ||
        o->title_target == NULL) {
        return 0x551u;
    }
    if (create(device, &kReadbackHeap, 0u, &kPixels, PZ_COPY_DEST, NULL, &kIidResource, &o->title_pixels) != 0 ||
        create_heap(device, &kRtvHeap, &kIidDescriptorHeap, &o->title_rtv_heap) != 0 ||
        create_heap(device, &kViewHeap, &kIidDescriptorHeap, &o->title_views) != 0) {
        return 0x552u;
    }
    title_rtv = ((AddressFn)PZ_SLOT(o->title_rtv_heap, 0x48))(o->title_rtv_heap);
    sample_rtv = ((AddressFn)PZ_SLOT(o->sample_rtv_heap, 0x48))(o->sample_rtv_heap);
    view_table = ((AddressFn)PZ_SLOT(o->view_heap, 0x50))(o->view_heap);
    title_table = ((AddressFn)PZ_SLOT(o->title_views, 0x50))(o->title_views);
    sampler_table = ((AddressFn)PZ_SLOT(o->sampler_heap, 0x50))(o->sampler_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->title_target, NULL, title_rtv);
    /* The view by address and description: the texture the title made there. */
    srv.format = 28u;
    srv.dimension = 4u;                /* texture 2D */
    srv.mapping = 0x1688u;
    srv.pad = 0u;
    srv.first = 0x0000000100000000ull; /* MostDetailedMip 0, MipLevels 1 */
    srv.count = 0u;
    srv.stride = 0u;
    srv.flags = 0u;
    srv.pad2 = 0u;
    srv.address = (unsigned long long)(ULONG_PTR)title;
    srv.console[0] = srv.console[1] = srv.console[2] = srv.console[3] = 0u;
    ((PlacedViewFn)PZ_SLOT(device, 0x230))(device, &kTitleTarget.desc, &srv, title_table);
    if (*(const unsigned int*)(ULONG_PTR)title_table == 0u) {
        return 0x553u; /* the view was not made */
    }
    /* Step 3's second sampler slot (its comparing sampler was refused): a point sampler. */
    ((CreateSamplerFn)PZ_SLOT(device, 0xb0))(device, &kPoint, sampler_table + 16u);

    /* Render step 3's gradient into the title's target. */
    Transition(o->title_target, 0u /* common */, PZ_RENDER_TARGET);
    heaps[0] = o->view_heap;
    heaps[1] = o->sampler_heap;
    ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 2u, heaps);
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &title_rtv, TRUE, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u);
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->sample_root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->sample_pipeline);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 0u, view_table);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 1u, sampler_table);
    vertices.location = ((AddressFn)PZ_SLOT(o->vertices, 0x58))(o->vertices);
    vertices.size = 48u;
    vertices.stride_or_format = 8u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 6u, 1u, 0u, 0u);
    /* Sample it, point by point, into step 3's target. */
    Transition(o->title_target, PZ_RENDER_TARGET, 0x80u /* pixel shader resource */);
    Transition(o->sample_target, PZ_COPY_SOURCE, PZ_RENDER_TARGET);
    heaps[0] = o->title_views;
    ((SetHeapsFn)PZ_SLOT(list, 0x100))(list, 2u, heaps);
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &sample_rtv, TRUE, NULL);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 0u, title_table);
    ((RootAddressFn)PZ_SLOT(list, 0x120))(list, 1u, sampler_table + 16u);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 6u, 1u, 0u, 0u);
    Transition(o->title_target, 0x80u, PZ_COPY_SOURCE);
    Transition(o->sample_target, PZ_RENDER_TARGET, PZ_COPY_SOURCE);
    CopyTarget(device, o->title_pixels, o->title_target, &drawn);
    CopyTarget(device, o->sample_pixels, o->sample_target, &sampled);
    r = Submit(0x554u);
    if (r != 0u) {
        return r;
    }
    a = MapBytes(o->title_pixels);
    b = MapBytes(o->sample_pixels);
    if (a == NULL || b == NULL) {
        return 0x556u;
    }
    a += drawn.offset;
    b += sampled.offset;
    r = 0u;
    for (y = 0u; y < 64u && r == 0u; ++y) {
        /* The draw's gradient, as in step 3. */
        if (!RedAt(a, drawn.row_pitch, 0u, y, &red) || red != 0u || !RedAt(a, drawn.row_pitch, 63u, y, &red) ||
            red != 255u) {
            r = 0x557u;
        } else if (!RedAt(a, drawn.row_pitch, 32u, y, &red) || red < 128u || red > 136u) {
            r = 0x558u;
        }
        for (x = 0u; x < 64u && r == 0u; ++x) {
            const unsigned char* p = a + (unsigned long long)(63u - y) * drawn.row_pitch + x * 4u;
            const unsigned char* q = b + (unsigned long long)y * sampled.row_pitch + x * 4u;
            for (i = 0u; i < 4u; ++i) {
                if (p[i] != q[i]) {
                    r = 0x559u;
                }
            }
        }
    }
    Unmap(o->sample_pixels);
    Unmap(o->title_pixels);
    return r;
}

/* ---- 7. page pools (0x560-0x565) ---------------------------------------------------------------------- */

typedef PZ_HRESULT(__stdcall* RegisterPoolFn)(void* self, unsigned long long address, unsigned int pages, ULONG_PTR* out);
typedef PZ_HRESULT(__stdcall* UnregisterPoolFn)(void* self, ULONG_PTR handle);

/* Two pools registered (64 KiB-aligned, nonzero counts) with different handles; an unaligned address and a
 * zero count refused; each unregistered once, a second time refused. */
static DWORD PagePools(void* device) {
    RegisterPoolFn register_pool = (RegisterPoolFn)PZ_SLOT(device, 0x250);
    UnregisterPoolFn unregister_pool = (UnregisterPoolFn)PZ_SLOT(device, 0x258);
    unsigned char* pages = (unsigned char*)VirtualAlloc(NULL, 4u << 16, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    const unsigned long long at = (unsigned long long)(ULONG_PTR)pages;
    ULONG_PTR first = 0u;
    ULONG_PTR second = 0u;
    ULONG_PTR unused = 0u;
    if (pages == NULL) {
        return 0x560u;
    }
    if (register_pool(device, at, 2u, &first) != 0 || register_pool(device, at + (2u << 16), 2u, &second) != 0 ||
        first == 0u || second == 0u || first == second) {
        return 0x561u;
    }
    if (register_pool(device, at + 4096u, 1u, &unused) != (PZ_HRESULT)0x80070057L ||
        register_pool(device, at, 0u, &unused) != (PZ_HRESULT)0x80070057L) {
        return 0x562u;
    }
    if (unregister_pool(device, first) != 0 || unregister_pool(device, second) != 0) {
        return 0x563u;
    }
    if (unregister_pool(device, first) != (PZ_HRESULT)0x80070057L || unregister_pool(device, 0u) != (PZ_HRESULT)0x80070057L) {
        return 0x564u;
    }
    VirtualFree(pages, 0u, MEM_RELEASE);
    return 0u;
}

/* ---- 8. the queue's own slots past Signal (0x570-0x571) -------------------------------------------------- */

typedef PZ_HRESULT(__stdcall* FrequencyFn)(void* self, unsigned long long* out);
typedef void(__stdcall* QueueDescFn)(void* self, unsigned int* out);

static DWORD QueueSlots(void) {
    void* queue = g_objects.queue;
    unsigned long long frequency = 0ull;
    unsigned int desc[4] = {0xffu, 0xffu, 0xffu, 0xffu};
    if (((FrequencyFn)PZ_SLOT(queue, PZ_QUEUE_FREQUENCY))(queue, &frequency) != 0 || frequency == 0ull) {
        return 0x570u;
    }
    ((QueueDescFn)PZ_SLOT(queue, PZ_QUEUE_DESC))(queue, desc);
    if (desc[0] != 0u || desc[1] != 0u || desc[2] != 0u) {
        return 0x571u; /* direct, normal priority, no flags, as created */
    }
    return 0u;
}

/* ---- 9. the methods only the newer layouts have (0x580-0x581; PZ_NEWER_LAYOUTS only) ------------------- */

#if defined(PZ_NEWER_LAYOUTS)
typedef void(__stdcall* QueueMarkerFn)(void* self, unsigned int kind, const void* data, unsigned int size);
typedef void*(__stdcall* AllocateUploadFn)(void* self, unsigned int size, unsigned int alignment);
typedef void(__stdcall* SampleMaskFn)(void* self, unsigned long long mask);
typedef void(__stdcall* BarrierGroupsFn)(void* self, unsigned int count, const void* groups);

/* The queue's two markers (0x70 / 0x78) are served and leave the queue working; the list's sample mask
 * (0x470), barrier groups (0x490) and upload allocation (0x4a0) are recorded gaps, the allocation null. */
static DWORD NewerMethods(void) {
    PipelineObjects* o = &g_objects;
    void* queue = o->queue;
    void* list = o->list;
    ((QueueMarkerFn)PZ_SLOT(queue, 0x70))(queue, 0u, NULL, 0u);
    ((QueueMarkerFn)PZ_SLOT(queue, 0x78))(queue, 0u, NULL, 0u);
    if (((AllocateUploadFn)PZ_SLOT(list, 0x4a0))(list, 64u, 256u) != NULL) {
        return 0x580u;
    }
    ((SampleMaskFn)PZ_SLOT(list, 0x470))(list, 0xffffffffffffffffull);
    ((BarrierGroupsFn)PZ_SLOT(list, 0x490))(list, 0u, NULL);
    /* The queue still runs and signals after its markers. */
    return Submit(0x581u);
}
#endif

/* ---- the run ------------------------------------------------------------------------------------------ */

/* Releases (0x10) `object` if it is there; 0 if that was the last reference (or there was none). */
static unsigned long ReleaseObject(void* object) {
    return object != NULL ? ((RefFn)PZ_SLOT(object, 0x10))(object) : 0u;
}

static DWORD ReleaseObjects(void) {
    PipelineObjects* o = &g_objects;
    return ReleaseObject(o->list) != 0u || ReleaseObject(o->allocator) != 0u || ReleaseObject(o->queue) != 0u ||
                   ReleaseObject(o->fence) != 0u || ReleaseObject(o->vertices) != 0u ||
                   ReleaseObject(o->uint_plain) != 0u || ReleaseObject(o->uint_stream) != 0u ||
                   ReleaseObject(o->uint_root) != 0u || ReleaseObject(o->uint_target) != 0u ||
                   ReleaseObject(o->uint_pixels) != 0u || ReleaseObject(o->rtv_heap) != 0u ||
                   ReleaseObject(o->fill_pipeline) != 0u || ReleaseObject(o->fill_root) != 0u ||
                   ReleaseObject(o->words) != 0u || ReleaseObject(o->written) != 0u ||
                   ReleaseObject(o->words_back) != 0u || ReleaseObject(o->texels) != 0u ||
                   ReleaseObject(o->texels_upload) != 0u || ReleaseObject(o->sample_pipeline) != 0u ||
                   ReleaseObject(o->sample_root) != 0u || ReleaseObject(o->sample_target) != 0u ||
                   ReleaseObject(o->sample_pixels) != 0u || ReleaseObject(o->view_heap) != 0u ||
                   ReleaseObject(o->sampler_heap) != 0u || ReleaseObject(o->sample_rtv_heap) != 0u ||
                   ReleaseObject(o->occlusion) != 0u || ReleaseObject(o->timestamps) != 0u ||
                   ReleaseObject(o->results) != 0u || ReleaseObject(o->signature) != 0u ||
                   ReleaseObject(o->records) != 0u || ReleaseObject(o->title_target) != 0u ||
                   ReleaseObject(o->title_pixels) != 0u || ReleaseObject(o->title_rtv_heap) != 0u ||
                   ReleaseObject(o->title_views) != 0u
               ? 0x5FFu
               : 0u;
}

static DWORD RunSteps(void* device) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    static const ProbeResourceDesc kVertexBuffer = {1u, 0ull, 256ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
    /* Two triangles over the whole target. */
    static const float kScreen[12] = {-1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f, -1.0f};
    PipelineObjects* o = &g_objects;
    unsigned char* bytes;
    unsigned int i;
    DWORD r;

    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &o->fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &o->queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &o->allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, o->allocator, NULL, &kIidGraphicsCommandList, &o->list) != 0 ||
        ((CreateCommittedFn)PZ_SLOT(device, 0xd8))(device, &kUploadHeap, 0u, &kVertexBuffer, PZ_GENERIC_READ, NULL,
                                                   &kIidResource, &o->vertices) != 0) {
        return 0x500u;
    }
    bytes = MapBytes(o->vertices);
    if (bytes == NULL) {
        return 0x500u;
    }
    for (i = 0u; i < 12u; ++i) {
        ((float*)bytes)[i] = kScreen[i];
    }
    Unmap(o->vertices);
    r = IntegerTargets(device);
    if (r == 0u) {
        r = ComputePipelineX(device);
    }
    if (r == 0u) {
        r = ConsoleSampler(device);
    }
    if (r == 0u) {
        r = Queries(device);
    }
    if (r == 0u) {
        r = Indirect(device);
    }
    if (r == 0u) {
        r = TitleRenderTarget(device);
    }
    if (r == 0u) {
        r = PagePools(device);
    }
    if (r == 0u) {
        r = QueueSlots();
    }
#if defined(PZ_NEWER_LAYOUTS)
    if (r == 0u) {
        r = NewerMethods();
    }
#endif
    return r;
}

#if defined(PZ_NEWER_LAYOUTS)
/* ID3D12Device11 (public d3d12.h value; ReVIctory device.rs LEVEL_IIDS[8]): the newer queue and list layouts. */
static const GUID kIidDevice11 = {0x5405c344u, 0xd457u, 0x444eu, {0xb4u, 0xddu, 0x23u, 0x66u, 0xe4u, 0x5au, 0xeeu, 0x39u}};
#endif

DWORD __stdcall ConsolePipelineEntry(void) {
    /* The creation parameters begin with the interface version (2.4), as in the other console guests. */
    static const unsigned int kParameters[16] = {0x00020004u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    void* device = NULL;
    DWORD ran;
    DWORD released;
    PZ_HRESULT hr;
    ProbeVirtualMemory virtual_memory;

    if (XGameRuntimeInitialize() != 0) {
        return 0x5F0u;
    }
    virtual_memory.flags = 0u;
    virtual_memory.page_table_pages = 7u;
    virtual_memory.preserved_bytes = 0u;
    virtual_memory.lowest = 0ull;
    virtual_memory.highest = 0ull;
    if (D3D12ConfigureVirtualMemoryX(&virtual_memory) != 0) {
        return 0x5F1u;
    }
#if defined(PZ_NEWER_LAYOUTS)
    hr = D3D12XboxCreateDevice(NULL, kParameters, &kIidDevice11, &device);
#else
    hr = D3D12XboxCreateDevice(NULL, kParameters, &IID_ID3D12Device, &device);
#endif
    if (hr < 0 || device == NULL) {
        XGameRuntimeUninitialize();
        return device == NULL ? 0x600Eu : 0x5F1u;
    }
    ran = RunSteps(device);
    released = ReleaseObjects();
    if (((RefFn)PZ_SLOT(device, 0x10))(device) != 0u && released == 0u) {
        released = 0x5FFu;
    }
    XGameRuntimeUninitialize();
    return ran != 0u ? ran : released;
}
