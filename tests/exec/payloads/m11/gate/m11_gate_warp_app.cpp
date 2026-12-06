// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-G2 software-adapter conformance guest: an ordinary /MD windowed D3D12 program that
// deliberately renders on the WARP (software) adapter, picked with IDXGIFactory4::EnumWarpAdapter
// exactly as a Windows program would. Renders a vertex-coloured triangle into a 256x256 flip-model
// swapchain for --frames N frames (default 3), compiling shaders.hlsl next to the EXE with
// D3DCompileFromFile. No Project Zero headers, no thread_local, no function-local statics.
// Exit codes: 0 success, 1 runtime failure, 2 bad arguments.
//
// WP-G3 fault modes (unhandled EXCEPTION_ACCESS_VIOLATION through a null-pointer write):
//   --fault before-device        right after the DXGI factory was created, before any D3D12 device
//   --fault after-first-present  right after the first frame was presented and the GPU finished it

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kSize = 256;
constexpr UINT kBuffers = 2;
constexpr wchar_t kClassName[] = L"M11GateWarpWindow";

struct Vertex {
    float position[3];
    float color[4];
};

bool g_failed = false;
bool g_fault_before_device = false;
bool g_fault_after_first_present = false;

void Fault(const char* where) {
    std::printf("m11_gate_warp_app: faulting %s\n", where);
    std::fflush(stdout);
    volatile int* p = nullptr;
    *p = 42;
}

bool Ok(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        std::fprintf(stderr, "m11_gate_warp_app: %s failed (HRESULT 0x%08X)\n", what, static_cast<unsigned>(hr));
        g_failed = true;
        return false;
    }
    return true;
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

struct Renderer {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swap_chain;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12Resource> back_buffers[kBuffers];
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12RootSignature> root_signature;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> vertex_buffer;
    D3D12_VERTEX_BUFFER_VIEW vertex_view{};
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event{nullptr};
    UINT64 fence_value{0};
    UINT rtv_stride{0};

    bool Init(HWND hwnd, const wchar_t* shader_path) {
        ComPtr<IDXGIFactory4> factory;
        if (!Ok(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2")) return false;
        if (g_fault_before_device) {
            Fault("before creating a D3D12 device");
        }
        ComPtr<IDXGIAdapter> warp;
        if (!Ok(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "EnumWarpAdapter")) return false;
        if (!Ok(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice")) {
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (!Ok(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue")) return false;

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = kSize;
        sd.Height = kSize;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = kBuffers;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> sc1;
        if (!Ok(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1), "CreateSwapChainForHwnd")) {
            return false;
        }
        if (!Ok(sc1.As(&swap_chain), "IDXGISwapChain3")) return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = kBuffers;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        if (!Ok(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)), "CreateDescriptorHeap")) return false;
        rtv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < kBuffers; ++i) {
            if (!Ok(swap_chain->GetBuffer(i, IID_PPV_ARGS(&back_buffers[i])), "GetBuffer")) return false;
            device->CreateRenderTargetView(back_buffers[i].Get(), nullptr, rtv);
            rtv.ptr += rtv_stride;
        }
        if (!Ok(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
                "CreateCommandAllocator")) {
            return false;
        }

        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> errors;
        if (!Ok(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors),
                "D3D12SerializeRootSignature")) {
            return false;
        }
        if (!Ok(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                            IID_PPV_ARGS(&root_signature)),
                "CreateRootSignature")) {
            return false;
        }

        ComPtr<ID3DBlob> vs;
        ComPtr<ID3DBlob> ps;
        if (!Ok(D3DCompileFromFile(shader_path, nullptr, nullptr, "VSMain", "vs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0,
                                   &vs, &errors),
                "D3DCompileFromFile(VSMain)") ||
            !Ok(D3DCompileFromFile(shader_path, nullptr, nullptr, "PSMain", "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0,
                                   &ps, &errors),
                "D3DCompileFromFile(PSMain)")) {
            return false;
        }
        const D3D12_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root_signature.Get();
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.InputLayout = {layout, static_cast<UINT>(std::size(layout))};
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        if (!Ok(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pipeline)), "CreateGraphicsPipelineState")) {
            return false;
        }
        if (!Ok(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pipeline.Get(),
                                          IID_PPV_ARGS(&list)),
                "CreateCommandList") ||
            !Ok(list->Close(), "Close")) {
            return false;
        }

        const Vertex vertices[3] = {
            {{0.0f, 0.6f, 0.0f}, {1.0f, 0.0f, 0.0f, 1.0f}},
            {{0.6f, -0.6f, 0.0f}, {0.0f, 1.0f, 0.0f, 1.0f}},
            {{-0.6f, -0.6f, 0.0f}, {0.0f, 0.0f, 1.0f, 1.0f}},
        };
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = sizeof(vertices);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (!Ok(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&vertex_buffer)),
                "CreateCommittedResource")) {
            return false;
        }
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        if (!Ok(vertex_buffer->Map(0, &none, &mapped), "Map")) return false;
        std::memcpy(mapped, vertices, sizeof(vertices));
        vertex_buffer->Unmap(0, nullptr);
        vertex_view.BufferLocation = vertex_buffer->GetGPUVirtualAddress();
        vertex_view.StrideInBytes = sizeof(Vertex);
        vertex_view.SizeInBytes = sizeof(vertices);

        if (!Ok(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence")) return false;
        fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return fence_event != nullptr;
    }

    bool WaitForGpu() {
        const UINT64 value = ++fence_value;
        if (!Ok(queue->Signal(fence.Get(), value), "Signal")) return false;
        if (fence->GetCompletedValue() < value) {
            if (!Ok(fence->SetEventOnCompletion(value, fence_event), "SetEventOnCompletion")) return false;
            if (WaitForSingleObject(fence_event, 30000) != WAIT_OBJECT_0) {
                std::fputs("m11_gate_warp_app: GPU wait timed out\n", stderr);
                return false;
            }
        }
        return true;
    }

    bool Frame() {
        if (!Ok(allocator->Reset(), "Allocator::Reset") || !Ok(list->Reset(allocator.Get(), pipeline.Get()), "List::Reset")) {
            return false;
        }
        const UINT index = swap_chain->GetCurrentBackBufferIndex();
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = back_buffers[index].Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        list->ResourceBarrier(1, &barrier);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(index) * rtv_stride;
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const float clear[4] = {0.0f, 0.2f, 0.4f, 1.0f};
        list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
        list->SetGraphicsRootSignature(root_signature.Get());
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &scissor);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &vertex_view);
        list->DrawInstanced(3, 1, 0, 0);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        list->ResourceBarrier(1, &barrier);
        if (!Ok(list->Close(), "Close")) return false;
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (!Ok(swap_chain->Present(1, 0), "Present")) return false;
        return WaitForGpu();
    }

    void Shutdown() {
        if (fence_event != nullptr) {
            (void)WaitForGpu();
            CloseHandle(fence_event);
            fence_event = nullptr;
        }
    }
};

