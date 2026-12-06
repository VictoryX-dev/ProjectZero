// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X7 guest (V3B-17): the M11-A windowed D3D12 conformance program
// (tests/exec/payloads/m11/windowed/m11_md_windowed_d3d12_app.cpp, same window, swapchain, shaders and
// triangle, so the same frame) with a choice of how it ends. It includes no Project Zero header and links
// the dynamic (/MD) MSVC runtime.
//
// Command line:  --frames N --end MODE
//   return          render N frames, close the window, release everything, return 0 (the normal end)
//   render-forever  keep rendering until the host ends the guest (N is ignored)
//   release-wait    render N frames, release every D3D12/DXGI object, then wait for messages forever
//   leak-known-wait render N frames, release everything, then create and deliberately keep exactly
//                   2 command allocators, 3 fences, 1 descriptor heap and 1 root signature on the device
//                   (and nothing else), then wait for messages forever
//   fault           render N frames, then write through a null pointer (every object still held)
//   exit            render N frames, then call exit(0) from the window procedure (every object still held:
//                   the renderer lives in wWinMain's frame, so no destructor releases it)
//   exitprocess     render N frames, then call ExitProcess(0) (every object still held)
// render-forever, release-wait and leak-known-wait ignore WM_QUIT (the host's timeout delivers one before it
// cancels the guest), so the host's cancellation is what ends them, whatever the timing.
// Exit codes:    0 success, 1 runtime failure, 2 bad arguments.

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kClientWidth = 1280;
constexpr UINT kClientHeight = 720;
constexpr UINT kBufferCount = 2;
constexpr wchar_t kWindowClassName[] = L"M11X7WindowedD3D12Window";
constexpr wchar_t kWindowTitle[] = L"M11 X7 windowed D3D12 application";

enum class EndMode { Return, RenderForever, ReleaseWait, LeakKnownWait, Fault, Exit, ExitProcessCall };

void Check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buffer[160]{};
        std::snprintf(buffer, sizeof(buffer), "%s (HRESULT 0x%08X)", what, static_cast<unsigned>(hr));
        throw std::runtime_error(buffer);
    }
}

struct Vertex {
    float position[3];
    float color[4];
};

std::wstring ExecutableDirectory() {
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (n == 0) {
            throw std::runtime_error("GetModuleFileNameW failed");
        }
        if (n < buffer.size()) {
            buffer.resize(n);
            break;
        }
        if (buffer.size() > 32768) {
            throw std::runtime_error("module path too long");
        }
        buffer.resize(buffer.size() * 2);
    }
    std::wstring path(buffer.begin(), buffer.end());
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        throw std::runtime_error("module path has no directory");
    }
    return path.substr(0, slash + 1);
}

// Objects kept on purpose by leak-known-wait (never released).
std::vector<IUnknown*> g_kept;

