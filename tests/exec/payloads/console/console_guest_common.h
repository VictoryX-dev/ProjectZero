// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console guest programs: what the in-tree console guests share (console_probe_app.c,
 * console_frame_app.c, console_copy_app.c, console_shader_app.c). Written for Project Zero; freestanding (no C runtime, zero Project Zero headers).
 *
 * The console graphics objects are called the way title code calls them: through the function table at
 * the start of each object, by table offset (layout as ReVIctory reads it: crates/victory-gpu/src/
 * object.rs, device.rs, fence.rs, queue.rs, list.rs, resource.rs, descriptor.rs, root.rs, pipeline.rs).
 * The descriptions are the desktop layouts, as the console device takes them.
 *
 * Include once per program: it defines _fltused. Helpers are static __inline so that a program that
 * does not use one is not warned about it.
 */
#ifndef PZ_CONSOLE_GUEST_COMMON_H
#define PZ_CONSOLE_GUEST_COMMON_H

#include <windows.h>

typedef long PZ_HRESULT;

/* xgameruntime.dll (console only) */
__declspec(dllimport) PZ_HRESULT __stdcall XGameRuntimeInitialize(void);
__declspec(dllimport) void __stdcall XGameRuntimeUninitialize(void);

/* d3d12_xs.dll (console only): the device entry point and the interface identifier as a data import */
__declspec(dllimport) PZ_HRESULT __stdcall D3D12XboxCreateDevice(void* adapter, const void* parameters, const GUID* iid,
                                                                 void** device);
extern __declspec(dllimport) const GUID IID_ID3D12Device;
__declspec(dllimport) PZ_HRESULT __stdcall D3D12ConfigureVirtualMemoryX(void* config);
__declspec(dllimport) PZ_HRESULT __stdcall D3D12SerializeRootSignature(const void* desc, unsigned int version, void** blob,
                                                                       void** error);
__declspec(dllimport) PZ_HRESULT __stdcall D3D12SerializeVersionedRootSignature(const void* desc, void** blob,
                                                                                void** error);

typedef PZ_HRESULT(__stdcall* InitializeApiImplEx2Fn)(unsigned long long version, unsigned long long build,
                                                      unsigned long long flags, const void* options);
typedef PZ_HRESULT(__stdcall* QueryApiImplFn)(const GUID* provider, const GUID* iid, void** out);
typedef void(__stdcall* XErrorReportFn)(PZ_HRESULT hr, const char* message);
typedef void(__stdcall* UninitializeApiImplFn)(void);

/* Console device function-table slots, by byte offset / 8. */
typedef PZ_HRESULT(__stdcall* QueryFn)(void* self, const GUID* iid, void** out);
typedef unsigned long(__stdcall* RefFn)(void* self);
typedef unsigned int(__stdcall* NodeCountFn)(void* self);
typedef PZ_HRESULT(__stdcall* FeatureFn)(void* self, unsigned int feature, void* data, unsigned int size);
typedef unsigned int(__stdcall* IncrementFn)(void* self, unsigned int kind);
typedef PZ_HRESULT(__stdcall* CreateFenceFn)(void* self, unsigned long long initial, unsigned int flags, const GUID* iid,
                                             void** out);
typedef PZ_HRESULT(__stdcall* RemovedFn)(void* self);
typedef PZ_HRESULT(__stdcall* CreateQueueFn)(void* self, const void* desc, const GUID* iid, void** out);
typedef unsigned long long(__stdcall* FenceValueFn)(void* self);
typedef PZ_HRESULT(__stdcall* FenceSignalFn)(void* self, unsigned long long value);
typedef PZ_HRESULT(__stdcall* FenceEventFn)(void* self, unsigned long long value, HANDLE event);
typedef PZ_HRESULT(__stdcall* CreateAllocatorFn)(void* self, unsigned int type, const GUID* iid, void** out);
typedef PZ_HRESULT(__stdcall* CreateListFn)(void* self, unsigned int nodes, unsigned int type, void* allocator,
                                            void* pipeline, const GUID* iid, void** out);
typedef PZ_HRESULT(__stdcall* CreateCommittedFn)(void* self, const void* heap, unsigned int heap_flags, const void* desc,
                                                 unsigned int state, const void* clear, const GUID* iid, void** out);
typedef PZ_HRESULT(__stdcall* MethodFn)(void* self);
typedef PZ_HRESULT(__stdcall* ListResetFn)(void* self, void* allocator, void* pipeline);
typedef void(__stdcall* ExecuteFn)(void* self, unsigned int count, void* const* lists);
typedef PZ_HRESULT(__stdcall* QueueFenceFn)(void* self, void* fence, unsigned long long value);

