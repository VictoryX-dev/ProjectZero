// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Milestone 11-A WP-D freestanding guest application.
 *
 * An ordinary windowed Win32 + Direct3D 12 program written against the public Windows SDK only
 * (zero Project Zero headers, no C runtime). It registers a window class, creates a window,
 * builds a D3D12 device / DXGI flip-model swapchain, compiles its shaders at run time with
 * D3DCompile, and renders one vertex-coloured triangle over a known clear colour from WM_PAINT.
 * WM_PAINT is never validated while frames remain, so the window keeps receiving it; once the
 * requested number of frames has been presented it validates with BeginPaint/EndPaint and posts
 * WM_QUIT. Everything is released, the window destroyed and the class unregistered before return.
 *
 * Exports: M11DesktopTriangleRun(frames) -> 0 on success, otherwise the failing stage number.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define CINTERFACE
#define UNICODE
#define _UNICODE
#pragma warning(push)
#pragma warning(disable : 4201 4115)
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#pragma warning(pop)
#include <stdint.h>

int _fltused = 1;

extern IMAGE_DOS_HEADER __ImageBase;

#define APP_WIDTH 256u
#define APP_HEIGHT 256u
#define APP_BUFFERS 2u
#define APP_MAX_FRAMES 64u
#define APP_MAX_LOOP_ITERATIONS 100000u
#define APP_FENCE_TIMEOUT_MS 10000u

static const wchar_t k_class_name[] = L"ProjectZeroM11DesktopTriangle";

static const char k_hlsl[] =
    "struct VSOut { float4 pos : SV_Position; float3 col : COLOR; };\n"
    "VSOut vs_main(float2 pos : POSITION, float3 col : COLOR) {\n"
    "    VSOut o; o.pos = float4(pos, 0.0, 1.0); o.col = col; return o;\n"
    "}\n"
    "float4 ps_main(VSOut i) : SV_Target { return float4(i.col, 1.0); }\n";

/* position.xy, colour.rgb */
static const float k_vertices[15] = {
    0.0f,  0.5f,  1.0f, 0.0f, 0.0f,
    0.5f,  -0.5f, 0.0f, 1.0f, 0.0f,
    -0.5f, -0.5f, 0.0f, 0.0f, 1.0f,
};

/* (0, 0.2, 0.4, 1) -> R8G8B8A8_UNORM bytes (0, 51, 102, 255). */
static const FLOAT k_clear[4] = {0.0f, 0.2f, 0.4f, 1.0f};

typedef struct App {
    HWND hwnd;
    IDXGIFactory4* factory;
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    IDXGISwapChain3* swapchain;
    ID3D12DescriptorHeap* rtv_heap;
    UINT rtv_stride;
    ID3D12Resource* back[APP_BUFFERS];
    ID3D12CommandAllocator* alloc;
    ID3D12GraphicsCommandList* list;
    ID3D12RootSignature* root_sig;
    ID3D12PipelineState* pso;
    ID3D12Resource* vb;
    D3D12_VERTEX_BUFFER_VIEW vbv;
    ID3D12Fence* fence;
    UINT64 fence_value;
    HANDLE fence_event;
    uint64_t frames_target;
    uint64_t frames_done;
    uint64_t failure;
    int quit_posted;
} App;

static App g;

static void zero_bytes(void* dst, size_t n) {
    volatile uint8_t* p = (volatile uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0u;
    }
}