class Renderer {
public:
    void Initialize(HWND hwnd, const std::wstring& shader_path) {
        ComPtr<IDXGIFactory4> factory;
        Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
        Check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Check(device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue_)), "CreateCommandQueue");

        RECT client{};
        if (!GetClientRect(hwnd, &client)) {
            throw std::runtime_error("GetClientRect failed");
        }
        width_ = static_cast<UINT>(client.right - client.left);
        height_ = static_cast<UINT>(client.bottom - client.top);
        if (width_ == 0 || height_ == 0) {
            throw std::runtime_error("window has an empty client area");
        }
        DXGI_SWAP_CHAIN_DESC1 sc_desc{};
        sc_desc.Width = width_;
        sc_desc.Height = height_;
        sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc_desc.SampleDesc.Count = 1;
        sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc_desc.BufferCount = kBufferCount;
        sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> swap_chain1;
        Check(factory->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sc_desc, nullptr, nullptr, &swap_chain1),
              "CreateSwapChainForHwnd");
        Check(swap_chain1.As(&swap_chain_), "IDXGISwapChain3 query");
        Check(factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER), "MakeWindowAssociation");

        D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
        rtv_heap_desc.NumDescriptors = kBufferCount;
        rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        Check(device_->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap_)), "CreateDescriptorHeap");
        rtv_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < kBufferCount; ++i) {
            Check(swap_chain_->GetBuffer(i, IID_PPV_ARGS(&back_buffers_[i])), "IDXGISwapChain::GetBuffer");
            device_->CreateRenderTargetView(back_buffers_[i].Get(), nullptr, rtv);
            rtv.ptr += rtv_stride_;
        }
        Check(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_)),
              "CreateCommandAllocator");
        root_signature_ = CreateEmptyRootSignature(device_.Get(), D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
        CreatePipeline(shader_path);
        Check(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), pipeline_.Get(),
                                         IID_PPV_ARGS(&list_)),
              "CreateCommandList");
        Check(list_->Close(), "ID3D12GraphicsCommandList::Close");
        CreateVertexBuffer();
        Check(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)), "CreateFence");
        fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fence_event_ == nullptr) {
            throw std::runtime_error("CreateEventW failed");
        }
    }

    ~Renderer() { Release(); }

    // Waits for the GPU, then releases every D3D12/DXGI object and the fence event.
    void Release() {
        if (fence_event_ != nullptr) {
            try {
                WaitForGpu();
            } catch (...) {
            }
            CloseHandle(fence_event_);
            fence_event_ = nullptr;
        }
        fence_.Reset();
        vertex_buffer_.Reset();
        list_.Reset();
        pipeline_.Reset();
        root_signature_.Reset();
        allocator_.Reset();
        for (auto& b : back_buffers_) {
            b.Reset();
        }
        rtv_heap_.Reset();
        swap_chain_.Reset();
        queue_.Reset();
        device_.Reset();
    }

    [[nodiscard]] ID3D12Device* Device() const noexcept { return device_.Get(); }

    void RenderFrame() {
        Check(allocator_->Reset(), "ID3D12CommandAllocator::Reset");
        Check(list_->Reset(allocator_.Get(), pipeline_.Get()), "ID3D12GraphicsCommandList::Reset");
        const UINT index = swap_chain_->GetCurrentBackBufferIndex();
        ID3D12Resource* target = back_buffers_[index].Get();
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = target;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        list_->ResourceBarrier(1, &barrier);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(index) * rtv_stride_;
        list_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const float clear_color[4] = {0.0f, 0.2f, 0.4f, 1.0f};
        list_->ClearRenderTargetView(rtv, clear_color, 0, nullptr);
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
        list_->SetGraphicsRootSignature(root_signature_.Get());
        list_->RSSetViewports(1, &viewport);
        list_->RSSetScissorRects(1, &scissor);
        list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list_->IASetVertexBuffers(0, 1, &vertex_view_);
        list_->DrawInstanced(3, 1, 0, 0);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        list_->ResourceBarrier(1, &barrier);
        Check(list_->Close(), "ID3D12GraphicsCommandList::Close");
        ID3D12CommandList* lists[] = {list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        Check(swap_chain_->Present(1, 0), "IDXGISwapChain::Present");
        WaitForGpu();
        ++frames_rendered_;
    }

    [[nodiscard]] std::uint32_t FramesRendered() const noexcept { return frames_rendered_; }

    static ComPtr<ID3D12RootSignature> CreateEmptyRootSignature(ID3D12Device* device, D3D12_ROOT_SIGNATURE_FLAGS flags) {
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.Flags = flags;
        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3DBlob> errors;
        Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors),
              "D3D12SerializeRootSignature");
        ComPtr<ID3D12RootSignature> rs;
        Check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&rs)),
              "CreateRootSignature");
        return rs;
    }