#define PZ_SLOT(object, offset) ((*(void* const* const*)(object))[(offset) / 8u])

/* The queue's Signal: 0x70 in the older queue layout; a guest on the newer layout (a device created as
 * ID3D12Device11; ReVIctory queue.rs `newer_slot`) defines it as 0x80 before including this file. */
#ifndef PZ_QUEUE_SIGNAL
#define PZ_QUEUE_SIGNAL 0x70u
#endif

/* A feature-levels query (CheckFeatureSupport feature 2). */
typedef struct ProbeFeatureLevels {
    unsigned int count;
    const unsigned int* requested;
    unsigned int highest;
} ProbeFeatureLevels;

static const GUID kIidUnknown = {0x00000000u, 0x0000u, 0x0000u, {0xc0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x46u}};
static const GUID kIidFence = {0x0a753dcfu, 0xc4d8u, 0x4b91u, {0xadu, 0xf6u, 0xbeu, 0x5au, 0x60u, 0xd9u, 0x5au, 0x76u}};
static const GUID kIidCommandQueue = {0x0ec870a6u, 0x5d7eu, 0x4c22u, {0x8cu, 0xfcu, 0x5bu, 0xaau, 0xe0u, 0x76u, 0x16u, 0xedu}};
static const GUID kIidCommandAllocator = {0x6102dee4u, 0xaf59u, 0x4b09u, {0xb9u, 0x99u, 0xb4u, 0x4du, 0x73u, 0xf0u, 0x9bu, 0x24u}};
static const GUID kIidGraphicsCommandList = {0x5b160d0fu, 0xac1bu, 0x4185u, {0x8bu, 0xa8u, 0xb3u, 0xaeu, 0x42u, 0xa5u, 0xa4u, 0x55u}};
static const GUID kIidResource = {0x696442beu, 0xa72eu, 0x4059u, {0xbcu, 0x79u, 0x5bu, 0x5cu, 0x98u, 0x04u, 0x0fu, 0xadu}};

/* Desktop layouts, as the console's device takes them (ReVIctory resource.rs, descriptor.rs, list.rs). */
typedef struct ProbeHeapProperties {
    unsigned int type, cpu_page, pool, creation_nodes, visible_nodes;
} ProbeHeapProperties;
typedef struct ProbeResourceDesc {
    unsigned int dimension;
    unsigned long long alignment;
    unsigned long long width;
    unsigned int height;
    unsigned short depth_or_array;
    unsigned short mips;
    unsigned int format, sample_count, sample_quality, layout, flags;
} ProbeResourceDesc;
typedef struct ProbeClearValue {
    unsigned int format;
    float value[4];
} ProbeClearValue;
typedef struct ProbeDescriptorHeapDesc {
    unsigned int type, count, flags, nodes;
} ProbeDescriptorHeapDesc;
typedef struct ProbeFootprint {
    unsigned long long offset;
    unsigned int format, width, height, depth, row_pitch;
} ProbeFootprint;
typedef struct ProbeCopyLocation {
    void* resource;
    unsigned int type; /* 0: subresource index (in the low word of `at.offset`), 1: placed footprint */
    unsigned int pad;
    ProbeFootprint at;
} ProbeCopyLocation;
typedef struct ProbeBarrier {
    unsigned int type, flags;
    void* resource;
    unsigned int subresource, before, after;
} ProbeBarrier;
typedef struct ProbeCbvDesc {
    unsigned long long location;
    unsigned int size;
} ProbeCbvDesc;
typedef struct ProbeBufferView {
    unsigned long long location;
    unsigned int size, stride_or_format;
} ProbeBufferView;
typedef struct ProbeVirtualMemory {
    unsigned int flags, page_table_pages, preserved_bytes;
    unsigned long long lowest, highest;
} ProbeVirtualMemory;

typedef ProbeResourceDesc*(__stdcall* ResourceDescFn)(void* self, ProbeResourceDesc* out);
typedef PZ_HRESULT(__stdcall* MapFn)(void* self, unsigned int subresource, const void* range, void** out);
typedef void(__stdcall* UnmapFn)(void* self, unsigned int subresource, const void* range);
typedef unsigned long long(__stdcall* AddressFn)(void* self);
typedef PZ_HRESULT(__stdcall* CreateHeapFn)(void* self, const ProbeDescriptorHeapDesc* desc, const GUID* iid, void** out);
typedef ProbeDescriptorHeapDesc*(__stdcall* HeapDescFn)(void* self, ProbeDescriptorHeapDesc* out);
typedef void(__stdcall* CreateViewFn)(void* self, void* resource, const void* desc, unsigned long long handle);
typedef void(__stdcall* CreateCbvFn)(void* self, const ProbeCbvDesc* desc, unsigned long long handle);
typedef void(__stdcall* CopySimpleFn)(void* self, unsigned int count, unsigned long long dst, unsigned long long src,
                                      unsigned int type);
