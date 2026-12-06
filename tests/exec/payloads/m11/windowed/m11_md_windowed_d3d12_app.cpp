// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A conformance guest: an ordinary, self-contained windowed D3D12 program.
//
// Deliberately written like a stock Windows sample: wWinMain, RegisterClassExW/CreateWindowExW,
// a PeekMessage pump that renders from WM_PAINT without validating the window, a flip-model
// swapchain, D3DCompileFromFile on a shader file next to the EXE, one graphics PSO, the C++
// standard library and exceptions. It includes no Project Zero header and links the dynamic
// (/MD) MSVC runtime in every configuration.
//
// Command line:  --frames N   render N frames, then close the window and exit 0.
//                (no argument) run until the window is closed.
// Exit codes:    0 success, 1 runtime failure (message on stderr / debugger), 2 bad arguments.

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <climits>
#include <cstdint>
#include <cstdio>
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
constexpr wchar_t kWindowClassName[] = L"M11WindowedD3D12ConformanceWindow";
constexpr wchar_t kWindowTitle[] = L"M11 windowed D3D12 conformance application";

class HrError : public std::runtime_error {
public:
    HrError(const char* what, HRESULT hr)
        : std::runtime_error(Describe(what, hr)), hr_(hr) {}
    [[nodiscard]] HRESULT hr() const noexcept { return hr_; }

private:
    static std::string Describe(const char* what, HRESULT hr) {
        char buffer[32]{};
        std::snprintf(buffer, sizeof(buffer), " (HRESULT 0x%08X)", static_cast<unsigned>(hr));
        return std::string(what) + buffer;
    }
    HRESULT hr_;
};

void Check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        throw HrError(what, hr);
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

class Renderer {
public:
    void Initialize(HWND hwnd, const std::wstring& shader_path) {
        UINT factory_flags = 0;
        ComPtr<IDXGIFactory4> factory;
        Check(CreateDXGIFactory2(factory_flags, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");

        Check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_)),
              "D3D12CreateDevice");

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
        Check(device_->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap_)),
              "CreateDescriptorHeap");
        rtv_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < kBufferCount; ++i) {
            Check(swap_chain_->GetBuffer(i, IID_PPV_ARGS(&back_buffers_[i])), "IDXGISwapChain::GetBuffer");
            device_->CreateRenderTargetView(back_buffers_[i].Get(), nullptr, rtv);
            rtv.ptr += rtv_stride_;
        }

        Check(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_)),
              "CreateCommandAllocator");

        CreateRootSignature();
        CreatePipeline(shader_path);

        Check(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(),
                                         pipeline_.Get(), IID_PPV_ARGS(&list_)),
              "CreateCommandList");
        Check(list_->Close(), "ID3D12GraphicsCommandList::Close");

        CreateVertexBuffer();

        Check(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)), "CreateFence");
        fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fence_event_ == nullptr) {
            throw std::runtime_error("CreateEventW failed");
        }
    }

    ~Renderer() {
        if (fence_event_ != nullptr) {
            try {
                WaitForGpu();
            } catch (...) {
            }
            CloseHandle(fence_event_);
        }
    }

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

        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_),
                                      0.0f, 1.0f};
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

