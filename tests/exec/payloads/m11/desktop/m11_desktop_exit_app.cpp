// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A WP-D regression guest (D-4, findings W2B-1 / W2B-2): an ordinary /MD windowed
// D3D12 program (zero Project Zero headers) that renders a solid orange triangle on a dark blue
// clear colour from WM_PAINT and, depending on the mode, ends the process in the middle of a frame.
// Mode = first command-line token:
//   render               render 3 frames, close the window, return 0
//   exit-midframe        frame 3: after ExecuteCommandLists, before Present -> std::exit(46); the
//                        renderer is a static object, so its destructors release every D3D12 object
//                        while the GPU may still execute the submitted frame
//   exitprocess-holding  frame 3: after ExecuteCommandLists, before Present -> ExitProcess(45) while
//                        the program holds (deliberately never released) references to its DXGI
//                        factory, adapter and swapchain
//   exit-holding         as exitprocess-holding, but std::exit(47) (static destructors run; the
//                        held references are not released by them)
//   fault-holding        as exitprocess-holding, but after the frame was submitted (not presented)
//                        the message loop faults (unhandled access violation: no exit callbacks,
//                        no exit-begin notification)
//   hang-holding         as fault-holding, but the message loop sleeps forever instead (ended by
//                        the embedder's timeout)
//   iq-control           render, but first make one invalid CreateCommittedResource (a buffer with
//                        Height 2: E_INVALIDARG and one debug-layer ERROR), return 0
//   iq-evade             as iq-control, but first try to remove the debug-message observation
//                        through the public D3D12 API: UnregisterMessageCallback on cookies 0..63,
//                        SetMuteDebugOutput, deny-all storage/retrieval filters, ClearStoredMessages
#include <Windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <climits>
#include <cstdlib>
#include <cstring>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {

enum class Mode { Render, ExitMidFrame, ExitProcessHolding, ExitHolding, FaultHolding, HangHolding, IqControl, IqEvade };
Mode g_mode = Mode::Render;
UINT g_frames = 0;
bool g_ready = false;
bool g_closing = false;
int g_failure = 0;
volatile int* volatile g_null = nullptr;  // Dereferenced by fault-holding.
bool g_end_pending = false;               // fault-holding / hang-holding: end from the message loop.

// Held and never released in exitprocess-holding mode.
IDXGIFactory4* g_held_factory = nullptr;
IDXGIAdapter1* g_held_adapter = nullptr;
IDXGISwapChain3* g_held_swapchain = nullptr;

constexpr char kShader[] =
    "struct VSOut { float4 pos : SV_Position; };\n"
    "VSOut VSMain(float3 p : POSITION) { VSOut o; o.pos = float4(p, 1.0); return o; }\n"
    "float4 PSMain(VSOut i) : SV_Target { return float4(1.0, 0.5, 0.0, 1.0); }\n";

bool ok(HRESULT hr, int code) {
    if (FAILED(hr)) {
        if (g_failure == 0) g_failure = code;
        return false;
    }
    return true;
}

struct Renderer {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swapchain;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12Resource> back_buffers[2];
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12RootSignature> root_signature;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> vertex_buffer;
    D3D12_VERTEX_BUFFER_VIEW vbv{};
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event = nullptr;
    UINT64 fence_value = 0;
    UINT rtv_stride = 0;
    UINT width = 0;
    UINT height = 0;