typedef void(__stdcall* CopyDescriptorsFn)(void* self, unsigned int dst_ranges, const unsigned long long* dst_starts,
                                           const unsigned int* dst_sizes, unsigned int src_ranges,
                                           const unsigned long long* src_starts, const unsigned int* src_sizes,
                                           unsigned int type);
typedef void(__stdcall* FootprintsFn)(void* self, const ProbeResourceDesc* desc, unsigned int first, unsigned int count,
                                      unsigned long long base, ProbeFootprint* layouts, unsigned int* rows,
                                      unsigned long long* row_sizes, unsigned long long* total);
typedef unsigned int(__stdcall* BarrierFn)(void* self, unsigned int count, const ProbeBarrier* barriers);
typedef void(__stdcall* CopyBufferFn)(void* self, void* dst, unsigned long long dst_offset, void* src,
                                      unsigned long long src_offset, unsigned long long bytes);
typedef void(__stdcall* CopyTextureFn)(void* self, const ProbeCopyLocation* dst, unsigned int x, unsigned int y,
                                       unsigned int z, const ProbeCopyLocation* src, const void* box);
typedef void(__stdcall* SetHeapsFn)(void* self, unsigned int count, void* const* heaps);
typedef void(__stdcall* VertexBuffersFn)(void* self, unsigned int start, unsigned int count, const ProbeBufferView* views);
typedef void(__stdcall* IndexBufferFn)(void* self, const ProbeBufferView* view);
typedef void(__stdcall* TargetsFn)(void* self, unsigned int count, const unsigned long long* handles, BOOL one_range,
                                   const unsigned long long* depth);
typedef void(__stdcall* ClearRtvFn)(void* self, unsigned long long handle, const float* color, unsigned int count,
                                    const void* rects);
typedef void(__stdcall* ClearDsvFn)(void* self, unsigned long long handle, unsigned int flags, float depth,
                                    unsigned char stencil, unsigned int count, const void* rects);
typedef PZ_HRESULT(__stdcall* CreateRootSignatureFn)(void* self, unsigned int nodes, const void* blob,
                                                      unsigned long long size, const GUID* iid, void** out);

static const GUID kIidDescriptorHeap = {0x8efb471du, 0x616cu, 0x4f49u, {0x90u, 0xf7u, 0x12u, 0x7bu, 0xb7u, 0x63u, 0xfau, 0x51u}};
static const GUID kIidRootSignature = {0xc54a6b66u, 0x72dfu, 0x4ee8u, {0x8bu, 0xe5u, 0xa9u, 0x46u, 0xa1u, 0x42u, 0x92u, 0x14u}};

/* Heap types: default, upload, readback. */
static const ProbeHeapProperties kDefaultHeap = {1u, 0u, 0u, 0u, 0u};
static const ProbeHeapProperties kUploadHeap = {2u, 0u, 0u, 0u, 0u};
static const ProbeHeapProperties kReadbackHeap = {3u, 0u, 0u, 0u, 0u};

int _fltused = 0; /* floating point without the C runtime */

/* Within one of each other (unorm rounding). */
static __inline int Near(unsigned int a, unsigned int b) {
    return a == b || a + 1 == b || a == b + 1;
}