Renderer g_renderer;

}  // namespace

int main(int argc, char** argv) {
    long frames = 3;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 < argc && std::strcmp(argv[i], "--frames") == 0) {
            frames = std::strtol(argv[i + 1], nullptr, 10);
        } else if (i + 1 < argc && std::strcmp(argv[i], "--fault") == 0 &&
                   std::strcmp(argv[i + 1], "before-device") == 0) {
            g_fault_before_device = true;
        } else if (i + 1 < argc && std::strcmp(argv[i], "--fault") == 0 &&
                   std::strcmp(argv[i + 1], "after-first-present") == 0) {
            g_fault_after_first_present = true;
        } else {
            std::fputs("usage: m11_gate_warp_app [--frames N] [--fault before-device|after-first-present]\n", stderr);
            return 2;
        }
    }
    if (frames <= 0 || frames > 1000) {
        return 2;
    }
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return 1;
    }
    wchar_t* slash = std::wcsrchr(path, L'\\');
    if (slash == nullptr) {
        return 1;
    }
    slash[1] = L'\0';
    if (std::wcslen(path) + std::wcslen(L"shaders.hlsl") >= MAX_PATH) {
        return 1;
    }
    std::wcscat(path, L"shaders.hlsl");

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = kClassName;
    if (RegisterClassExW(&wc) == 0) {
        return 1;
    }
    RECT rect{0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
    AdjustWindowRectEx(&rect, WS_OVERLAPPEDWINDOW, FALSE, 0);
    HWND hwnd = CreateWindowExW(0, kClassName, L"M11 gate WARP guest", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                instance, nullptr);
    if (hwnd == nullptr) {
        return 1;
    }
    int rc = 0;
    if (!g_renderer.Init(hwnd, path)) {
        rc = 1;
    } else {
        for (long i = 0; i < frames; ++i) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!g_renderer.Frame()) {
                rc = 1;
                break;
            }
            if (g_fault_after_first_present) {
                Fault("after the first presented frame");
            }
        }
    }
    g_renderer.Shutdown();
    g_renderer = Renderer{};
    DestroyWindow(hwnd);
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            break;
        }
        DispatchMessageW(&msg);
    }
    UnregisterClassW(kClassName, instance);
    std::printf("m11_gate_warp_app: %s\n", rc == 0 && !g_failed ? "ok" : "failed");
    return rc == 0 && !g_failed ? 0 : 1;
}