static void copy_bytes(void* dst, const void* src, size_t n) {
    volatile uint8_t* d = (volatile uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
}

#define SAFE_RELEASE(type, p)        \
    do {                             \
        if ((p) != NULL) {           \
            type##_Release(p);       \
            (p) = NULL;              \
        }                            \
    } while (0)

static uint64_t wait_gpu(void) {
    g.fence_value += 1u;
    if (FAILED(ID3D12CommandQueue_Signal(g.queue, g.fence, g.fence_value))) {
        return 90u;
    }
    if (ID3D12Fence_GetCompletedValue(g.fence) < g.fence_value) {
        if (FAILED(ID3D12Fence_SetEventOnCompletion(g.fence, g.fence_value, g.fence_event))) {
            return 91u;
        }
        if (WaitForSingleObject(g.fence_event, APP_FENCE_TIMEOUT_MS) != WAIT_OBJECT_0) {
            return 92u;
        }
    }
    return 0u;
}

static uint64_t create_pipeline(void) {
    D3D12_ROOT_SIGNATURE_DESC rsd;
    ID3DBlob* blob = NULL;
    ID3DBlob* errors = NULL;
    ID3DBlob* vs = NULL;
    ID3DBlob* ps = NULL;
    uint64_t rc = 0u;

    zero_bytes(&rsd, sizeof(rsd));
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) || blob == NULL) {
        rc = 30u;
        goto done;
    }
    if (FAILED(ID3D12Device_CreateRootSignature(g.device, 0u, ID3D10Blob_GetBufferPointer(blob),
                                                ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature,
                                                (void**)&g.root_sig))) {
        rc = 31u;
        goto done;
    }
    SAFE_RELEASE(ID3D10Blob, errors);
    if (FAILED(D3DCompile(k_hlsl, sizeof(k_hlsl) - 1u, "m11_desktop_triangle.hlsl", NULL,
                          D3D_COMPILE_STANDARD_FILE_INCLUDE, "vs_main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u,
                          &vs, &errors)) ||
        vs == NULL) {
        rc = 32u;
        goto done;
    }
    SAFE_RELEASE(ID3D10Blob, errors);
    if (FAILED(D3DCompile(k_hlsl, sizeof(k_hlsl) - 1u, "m11_desktop_triangle.hlsl", NULL,
                          D3D_COMPILE_STANDARD_FILE_INCLUDE, "ps_main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u,
                          &ps, &errors)) ||
        ps == NULL) {
        rc = 33u;
        goto done;
    }

    {
        D3D12_INPUT_ELEMENT_DESC ie[2];
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
        D3D12_RENDER_TARGET_BLEND_DESC* rt;

        zero_bytes(ie, sizeof(ie));
        ie[0].SemanticName = "POSITION";
        ie[0].Format = DXGI_FORMAT_R32G32_FLOAT;
        ie[0].AlignedByteOffset = 0u;
        ie[0].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        ie[1].SemanticName = "COLOR";
        ie[1].Format = DXGI_FORMAT_R32G32B32_FLOAT;
        ie[1].AlignedByteOffset = 8u;
        ie[1].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

        zero_bytes(&pd, sizeof(pd));
        pd.pRootSignature = g.root_sig;
        pd.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs);
        pd.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
        pd.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps);
        pd.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
        rt = &pd.BlendState.RenderTarget[0];
        rt->BlendEnable = FALSE;
        rt->LogicOpEnable = FALSE;
        rt->SrcBlend = D3D12_BLEND_ONE;
        rt->DestBlend = D3D12_BLEND_ZERO;
        rt->BlendOp = D3D12_BLEND_OP_ADD;
        rt->SrcBlendAlpha = D3D12_BLEND_ONE;
        rt->DestBlendAlpha = D3D12_BLEND_ZERO;
        rt->BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt->LogicOp = D3D12_LOGIC_OP_NOOP;
        rt->RenderTargetWriteMask = (UINT8)D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = 0xFFFFFFFFu;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.DepthStencilState.DepthEnable = FALSE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        pd.DepthStencilState.StencilEnable = FALSE;
        pd.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        pd.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        pd.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        pd.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        pd.DepthStencilState.BackFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        pd.DepthStencilState.BackFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        pd.DepthStencilState.BackFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        pd.DepthStencilState.BackFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        pd.InputLayout.pInputElementDescs = ie;
        pd.InputLayout.NumElements = 2u;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1u;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pd.SampleDesc.Count = 1u;
        if (FAILED(ID3D12Device_CreateGraphicsPipelineState(g.device, &pd, &IID_ID3D12PipelineState,
                                                            (void**)&g.pso))) {
            rc = 34u;
            goto done;
        }
    }

done:
    SAFE_RELEASE(ID3D10Blob, ps);
    SAFE_RELEASE(ID3D10Blob, vs);
    SAFE_RELEASE(ID3D10Blob, errors);
    SAFE_RELEASE(ID3D10Blob, blob);
    return rc;
}

static uint64_t create_vertex_buffer(void) {
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd;
    D3D12_RANGE no_read;
    void* mapped = NULL;

    zero_bytes(&hp, sizeof(hp));
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    zero_bytes(&rd, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = sizeof(k_vertices);
    rd.Height = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels = 1u;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1u;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(ID3D12Device_CreateCommittedResource(g.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource,
                                                    (void**)&g.vb))) {
        return 40u;
    }
    no_read.Begin = 0u;
    no_read.End = 0u;
    if (FAILED(ID3D12Resource_Map(g.vb, 0u, &no_read, &mapped)) || mapped == NULL) {
        return 41u;
    }
    copy_bytes(mapped, k_vertices, sizeof(k_vertices));
    ID3D12Resource_Unmap(g.vb, 0u, NULL);
    g.vbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(g.vb);
    g.vbv.SizeInBytes = (UINT)sizeof(k_vertices);
    g.vbv.StrideInBytes = 5u * (UINT)sizeof(float);
    return 0u;
}