/* Runs `list` on `queue`, signals `fence` with `value` and waits for it (bounded). 0 = done. */
static __inline DWORD RunAndWait(void* queue, void* list, void* fence, unsigned long long value) {
    HANDLE done;
    DWORD waited;
    ((ExecuteFn)PZ_SLOT(queue, 0x50))(queue, 1u, &list);
    if (((QueueFenceFn)PZ_SLOT(queue, PZ_QUEUE_SIGNAL))(queue, fence, value) != 0) {
        return 1u;
    }
    done = CreateEventA(NULL, TRUE, FALSE, NULL);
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

/* Desktop layouts, as the console's device and serializer take them (ReVIctory root.rs: "laid out as on
 * PC"; pipeline.rs: descriptions start as on PC, streams carry the standard subobjects). */
typedef struct ProbeBytecode {
    const void* code;
    unsigned long long size;
} ProbeBytecode;
typedef struct ProbeRange {
    unsigned int type, count, base_register, space, offset;
} ProbeRange;
typedef struct ProbeRootParameter {
    unsigned int type;
    unsigned int pad;
    union {
        struct {
            unsigned int count;
            unsigned int pad;
            const ProbeRange* ranges;
        } table;
        struct {
            unsigned int shader_register, space, values;
        } constants;
        struct {
            unsigned int shader_register, space;
        } view;
    } u;
    unsigned int visibility;
    unsigned int pad2;
} ProbeRootParameter;
typedef struct ProbeRootSignatureDesc {
    unsigned int parameter_count;
    const ProbeRootParameter* parameters;
    unsigned int sampler_count;
    const void* samplers;
    unsigned int flags;
} ProbeRootSignatureDesc;
typedef struct ProbeVersionedRootSignatureDesc {
    unsigned int version;
    ProbeRootSignatureDesc desc;
} ProbeVersionedRootSignatureDesc;
typedef struct ProbeTargetBlend {
    unsigned int enable, logic_enable, src, dst, op, src_alpha, dst_alpha, op_alpha, logic_op;
    unsigned char write_mask;
    unsigned char pad[3];
} ProbeTargetBlend;
typedef struct ProbeRasterizer {
    unsigned int fill, cull, front_ccw;
    int depth_bias;
    float bias_clamp, slope_bias;
    unsigned int depth_clip, multisample, antialiased_lines, forced_samples, conservative;
} ProbeRasterizer;
typedef struct ProbeStencilOps {
    unsigned int fail, depth_fail, pass, func;
} ProbeStencilOps;
typedef struct ProbeDepthStencil {
    unsigned int depth_enable, depth_write, depth_func, stencil_enable;
    unsigned char read_mask, write_mask, pad[2];
    ProbeStencilOps front, back;
} ProbeDepthStencil;
typedef struct ProbeInputElement {
    const char* semantic;
    unsigned int index, format, slot, offset, classification, step;
} ProbeInputElement;
typedef struct ProbeInputLayout {
    const ProbeInputElement* elements;
    unsigned int count;
} ProbeInputLayout;
typedef struct ProbeGraphicsPipelineDesc {
    void* root;
    ProbeBytecode vs, ps, ds, hs, gs;
    const void* so_declarations;
    unsigned int so_entries;
    const unsigned int* so_strides;
    unsigned int so_stride_count, so_rasterized;
    unsigned int alpha_to_coverage, independent_blend;
    ProbeTargetBlend blend[8];
    unsigned int sample_mask;
    ProbeRasterizer rasterizer;
    ProbeDepthStencil depth_stencil;
    ProbeInputLayout input_layout;
    unsigned int strip_cut, topology_type, target_count;
    unsigned int target_formats[8];
    unsigned int depth_format;
    unsigned int sample_count, sample_quality;
    unsigned int node_mask;
    ProbeBytecode cached;
    unsigned int flags;
} ProbeGraphicsPipelineDesc;
/* sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC) on x64. */
typedef char ProbeGraphicsPipelineDescSize[sizeof(ProbeGraphicsPipelineDesc) == 656u ? 1 : -1];
typedef struct ProbeStreamDesc {
    unsigned long long size;
    const void* stream;
} ProbeStreamDesc;
typedef struct ProbeSamplerDesc {
    unsigned int filter, address_u, address_v, address_w;
    float mip_bias;
    unsigned int max_anisotropy, comparison;
    float border[4];
    float min_lod, max_lod;
} ProbeSamplerDesc;
typedef struct ProbeViewport {
    float x, y, width, height, min_depth, max_depth;
} ProbeViewport;
typedef struct ProbeRect {
    long left, top, right, bottom;
} ProbeRect;
typedef struct ProbeQueryHeapDesc {
    unsigned int type, count, nodes;
} ProbeQueryHeapDesc;

typedef void*(__stdcall* BlobPointerFn)(void* self);
typedef unsigned long long(__stdcall* BlobSizeFn)(void* self);
typedef PZ_HRESULT(__stdcall* CreatePipelineFn)(void* self, const void* desc, const GUID* iid, void** out);
typedef void(__stdcall* CreateSamplerFn)(void* self, const ProbeSamplerDesc* desc, unsigned long long handle);
typedef void(__stdcall* ViewportsFn)(void* self, unsigned int count, const ProbeViewport* viewports);
typedef void(__stdcall* ScissorsFn)(void* self, unsigned int count, const ProbeRect* rects);
typedef void(__stdcall* TopologyFn)(void* self, unsigned int topology);
typedef void(__stdcall* SetObjectFn)(void* self, void* object);
typedef void(__stdcall* RootAddressFn)(void* self, unsigned int index, unsigned long long address_or_handle);
typedef void(__stdcall* RootConstantFn)(void* self, unsigned int index, unsigned int value, unsigned int offset);
typedef void(__stdcall* RootConstantsFn)(void* self, unsigned int index, unsigned int count, const void* values,
                                        unsigned int offset);
typedef void(__stdcall* DrawFn)(void* self, unsigned int vertices, unsigned int instances, unsigned int first_vertex,
                               unsigned int first_instance);
typedef void(__stdcall* DrawIndexedFn)(void* self, unsigned int indices, unsigned int instances, unsigned int first_index,
                                      int base_vertex, unsigned int first_instance);

/* D3D12_HEAP_DESC and D3D12_COMPUTE_PIPELINE_STATE_DESC (desktop layouts; ReVIctory resource.rs
 * `HeapDesc`, pipeline.rs `ComputeHead`). */
typedef struct ProbeMemoryHeapDesc {
    unsigned long long size;
    ProbeHeapProperties properties;
    unsigned long long alignment;
    unsigned int flags;
} ProbeMemoryHeapDesc;
typedef char ProbeMemoryHeapDescSize[sizeof(ProbeMemoryHeapDesc) == 48u ? 1 : -1];
typedef struct ProbeComputePipelineDesc {
    void* root;
    ProbeBytecode cs;
    unsigned int node_mask;
    ProbeBytecode cached;
    unsigned int flags;
} ProbeComputePipelineDesc;
typedef char ProbeComputePipelineDescSize[sizeof(ProbeComputePipelineDesc) == 56u ? 1 : -1];

/* Device CreateHeap 0xe0, CreatePlacedResource 0xe8; heap GetDesc 0x40; resource GetHeapProperties
 * 0x70; list Dispatch 0x70. */
typedef PZ_HRESULT(__stdcall* CreateMemoryHeapFn)(void* self, const ProbeMemoryHeapDesc* desc, const GUID* iid, void** out);
typedef ProbeMemoryHeapDesc*(__stdcall* MemoryHeapDescFn)(void* self, ProbeMemoryHeapDesc* out);
typedef PZ_HRESULT(__stdcall* CreatePlacedFn)(void* self, void* heap, unsigned long long offset, const ProbeResourceDesc* desc,
                                              unsigned int state, const void* clear, const GUID* iid, void** out);
typedef PZ_HRESULT(__stdcall* HeapPropertiesFn)(void* self, ProbeHeapProperties* properties, unsigned int* flags);
typedef void(__stdcall* DispatchFn)(void* self, unsigned int x, unsigned int y, unsigned int z);

static const GUID kIidHeap = {0x6b3b2502u, 0x6e51u, 0x45b3u, {0x90u, 0xeeu, 0x98u, 0x84u, 0x26u, 0x5eu, 0x8du, 0xf3u}};

static const GUID kIidPipelineState ={0x765a30f3u, 0xf624u, 0x4c6fu, {0xa8u, 0x28u, 0xacu, 0xe9u, 0x48u, 0x62u, 0x24u, 0x45u}};
static const GUID kIidQueryHeap = {0x0d9658aeu, 0xed45u, 0x469eu, {0xa6u, 0x1du, 0x97u, 0x0eu, 0xc5u, 0x83u, 0xcau, 0xb4u}};

/* The rasterizer (no culling) and an all-off depth-stencil state, both pipelines. */
static __inline void SolidNoCull(ProbeRasterizer* r) {
    r->fill = 3u;
    r->cull = 1u;
    r->depth_clip = 1u;
}
static __inline void NoDepth(ProbeDepthStencil* d) {
    d->depth_func = 8u;
    d->read_mask = 0xffu;
    d->write_mask = 0xffu;
    d->front.fail = 1u;
    d->front.depth_fail = 1u;
    d->front.pass = 1u;
    d->front.func = 8u;
    d->back = d->front;
}

/* The pixel at (x, y) of the read-back footprint is within one of (r, g, b) with alpha 0xff. */
static __inline int PixelIs(const unsigned char* base, unsigned int pitch, unsigned int x, unsigned int y, unsigned int r,
                   unsigned int g, unsigned int b) {
    const unsigned char* p = base + (unsigned long long)y * pitch + x * 4u;
    return Near(p[0], r) && Near(p[1], g) && Near(p[2], b) && p[3] == 0xffu;
}

#endif /* PZ_CONSOLE_GUEST_COMMON_H */
