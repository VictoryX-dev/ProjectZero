// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console frame guest: a stand-in for a console title's frame loop, written for Project Zero.
 *
 * Like the probe (console_probe_app.c) it reaches the system the way a console title does: it imports
 * from console-only modules (xgameruntime.dll, d3d12_xs.dll) and calls the console graphics objects
 * through their function tables (console_guest_common.h). Unlike the probe it calls nothing that is not
 * implemented: it initialises the runtime, makes the device, a queue, resources, a root signature and a
 * pipeline, sets a frame interval and, for PZ_FRAME_COUNT frames, waits for the frame to begin, draws a
 * triangle whose colour changes every frame over a clear colour and presents the render target with the
 * queue's PresentX. Then it releases everything and exits 0.
 *
 * Frame i (0-based; its PresentX is present i of the run): clear colour 0x10, 0x20, 0x30, 0xff; the
 * triangle (-0.5, -0.5), (0, 0.5), (0.5, -0.5) in clip space, colour R = 8 * i, G = 255 - 8 * i,
 * B = 0x40, A = 0xff. The render target is PZ_FRAME_WIDTH x PZ_FRAME_HEIGHT RGBA8.
 *
 * Frame calls (as ReVIctory reads them, crates/victory-gpu/src/device.rs, frame.rs, queue.rs): device
 * SetFrameIntervalX 0x270 (output, microseconds, period, flags), ScheduleFrameEventX 0x278, WaitFrameEventX
 * 0x280 (kind, time-out ms, list, flags, token), GetFrameStatisticsX 0x288; queue SuspendX 0xa8, ResumeX
 * 0xb0, PresentX 0xf0 (planes, plane parameters - token, resource count, resources - parameters).
 *
 * Exit code: 0 when every step worked; 0x600E when the device was refused cleanly (as on a machine without
 * a hardware D3D12 adapter); else 0x2xx naming the step that failed (see the returns below).
 */
/* Built twice. console_frame_app creates its device as ID3D12Device and runs on the older queue layout.
 * console_frame_newer_app (PZ_NEWER_LAYOUTS) creates it as ID3D12Device11 and runs the same frames on the newer
 * queue layout (ReVIctory queue.rs `newer_slot`: every slot from Signal on two slots later): Signal 0x80,
 * SuspendX 0xb8, ResumeX 0xc0, PresentX 0x100. The list methods used here are all before 0x1d8: unchanged. */
#if defined(PZ_NEWER_LAYOUTS)
#define PZ_QUEUE_SIGNAL 0x80u
#define PZ_QUEUE_SUSPEND 0xb8u
#define PZ_QUEUE_RESUME 0xc0u
#define PZ_QUEUE_PRESENT 0x100u
#else
#define PZ_QUEUE_SUSPEND 0xa8u
#define PZ_QUEUE_RESUME 0xb0u
#define PZ_QUEUE_PRESENT 0xf0u
#endif
#include "console_guest_common.h"

/* DXIL of console_probe_shaders.hlsl (vs_main, ps_frame), compiled by dxc.exe at build time. */
#include "console_probe_vs.h"
#include "console_frame_ps.h"

#ifndef PZ_FRAME_COUNT /* console_frame_long_app: built with a count nobody waits for */
#define PZ_FRAME_COUNT 30u
#endif
#define PZ_FRAME_WIDTH 320u
#define PZ_FRAME_HEIGHT 180u

typedef PZ_HRESULT(__stdcall* SetIntervalFn)(void* self, void* output, unsigned int length_us, unsigned int period,
                                             unsigned int flags);
typedef PZ_HRESULT(__stdcall* ScheduleFn)(void* self, unsigned int kind, unsigned int offset_us, const void* list,
                                          unsigned int flags);
typedef PZ_HRESULT(__stdcall* WaitEventFn)(void* self, unsigned int kind, unsigned int timeout_ms, const void* list,
                                           unsigned int flags, unsigned long long* token);