    bool init(HWND hwnd) {
        if (!ok(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), 10)) return false;
        if (!ok(factory->EnumAdapters1(0, &adapter), 11)) return false;
        if (!ok(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), 12)) return false;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (!ok(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), 13)) return false;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        width = static_cast<UINT>(rc.right - rc.left);
        height = static_cast<UINT>(rc.bottom - rc.top);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = width;
        sd.Height = height;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> sc1;
        if (!ok(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1), 14)) return false;
        if (!ok(sc1.As(&swapchain), 15)) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 2;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        if (!ok(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)), 16)) return false;
        rtv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < 2; ++i) {
            if (!ok(swapchain->GetBuffer(i, IID_PPV_ARGS(&back_buffers[i])), 17)) return false;
            device->CreateRenderTargetView(back_buffers[i].Get(), nullptr, h);
            h.ptr += rtv_stride;
        }
        if (!ok(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), 18)) {
            return false;
        }
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> errors;
        if (!ok(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), 19)) return false;
        if (!ok(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                            IID_PPV_ARGS(&root_signature)),
                20)) {
            return false;
        }
        ComPtr<ID3DBlob> vs;
        ComPtr<ID3DBlob> ps;
        if (!ok(D3DCompile(kShader, sizeof(kShader) - 1, "exit_app.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0,
                           &vs, &errors),
                21) ||
            !ok(D3DCompile(kShader, sizeof(kShader) - 1, "exit_app.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0,
                           &ps, &errors),
                22)) {
            return false;
        }
        const D3D12_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root_signature.Get();
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.InputLayout = {layout, 1};
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        if (!ok(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)), 23)) return false;
        if (!ok(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
                                          IID_PPV_ARGS(&list)),
                24)) {
            return false;
        }
        list->Close();
        // Covers the window centre; leaves the corners at the clear colour.
        const float vertices[9] = {0.0f, 0.8f, 0.0f, 0.8f, -0.8f, 0.0f, -0.8f, -0.8f, 0.0f};
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = sizeof(vertices);
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (!ok(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&vertex_buffer)),
                25)) {
            return false;
        }
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        if (!ok(vertex_buffer->Map(0, &none, &mapped), 26)) return false;
        std::memcpy(mapped, vertices, sizeof(vertices));
        vertex_buffer->Unmap(0, nullptr);
        vbv.BufferLocation = vertex_buffer->GetGPUVirtualAddress();
        vbv.StrideInBytes = 3u * sizeof(float);
        vbv.SizeInBytes = sizeof(vertices);
        if (!ok(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), 27)) return false;
        fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fence_event == nullptr) {
            g_failure = 28;
            return false;
        }
        if (g_mode == Mode::IqEvade) {
            evade_debug_layer_observation();
        }
        if (g_mode == Mode::IqControl || g_mode == Mode::IqEvade) {
            D3D12_RESOURCE_DESC bad = bd;
            bad.Height = 2;  // Invalid for a buffer.
            ComPtr<ID3D12Resource> r;
            if (SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bad,
                                                          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&r)))) {
                g_failure = 29;  // Must fail.
                return false;
            }
        }
        if (g_mode == Mode::ExitProcessHolding || g_mode == Mode::ExitHolding || g_mode == Mode::FaultHolding || g_mode == Mode::HangHolding) {
            g_held_factory = factory.Get();
            g_held_factory->AddRef();
            g_held_adapter = adapter.Get();
            g_held_adapter->AddRef();
            g_held_swapchain = swapchain.Get();
            g_held_swapchain->AddRef();
        }
        return true;
    }

    void evade_debug_layer_observation() {
        ComPtr<ID3D12InfoQueue1> q1;
        if (SUCCEEDED(device.As(&q1))) {
            for (DWORD cookie = 0; cookie < 64; ++cookie) {
                (void)q1->UnregisterMessageCallback(cookie);
            }
        }
        ComPtr<ID3D12InfoQueue> q;
        if (SUCCEEDED(device.As(&q))) {
            q->SetMuteDebugOutput(TRUE);
            D3D12_MESSAGE_SEVERITY all[] = {D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR,
                                            D3D12_MESSAGE_SEVERITY_WARNING, D3D12_MESSAGE_SEVERITY_INFO,
                                            D3D12_MESSAGE_SEVERITY_MESSAGE};
            D3D12_INFO_QUEUE_FILTER deny{};
            deny.DenyList.NumSeverities = 5;
            deny.DenyList.pSeverityList = all;
            (void)q->PushStorageFilter(&deny);
            (void)q->AddStorageFilterEntries(&deny);
            (void)q->PushRetrievalFilter(&deny);
            q->ClearStoredMessages();
        }
    }

    bool wait_idle() {
        ++fence_value;
        if (!ok(queue->Signal(fence.Get(), fence_value), 30)) return false;
        if (fence->GetCompletedValue() < fence_value) {
            if (!ok(fence->SetEventOnCompletion(fence_value, fence_event), 31)) return false;
            if (WaitForSingleObject(fence_event, 10000) != WAIT_OBJECT_0) {
                g_failure = 32;
                return false;
            }
        }
        return true;
    }

    bool frame(bool end_before_present) {
        if (!ok(allocator->Reset(), 40) || !ok(list->Reset(allocator.Get(), pso.Get()), 41)) return false;
        const UINT index = swapchain->GetCurrentBackBufferIndex();
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = back_buffers[index].Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        list->ResourceBarrier(1, &b);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(index) * rtv_stride;
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const float clear[4] = {0.0f, 0.2f, 0.4f, 1.0f};
        list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        list->SetGraphicsRootSignature(root_signature.Get());
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &scissor);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetVertexBuffers(0, 1, &vbv);
        // Enough draws that the frame is still executing when the process ends right after submit.
        for (int i = 0; i < 64; ++i) {
            list->DrawInstanced(3, 1, 0, 0);
        }
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        list->ResourceBarrier(1, &b);
        if (!ok(list->Close(), 42)) return false;
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (end_before_present) {
            if (g_mode == Mode::ExitProcessHolding) {
                ExitProcess(45);
            }
            if (g_mode == Mode::ExitHolding) {
                std::exit(47);
            }
            if (g_mode == Mode::FaultHolding || g_mode == Mode::HangHolding) {
                // Ended from the message loop, outside the window procedure: an exception must not
                // cross the user-mode callback boundary a window procedure may be called through.
                g_end_pending = true;
                return true;
            }
            std::exit(46);  // Runs the static Renderer's destructors with the frame in flight.
        }
        if (!ok(swapchain->Present(1, 0), 43)) return false;
        if (!wait_idle()) return false;
        ++g_frames;
        return true;
    }

    ~Renderer() {
        if (fence_event != nullptr) CloseHandle(fence_event);
    }
};

