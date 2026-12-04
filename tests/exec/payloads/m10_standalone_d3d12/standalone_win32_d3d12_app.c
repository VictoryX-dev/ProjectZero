// SPDX-License-Identifier: GPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define CINTERFACE
#pragma warning(push)
#pragma warning(disable: 4201)
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#pragma warning(pop)
#include <stdint.h>

int _fltused = 1;

static void zero_bytes(void* dst, size_t n) {
    volatile uint8_t* p = (volatile uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0u;
    }
}

static uint64_t fnv1a_64(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static ID3D12Resource* create_committed_buf(
    ID3D12Device* dev,
    D3D12_HEAP_TYPE heap_type,
    D3D12_RESOURCE_STATES init_state,
    uint64_t bytes) {
    D3D12_HEAP_PROPERTIES hp;
    zero_bytes(&hp, sizeof(hp));
    hp.Type = heap_type;

    D3D12_RESOURCE_DESC rd;
    zero_bytes(&rd, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels = 1u;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1u;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* res = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(
            dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, NULL, &IID_ID3D12Resource, (void**)&res))) {
        return NULL;
    }
    return res;
}

__declspec(dllexport) uint64_t __cdecl RunStandaloneD3d12Workload(uint64_t seed) {
    IDXGIFactory1* factory = NULL;
    IDXGIAdapter1* adapter = NULL;
    ID3D12Device* dev = NULL;
    ID3D12CommandQueue* queue = NULL;
    ID3D12CommandAllocator* alloc = NULL;
    ID3D12GraphicsCommandList* cmd = NULL;
    ID3D12Fence* fence = NULL;
    HANDLE ev = NULL;
    ID3D12Resource* up_buf = NULL;
    ID3D12Resource* def_buf = NULL;
    ID3D12Resource* rb_buf = NULL;
    uint64_t checksum = 0ULL;

    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void**)&factory)) || !factory) {
        goto cleanup;
    }
    if (FAILED(IDXGIFactory1_EnumAdapters1(factory, 0u, &adapter)) || !adapter) {
        goto cleanup;
    }
    if (FAILED(D3D12CreateDevice((IUnknown*)adapter, D3D_FEATURE_LEVEL_12_0, &IID_ID3D12Device, (void**)&dev)) || !dev) {
        goto cleanup;
    }

    D3D12_COMMAND_QUEUE_DESC qd;
    zero_bytes(&qd, sizeof(qd));
    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (FAILED(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void**)&queue)) || !queue) {
        goto cleanup;
    }
    if (FAILED(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_COPY, &IID_ID3D12CommandAllocator, (void**)&alloc)) || !alloc) {
        goto cleanup;
    }
    if (FAILED(ID3D12Device_CreateCommandList(dev, 0u, D3D12_COMMAND_LIST_TYPE_COPY, alloc, NULL, &IID_ID3D12GraphicsCommandList, (void**)&cmd)) || !cmd) {
        goto cleanup;
    }
    if (FAILED(ID3D12Device_CreateFence(dev, 0ULL, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence)) || !fence) {
        goto cleanup;
    }
    ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ev) {
        goto cleanup;
    }

    const uint64_t kBytes = 4096ULL;
    up_buf = create_committed_buf(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, kBytes);
    def_buf = create_committed_buf(dev, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, kBytes);
    rb_buf = create_committed_buf(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, kBytes);
    if (!up_buf || !def_buf || !rb_buf) {
        goto cleanup;
    }

    void* mapped = NULL;
    if (FAILED(ID3D12Resource_Map(up_buf, 0u, NULL, &mapped)) || !mapped) {
        goto cleanup;
    }
    uint64_t* words = (uint64_t*)mapped;
    for (uint64_t i = 0; i < kBytes / sizeof(uint64_t); ++i) {
        words[i] = 0x4D31305F53544431ULL ^ (seed + i * 0x9E3779B97F4A7C15ULL);
    }
    ID3D12Resource_Unmap(up_buf, 0u, NULL);

    ID3D12GraphicsCommandList_CopyBufferRegion(cmd, def_buf, 0ULL, up_buf, 0ULL, kBytes);
    if (FAILED(ID3D12GraphicsCommandList_Close(cmd))) {
        goto cleanup;
    }
    {
        ID3D12CommandList* lists[1] = { (ID3D12CommandList*)cmd };
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1u, lists);
    }
    ID3D12CommandQueue_Signal(queue, fence, 1ULL);
    if (ID3D12Fence_GetCompletedValue(fence) < 1ULL) {
        ID3D12Fence_SetEventOnCompletion(fence, 1ULL, ev);
        WaitForSingleObject(ev, INFINITE);
    }

    if (FAILED(ID3D12CommandAllocator_Reset(alloc)) ||
        FAILED(ID3D12GraphicsCommandList_Reset(cmd, alloc, NULL))) {
        goto cleanup;
    }
    ID3D12GraphicsCommandList_CopyBufferRegion(cmd, rb_buf, 0ULL, def_buf, 0ULL, kBytes);
    if (FAILED(ID3D12GraphicsCommandList_Close(cmd))) {
        goto cleanup;
    }
    {
        ID3D12CommandList* lists[1] = { (ID3D12CommandList*)cmd };
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1u, lists);
    }
    ID3D12CommandQueue_Signal(queue, fence, 2ULL);
    if (ID3D12Fence_GetCompletedValue(fence) < 2ULL) {
        ID3D12Fence_SetEventOnCompletion(fence, 2ULL, ev);
        WaitForSingleObject(ev, INFINITE);
    }

    mapped = NULL;
    if (SUCCEEDED(ID3D12Resource_Map(rb_buf, 0u, NULL, &mapped)) && mapped) {
        checksum = fnv1a_64((const uint8_t*)mapped, (size_t)kBytes);
        ID3D12Resource_Unmap(rb_buf, 0u, NULL);
    }

cleanup:
    if (rb_buf) ID3D12Resource_Release(rb_buf);
    if (def_buf) ID3D12Resource_Release(def_buf);
    if (up_buf) ID3D12Resource_Release(up_buf);
    if (ev) CloseHandle(ev);
    if (fence) ID3D12Fence_Release(fence);
    if (cmd) ID3D12GraphicsCommandList_Release(cmd);
    if (alloc) ID3D12CommandAllocator_Release(alloc);
    if (queue) ID3D12CommandQueue_Release(queue);
    if (dev) ID3D12Device_Release(dev);
    if (adapter) IDXGIAdapter1_Release(adapter);
    if (factory) IDXGIFactory1_Release(factory);
    return checksum;
}

DWORD __stdcall StandaloneEntry(void) {
    const uint64_t cksum = RunStandaloneD3d12Workload(0x123456789ABCDEF0ULL);
    HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h_out && h_out != INVALID_HANDLE_VALUE) {
        char buf[64];
        const char prefix[] = "M10_STANDALONE_CHECKSUM=0x";
        size_t pos = 0;
        for (size_t i = 0; i < sizeof(prefix) - 1u; ++i) {
            buf[pos++] = prefix[i];
        }
        const char hex[] = "0123456789ABCDEF";
        for (int shift = 60; shift >= 0; shift -= 4) {
            buf[pos++] = hex[(cksum >> shift) & 0xFULL];
        }
        buf[pos++] = '\r';
        buf[pos++] = '\n';
        DWORD written = 0;
        WriteFile(h_out, buf, (DWORD)pos, &written, NULL);
    }
    return (cksum != 0ULL) ? 0u : 1u;
}