typedef PZ_HRESULT(__stdcall* StatisticsFn)(void* self, unsigned long long token, unsigned int kinds,
                                            unsigned int* count, void* out);
typedef PZ_HRESULT(__stdcall* SuspendFn)(void* self, unsigned int flags);
typedef PZ_HRESULT(__stdcall* PresentFn)(void* self, unsigned int planes, const void* plane_parameters,
                                         const void* parameters);

/* queue.rs `Plane`: frame token, then the plane's resources. */
typedef struct FramePlane {
    unsigned long long token;
    unsigned int count;
    void* const* resources;
} FramePlane;

/* The render target (common state, so that PresentX finds it there), the vertex buffer (upload). */
static const ProbeResourceDesc kFrameTargetDesc = {3u, 0ull, PZ_FRAME_WIDTH, PZ_FRAME_HEIGHT, 1u, 1u, 28u, 1u, 0u, 0u, 0x1u};
static const ProbeResourceDesc kVertexDesc = {1u, 0ull, 256ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
/* The clear colour: 0x10, 0x20, 0x30, 0xff. */
static const ProbeClearValue kFrameClear = {28u, {16.0f / 255.0f, 32.0f / 255.0f, 48.0f / 255.0f, 1.0f}};
static const ProbeDescriptorHeapDesc kFrameRtvHeap = {2u, 1u, 0u, 0u};
static const ProbeInputElement kFrameElements[1] = {{"POSITION", 0u, 16u /* R32G32_FLOAT */, 0u, 0u, 0u, 0u}};
/* One root parameter: four 32-bit constants at b1, pixel stage. */
static const ProbeRootParameter kFrameParameters[1] = {
    {1u /* 32-bit constants */, 0u, {.constants = {1u, 0u, 4u}}, 5u /* pixel */, 0u},
};
static const float kFrameTriangle[6] = {-0.5f, -0.5f, 0.0f, 0.5f, 0.5f, -0.5f};
static const ProbeViewport kFrameViewport = {0.0f, 0.0f, (float)PZ_FRAME_WIDTH, (float)PZ_FRAME_HEIGHT, 0.0f, 1.0f};
static const ProbeRect kFrameScissor = {0, 0, (long)PZ_FRAME_WIDTH, (long)PZ_FRAME_HEIGHT};

/* Large descriptions live in zeroed static storage (no C runtime to clear a local). */
static ProbeGraphicsPipelineDesc g_frame_pipeline;

/* Everything the frame loop uses; released at the end. */
typedef struct FrameObjects {
    void* fence;
    void* queue;
    void* allocator;
    void* list;
    void* target;
    void* vertices;
    void* rtv_heap;
    void* root;
    void* pipeline;
} FrameObjects;
static FrameObjects g_objects;

/* Releases (0x10) `object` if it is there; 0 if that was the last reference (or there was none). */
static unsigned long ReleaseObject(void* object) {
    return object != NULL ? ((RefFn)PZ_SLOT(object, 0x10))(object) : 0u;
}

/* Device, queue, list, render target, vertex buffer, render target view, root signature, pipeline. */
static DWORD MakeObjects(void* device, unsigned long long* rtv) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    FrameObjects* o = &g_objects;
    ProbeRootSignatureDesc root_desc;
    void* blob = NULL;
    void* error = NULL;
    void* mapped = NULL;
    unsigned int i;

    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &o->fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &o->queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &o->allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, o->allocator, NULL, &kIidGraphicsCommandList, &o->list) != 0 ||
        ((MethodFn)PZ_SLOT(o->list, 0x48))(o->list) != 0) {
        return 0x203u;
    }
    if (create(device, &kDefaultHeap, 0u, &kFrameTargetDesc, 0u, &kFrameClear, &kIidResource, &o->target) != 0 ||
        create(device, &kUploadHeap, 0u, &kVertexDesc, 0xac3u, NULL, &kIidResource, &o->vertices) != 0 ||
        ((MapFn)PZ_SLOT(o->vertices, 0x40))(o->vertices, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x204u;
    }
    for (i = 0u; i < 6u; ++i) {
        ((float*)mapped)[i] = kFrameTriangle[i];
    }
    ((UnmapFn)PZ_SLOT(o->vertices, 0x48))(o->vertices, 0u, NULL);
    if (((CreateHeapFn)PZ_SLOT(device, 0x70))(device, &kFrameRtvHeap, &kIidDescriptorHeap, &o->rtv_heap) != 0) {
        return 0x205u;
    }
    *rtv = ((AddressFn)PZ_SLOT(o->rtv_heap, 0x48))(o->rtv_heap);
    ((CreateViewFn)PZ_SLOT(device, 0xa0))(device, o->target, NULL, *rtv);

    root_desc.parameter_count = 1u;
    root_desc.parameters = kFrameParameters;
    root_desc.sampler_count = 0u;
    root_desc.samplers = NULL;
    root_desc.flags = 0x1u; /* input assembler input layout */
    if (D3D12SerializeRootSignature(&root_desc, 1u, &blob, &error) != 0 || blob == NULL || error != NULL ||
        ((CreateRootSignatureFn)PZ_SLOT(device, 0x80))(device, 0u, ((BlobPointerFn)PZ_SLOT(blob, 0x18))(blob),
                                                       ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob), &kIidRootSignature,
                                                       &o->root) != 0 ||
        o->root == NULL || ((RefFn)PZ_SLOT(blob, 0x10))(blob) != 0u) {
        return 0x206u;
    }
    g_frame_pipeline.root = o->root;
    g_frame_pipeline.vs.code = kProbeVs;
    g_frame_pipeline.vs.size = sizeof(kProbeVs);
    g_frame_pipeline.ps.code = kFramePs;
    g_frame_pipeline.ps.size = sizeof(kFramePs);
    for (i = 0u; i < 8u; ++i) {
        g_frame_pipeline.blend[i].src = 2u;      /* one */
        g_frame_pipeline.blend[i].dst = 1u;      /* zero */
        g_frame_pipeline.blend[i].op = 1u;       /* add */
        g_frame_pipeline.blend[i].src_alpha = 2u;
        g_frame_pipeline.blend[i].dst_alpha = 1u;
        g_frame_pipeline.blend[i].op_alpha = 1u;
        g_frame_pipeline.blend[i].logic_op = 4u; /* no-op */
        g_frame_pipeline.blend[i].write_mask = 0xfu;
    }
    g_frame_pipeline.sample_mask = 0xffffffffu;
    SolidNoCull(&g_frame_pipeline.rasterizer);
    NoDepth(&g_frame_pipeline.depth_stencil);
    g_frame_pipeline.input_layout.elements = kFrameElements;
    g_frame_pipeline.input_layout.count = 1u;
    g_frame_pipeline.topology_type = 3u; /* triangles */
    g_frame_pipeline.target_count = 1u;
    g_frame_pipeline.target_formats[0] = 28u;
    g_frame_pipeline.sample_count = 1u;
    if (((CreatePipelineFn)PZ_SLOT(device, 0x50))(device, &g_frame_pipeline, &kIidPipelineState, &o->pipeline) != 0 ||
        o->pipeline == NULL) {
        return 0x207u;
    }
    return 0u;
}