static uint64_t init_d3d(void) {
    D3D12_COMMAND_QUEUE_DESC qd;
    DXGI_SWAP_CHAIN_DESC1 sd;
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    IDXGISwapChain1* sc1 = NULL;
    uint64_t rc;
    UINT i;

    if (FAILED(CreateDXGIFactory2(0u, &IID_IDXGIFactory4, (void**)&g.factory)) || g.factory == NULL) {
        return 10u;
    }
    if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&g.device)) ||
        g.device == NULL) {
        return 11u;
    }
    zero_bytes(&qd, sizeof(qd));
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(ID3D12Device_CreateCommandQueue(g.device, &qd, &IID_ID3D12CommandQueue, (void**)&g.queue))) {
        return 12u;
    }

    zero_bytes(&sd, sizeof(sd));
    sd.Width = APP_WIDTH;
    sd.Height = APP_HEIGHT;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1u;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = APP_BUFFERS;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    if (FAILED(IDXGIFactory4_CreateSwapChainForHwnd(g.factory, (IUnknown*)g.queue, g.hwnd, &sd, NULL, NULL, &sc1)) ||
        sc1 == NULL) {
        return 13u;
    }
    if (FAILED(IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void**)&g.swapchain))) {
        IDXGISwapChain1_Release(sc1);
        return 14u;
    }
    IDXGISwapChain1_Release(sc1);
    if (FAILED(IDXGIFactory4_MakeWindowAssociation(g.factory, g.hwnd, DXGI_MWA_NO_ALT_ENTER))) {
        return 15u;
    }

    zero_bytes(&hd, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = APP_BUFFERS;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(g.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&g.rtv_heap))) {
        return 16u;
    }
    g.rtv_stride = ID3D12Device_GetDescriptorHandleIncrementSize(g.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(g.rtv_heap, &rtv);
    for (i = 0u; i < APP_BUFFERS; ++i) {
        if (FAILED(IDXGISwapChain3_GetBuffer(g.swapchain, i, &IID_ID3D12Resource, (void**)&g.back[i]))) {
            return 17u;
        }
        ID3D12Device_CreateRenderTargetView(g.device, g.back[i], NULL, rtv);
        rtv.ptr += g.rtv_stride;
    }

    if (FAILED(ID3D12Device_CreateCommandAllocator(g.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   &IID_ID3D12CommandAllocator, (void**)&g.alloc))) {
        return 18u;
    }
    if (FAILED(ID3D12Device_CreateCommandList(g.device, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc, NULL,
                                              &IID_ID3D12GraphicsCommandList, (void**)&g.list))) {
        return 19u;
    }
    ID3D12GraphicsCommandList_Close(g.list);
    if (FAILED(ID3D12Device_CreateFence(g.device, 0u, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&g.fence))) {
        return 20u;
    }
    g.fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (g.fence_event == NULL) {
        return 21u;
    }

    rc = create_pipeline();
    if (rc != 0u) {
        return rc;
    }
    return create_vertex_buffer();
}

static void transition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b;
    zero_bytes(&b, sizeof(b));
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(g.list, 1u, &b);
}