private:
    ComPtr<ID3DBlob> CompileShader(const std::wstring& path, const char* entry, const char* target) {
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errors;
        Check(D3DCompileFromFile(path.c_str(), nullptr, nullptr, entry, target, D3DCOMPILE_ENABLE_STRICTNESS, 0, &code,
                                 &errors),
              "D3DCompileFromFile");
        return code;
    }

    void CreatePipeline(const std::wstring& shader_path) {
        const ComPtr<ID3DBlob> vs = CompileShader(shader_path, "VSMain", "vs_5_0");
        const ComPtr<ID3DBlob> ps = CompileShader(shader_path, "PSMain", "ps_5_0");
        const D3D12_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = root_signature_.Get();
        pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pso.InputLayout = {layout, static_cast<UINT>(std::size(layout))};
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.SampleMask = UINT_MAX;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pso.SampleDesc.Count = 1;
        Check(device_->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline_)), "CreateGraphicsPipelineState");
    }

    void CreateVertexBuffer() {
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
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Check(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&vertex_buffer_)),
              "CreateCommittedResource(vertex buffer)");
        void* mapped = nullptr;
        const D3D12_RANGE no_read{0, 0};
        Check(vertex_buffer_->Map(0, &no_read, &mapped), "ID3D12Resource::Map");
        std::memcpy(mapped, vertices, sizeof(vertices));
        vertex_buffer_->Unmap(0, nullptr);
        vertex_view_.BufferLocation = vertex_buffer_->GetGPUVirtualAddress();
        vertex_view_.StrideInBytes = sizeof(Vertex);
        vertex_view_.SizeInBytes = sizeof(vertices);
    }

    void WaitForGpu() {
        const UINT64 value = ++fence_value_;
        Check(queue_->Signal(fence_.Get(), value), "ID3D12CommandQueue::Signal");
        if (fence_->GetCompletedValue() < value) {
            Check(fence_->SetEventOnCompletion(value, fence_event_), "SetEventOnCompletion");
            if (WaitForSingleObject(fence_event_, 30000) != WAIT_OBJECT_0) {
                throw std::runtime_error("timed out waiting for the GPU");
            }
        }
    }

    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swap_chain_;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    ComPtr<ID3D12Resource> back_buffers_[kBufferCount];
    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12RootSignature> root_signature_;
    ComPtr<ID3D12PipelineState> pipeline_;
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Resource> vertex_buffer_;
    D3D12_VERTEX_BUFFER_VIEW vertex_view_{};
    ComPtr<ID3D12Fence> fence_;
    HANDLE fence_event_{nullptr};
    UINT64 fence_value_{0};
    UINT rtv_stride_{0};
    UINT width_{0};
    UINT height_{0};
    std::uint32_t frames_rendered_{0};
};

// leak-known-wait: exactly 2 command allocators, 3 fences, 1 descriptor heap, 1 root signature.
void KeepKnownObjects(ID3D12Device* device) {
    for (int i = 0; i < 2; ++i) {
        ID3D12CommandAllocator* a = nullptr;
        Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)), "keep: CreateCommandAllocator");
        g_kept.push_back(a);
    }
    for (int i = 0; i < 3; ++i) {
        ID3D12Fence* f = nullptr;
        Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)), "keep: CreateFence");
        g_kept.push_back(f);
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = 4;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    ID3D12DescriptorHeap* h = nullptr;
    Check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h)), "keep: CreateDescriptorHeap");
    g_kept.push_back(h);
    g_kept.push_back(Renderer::CreateEmptyRootSignature(device, D3D12_ROOT_SIGNATURE_FLAG_NONE).Detach());
}

class Application {
public:
    Application(std::uint32_t frame_limit, EndMode mode) : frame_limit_(frame_limit), mode_(mode) {}

    int Run(HINSTANCE instance, const std::wstring& shader_path) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &Application::WindowProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kWindowClassName;
        if (RegisterClassExW(&wc) == 0) {
            throw std::runtime_error("RegisterClassExW failed");
        }
        constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT rect{0, 0, static_cast<LONG>(kClientWidth), static_cast<LONG>(kClientHeight)};
        if (!AdjustWindowRectEx(&rect, style, FALSE, 0)) {
            throw std::runtime_error("AdjustWindowRectEx failed");
        }
        HWND hwnd = CreateWindowExW(0, kWindowClassName, kWindowTitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
                                    rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, instance, this);
        if (hwnd == nullptr) {
            throw std::runtime_error("CreateWindowExW failed");
        }
        try {
            renderer_.Initialize(hwnd, shader_path);
            rendering_ = true;
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            UpdateWindow(hwnd);
        } catch (const std::exception& e) {
            failure_ = e.what();
            DestroyWindow(hwnd);
        }
        MSG msg{};
        int exit_code = 0;
        for (;;) {
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    if ((mode_ == EndMode::RenderForever || mode_ == EndMode::ReleaseWait ||
                         mode_ == EndMode::LeakKnownWait) &&
                        failure_.empty()) {
                        // A guest that does not react to a quit request: it keeps what it holds until the host
                        // ends it. (When the host's timeout fires, message retrieval delivers WM_QUIT first; a
                        // guest that honours it may return, and destroy its renderer, before it is cancelled.)
                        Sleep(1);
                        continue;
                    }
                    exit_code = static_cast<int>(msg.wParam);
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            } else {
                WaitMessage();
            }
        }
        UnregisterClassW(kWindowClassName, instance);
        if (!failure_.empty()) {
            std::fprintf(stderr, "m11_x7_windowed_app: %s\n", failure_.c_str());
            return 1;
        }
        return exit_code;
    }