/* Records frame `frame`: the target to render target state, cleared, the triangle drawn in this frame's
 * colour, the target back to the common state (where PresentX takes it). */
static DWORD RecordFrame(unsigned long long rtv, unsigned int frame) {
    FrameObjects* o = &g_objects;
    void* list = o->list;
    ProbeBarrier barrier;
    ProbeBufferView vertices;
    float colour[4];

    if (((MethodFn)PZ_SLOT(o->allocator, 0x40))(o->allocator) != 0 ||
        ((ListResetFn)PZ_SLOT(list, 0x50))(list, o->allocator, NULL) != 0) {
        return 0x20Bu;
    }
    barrier.type = 0u;
    barrier.flags = 0u;
    barrier.resource = o->target;
    barrier.subresource = 0xffffffffu;
    barrier.before = 0x0u;
    barrier.after = 0x4u;
    if (((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, &barrier) != 0u) {
        return 0x20Bu;
    }
    ((TargetsFn)PZ_SLOT(list, 0x190))(list, 1u, &rtv, TRUE, NULL);
    ((ClearRtvFn)PZ_SLOT(list, 0x1a0))(list, rtv, kFrameClear.value, 0u, NULL);
    ((ViewportsFn)PZ_SLOT(list, 0xa8))(list, 1u, &kFrameViewport);
    ((ScissorsFn)PZ_SLOT(list, 0xb0))(list, 1u, &kFrameScissor);
    ((TopologyFn)PZ_SLOT(list, 0xa0))(list, 4u); /* triangle list */
    ((SetObjectFn)PZ_SLOT(list, 0x110))(list, o->root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->pipeline);
    colour[0] = (float)(8u * frame) / 255.0f;
    colour[1] = (float)(255u - 8u * frame) / 255.0f;
    colour[2] = 64.0f / 255.0f;
    colour[3] = 1.0f;
    ((RootConstantsFn)PZ_SLOT(list, 0x140))(list, 0u, 4u, colour, 0u);
    vertices.location = ((AddressFn)PZ_SLOT(o->vertices, 0x58))(o->vertices);
    vertices.size = 24u;
    vertices.stride_or_format = 8u;
    ((VertexBuffersFn)PZ_SLOT(list, 0x180))(list, 0u, 1u, &vertices);
    ((DrawFn)PZ_SLOT(list, 0x60))(list, 3u, 1u, 0u, 0u);
    barrier.before = 0x4u;
    barrier.after = 0x0u;
    (void)((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, &barrier);
    return ((MethodFn)PZ_SLOT(list, 0x48))(list) == 0 ? 0u : 0x20Bu;
}

/* Waits (bounded) for the fence to reach `value` through its completion event. */
static DWORD WaitFence(unsigned long long value) {
    void* fence = g_objects.fence;
    HANDLE done = CreateEventA(NULL, TRUE, FALSE, NULL);
    DWORD waited;
    if (done == NULL) {
        return 1u;
    }
    if (((FenceEventFn)PZ_SLOT(fence, 0x48))(fence, value, done) != 0) {
        CloseHandle(done);
        return 1u;
    }
    waited = WaitForSingleObject(done, 10000u);
    CloseHandle(done);
    return waited == WAIT_OBJECT_0 ? 0u : 1u;
}

/* The frame loop: interval, events, PZ_FRAME_COUNT frames drawn and presented. */
static DWORD RunFrames(void* device) {
    FrameObjects* o = &g_objects;
    unsigned long long rtv = 0ull;
    unsigned long long token = 0ull;
    unsigned int frame;
    unsigned int statistics = 0xffffffffu;
    FramePlane plane;
    DWORD made;

    made = MakeObjects(device, &rtv);
    if (made != 0u) {
        return made;
    }
    /* A frame every sixtieth of a second; every event at the tick. */
    if (((SetIntervalFn)PZ_SLOT(device, 0x270))(device, NULL, 16667u, 1u, 0u) != 0 ||
        ((ScheduleFn)PZ_SLOT(device, 0x278))(device, 0u, 0u, NULL, 0u) != 0) {
        return 0x208u;
    }
    /* A suspend and resume of the queue (the title's suspend hook) before the first frame. */
    if (((SuspendFn)PZ_SLOT(o->queue, PZ_QUEUE_SUSPEND))(o->queue, 0u) != 0 || ((MethodFn)PZ_SLOT(o->queue, PZ_QUEUE_RESUME))(o->queue) != 0) {
        return 0x209u;
    }
    for (frame = 0u; frame < PZ_FRAME_COUNT; ++frame) {
        unsigned long long previous = token;
        /* The frame begins: a blocking wait for the origin event hands out its token. */
        if (((WaitEventFn)PZ_SLOT(device, 0x280))(device, 0u, 1000u, NULL, 2u /* token on time-out */, &token) < 0 ||
            token != previous + 1ull) {
            return 0x20Au;
        }
        if (RecordFrame(rtv, frame) != 0u) {
            return 0x20Bu;
        }
        ((ExecuteFn)PZ_SLOT(o->queue, 0x50))(o->queue, 1u, &o->list);
        plane.token = token;
        plane.count = 1u;
        plane.resources = &o->target;
        if (((PresentFn)PZ_SLOT(o->queue, PZ_QUEUE_PRESENT))(o->queue, 1u, &plane, NULL) != 0) {
            return 0x20Cu;
        }
        /* The frame's work (and the present's copy behind it) done before the list is recorded again. */
        if (((QueueFenceFn)PZ_SLOT(o->queue, PZ_QUEUE_SIGNAL))(o->queue, o->fence, 1ull + frame) != 0 || WaitFence(1ull + frame) != 0u) {
            return 0x20Du;
        }
    }
    if (((StatisticsFn)PZ_SLOT(device, 0x288))(device, token, 1u, &statistics, NULL) != 0 || statistics != 0u) {
        return 0x20Eu;
    }
    return 0u;
}

/* Releases everything to zero; 0 or 0x20F. */
static DWORD ReleaseObjects(void) {
    FrameObjects* o = &g_objects;
    return ReleaseObject(o->list) != 0u || ReleaseObject(o->allocator) != 0u || ReleaseObject(o->queue) != 0u ||
                   ReleaseObject(o->fence) != 0u || ReleaseObject(o->target) != 0u ||
                   ReleaseObject(o->vertices) != 0u || ReleaseObject(o->rtv_heap) != 0u ||
                   ReleaseObject(o->pipeline) != 0u || ReleaseObject(o->root) != 0u
               ? 0x20Fu
               : 0u;
}

DWORD __stdcall ConsoleFrameEntry(void) {
    /* The creation parameters begin with the interface version (2.4, as ReVIctory's device.rs checked
     * its layouts against). */
    static const unsigned int kParameters[16] = {0x00020004u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    void* device = NULL;
    DWORD frames;
    DWORD released;
    PZ_HRESULT hr;
    ProbeVirtualMemory virtual_memory;

    if (XGameRuntimeInitialize() != 0) {
        return 0x201u;
    }
    virtual_memory.flags = 0u;
    virtual_memory.page_table_pages = 7u;
    virtual_memory.preserved_bytes = 0u;
    virtual_memory.lowest = 0ull;
    virtual_memory.highest = 0ull;
    if (D3D12ConfigureVirtualMemoryX(&virtual_memory) != 0) {
        return 0x202u;
    }
#if defined(PZ_NEWER_LAYOUTS)
    /* ID3D12Device11 (public d3d12.h value; ReVIctory device.rs LEVEL_IIDS[8]): the newer queue and list layouts. */
    static const GUID kIidDevice11 = {0x5405c344u, 0xd457u, 0x444eu, {0xb4u, 0xddu, 0x23u, 0x66u, 0xe4u, 0x5au, 0xeeu, 0x39u}};
    hr = D3D12XboxCreateDevice(NULL, kParameters, &kIidDevice11, &device);
#else
    hr = D3D12XboxCreateDevice(NULL, kParameters, &IID_ID3D12Device, &device);
#endif
    if (hr < 0 || device == NULL) {
        XGameRuntimeUninitialize();
        return device == NULL ? 0x600Eu : 0x202u;
    }
    frames = RunFrames(device);
    released = ReleaseObjects();
    if (((RefFn)PZ_SLOT(device, 0x10))(device) != 0u && released == 0u) {
        released = 0x20Fu;
    }
    XGameRuntimeUninitialize();
    return frames != 0u ? frames : released;
}