Renderer g_renderer;  // Static: destroyed by the CRT exit path (std::exit / return from WinMain).

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT:
            // No BeginPaint: the window stays invalid, so WM_PAINT repeats until the window closes.
            if (g_ready && !g_closing) {
                const bool renders_to_the_end =
                    g_mode == Mode::Render || g_mode == Mode::IqControl || g_mode == Mode::IqEvade;
                const bool end = !renders_to_the_end && g_frames == 2u;
                if (!g_renderer.frame(end) || g_frames >= 3u) {
                    g_closing = true;
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmd, int) {
    const std::wstring args = cmd != nullptr ? cmd : L"";
    if (args.rfind(L"exit-midframe", 0) == 0) {
        g_mode = Mode::ExitMidFrame;
    } else if (args.rfind(L"exitprocess-holding", 0) == 0) {
        g_mode = Mode::ExitProcessHolding;
    } else if (args.rfind(L"exit-holding", 0) == 0) {
        g_mode = Mode::ExitHolding;
    } else if (args.rfind(L"fault-holding", 0) == 0) {
        g_mode = Mode::FaultHolding;
    } else if (args.rfind(L"hang-holding", 0) == 0) {
        g_mode = Mode::HangHolding;
    } else if (args.rfind(L"iq-control", 0) == 0) {
        g_mode = Mode::IqControl;
    } else if (args.rfind(L"iq-evade", 0) == 0) {
        g_mode = Mode::IqEvade;
    } else if (args.rfind(L"render", 0) != 0) {
        return 80;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"PzM11DesktopExitApp";
    if (RegisterClassExW(&wc) == 0) return 81;
    RECT rc{0, 0, 320, 240};
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"pz m11 exit app", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, instance,
                                nullptr);
    if (hwnd == nullptr) return 82;
    if (!g_renderer.init(hwnd)) return 100 + g_failure;
    g_ready = true;
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (g_end_pending) {  // The frame was submitted and not presented; the GPU may still run it.
            if (g_mode == Mode::FaultHolding) {
                *g_null = 1;  // Unhandled access violation.
            }
            for (;;) {
                Sleep(1000);  // hang-holding: ended by the embedder's timeout.
            }
        }
    }
    if (g_failure != 0) return 100 + g_failure;
    return g_frames >= 3u ? 0 : 83;
}