private:
    void OnFramesDone(HWND hwnd) {
        rendering_ = false;
        switch (mode_) {
            case EndMode::Return:
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
                break;
            case EndMode::RenderForever:
                rendering_ = true;
                break;
            case EndMode::ReleaseWait:
                renderer_.Release();
                break;
            case EndMode::LeakKnownWait: {
                ComPtr<ID3D12Device> device = renderer_.Device();
                renderer_.Release();
                KeepKnownObjects(device.Get());
                break;  // `device` is released here: the kept objects alone keep the device alive.
            }
            case EndMode::Fault: {
                volatile int* volatile p = nullptr;
                *p = 7;
                break;
            }
            case EndMode::Exit:
                std::exit(0);
            case EndMode::ExitProcessCall:
                ExitProcess(0);
        }
    }

    void OnPaint(HWND hwnd) {
        if (!rendering_ || !failure_.empty()) {
            ValidateRect(hwnd, nullptr);  // Nothing more to draw: let the message loop block in WaitMessage.
            return;
        }
        try {
            renderer_.RenderFrame();
            if (mode_ != EndMode::RenderForever && renderer_.FramesRendered() >= frame_limit_) {
                OnFramesDone(hwnd);
            }
        } catch (const std::exception& e) {
            failure_ = e.what();
            rendering_ = false;
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
    }

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        Application* self = nullptr;
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            self = static_cast<Application*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        switch (message) {
            case WM_PAINT:
                if (self != nullptr) {
                    self->OnPaint(hwnd);
                    return 0;
                }
                break;
            case WM_ERASEBKGND:
                return 1;
            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    Renderer renderer_;
    std::uint32_t frame_limit_{0};
    EndMode mode_{EndMode::Return};
    bool rendering_{false};
    std::string failure_;
};

bool ParseArguments(const wchar_t* command_line, std::uint32_t& frames, EndMode& mode) {
    std::vector<std::wstring> tokens;
    std::wstring current;
    bool have = false;
    for (const wchar_t* p = command_line; p != nullptr && *p != L'\0'; ++p) {
        if (*p == L' ' || *p == L'\t') {
            if (have) {
                tokens.push_back(current);
                current.clear();
                have = false;
            }
        } else if (*p != L'"') {
            current.push_back(*p);
            have = true;
        }
    }
    if (have) {
        tokens.push_back(current);
    }
    frames = 3;
    mode = EndMode::Return;
    for (std::size_t i = 0; i < tokens.size(); i += 2) {
        if (i + 1 >= tokens.size()) {
            return false;
        }
        const std::wstring& key = tokens[i];
        const std::wstring& value = tokens[i + 1];
        if (key == L"--frames") {
            frames = static_cast<std::uint32_t>(std::wcstoul(value.c_str(), nullptr, 10));
            if (frames == 0 || frames > 100000) {
                return false;
            }
        } else if (key == L"--end") {
            if (value == L"return") mode = EndMode::Return;
            else if (value == L"render-forever") mode = EndMode::RenderForever;
            else if (value == L"release-wait") mode = EndMode::ReleaseWait;
            else if (value == L"leak-known-wait") mode = EndMode::LeakKnownWait;
            else if (value == L"fault") mode = EndMode::Fault;
            else if (value == L"exit") mode = EndMode::Exit;
            else if (value == L"exitprocess") mode = EndMode::ExitProcessCall;
            else return false;
        } else {
            return false;
        }
    }
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR command_line, int) {
    try {
        std::uint32_t frames = 0;
        EndMode mode = EndMode::Return;
        if (!ParseArguments(command_line, frames, mode)) {
            std::fputs("usage: m11_x7_windowed_app [--frames N] [--end MODE]\n", stderr);
            return 2;
        }
        Application app(frames, mode);
        return app.Run(instance, ExecutableDirectory() + L"shaders.hlsl");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "m11_x7_windowed_app: %s\n", e.what());
        return 1;
    }
}