static uint64_t render_frame(void) {
    const UINT idx = IDXGISwapChain3_GetCurrentBackBufferIndex(g.swapchain);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    D3D12_VIEWPORT vp;
    D3D12_RECT scissor;
    ID3D12CommandList* lists[1];

    if (idx >= APP_BUFFERS) {
        return 60u;
    }
    if (FAILED(ID3D12CommandAllocator_Reset(g.alloc))) {
        return 61u;
    }
    if (FAILED(ID3D12GraphicsCommandList_Reset(g.list, g.alloc, g.pso))) {
        return 62u;
    }
    transition(g.back[idx], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(g.rtv_heap, &rtv);
    rtv.ptr += (SIZE_T)idx * (SIZE_T)g.rtv_stride;
    ID3D12GraphicsCommandList_ClearRenderTargetView(g.list, rtv, k_clear, 0u, NULL);
    ID3D12GraphicsCommandList_OMSetRenderTargets(g.list, 1u, &rtv, FALSE, NULL);
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = (FLOAT)APP_WIDTH;
    vp.Height = (FLOAT)APP_HEIGHT;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    scissor.left = 0;
    scissor.top = 0;
    scissor.right = (LONG)APP_WIDTH;
    scissor.bottom = (LONG)APP_HEIGHT;
    ID3D12GraphicsCommandList_RSSetViewports(g.list, 1u, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(g.list, 1u, &scissor);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(g.list, g.root_sig);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_IASetVertexBuffers(g.list, 0u, 1u, &g.vbv);
    ID3D12GraphicsCommandList_DrawInstanced(g.list, 3u, 1u, 0u, 0u);
    transition(g.back[idx], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(ID3D12GraphicsCommandList_Close(g.list))) {
        return 63u;
    }
    lists[0] = (ID3D12CommandList*)g.list;
    ID3D12CommandQueue_ExecuteCommandLists(g.queue, 1u, lists);
    if (FAILED(IDXGISwapChain3_Present(g.swapchain, 0u, 0u))) {
        return 64u;
    }
    return wait_gpu();
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        if (g.swapchain != NULL && g.failure == 0u && g.frames_done < g.frames_target) {
            const uint64_t rc = render_frame();
            if (rc != 0u) {
                g.failure = rc;
            } else {
                g.frames_done += 1u;
            }
        }
        if (g.failure != 0u || g.frames_done >= g.frames_target) {
            PAINTSTRUCT ps;
            /* Validating stops further WM_PAINT for this window. */
            if (BeginPaint(hwnd, &ps) != NULL) {
                EndPaint(hwnd, &ps);
            }
            if (!g.quit_posted) {
                g.quit_posted = 1;
                PostQuitMessage(0);
            }
        }
        /* While frames remain the window is deliberately left invalid: WM_PAINT keeps coming. */
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void release_all(void) {
    UINT i;
    if (g.queue != NULL && g.fence != NULL && g.fence_event != NULL) {
        (void)wait_gpu();
    }
    SAFE_RELEASE(ID3D12Resource, g.vb);
    SAFE_RELEASE(ID3D12PipelineState, g.pso);
    SAFE_RELEASE(ID3D12RootSignature, g.root_sig);
    SAFE_RELEASE(ID3D12GraphicsCommandList, g.list);
    SAFE_RELEASE(ID3D12CommandAllocator, g.alloc);
    for (i = 0u; i < APP_BUFFERS; ++i) {
        SAFE_RELEASE(ID3D12Resource, g.back[i]);
    }
    SAFE_RELEASE(ID3D12DescriptorHeap, g.rtv_heap);
    SAFE_RELEASE(IDXGISwapChain3, g.swapchain);
    SAFE_RELEASE(ID3D12Fence, g.fence);
    if (g.fence_event != NULL) {
        CloseHandle(g.fence_event);
        g.fence_event = NULL;
    }
    SAFE_RELEASE(ID3D12CommandQueue, g.queue);
    SAFE_RELEASE(ID3D12Device, g.device);
    SAFE_RELEASE(IDXGIFactory4, g.factory);
}

__declspec(dllexport) uint64_t __cdecl M11DesktopTriangleRun(uint64_t frames) {
    const HINSTANCE hinst = (HINSTANCE)&__ImageBase;
    WNDCLASSEXW wc;
    MSG msg;
    BOOL got;
    uint32_t iterations = 0u;
    uint64_t rc = 0u;

    zero_bytes(&g, sizeof(g));
    g.frames_target = (frames == 0u) ? 1u : (frames > APP_MAX_FRAMES ? APP_MAX_FRAMES : frames);

    zero_bytes(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(1)); /* No resources in this image: NULL is fine. */
    wc.lpszClassName = k_class_name;
    if (RegisterClassExW(&wc) == 0) {
        return 1u;
    }
    g.hwnd = CreateWindowExW(0u, k_class_name, L"Project Zero M11 desktop triangle", WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, (int)APP_WIDTH, (int)APP_HEIGHT, NULL, NULL, hinst, NULL);
    if (g.hwnd == NULL) {
        UnregisterClassW(k_class_name, hinst);
        return 2u;
    }

    rc = init_d3d();
    if (rc == 0u) {
        ShowWindow(g.hwnd, SW_SHOWDEFAULT);
        UpdateWindow(g.hwnd);
        while ((got = GetMessageW(&msg, NULL, 0u, 0u)) != 0) {
            if (got == -1) {
                rc = 70u;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (++iterations > APP_MAX_LOOP_ITERATIONS) {
                rc = 71u;
                break;
            }
        }
        if (rc == 0u) {
            rc = g.failure;
        }
        if (rc == 0u && g.frames_done != g.frames_target) {
            rc = 72u;
        }
    }

    release_all();
    if (!DestroyWindow(g.hwnd) && rc == 0u) {
        rc = 80u;
    }
    g.hwnd = NULL;
    if (!UnregisterClassW(k_class_name, hinst) && rc == 0u) {
        rc = 81u;
    }
    return rc;
}

DWORD __stdcall M11DesktopEntry(void) {
    return (DWORD)M11DesktopTriangleRun(4u);
}
