// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-063 console shader guest: hands the console device a compute shader container it reads from its
 * package ("shader.bin", written by the test) and reports whether the device made the pipeline. Written
 * for Project Zero; freestanding (no C runtime, zero Project Zero headers), calling the console graphics
 * objects through their function tables like the other console guests (console_guest_common.h).
 *
 * The container is the probe's compute shader (cs_fill of console_probe_shaders.hlsl: a root constant at
 * b2, a root shader resource view of t1, a root unordered access view of u0), as the test built it: plain,
 * or with console additions. The guest makes that root signature and calls CreateComputePipelineState
 * (0x58). A refused shader must come back as E_INVALIDARG with no object (exit 0x4F0); the test reads the
 * stated reason from the provider. A pipeline that was made is run: one group of 64 reads the upload
 * buffer's words through the root view and writes them, every one after the sixth plus the seed, through
 * the root unordered access view into a default-heap buffer, which is copied to a readback buffer and
 * compared (exit 0).
 *
 * Exit code: 0 pipeline made and its dispatch wrote the expected words; 0x4F0 pipeline refused cleanly;
 * 0x600E the device was refused cleanly; else 0x4xx naming the step that failed (see the returns below).
 */
#include "console_guest_common.h"

#define PZ_WORDS 64u
#define PZ_SEED 0x50000u

static const ProbeResourceDesc kWordsBuffer = {1u, 0ull, PZ_WORDS * 4ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0u};
static const ProbeResourceDesc kWrittenBuffer = {1u, 0ull, PZ_WORDS * 4ull, 1u, 1u, 1u, 0u, 1u, 0u, 1u, 0x4u};

/* The container read from the package. */
static unsigned char g_shader[1u << 16];
static ProbeComputePipelineDesc g_pipeline;

typedef struct ShaderObjects {
    void* fence;
    void* queue;
    void* allocator;
    void* list;
    void* root;
    void* pipeline;
    void* source;
    void* written;
    void* readback;
} ShaderObjects;
static ShaderObjects g_objects;

/* "shader.bin" of the package into g_shader; its size, or 0. */
static unsigned long long ReadShader(void) {
    LARGE_INTEGER size;
    DWORD got = 0u;
    HANDLE file = CreateFileA("shader.bin", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return 0ull;
    }
    size.QuadPart = 0;
    if (GetFileSizeEx(file, &size) == FALSE || size.QuadPart <= 0 || size.QuadPart > (LONGLONG)sizeof(g_shader) ||
        ReadFile(file, g_shader, (DWORD)size.QuadPart, &got, NULL) == FALSE || got != (DWORD)size.QuadPart) {
        CloseHandle(file);
        return 0ull;
    }
    CloseHandle(file);
    return (unsigned long long)size.QuadPart;
}