private:
    void CreateRootSignature() {
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3DBlob> errors;
        const HRESULT hr =
            D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors);
        if (FAILED(hr)) {
            ReportBlob(errors.Get());
        }
        Check(hr, "D3D12SerializeRootSignature");
        Check(device_->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                           IID_PPV_ARGS(&root_signature_)),
              "CreateRootSignature");
    }

    static void ReportBlob(ID3DBlob* blob) {
        if (blob != nullptr && blob->GetBufferSize() > 0) {
            const std::string text(static_cast<const char*>(blob->GetBufferPointer()), blob->GetBufferSize());
            OutputDebugStringA(text.c_str());
            std::fputs(text.c_str(), stderr);
        }
    }

    ComPtr<ID3DBlob> CompileShader(const std::wstring& path, const char* entry, const char* target) {
        UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errors;
        const HRESULT hr =
            D3DCompileFromFile(path.c_str(), nullptr, nullptr, entry, target, flags, 0, &code, &errors);
        if (FAILED(hr)) {
            ReportBlob(errors.Get());
        }
        Check(hr, "D3DCompileFromFile");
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
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        pso.SampleMask = UINT_MAX;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pso.SampleDesc.Count = 1;
        Check(device_->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline_)),
              "CreateGraphicsPipelineState");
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
        Check(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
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

class Application {
public:
    explicit Application(std::uint32_t frame_limit) : frame_limit_(frame_limit) {}

    int Run(HINSTANCE instance, const std::wstring& shader_path) {
        RegisterWindowClass(instance);
        HWND hwnd = CreateMainWindow(instance);
        try {
            renderer_.Initialize(hwnd, shader_path);
            ready_ = true;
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
            std::fprintf(stderr, "m11_md_windowed_d3d12_app: %s\n", failure_.c_str());
            OutputDebugStringA(failure_.c_str());
            return 1;
        }
        if (frame_limit_ != 0 && renderer_.FramesRendered() < frame_limit_) {
            std::fprintf(stderr, "m11_md_windowed_d3d12_app: closed after %u of %u frames\n",
                         renderer_.FramesRendered(), frame_limit_);
            return 1;
        }
        return exit_code;
    }

private:
    static void RegisterWindowClass(HINSTANCE instance) {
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
    }

    HWND CreateMainWindow(HINSTANCE instance) {
        constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT rect{0, 0, static_cast<LONG>(kClientWidth), static_cast<LONG>(kClientHeight)};
        if (!AdjustWindowRectEx(&rect, style, FALSE, 0)) {
            throw std::runtime_error("AdjustWindowRectEx failed");
        }
        HWND hwnd = CreateWindowExW(0, kWindowClassName, kWindowTitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
                                    rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                    instance, this);
        if (hwnd == nullptr) {
            throw std::runtime_error("CreateWindowExW failed");
        }
        return hwnd;
    }

    void OnPaint(HWND hwnd) {
        // Common sample pattern: render here and do not validate the window (no
        // BeginPaint/EndPaint/ValidateRect), so WM_PAINT keeps arriving while the queue is idle.
        if (!ready_ || !failure_.empty() || closing_) {
            return;
        }
        try {
            renderer_.RenderFrame();
        } catch (const std::exception& e) {
            failure_ = e.what();
            closing_ = true;
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return;
        }
        if (frame_limit_ != 0 && renderer_.FramesRendered() >= frame_limit_) {
            closing_ = true;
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
    bool ready_{false};
    bool closing_{false};
    std::string failure_;
};

// Parses "--frames N". Returns false on a malformed command line.
bool ParseFrameLimit(const std::wstring& command_line, std::uint32_t& frames) {
    frames = 0;
    std::vector<std::wstring> tokens;
    std::wstring current;
    bool in_quotes = false;
    bool have_token = false;
    for (const wchar_t ch : command_line) {
        if (ch == L'"') {
            in_quotes = !in_quotes;
            have_token = true;
        } else if ((ch == L' ' || ch == L'\t') && !in_quotes) {
            if (have_token) {
                tokens.push_back(current);
                current.clear();
                have_token = false;
            }
        } else {
            current.push_back(ch);
            have_token = true;
        }
    }
    if (have_token) {
        tokens.push_back(current);
    }
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i] != L"--frames" || i + 1 >= tokens.size()) {
            return false;
        }
        const std::wstring& value = tokens[i + 1];
        if (value.empty() || value.size() > 9) {
            return false;
        }
        std::uint32_t n = 0;
        for (const wchar_t digit : value) {
            if (digit < L'0' || digit > L'9') {
                return false;
            }
            n = n * 10u + static_cast<std::uint32_t>(digit - L'0');
        }
        if (n == 0) {
            return false;
        }
        frames = n;
        ++i;
    }
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR command_line, int) {
    try {
        std::uint32_t frame_limit = 0;
        if (!ParseFrameLimit(command_line != nullptr ? command_line : L"", frame_limit)) {
            std::fputs("usage: m11_md_windowed_d3d12_app [--frames N]\n", stderr);
            return 2;
        }
        const std::wstring shader_path = ExecutableDirectory() + L"shaders.hlsl";
        Application app(frame_limit);
        return app.Run(instance, shader_path);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "m11_md_windowed_d3d12_app: %s\n", e.what());
        OutputDebugStringA(e.what());
        return 1;
    } catch (...) {
        std::fputs("m11_md_windowed_d3d12_app: unknown failure\n", stderr);
        return 1;
    }
}