/* The made pipeline's dispatch, read back (0x407-0x40A). */
static DWORD RunPipeline(void* device) {
    CreateCommittedFn create = (CreateCommittedFn)PZ_SLOT(device, 0xd8);
    ShaderObjects* o = &g_objects;
    void* list = o->list;
    ProbeBarrier barrier;
    unsigned int* words;
    void* mapped = NULL;
    unsigned int i;

    if (create(device, &kUploadHeap, 0u, &kWordsBuffer, 0xac3u, NULL, &kIidResource, &o->source) != 0 ||
        create(device, &kDefaultHeap, 0u, &kWrittenBuffer, 0x8u, NULL, &kIidResource, &o->written) != 0 ||
        create(device, &kReadbackHeap, 0u, &kWordsBuffer, 0x400u, NULL, &kIidResource, &o->readback) != 0 ||
        ((MapFn)PZ_SLOT(o->source, 0x40))(o->source, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x407u;
    }
    words = (unsigned int*)mapped;
    for (i = 0u; i < PZ_WORDS; ++i) {
        words[i] = 0x7000u + i * 3u;
    }
    ((UnmapFn)PZ_SLOT(o->source, 0x48))(o->source, 0u, NULL);

    ((SetObjectFn)PZ_SLOT(list, 0x108))(list, o->root);
    ((SetObjectFn)PZ_SLOT(list, 0xc8))(list, o->pipeline);
    ((RootConstantFn)PZ_SLOT(list, 0x128))(list, 0u, PZ_SEED, 0u);
    ((RootAddressFn)PZ_SLOT(list, 0x158))(list, 1u, ((AddressFn)PZ_SLOT(o->source, 0x58))(o->source));
    ((RootAddressFn)PZ_SLOT(list, 0x168))(list, 2u, ((AddressFn)PZ_SLOT(o->written, 0x58))(o->written));
    ((DispatchFn)PZ_SLOT(list, 0x70))(list, 1u, 1u, 1u);
    barrier.type = 0u;
    barrier.flags = 0u;
    barrier.resource = o->written;
    barrier.subresource = 0xffffffffu;
    barrier.before = 0x8u;
    barrier.after = 0x800u;
    (void)((BarrierFn)PZ_SLOT(list, 0xd0))(list, 1u, &barrier);
    ((CopyBufferFn)PZ_SLOT(list, 0x78))(list, o->readback, 0ull, o->written, 0ull, PZ_WORDS * 4ull);
    if (((MethodFn)PZ_SLOT(list, 0x48))(list) != 0 || RunAndWait(o->queue, list, o->fence, 1ull) != 0u) {
        return 0x408u;
    }
    mapped = NULL;
    if (((MapFn)PZ_SLOT(o->readback, 0x40))(o->readback, 0u, NULL, &mapped) != 0 || mapped == NULL) {
        return 0x409u;
    }
    words = (unsigned int*)mapped;
    for (i = 0u; i < PZ_WORDS; ++i) {
        const unsigned int v = 0x7000u + i * 3u;
        if (words[i] != (i < 6u ? v : v + PZ_SEED)) {
            return 0x409u;
        }
    }
    ((UnmapFn)PZ_SLOT(o->readback, 0x48))(o->readback, 0u, NULL);
    return 0u;
}

static DWORD RunShader(void* device) {
    static const unsigned int kQueueDesc[4] = {0u, 0u, 0u, 0u};
    static const ProbeRootParameter kParameters[3] = {
        {1u /* 32-bit constants */, 0u, {.constants = {2u, 0u, 1u}}, 0u /* all */, 0u},
        {3u /* SRV */, 0u, {.view = {1u, 0u}}, 0u, 0u},
        {4u /* UAV */, 0u, {.view = {0u, 0u}}, 0u, 0u},
    };
    ShaderObjects* o = &g_objects;
    ProbeRootSignatureDesc root_desc;
    void* blob = NULL;
    void* error = NULL;
    unsigned long long size;
    PZ_HRESULT hr;

    if (((CreateFenceFn)PZ_SLOT(device, 0x120))(device, 0ull, 0u, &kIidFence, &o->fence) != 0 ||
        ((CreateQueueFn)PZ_SLOT(device, 0x40))(device, kQueueDesc, &kIidCommandQueue, &o->queue) != 0 ||
        ((CreateAllocatorFn)PZ_SLOT(device, 0x48))(device, 0u, &kIidCommandAllocator, &o->allocator) != 0 ||
        ((CreateListFn)PZ_SLOT(device, 0x60))(device, 0u, 0u, o->allocator, NULL, &kIidGraphicsCommandList, &o->list) != 0) {
        return 0x403u;
    }
    size = ReadShader();
    if (size == 0ull) {
        return 0x404u;
    }
    root_desc.parameter_count = 3u;
    root_desc.parameters = kParameters;
    root_desc.sampler_count = 0u;
    root_desc.samplers = NULL;
    root_desc.flags = 0u;
    if (D3D12SerializeRootSignature(&root_desc, 1u, &blob, &error) != 0 || blob == NULL ||
        ((CreateRootSignatureFn)PZ_SLOT(device, 0x80))(device, 0u, ((BlobPointerFn)PZ_SLOT(blob, 0x18))(blob),
                                                       ((BlobSizeFn)PZ_SLOT(blob, 0x20))(blob), &kIidRootSignature,
                                                       &o->root) != 0 ||
        o->root == NULL || ((RefFn)PZ_SLOT(blob, 0x10))(blob) != 0u) {
        return 0x405u;
    }
    g_pipeline.root = o->root;
    g_pipeline.cs.code = g_shader;
    g_pipeline.cs.size = size;
    o->pipeline = (void*)(ULONG_PTR)0x1234u;
    hr = ((CreatePipelineFn)PZ_SLOT(device, 0x58))(device, &g_pipeline, &kIidPipelineState, &o->pipeline);
    if (hr == (PZ_HRESULT)0x80070057L && o->pipeline == NULL) {
        return 0x4F0u; /* refused cleanly: no object */
    }
    if (hr != 0 || o->pipeline == NULL) {
        if (hr != 0) {
            o->pipeline = NULL;
        }
        return 0x406u;
    }
    return RunPipeline(device);
}

/* Releases (0x10) `object` if it is there; 0 if that was the last reference (or there was none). */
static unsigned long ReleaseObject(void* object) {
    return object != NULL ? ((RefFn)PZ_SLOT(object, 0x10))(object) : 0u;
}

static DWORD ReleaseObjects(void) {
    ShaderObjects* o = &g_objects;
    return ReleaseObject(o->list) != 0u || ReleaseObject(o->allocator) != 0u || ReleaseObject(o->queue) != 0u ||
                   ReleaseObject(o->fence) != 0u || ReleaseObject(o->pipeline) != 0u || ReleaseObject(o->root) != 0u ||
                   ReleaseObject(o->source) != 0u || ReleaseObject(o->written) != 0u ||
                   ReleaseObject(o->readback) != 0u
               ? 0x40Au
               : 0u;
}

DWORD __stdcall ConsoleShaderEntry(void) {
    /* The creation parameters begin with the interface version (2.4), as in the other console guests. */
    static const unsigned int kParameters[16] = {0x00020004u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    void* device = NULL;
    DWORD ran;
    DWORD released;
    PZ_HRESULT hr;
    ProbeVirtualMemory virtual_memory;

    if (XGameRuntimeInitialize() != 0) {
        return 0x401u;
    }
    virtual_memory.flags = 0u;
    virtual_memory.page_table_pages = 7u;
    virtual_memory.preserved_bytes = 0u;
    virtual_memory.lowest = 0ull;
    virtual_memory.highest = 0ull;
    if (D3D12ConfigureVirtualMemoryX(&virtual_memory) != 0) {
        return 0x402u;
    }
    hr = D3D12XboxCreateDevice(NULL, kParameters, &IID_ID3D12Device, &device);
    if (hr < 0 || device == NULL) {
        XGameRuntimeUninitialize();
        return device == NULL ? 0x600Eu : 0x402u;
    }
    ran = RunShader(device);
    released = ReleaseObjects();
    if (((RefFn)PZ_SLOT(device, 0x10))(device) != 0u && released == 0u) {
        released = 0x40Au;
    }
    XGameRuntimeUninitialize();
    return ran != 0u ? ran : released;
}
