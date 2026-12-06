// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-D: DxgiBridge (dxgi / d3d12 / D3DCompiler_47) host-side unit tests. Windows are
// headless WindowProvider windows; nothing is shown on the desktop.

#include <gtest/gtest.h>

#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "m11_desktop_test_support.hpp"
#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/window_provider.hpp"
#include "pz/core/compatibility_diagnostics.hpp"

using Microsoft::WRL::ComPtr;

namespace pz::abi::test {
namespace {

LRESULT CALLBACK plain_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    return ::DefWindowProcW(h, m, w, l);
}

bool debug_layer_available() {
    ComPtr<ID3D12Debug> dbg;
    return SUCCEEDED(::D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)));
}

struct Fns {
    decltype(&::CreateDXGIFactory) CreateDXGIFactory{nullptr};
    decltype(&::CreateDXGIFactory1) CreateDXGIFactory1{nullptr};
    decltype(&::CreateDXGIFactory2) CreateDXGIFactory2{nullptr};
    decltype(&::D3D12CreateDevice) D3D12CreateDevice{nullptr};
    decltype(&::D3DCompile) D3DCompile{nullptr};
    decltype(&::D3DCompile2) D3DCompile2{nullptr};
    decltype(&::D3DCompileFromFile) D3DCompileFromFile{nullptr};
    decltype(&::D3DPreprocess) D3DPreprocess{nullptr};
    decltype(&::D3DReadFileToBlob) D3DReadFileToBlob{nullptr};
    decltype(&::RegisterClassExW) RegisterClassExW{nullptr};
    decltype(&::CreateWindowExW) CreateWindowExW{nullptr};
    decltype(&::DestroyWindow) DestroyWindow{nullptr};
};

class DxgiBridgeTest : public ::testing::Test {
protected:
    void SetUp() override {
        hinstance_ = static_cast<HINSTANCE>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READONLY));
        ASSERT_NE(hinstance_, nullptr);
    }

    void TearDown() override {
        detach();
        drain_thread_messages();
        if (hinstance_ != nullptr) {
            VirtualFree(hinstance_, 0, MEM_RELEASE);
        }
    }

    void attach(DxgiBridgeConfig cfg = {}) {
        process_ = TestProcess::create(WindowMode::Headless);
        process_->set_image_base(reinterpret_cast<std::uintptr_t>(hinstance_));
        auto w = WindowProvider::create();
        ASSERT_TRUE(w.has_value());
        windows_ = std::move(*w);
        if (cfg.capture_sink == nullptr) {
            cfg.capture_sink = &captures_;
        }
        auto b = DxgiBridge::create(cfg, windows_.get());
        ASSERT_TRUE(b.has_value());
        bridge_ = std::move(*b);
        registry_ = std::make_unique<exec::HostImportRegistry>();
        const AbiProviderContext ctx{registry_.get(), &ledger_, process_.get()};
        ASSERT_TRUE(windows_->attach(ctx).has_value());
        ASSERT_TRUE(bridge_->attach(ctx).has_value());
        const auto& r = *registry_;
        f_.CreateDXGIFactory = import_fn<decltype(f_.CreateDXGIFactory)>(r, "dxgi.dll", "CreateDXGIFactory");
        f_.CreateDXGIFactory1 = import_fn<decltype(f_.CreateDXGIFactory1)>(r, "dxgi.dll", "CreateDXGIFactory1");
        f_.CreateDXGIFactory2 = import_fn<decltype(f_.CreateDXGIFactory2)>(r, "dxgi.dll", "CreateDXGIFactory2");
        f_.D3D12CreateDevice = import_fn<decltype(f_.D3D12CreateDevice)>(r, "d3d12.dll", "D3D12CreateDevice");
        f_.D3DCompile = import_fn<decltype(f_.D3DCompile)>(r, "d3dcompiler_47.dll", "D3DCompile");
        f_.D3DCompile2 = import_fn<decltype(f_.D3DCompile2)>(r, "d3dcompiler_47.dll", "D3DCompile2");
        f_.D3DCompileFromFile = import_fn<decltype(f_.D3DCompileFromFile)>(r, "d3dcompiler_47.dll", "D3DCompileFromFile");
        f_.D3DPreprocess = import_fn<decltype(f_.D3DPreprocess)>(r, "d3dcompiler_47.dll", "D3DPreprocess");
        f_.D3DReadFileToBlob = import_fn<decltype(f_.D3DReadFileToBlob)>(r, "d3dcompiler_47.dll", "D3DReadFileToBlob");
        f_.RegisterClassExW = import_fn<decltype(f_.RegisterClassExW)>(r, "user32.dll", "RegisterClassExW");
        f_.CreateWindowExW = import_fn<decltype(f_.CreateWindowExW)>(r, "user32.dll", "CreateWindowExW");
        f_.DestroyWindow = import_fn<decltype(f_.DestroyWindow)>(r, "user32.dll", "DestroyWindow");
        ASSERT_NE(f_.CreateDXGIFactory2, nullptr);
        ASSERT_NE(f_.D3D12CreateDevice, nullptr);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &plain_proc;
        wc.hInstance = hinstance_;
        wc.lpszClassName = L"PzM11DxgiTest";
        ASSERT_NE(f_.RegisterClassExW(&wc), 0);
    }

    void detach() {
        queue_.Reset();
        device_.Reset();
        if (bridge_ != nullptr) {
            bridge_->on_guest_process_exit();
        }
        if (windows_ != nullptr) {
            windows_->on_guest_process_exit();
            EXPECT_EQ(windows_->stats().live_windows, 0u);
        }
        bridge_.reset();
        windows_.reset();
    }

    HWND guest_window() {
        return f_.CreateWindowExW(0, L"PzM11DxgiTest", L"dxgi", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                  hinstance_, nullptr);
    }

    void make_device() {
        ASSERT_TRUE(SUCCEEDED(f_.D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_))));
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ASSERT_TRUE(SUCCEEDED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_))));
    }

    ComPtr<IDXGIFactory2> factory() {
        ComPtr<IDXGIFactory2> f;
        EXPECT_TRUE(SUCCEEDED(f_.CreateDXGIFactory2(0, IID_PPV_ARGS(&f))));
        return f;
    }

    ComPtr<IDXGISwapChain3> swapchain(IDXGIFactory2* f, HWND hwnd, DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM,
                                      UINT w = 64, UINT h = 32, HRESULT* out_hr = nullptr, UINT swap_flags = 0) {
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = w;
        sd.Height = h;
        sd.Format = fmt;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = swap_flags;
        ComPtr<IDXGISwapChain1> sc1;
        const HRESULT hr = f->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sd, nullptr, nullptr, &sc1);
        if (out_hr != nullptr) *out_hr = hr;
        ComPtr<IDXGISwapChain3> sc3;
        if (SUCCEEDED(hr)) {
            EXPECT_TRUE(SUCCEEDED(sc1.As(&sc3)));
        }
        return sc3;
    }

    // Clears the current back buffer to `rgba` on the application queue and presents it.
    HRESULT clear_and_present(IDXGISwapChain3* sc, std::array<float, 4> rgba, UINT present_flags = 0,
                              UINT sync_interval = 0) {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12DescriptorHeap> heap;
        ComPtr<ID3D12Fence> fence;
        ComPtr<ID3D12Resource> bb;
        EXPECT_TRUE(SUCCEEDED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
        EXPECT_TRUE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                                         IID_PPV_ARGS(&list))));
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        EXPECT_TRUE(SUCCEEDED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))));
        EXPECT_TRUE(SUCCEEDED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
        EXPECT_TRUE(SUCCEEDED(sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb))));
        const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
        device_->CreateRenderTargetView(bb.Get(), nullptr, rtv);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = bb.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        list->ResourceBarrier(1, &b);
        list->ClearRenderTargetView(rtv, rgba.data(), 0, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
        EXPECT_TRUE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {list.Get()};
        queue_->ExecuteCommandLists(1, lists);
        bb.Reset();
        const HRESULT hr = sc->Present(sync_interval, present_flags);
        wait_idle(fence.Get());
        return hr;
    }

    void wait_idle(ID3D12Fence* fence) {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const UINT64 v = fence->GetCompletedValue() + 1;
        EXPECT_TRUE(SUCCEEDED(queue_->Signal(fence, v)));
        if (fence->GetCompletedValue() < v) {
            fence->SetEventOnCompletion(v, ev);
            EXPECT_EQ(WaitForSingleObject(ev, 10000), WAIT_OBJECT_0);
        }
        CloseHandle(ev);
    }

    HINSTANCE hinstance_{nullptr};
    std::unique_ptr<TestProcess> process_{};
    std::unique_ptr<WindowProvider> windows_{};
    std::unique_ptr<DxgiBridge> bridge_{};
    std::unique_ptr<exec::HostImportRegistry> registry_{};
    TestLedger ledger_{};
    CaptureCollector captures_{};
    Fns f_{};
    ComPtr<ID3D12Device> device_{};
    ComPtr<ID3D12CommandQueue> queue_{};
};

TEST_F(DxgiBridgeTest, LedgerClassifiesEverySymbol) {
    attach();
    EXPECT_EQ(ledger_.count("dxgi.dll", ImportDisposition::Interposed), 3u);
    EXPECT_EQ(ledger_.count("dxgi.dll", ImportDisposition::HostForwarded), 2u);
    EXPECT_EQ(ledger_.count("d3d12.dll", ImportDisposition::Interposed), 1u);
    EXPECT_EQ(ledger_.count("d3d12.dll", ImportDisposition::HostForwarded), 6u);
    EXPECT_EQ(ledger_.count("d3d12.dll", ImportDisposition::Rejected), 1u);
    EXPECT_EQ(ledger_.count("D3DCOMPILER_47.dll", ImportDisposition::Interposed), 5u);
    EXPECT_EQ(ledger_.count("D3DCOMPILER_47.dll", ImportDisposition::HostForwarded), 5u);
    EXPECT_EQ(ledger_.count("D3DCOMPILER_47.dll", ImportDisposition::Rejected), 1u);

    const auto* ord = ledger_.find_ordinal("d3d12.dll", 101);
    ASSERT_NE(ord, nullptr);
    EXPECT_EQ(ord->disposition, ImportDisposition::Interposed);
    const auto by_name = registry_->resolve("d3d12.dll", "D3D12CreateDevice");
    const auto by_ordinal = registry_->resolve_ordinal("D3D12.DLL", 101);
    ASSERT_TRUE(by_name.has_value());
    ASSERT_TRUE(by_ordinal.has_value());
    EXPECT_EQ(by_name->value(), by_ordinal->value());
    EXPECT_FALSE(registry_->resolve("d3d12.dll", "D3D12GetInterface").has_value());
    EXPECT_FALSE(registry_->resolve("d3dcompiler_47.dll", "D3DWriteBlobToFile").has_value());
    for (const auto& e : ledger_.entries()) {
        if (e.provider == DxgiBridge::kProviderName && !e.by_ordinal) {
            EXPECT_EQ(registry_->resolve(e.module, e.symbol).has_value(), e.disposition != ImportDisposition::Rejected)
                << e.module << "!" << e.symbol;
        }
    }
}

TEST_F(DxgiBridgeTest, CreateRejectsInvalidConfiguration) {
    auto w = WindowProvider::create();
    ASSERT_TRUE(w.has_value());
    DxgiBridgeConfig cfg{};
    cfg.enable_gpu_based_validation = true;  // Without the debug layer.
    EXPECT_FALSE(DxgiBridge::create(cfg, w->get()).has_value());
    cfg = DxgiBridgeConfig{};
    cfg.capture.present_indices.assign(FrameCaptureConfig::kMaxPresentIndices + 1u, 0u);
    EXPECT_FALSE(DxgiBridge::create(cfg, w->get()).has_value());
    EXPECT_FALSE(DxgiBridge::create(DxgiBridgeConfig{}, nullptr).has_value());
    cfg = DxgiBridgeConfig{};
    cfg.fps_limit = 1001u;
    EXPECT_FALSE(DxgiBridge::create(cfg, w->get()).has_value());
    cfg.fps_limit = 1000u;
    EXPECT_TRUE(DxgiBridge::create(cfg, w->get()).has_value());
}

// ---- graphics.vsync and graphics.fpsLimit at the host Present --------------------------------------------

bool tearing_supported_by_host() {
    ComPtr<IDXGIFactory5> f5;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f5)))) {
        return false;
    }
    BOOL allow = FALSE;
    return SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))) &&
           allow != FALSE;
}

TEST_F(DxgiBridgeTest, VsyncNotConfiguredLeavesTheGuestsIntervalAndFlagsAlone) {
    attach();
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window());
    ASSERT_NE(sc, nullptr);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 0), S_OK);
    EXPECT_EQ(bridge_->observed_swapchains().at(0).last_sync_interval, 0u);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 1), S_OK);
    const auto o = bridge_->observed_swapchains().at(0);
    EXPECT_EQ(o.last_sync_interval, 1u);
    EXPECT_EQ(o.last_present_flags, 0u);
    EXPECT_EQ(o.presents_vsync_overridden, 0u);
    EXPECT_EQ(o.presents_tearing, 0u);
    const auto c = bridge_->counters();
    EXPECT_EQ(c.limiter_waits, 0u);
    EXPECT_EQ(c.limiter_waited_us, 0u);
}

TEST_F(DxgiBridgeTest, VsyncOnRaisesTheIntervalToOneAndKeepsLongerOnes) {
    DxgiBridgeConfig cfg{};
    cfg.vsync = true;
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window());
    ASSERT_NE(sc, nullptr);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 0), S_OK);
    auto o = bridge_->observed_swapchains().at(0);
    EXPECT_EQ(o.last_sync_interval, 1u) << "the guest asked for 0";
    EXPECT_EQ(o.presents_vsync_overridden, 1u);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 2), S_OK);
    o = bridge_->observed_swapchains().at(0);
    EXPECT_EQ(o.last_sync_interval, 2u) << "a guest interval above 1 is kept";
    EXPECT_EQ(o.presents_vsync_overridden, 1u);
    EXPECT_EQ(bridge_->counters().present_failures, 0u);
}

TEST_F(DxgiBridgeTest, VsyncOffForcesIntervalZero) {
    DxgiBridgeConfig cfg{};
    cfg.vsync = false;
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window());  // no tearing flag: DXGI would refuse a tearing present
    ASSERT_NE(sc, nullptr);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 1), S_OK);
    const auto o = bridge_->observed_swapchains().at(0);
    EXPECT_EQ(o.last_sync_interval, 0u) << "the guest asked for 1";
    EXPECT_EQ(o.last_present_flags, 0u);
    EXPECT_EQ(o.presents_vsync_overridden, 1u);
    EXPECT_EQ(o.presents_tearing, 0u);
    EXPECT_EQ(bridge_->counters().present_failures, 0u);
}

TEST_F(DxgiBridgeTest, VsyncRespectsTheTearingRulesOfDxgi) {
    if (!tearing_supported_by_host()) {
        GTEST_SKIP() << "the host reports no DXGI_FEATURE_PRESENT_ALLOW_TEARING";
    }
    // vsync off on a swap chain made with the tearing flag: interval 0 with DXGI_PRESENT_ALLOW_TEARING.
    {
        DxgiBridgeConfig cfg{};
        cfg.vsync = false;
        attach(cfg);
        make_device();
        auto f = factory();
        HRESULT hr = S_OK;
        auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32, &hr,
                            DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        ASSERT_NE(sc, nullptr) << std::hex << hr;
        ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 1), S_OK);
        const auto o = bridge_->observed_swapchains().at(0);
        EXPECT_EQ(o.last_sync_interval, 0u);
        EXPECT_EQ(o.last_present_flags, static_cast<std::uint32_t>(DXGI_PRESENT_ALLOW_TEARING));
        EXPECT_EQ(o.presents_tearing, 1u);
        EXPECT_EQ(bridge_->counters().present_failures, 0u);
        detach();
    }
    // vsync on while the guest presents for tearing (interval 0 + the flag): DXGI accepts the flag with
    // interval 0 only, so the flag goes and the present succeeds with interval 1.
    {
        DxgiBridgeConfig cfg{};
        cfg.vsync = true;
        attach(cfg);
        make_device();
        auto f = factory();
        auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32, nullptr,
                            DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        ASSERT_NE(sc, nullptr);
        ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, DXGI_PRESENT_ALLOW_TEARING, 0), S_OK);
        const auto o = bridge_->observed_swapchains().at(0);
        EXPECT_EQ(o.last_sync_interval, 1u);
        EXPECT_EQ(o.last_present_flags, 0u);
        EXPECT_EQ(o.presents_tearing, 0u);
        EXPECT_EQ(bridge_->counters().present_failures, 0u);
    }
}

TEST_F(DxgiBridgeTest, FpsLimitHoldsPresentsBackAndEndsOnTheExitRequest) {
    DxgiBridgeConfig cfg{};
    cfg.fps_limit = 20u;  // 50 ms
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window());
    ASSERT_NE(sc, nullptr);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 7; ++i) {
        ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}), S_OK);
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_GE(ms, 6 * 50 - 5) << "six gaps of 50 ms";
    auto c = bridge_->counters();
    EXPECT_EQ(c.presents, 7u);
    EXPECT_GE(c.limiter_waits, 5u);
    EXPECT_LE(c.limiter_waits, 6u);
    EXPECT_GE(c.limiter_waited_us, 5u * 30'000u);
    EXPECT_EQ(c.limiter_interrupted, 0u);
    detach();

    // One frame per second; the guest process is asked to exit during the wait: the present goes on at once.
    cfg.fps_limit = 1u;
    attach(cfg);
    make_device();
    auto f2 = factory();
    auto sc2 = swapchain(f2.Get(), guest_window());
    ASSERT_NE(sc2, nullptr);
    ASSERT_EQ(clear_and_present(sc2.Get(), {0.f, 0.f, 0.f, 1.f}), S_OK);
    std::thread asker{[&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        process_->request_exit();
    }};
    const auto t1 = std::chrono::steady_clock::now();
    EXPECT_EQ(clear_and_present(sc2.Get(), {0.f, 0.f, 0.f, 1.f}), S_OK);
    const auto ms2 = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count();
    asker.join();
    EXPECT_LT(ms2, 700) << "the exit request ended the second-long wait";
    c = bridge_->counters();
    EXPECT_EQ(c.limiter_waits, 1u);
    EXPECT_EQ(c.limiter_interrupted, 1u);
}

TEST_F(DxgiBridgeTest, FactoryProxyHasComIdentityAndBalancedRefcounts) {
    attach();
    ComPtr<IDXGIFactory2> f2 = factory();
    ASSERT_NE(f2, nullptr);
    ComPtr<IUnknown> unk1;
    ComPtr<IUnknown> unk2;
    ASSERT_TRUE(SUCCEEDED(f2.As(&unk1)));
    ComPtr<IDXGIFactory> f0;
    ComPtr<IDXGIFactory1> f1;
    ASSERT_TRUE(SUCCEEDED(f2.As(&f0)));
    ASSERT_TRUE(SUCCEEDED(f2.As(&f1)));
    ASSERT_TRUE(SUCCEEDED(f0.As(&unk2)));
    EXPECT_EQ(unk1.Get(), unk2.Get());
    ComPtr<IDXGIFactory4> f4;
    if (SUCCEEDED(f2.As(&f4))) {
        ComPtr<IUnknown> unk4;
        ASSERT_TRUE(SUCCEEDED(f4.As(&unk4)));
        EXPECT_EQ(unk4.Get(), unk1.Get());
    }
    // Every IDXGIFactoryN the proxy implements resolves to the same object.
    EXPECT_EQ(static_cast<IUnknown*>(f0.Get()), unk1.Get());
    EXPECT_EQ(bridge_->counters().factories_created, 1u);
    EXPECT_EQ(bridge_->counters().live_factory_proxies, 1u);

    // Refcount: AddRef/Release are balanced and the proxy dies with the last reference.
    IDXGIFactory2* raw = f2.Get();
    const ULONG after_add = raw->AddRef();
    EXPECT_EQ(raw->Release(), after_add - 1u);
    unk1.Reset();
    unk2.Reset();
    f0.Reset();
    f1.Reset();
    f4.Reset();
    EXPECT_EQ(f2.Reset(), 0u);
    EXPECT_EQ(bridge_->counters().live_factory_proxies, 0u);

    // CreateDXGIFactory / CreateDXGIFactory1 produce proxies too.
    ComPtr<IDXGIFactory1> via1;
    ASSERT_TRUE(SUCCEEDED(f_.CreateDXGIFactory1(IID_PPV_ARGS(&via1))));
    ComPtr<IDXGIFactory> via0;
    ASSERT_TRUE(SUCCEEDED(f_.CreateDXGIFactory(IID_PPV_ARGS(&via0))));
    EXPECT_EQ(bridge_->counters().live_factory_proxies, 2u);
}

TEST_F(DxgiBridgeTest, SwapchainRequiresAWindowOwnedByTheGuest) {
    attach();
    make_device();
    auto f = factory();
    HWND foreign = ::CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
    ASSERT_NE(foreign, nullptr);
    ASSERT_FALSE(::IsWindowVisible(foreign));
    HRESULT hr = S_OK;
    auto sc = swapchain(f.Get(), foreign, DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32, &hr);
    EXPECT_EQ(hr, DXGI_ERROR_INVALID_CALL);
    EXPECT_EQ(sc, nullptr);
    EXPECT_EQ(bridge_->counters().swapchains_rejected, 1u);
    EXPECT_EQ(f->MakeWindowAssociation(foreign, DXGI_MWA_NO_ALT_ENTER), DXGI_ERROR_INVALID_CALL);
    ::DestroyWindow(foreign);

    HWND mine = guest_window();
    ASSERT_NE(mine, nullptr);
    sc = swapchain(f.Get(), mine, DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32, &hr);
    EXPECT_EQ(hr, S_OK);
    EXPECT_NE(sc, nullptr);
    EXPECT_EQ(f->MakeWindowAssociation(mine, DXGI_MWA_NO_ALT_ENTER), S_OK);
    EXPECT_EQ(bridge_->counters().swapchains_created, 1u);
    EXPECT_EQ(bridge_->counters().command_queues_seen, 1u);

    // A device (not a queue) as pDevice is refused deterministically.
    HWND second = guest_window();
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 16;
    sd.Height = 16;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> bad;
    EXPECT_EQ(f->CreateSwapChainForHwnd(device_.Get(), second, &sd, nullptr, nullptr, &bad), DXGI_ERROR_INVALID_CALL);
}

TEST_F(DxgiBridgeTest, SwapchainProxyIdentityParentAndHeadlessFullscreenRefusal) {
    attach();
    make_device();
    auto f = factory();
    HWND hwnd = guest_window();
    auto sc3 = swapchain(f.Get(), hwnd);
    ASSERT_NE(sc3, nullptr);
    ComPtr<IDXGISwapChain> sc0;
    ComPtr<IDXGISwapChain1> sc1;
    ComPtr<IDXGISwapChain2> sc2;
    ASSERT_TRUE(SUCCEEDED(sc3.As(&sc0)));
    ASSERT_TRUE(SUCCEEDED(sc3.As(&sc1)));
    ASSERT_TRUE(SUCCEEDED(sc3.As(&sc2)));
    ComPtr<IUnknown> u0;
    ComPtr<IUnknown> u3;
    ASSERT_TRUE(SUCCEEDED(sc0.As(&u0)));
    ASSERT_TRUE(SUCCEEDED(sc3.As(&u3)));
    EXPECT_EQ(u0.Get(), u3.Get());
    ComPtr<IDXGISwapChain4> sc4;
    if (SUCCEEDED(sc3.As(&sc4))) {
        ComPtr<IUnknown> u4;
        ASSERT_TRUE(SUCCEEDED(sc4.As(&u4)));
        EXPECT_EQ(u4.Get(), u0.Get());
    }

    // GetParent returns the factory proxy, not the host factory.
    ComPtr<IDXGIFactory2> parent;
    ASSERT_TRUE(SUCCEEDED(sc3->GetParent(IID_PPV_ARGS(&parent))));
    ComPtr<IUnknown> pu;
    ComPtr<IUnknown> fu;
    ASSERT_TRUE(SUCCEEDED(parent.As(&pu)));
    ASSERT_TRUE(SUCCEEDED(f.As(&fu)));
    EXPECT_EQ(pu.Get(), fu.Get());

    // GetHwnd reports the guest window.
    HWND got = nullptr;
    EXPECT_TRUE(SUCCEEDED(sc1->GetHwnd(&got)));
    EXPECT_EQ(got, hwnd);

    // Exclusive fullscreen is refused in headless mode; windowed state is fine.
    EXPECT_EQ(sc3->SetFullscreenState(TRUE, nullptr), DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
    EXPECT_TRUE(SUCCEEDED(sc3->SetFullscreenState(FALSE, nullptr)));
    BOOL fs = TRUE;
    EXPECT_TRUE(SUCCEEDED(sc3->GetFullscreenState(&fs, nullptr)));
    EXPECT_FALSE(fs);
    EXPECT_EQ(bridge_->counters().fullscreen_refusals, 1u);

    // A fullscreen swapchain description is refused at creation.
    HWND other = guest_window();
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 16;
    sd.Height = 16;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsd{};
    fsd.Windowed = FALSE;
    ComPtr<IDXGISwapChain1> refused;
    EXPECT_EQ(f->CreateSwapChainForHwnd(queue_.Get(), other, &sd, &fsd, nullptr, &refused),
              DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
    EXPECT_EQ(bridge_->counters().fullscreen_refusals, 2u);

    // Swapchain lifetime is tracked.
    EXPECT_EQ(bridge_->counters().live_swapchain_proxies, 1u);
    sc0.Reset();
    sc1.Reset();
    sc2.Reset();
    sc4.Reset();
    u0.Reset();
    u3.Reset();
    sc3.Reset();
    EXPECT_EQ(bridge_->counters().live_swapchain_proxies, 0u);
}

TEST_F(DxgiBridgeTest, CompositionSwapchainsAreUnsupported) {
    attach();
    make_device();
    auto f = factory();
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 16;
    sd.Height = 16;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> sc;
    EXPECT_EQ(f->CreateSwapChainForComposition(queue_.Get(), &sd, nullptr, &sc), DXGI_ERROR_UNSUPPORTED);
    EXPECT_EQ(sc, nullptr);
    ComPtr<IUnknown> media;
    EXPECT_EQ(f->QueryInterface(__uuidof(IDXGIFactoryMedia), reinterpret_cast<void**>(media.GetAddressOf())),
              E_NOINTERFACE);
}

// What the in-game quick settings do: the two settings change through a PresentationControl while the
// guest presents, and each present is made with what the control holds at that moment.
TEST_F(DxgiBridgeTest, PresentationControlChangesVsyncAndTheFrameLimitWhileTheGuestRuns) {
    PresentationControl control;
    DxgiBridgeConfig cfg{};  // nothing configured
    cfg.presentation_control = &control;
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window());
    ASSERT_NE(sc, nullptr);
    // Nothing set yet: the guest's own interval reaches the host.
    ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 0), S_OK);
    auto o = bridge_->observed_swapchains().at(0);
    EXPECT_EQ(o.last_sync_interval, 0u);
    EXPECT_EQ(o.presents_vsync_overridden, 0u);
    control.set_vsync(true);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 0), S_OK);
    o = bridge_->observed_swapchains().at(0);
    EXPECT_EQ(o.last_sync_interval, 1u) << "the guest asked for 0";
    EXPECT_EQ(o.presents_vsync_overridden, 1u);
    control.set_vsync(false);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}, 0, 1), S_OK);
    o = bridge_->observed_swapchains().at(0);
    EXPECT_EQ(o.last_sync_interval, 0u) << "the guest asked for 1";
    EXPECT_EQ(o.presents_vsync_overridden, 2u);
    EXPECT_EQ(bridge_->counters().limiter_waits, 0u);

    // A limit set while running: the present it is first read at is not held back, the next four are.
    EXPECT_FALSE(control.set_fps_limit(PresentationControl::kMaxFpsLimit + 1u));
    ASSERT_TRUE(control.set_fps_limit(20u));  // 50 ms
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 5; ++i) {
        ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}), S_OK);
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_GE(ms, 4 * 50 - 5) << "four gaps of 50 ms";
    auto c = bridge_->counters();
    EXPECT_GE(c.limiter_waits, 3u);
    EXPECT_LE(c.limiter_waits, 4u);

    // And removed again: no further waits.
    ASSERT_TRUE(control.set_fps_limit(0u));
    const std::uint64_t waits = c.limiter_waits;
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(clear_and_present(sc.Get(), {0.f, 0.f, 0.f, 1.f}), S_OK);
    }
    c = bridge_->counters();
    EXPECT_EQ(c.limiter_waits, waits);
    EXPECT_EQ(c.present_failures, 0u);
}

TEST_F(DxgiBridgeTest, SwapchainLimitIsEnforced) {
    DxgiBridgeConfig cfg{};
    cfg.max_swapchains = 1;
    attach(cfg);
    make_device();
    auto f = factory();
    auto a = swapchain(f.Get(), guest_window());
    ASSERT_NE(a, nullptr);
    HRESULT hr = S_OK;
    auto b = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32, &hr);
    EXPECT_EQ(hr, DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
    a.Reset();
    auto c = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32, &hr);
    EXPECT_EQ(hr, S_OK);
}

TEST_F(DxgiBridgeTest, CapturesSelectedPresentsWithExactPixels) {
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {2, 0};
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32);
    ASSERT_NE(sc, nullptr);
    const std::array<std::array<float, 4>, 4> colours = {{
        {0.0f, 0.2f, 0.4f, 1.0f},
        {1.0f, 0.0f, 0.0f, 1.0f},
        {0.6f, 0.8f, 1.0f, 1.0f},
        {0.0f, 1.0f, 0.0f, 1.0f},
    }};
    // DXGI_PRESENT_TEST neither presents nor advances the present index.
    EXPECT_TRUE(SUCCEEDED(clear_and_present(sc.Get(), colours[0], DXGI_PRESENT_TEST)));
    for (const auto& c : colours) {
        ASSERT_EQ(clear_and_present(sc.Get(), c), S_OK);
    }
    const auto caps = captures_.captures();
    ASSERT_EQ(caps.size(), 2u);
    EXPECT_EQ(caps[0].present_index, 0u);
    EXPECT_EQ(caps[1].present_index, 2u);
    const std::array<Rgba, 2> expect = {Rgba{0, 51, 102, 255}, Rgba{153, 204, 255, 255}};
    for (std::size_t i = 0; i < caps.size(); ++i) {
        const auto& cap = caps[i];
        EXPECT_EQ(cap.width, 64u);
        EXPECT_EQ(cap.height, 32u);
        EXPECT_EQ(cap.dxgi_format, static_cast<std::uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM));
        EXPECT_EQ(cap.swapchain_id, 1u);
        ASSERT_EQ(cap.rgba8.size(), 64u * 32u * 4u);
        EXPECT_EQ(cap.fnv1a64, fnv1a64(cap.rgba8));
        for (std::uint32_t y : {0u, 15u, 31u}) {
            for (std::uint32_t x : {0u, 33u, 63u}) {
                const Rgba p = pixel(cap, x, y);
                EXPECT_EQ(p.r, expect[i].r);
                EXPECT_EQ(p.g, expect[i].g);
                EXPECT_EQ(p.b, expect[i].b);
                EXPECT_EQ(p.a, expect[i].a);
            }
        }
    }
    EXPECT_NE(caps[0].fnv1a64, caps[1].fnv1a64);
    const auto c = bridge_->counters();
    EXPECT_EQ(c.presents, 4u);
    EXPECT_EQ(c.captures_delivered, 2u);
    EXPECT_EQ(c.captures_skipped, 0u);
    EXPECT_EQ(c.present_failures, 0u);
}

TEST_F(DxgiBridgeTest, CaptureConvertsBgraAndR10G10B10A2AndSkipsOtherFormats) {
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {0, 1, 2};
    attach(cfg);
    make_device();
    auto f = factory();
    {
        auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_B8G8R8A8_UNORM, 16, 8);
        ASSERT_NE(sc, nullptr);
        ASSERT_EQ(clear_and_present(sc.Get(), {1.0f, 0.2f, 0.0f, 1.0f}), S_OK);
    }
    {
        auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R10G10B10A2_UNORM, 16, 8);
        ASSERT_NE(sc, nullptr);
        ASSERT_EQ(clear_and_present(sc.Get(), {1.0f, 0.0f, 0.6f, 1.0f}), S_OK);
    }
    {
        auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R16G16B16A16_FLOAT, 16, 8);
        ASSERT_NE(sc, nullptr);
        ASSERT_EQ(clear_and_present(sc.Get(), {1.0f, 1.0f, 1.0f, 1.0f}), S_OK);
    }
    const auto caps = captures_.captures();
    ASSERT_EQ(caps.size(), 2u);
    EXPECT_EQ(caps[0].dxgi_format, static_cast<std::uint32_t>(DXGI_FORMAT_B8G8R8A8_UNORM));
    const Rgba bgra = pixel(caps[0], 3, 3);
    EXPECT_EQ(bgra.r, 255);
    EXPECT_EQ(bgra.g, 51);
    EXPECT_EQ(bgra.b, 0);
    EXPECT_EQ(bgra.a, 255);
    EXPECT_EQ(caps[1].dxgi_format, static_cast<std::uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM));
    const Rgba r10 = pixel(caps[1], 3, 3);
    EXPECT_EQ(r10.r, 255);
    EXPECT_EQ(r10.g, 0);
    EXPECT_NEAR(r10.b, 153, 1);
    EXPECT_EQ(r10.a, 255);
    EXPECT_EQ(bridge_->counters().captures_skipped, 1u);
    EXPECT_EQ(bridge_->counters().captures_delivered, 2u);
}

TEST_F(DxgiBridgeTest, CaptureHoldsNoBackBufferReferencesSoResizeBuffersWorks) {
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {0, 1};
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32);
    ASSERT_NE(sc, nullptr);
    ASSERT_EQ(clear_and_present(sc.Get(), {1.0f, 0.0f, 0.0f, 1.0f}), S_OK);
    ASSERT_EQ(sc->ResizeBuffers(0, 32, 16, DXGI_FORMAT_UNKNOWN, 0), S_OK);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.0f, 0.0f, 1.0f, 1.0f}), S_OK);
    const auto caps = captures_.captures();
    ASSERT_EQ(caps.size(), 2u);
    EXPECT_EQ(caps[0].width, 64u);
    EXPECT_EQ(caps[1].width, 32u);
    EXPECT_EQ(caps[1].height, 16u);
    EXPECT_EQ(pixel(caps[1], 31, 15).b, 255);
}

TEST_F(DxgiBridgeTest, DebugLayerSnapshotCountsPipelineCreationAndErrors) {
    if (!debug_layer_available()) {
        GTEST_SKIP() << "D3D12 debug layer (Graphics Tools) not installed";
    }
    DxgiBridgeConfig cfg{};
    cfg.enable_debug_layer = true;
    cfg.capture.present_indices = {0};
    attach(cfg);
    make_device();

    // Capture under the debug layer: the copy must not introduce validation messages.
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window());
    ASSERT_NE(sc, nullptr);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.0f, 0.2f, 0.4f, 1.0f}), S_OK);
    ASSERT_EQ(captures_.captures().size(), 1u);

    // A compute PSO, compiled through the bridge.
    static const char kCs[] = "RWByteAddressBuffer b : register(u0); [numthreads(1,1,1)] void main() { b.Store(0, 1); }";
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errs;
    ASSERT_EQ(f_.D3DCompile(kCs, sizeof(kCs) - 1, "cs", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errs), S_OK);
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> rs_blob;
    ASSERT_EQ(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &errs), S_OK);
    ComPtr<ID3D12RootSignature> rs;
    ASSERT_EQ(device_->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs)),
              S_OK);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pso;
    ASSERT_EQ(device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)), S_OK);

    auto snap = bridge_->info_queue_snapshot();
    EXPECT_TRUE(snap.available);
    EXPECT_GE(snap.pipeline_state_creations, 1u);
    EXPECT_EQ(snap.error, 0u) << (snap.first_errors.empty() ? std::string() : snap.first_errors.front());
    EXPECT_EQ(snap.corruption, 0u);

    // A deliberately invalid call is counted as an ERROR with its text kept.
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 0;  // Invalid.
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> bad;
    EXPECT_TRUE(FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                        nullptr, IID_PPV_ARGS(&bad))));
    snap = bridge_->info_queue_snapshot();
    EXPECT_GE(snap.error, 1u);
    EXPECT_FALSE(snap.first_errors.empty());

    // The device record reports the active debug layer and the observed info queue.
    const auto devices = bridge_->observed_devices();
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_TRUE(devices[0].debug_layer_enabled);
    EXPECT_TRUE(devices[0].info_queue_available);
    EXPECT_FALSE(devices[0].gpu_based_validation_requested);
    EXPECT_EQ(devices[0].requested_feature_level, static_cast<std::uint32_t>(D3D_FEATURE_LEVEL_11_0));
}

TEST_F(DxgiBridgeTest, DeviceCreationIsCountedAndCapabilityQueryCreatesNothing) {
    attach();
    make_device();
    EXPECT_EQ(bridge_->counters().devices_created, 1u);
    // A capability query (null out pointer) creates no device.
    EXPECT_EQ(f_.D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr), S_FALSE);
    EXPECT_EQ(bridge_->counters().devices_created, 1u);
}

// --- D3DCompiler sandbox --------------------------------------------------------------------------

constexpr char kMainHlsl[] =
    "#include \"common/defs.hlsli\"\n"
    "float4 main() : SV_Target { return COLOR_VALUE; }\n";
constexpr char kDefsHlsli[] =
    "#include \"../shared.hlsli\"\n"
    "#define COLOR_VALUE float4(SHARED_R, 0, 0, 1)\n";
constexpr char kSharedHlsli[] = "#define SHARED_R 1\n";
constexpr char kEscapeHlsl[] =
    "#include \"../../outside.hlsli\"\n"
    "float4 main() : SV_Target { return 0; }\n";

class CountingInclude final : public ID3DInclude {
public:
    HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID* data, UINT* bytes) override {
        ++opens;
        last = name;
        static const char kText[] = "#define COLOR_VALUE float4(0, 1, 0, 1)\n";
        *data = kText;
        *bytes = sizeof(kText) - 1;
        return S_OK;
    }
    HRESULT __stdcall Close(LPCVOID) override { return S_OK; }
    int opens{0};
    std::string last{};
};

TEST_F(DxgiBridgeTest, CompileFromFileReadsThroughTheSandboxWithRelativeIncludes) {
    attach();
    process_->write_file("shaders/main.hlsl", kMainHlsl);
    process_->write_file("shaders/common/defs.hlsli", kDefsHlsli);
    process_->write_file("shaders/shared.hlsli", kSharedHlsli);
    for (const wchar_t* name : {L"shaders/main.hlsl", L"G:\\pkg\\shaders\\main.hlsl", L"shaders\\.\\main.hlsl"}) {
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errs;
        const HRESULT hr = f_.D3DCompileFromFile(name, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", "ps_5_0", 0, 0,
                                                 &code, &errs);
        EXPECT_EQ(hr, S_OK) << (errs ? static_cast<const char*>(errs->GetBufferPointer()) : "");
        EXPECT_NE(code, nullptr);
    }
    EXPECT_EQ(bridge_->counters().shader_compiles_succeeded, 3u);
    EXPECT_EQ(bridge_->counters().sandbox_rejections, 0u);

    // Without an include handler #include fails, exactly as on Windows.
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errs;
    EXPECT_TRUE(FAILED(f_.D3DCompileFromFile(L"shaders/main.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &code,
                                             &errs)));
    // Diagnostics name the guest path (under the virtual package root), never a host path: the
    // host compiler would otherwise absolutize a relative name against the host's current directory.
    ASSERT_NE(errs, nullptr);
    const std::string text(static_cast<const char*>(errs->GetBufferPointer()), errs->GetBufferSize());
    EXPECT_NE(text.find("\\\\guest-package\\shaders\\main.hlsl"), std::string::npos) << text;
    EXPECT_EQ(text.find(process_->root().filename().string()), std::string::npos) << text;
    EXPECT_EQ(text.find(std::filesystem::current_path().string()), std::string::npos) << text;

    // A guest-supplied ID3DInclude is used as is.
    CountingInclude inc;
    code.Reset();
    errs.Reset();
    EXPECT_EQ(f_.D3DCompileFromFile(L"shaders/main.hlsl", nullptr, &inc, "main", "ps_5_0", 0, 0, &code, &errs), S_OK);
    EXPECT_EQ(inc.opens, 1);
    EXPECT_EQ(inc.last, "common/defs.hlsli");
}

TEST_F(DxgiBridgeTest, CompileFromFileRejectsPathsOutsideThePackage) {
    attach();
    process_->write_file("shaders/escape.hlsl", kEscapeHlsl);
    for (const wchar_t* name : {L"C:\\Windows\\win.ini", L"..\\outside.hlsl", L"shaders\\..\\..\\x.hlsl",
                                L"\\\\server\\share\\x.hlsl"}) {
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errs;
        EXPECT_EQ(f_.D3DCompileFromFile(name, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", "ps_5_0", 0, 0, &code,
                                        &errs),
                  E_ACCESSDENIED);
        EXPECT_EQ(code, nullptr);
    }
    // An #include that climbs above the package root is refused by the sandboxed handler.
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errs;
    EXPECT_TRUE(FAILED(f_.D3DCompileFromFile(L"shaders/escape.hlsl", nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, "main",
                                             "ps_5_0", 0, 0, &code, &errs)));
    EXPECT_GE(bridge_->counters().sandbox_rejections, 5u);
    EXPECT_GE(bridge_->counters().shader_compiles_failed, 5u);

    // Missing files fail with the host error, not a sandbox rejection.
    const auto before = bridge_->counters().sandbox_rejections;
    EXPECT_EQ(f_.D3DCompileFromFile(L"shaders/missing.hlsl", nullptr, nullptr, "main", "ps_5_0", 0, 0, &code, &errs),
              HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
    EXPECT_EQ(bridge_->counters().sandbox_rejections, before);
}

TEST_F(DxgiBridgeTest, InMemoryCompileUsesSandboxedStandardInclude) {
    attach();
    process_->write_file("shaders/common/defs.hlsli", kDefsHlsli);
    process_->write_file("shaders/shared.hlsli", kSharedHlsli);
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errs;
    EXPECT_EQ(f_.D3DCompile(kMainHlsl, sizeof(kMainHlsl) - 1, "shaders/main.hlsl", nullptr,
                            D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", "ps_5_0", 0, 0, &code, &errs),
              S_OK)
        << (errs ? static_cast<const char*>(errs->GetBufferPointer()) : "");
    ComPtr<ID3DBlob> text;
    errs.Reset();
    EXPECT_EQ(f_.D3DPreprocess(kMainHlsl, sizeof(kMainHlsl) - 1, "shaders/main.hlsl", nullptr,
                               D3D_COMPILE_STANDARD_FILE_INCLUDE, &text, &errs),
              S_OK);
    ASSERT_NE(text, nullptr);
    const std::string pre(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
    EXPECT_EQ(pre.find("COLOR_VALUE"), std::string::npos) << pre;  // Macro from the include expanded.
    EXPECT_EQ(pre.find("SHARED_R"), std::string::npos) << pre;     // Nested relative include resolved.
    EXPECT_NE(pre.find("float4"), std::string::npos) << pre;
}

TEST_F(DxgiBridgeTest, ReadFileToBlobIsSandboxed) {
    attach();
    process_->write_file("data/blob.bin", "0123456789");
    ComPtr<ID3DBlob> blob;
    ASSERT_EQ(f_.D3DReadFileToBlob(L"data/blob.bin", &blob), S_OK);
    ASSERT_EQ(blob->GetBufferSize(), 10u);
    EXPECT_EQ(std::memcmp(blob->GetBufferPointer(), "0123456789", 10), 0);
    ComPtr<ID3DBlob> refused;
    EXPECT_EQ(f_.D3DReadFileToBlob(L"C:\\Windows\\win.ini", &refused), E_ACCESSDENIED);
    EXPECT_EQ(refused, nullptr);
}

TEST_F(DxgiBridgeTest, ExitDetachesProxiesTheGuestStillReferences) {
    attach();
    make_device();
    ComPtr<IDXGIFactory2> f = factory();
    ComPtr<IDXGISwapChain3> sc = swapchain(f.Get(), guest_window());
    ASSERT_NE(sc, nullptr);
    queue_.Reset();
    device_.Reset();
    bridge_->on_guest_process_exit();
    auto c = bridge_->counters();
    EXPECT_EQ(c.live_factory_proxies, 0u);
    EXPECT_EQ(c.live_swapchain_proxies, 0u);
    EXPECT_EQ(c.detached_proxy_shells, 2u);
    // Inert shells: every call fails deterministically, Release still works.
    EXPECT_EQ(sc->Present(0, 0), DXGI_ERROR_DEVICE_REMOVED);
    ComPtr<IDXGIAdapter> adapter;
    EXPECT_EQ(f->EnumAdapters(0, &adapter), DXGI_ERROR_DEVICE_REMOVED);
    sc.Reset();
    f.Reset();
    EXPECT_EQ(bridge_->counters().detached_proxy_shells, 0u);
    // The bridge can be attached again for a new guest.
    windows_->on_guest_process_exit();
    registry_ = std::make_unique<exec::HostImportRegistry>();
    const AbiProviderContext ctx{registry_.get(), &ledger_, process_.get()};
    ASSERT_TRUE(windows_->attach(ctx).has_value());
    ASSERT_TRUE(bridge_->attach(ctx).has_value());
}

// --- D-2: adapter / output proxies, unwrapping, observation records --------------------------------

// {12345678-9ABC-DEF0-1234-56789ABCDEF0}: implemented by no DXGI object.
constexpr GUID kUnknownIid = {0x12345678, 0x9abc, 0xdef0, {0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0}};

ComPtr<IUnknown> identity_of(IUnknown* p) {
    ComPtr<IUnknown> u;
    EXPECT_NE(p, nullptr);
    if (p != nullptr) {
        EXPECT_EQ(p->QueryInterface(IID_PPV_ARGS(&u)), S_OK);
    }
    return u;
}

std::uint64_t last_diag_sequence() {
    std::uint64_t seq = 0;
    for (const auto& r : core::CompatibilityDiagnostics::instance().snapshot_records()) {
        seq = std::max(seq, r.sequence_id);
    }
    return seq;
}

std::size_t diags_since(std::uint64_t seq, std::string_view text) {
    std::size_t n = 0;
    for (const auto& r : core::CompatibilityDiagnostics::instance().snapshot_records()) {
        if (r.sequence_id > seq && r.detail.find(text) != std::string::npos) {
            ++n;
        }
    }
    return n;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool same_luid(LUID a, LUID b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

// First adapter (through `f`) that has an output, with that output; both null on a machine
// without any display output.
void find_output(IDXGIFactory* f, ComPtr<IDXGIAdapter>& adapter, ComPtr<IDXGIOutput>& output) {
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter> a;
        if (f->EnumAdapters(i, &a) != S_OK) {
            break;
        }
        ComPtr<IDXGIOutput> o;
        if (a->EnumOutputs(0, &o) == S_OK) {
            adapter = a;
            output = o;
            return;
        }
    }
}

TEST_F(DxgiBridgeTest, AdapterAndOutputProxiesLeadBackToTheFactoryProxy) {
    attach();
    auto f = factory();
    ASSERT_NE(f, nullptr);
    const ComPtr<IUnknown> fid = identity_of(f.Get());

    ComPtr<IDXGIAdapter> a0;
    ASSERT_EQ(f->EnumAdapters(0, &a0), S_OK);
    ComPtr<IUnknown> aid = identity_of(a0.Get());
    ComPtr<IDXGIFactory2> parent;
    ASSERT_EQ(a0->GetParent(IID_PPV_ARGS(&parent)), S_OK);
    EXPECT_EQ(identity_of(parent.Get()).Get(), fid.Get());
    // Every adapter interface level of the proxy is the same object.
    ComPtr<IDXGIAdapter1> a0_1;
    ASSERT_EQ(a0.As(&a0_1), S_OK);
    EXPECT_EQ(static_cast<IUnknown*>(a0_1.Get()), aid.Get());
    ComPtr<IDXGIAdapter4> a4;
    if (SUCCEEDED(a0.As(&a4))) {
        EXPECT_EQ(static_cast<IUnknown*>(a4.Get()), aid.Get());
    }

    // Every enumeration entry point yields an adapter proxy of the same physical adapter (host
    // DXGI hands out a new adapter object per call, and so does the bridge).
    ComPtr<IDXGIAdapter1> a1;
    ASSERT_EQ(f->EnumAdapters1(0, &a1), S_OK);
    DXGI_ADAPTER_DESC1 d1{};
    ASSERT_EQ(a1->GetDesc1(&d1), S_OK);
    DXGI_ADAPTER_DESC d0{};
    ASSERT_EQ(a0->GetDesc(&d0), S_OK);
    EXPECT_TRUE(same_luid(d0.AdapterLuid, d1.AdapterLuid));
    ComPtr<IDXGIFactory> a1_parent;
    ASSERT_EQ(a1->GetParent(IID_PPV_ARGS(&a1_parent)), S_OK);
    EXPECT_EQ(identity_of(a1_parent.Get()).Get(), fid.Get());
    ComPtr<IDXGIFactory4> f4;
    ASSERT_EQ(f.As(&f4), S_OK);
    ComPtr<IDXGIAdapter> by_luid;
    ASSERT_EQ(f4->EnumAdapterByLuid(d1.AdapterLuid, IID_PPV_ARGS(&by_luid)), S_OK);
    ComPtr<IDXGIFactory> luid_parent;
    ASSERT_EQ(by_luid->GetParent(IID_PPV_ARGS(&luid_parent)), S_OK);
    EXPECT_EQ(identity_of(luid_parent.Get()).Get(), fid.Get());

    // WARP and GPU-preference enumeration return adapter proxies parented to the factory proxy.
    ComPtr<IDXGIAdapter1> warp;
    ASSERT_EQ(f4->EnumWarpAdapter(IID_PPV_ARGS(&warp)), S_OK);
    DXGI_ADAPTER_DESC1 wd{};
    ASSERT_EQ(warp->GetDesc1(&wd), S_OK);
    EXPECT_EQ(wd.VendorId, 0x1414u);
    ComPtr<IUnknown> warp_parent;
    ASSERT_EQ(warp->GetParent(IID_PPV_ARGS(&warp_parent)), S_OK);
    EXPECT_EQ(warp_parent.Get(), fid.Get());
    ComPtr<IDXGIFactory6> f6;
    if (SUCCEEDED(f.As(&f6))) {
        ComPtr<IDXGIAdapter> gp;
        ASSERT_EQ(f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_UNSPECIFIED, IID_PPV_ARGS(&gp)), S_OK);
        ComPtr<IUnknown> gp_parent;
        ASSERT_EQ(gp->GetParent(IID_PPV_ARGS(&gp_parent)), S_OK);
        EXPECT_EQ(gp_parent.Get(), fid.Get());
    }
    // A factory has no parent; nothing of the host's is handed out.
    ComPtr<IUnknown> factory_parent;
    EXPECT_TRUE(FAILED(f->GetParent(IID_PPV_ARGS(&factory_parent))));
    EXPECT_EQ(factory_parent, nullptr);
    EXPECT_GE(bridge_->counters().adapter_proxies_created, 2u);
    EXPECT_GE(bridge_->counters().live_adapter_proxies, 2u);

    // Outputs are proxies parented to the adapter proxy (when the machine has a display output).
    ComPtr<IDXGIAdapter> out_adapter;
    ComPtr<IDXGIOutput> out;
    find_output(f.Get(), out_adapter, out);
    if (out != nullptr) {
        ComPtr<IDXGIAdapter> out_parent;
        ASSERT_EQ(out->GetParent(IID_PPV_ARGS(&out_parent)), S_OK);
        EXPECT_EQ(identity_of(out_parent.Get()).Get(), identity_of(out_adapter.Get()).Get());
        ComPtr<IDXGIFactory> grand_parent;
        ASSERT_EQ(out_parent->GetParent(IID_PPV_ARGS(&grand_parent)), S_OK);
        EXPECT_EQ(identity_of(grand_parent.Get()).Get(), fid.Get());
        ComPtr<IDXGIOutput6> o6;
        if (SUCCEEDED(out.As(&o6))) {
            EXPECT_EQ(static_cast<IUnknown*>(o6.Get()), identity_of(out.Get()).Get());
        }
        DXGI_OUTPUT_DESC od{};
        EXPECT_EQ(out->GetDesc(&od), S_OK);
        EXPECT_EQ(bridge_->counters().live_output_proxies, 1u);
        EXPECT_EQ(bridge_->counters().output_proxies_created, 1u);
        {
            ComPtr<IDXGIOutput> again;
            ASSERT_EQ(out_adapter->EnumOutputs(0, &again), S_OK);
            DXGI_OUTPUT_DESC again_desc{};
            ASSERT_EQ(again->GetDesc(&again_desc), S_OK);
            EXPECT_EQ(again_desc.Monitor, od.Monitor);
            EXPECT_EQ(bridge_->counters().live_output_proxies, 2u);
        }
        EXPECT_EQ(bridge_->counters().live_output_proxies, 1u);

        // Desktop reads/duplication and display ownership are refused deterministically.
        const auto refused_before = bridge_->counters().output_calls_refused;
        EXPECT_EQ(out->TakeOwnership(nullptr, TRUE), DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
        EXPECT_EQ(out->GetDisplaySurfaceData(nullptr), DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
        EXPECT_EQ(out->SetGammaControl(nullptr), DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
        ComPtr<IDXGIOutput1> o1;
        if (SUCCEEDED(out.As(&o1))) {
            ComPtr<IDXGIOutputDuplication> dup;
            EXPECT_EQ(o1->DuplicateOutput(nullptr, &dup), E_ACCESSDENIED);
            EXPECT_EQ(dup, nullptr);
        }
        EXPECT_GE(bridge_->counters().output_calls_refused, refused_before + 3u);
    } else {
        RecordProperty("display_outputs", "none: output proxy assertions not exercised");
    }

    // Balanced reference counts; every proxy dies with its last guest reference.
    IDXGIAdapter* raw = a0.Get();
    const ULONG after_add = raw->AddRef();
    EXPECT_EQ(raw->Release(), after_add - 1u);
    aid.Reset();
    a0.Reset();
    a0_1.Reset();
    a1.Reset();
    a1_parent.Reset();
    a4.Reset();
    by_luid.Reset();
    luid_parent.Reset();
    warp.Reset();
    warp_parent.Reset();
    parent.Reset();
    out.Reset();
    out_adapter.Reset();
    EXPECT_EQ(bridge_->counters().live_adapter_proxies, 0u);
    EXPECT_EQ(bridge_->counters().live_output_proxies, 0u);
    EXPECT_EQ(bridge_->counters().live_factory_proxies, 1u);
}

TEST_F(DxgiBridgeTest, DevicesAreCreatedThroughAdapterProxiesOnHardwareAndWarp) {
    attach();
    auto f = factory();
    ComPtr<IDXGIFactory4> f4;
    ASSERT_EQ(f.As(&f4), S_OK);

    // WARP: capability query with a null out-pointer creates and records nothing.
    ComPtr<IDXGIAdapter1> warp;
    ASSERT_EQ(f4->EnumWarpAdapter(IID_PPV_ARGS(&warp)), S_OK);
    EXPECT_EQ(f_.D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr), S_FALSE);
    EXPECT_EQ(bridge_->counters().devices_created, 0u);
    EXPECT_TRUE(bridge_->observed_devices().empty());
    ComPtr<ID3D12Device> warp_device;
    ASSERT_EQ(f_.D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&warp_device)), S_OK);
    DXGI_ADAPTER_DESC1 wd{};
    ASSERT_EQ(warp->GetDesc1(&wd), S_OK);
    EXPECT_TRUE(same_luid(warp_device->GetAdapterLuid(), wd.AdapterLuid));

    // Hardware: the first non-software adapter that supports D3D12, created by ordinal 101.
    ComPtr<IDXGIAdapter1> hw;
    DXGI_ADAPTER_DESC1 hd{};
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (f->EnumAdapters1(i, &a) != S_OK) {
            break;
        }
        DXGI_ADAPTER_DESC1 d{};
        ASSERT_EQ(a->GetDesc1(&d), S_OK);
        const bool software = (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u || (d.VendorId == 0x1414u && d.DeviceId == 0x8cu);
        if (!software &&
            f_.D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr) == S_FALSE) {
            hw = a;
            hd = d;
            break;
        }
    }
    ComPtr<ID3D12Device> hw_device;
    if (hw != nullptr) {
        const auto ord = registry_->resolve_ordinal("d3d12.dll", 101);
        ASSERT_TRUE(ord.has_value());
        const auto by_ordinal =
            reinterpret_cast<decltype(&::D3D12CreateDevice)>(static_cast<std::uintptr_t>(ord->value()));
        ASSERT_EQ(by_ordinal(hw.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&hw_device)), S_OK);
        EXPECT_TRUE(same_luid(hw_device->GetAdapterLuid(), hd.AdapterLuid));
    } else {
        RecordProperty("hardware_adapter", "none: hardware device assertions not exercised");
    }

    const auto devices = bridge_->observed_devices();
    ASSERT_EQ(devices.size(), hw != nullptr ? 2u : 1u);
    EXPECT_EQ(bridge_->counters().devices_created, devices.size());
    EXPECT_TRUE(devices[0].software_adapter);
    EXPECT_EQ(devices[0].vendor_id, 0x1414u);
    EXPECT_EQ(devices[0].device_id, wd.DeviceId);
    EXPECT_FALSE(devices[0].adapter_description.empty());
    EXPECT_EQ(devices[0].requested_feature_level, static_cast<std::uint32_t>(D3D_FEATURE_LEVEL_11_0));
    EXPECT_FALSE(devices[0].gpu_based_validation_requested);
    // Without a process-wide debug layer there is no info queue to observe.
    EXPECT_EQ(devices[0].info_queue_available, devices[0].debug_layer_enabled);
    if (hw != nullptr) {
        EXPECT_FALSE(devices[1].software_adapter);
        EXPECT_EQ(devices[1].vendor_id, hd.VendorId);
        EXPECT_EQ(devices[1].device_id, hd.DeviceId);
        EXPECT_FALSE(devices[1].adapter_description.empty());
    }

    // A null adapter (default adapter) is resolved through the device LUID.
    warp_device.Reset();
    hw_device.Reset();
    make_device();
    const auto all = bridge_->observed_devices();
    ASSERT_EQ(all.size(), devices.size() + 1u);
    ComPtr<IDXGIAdapter1> resolved;
    ASSERT_EQ(f4->EnumAdapterByLuid(device_->GetAdapterLuid(), IID_PPV_ARGS(&resolved)), S_OK);
    DXGI_ADAPTER_DESC1 rd{};
    ASSERT_EQ(resolved->GetDesc1(&rd), S_OK);
    EXPECT_EQ(all.back().vendor_id, rd.VendorId);
    EXPECT_EQ(all.back().device_id, rd.DeviceId);
}

TEST_F(DxgiBridgeTest, SwapchainFromTheAdapterParentFactoryIsObservedAndCaptured) {
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {0};
    attach(cfg);
    make_device();
    auto f = factory();
    const ComPtr<IUnknown> fid = identity_of(f.Get());
    ComPtr<IDXGIAdapter> adapter;
    ASSERT_EQ(f->EnumAdapters(0, &adapter), S_OK);
    ComPtr<IDXGIFactory2> pf;
    ASSERT_EQ(adapter->GetParent(IID_PPV_ARGS(&pf)), S_OK);
    EXPECT_EQ(identity_of(pf.Get()).Get(), fid.Get());

    // Ownership is still checked through this factory.
    HWND foreign = ::CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
    ASSERT_NE(foreign, nullptr);
    HRESULT hr = S_OK;
    EXPECT_EQ(swapchain(pf.Get(), foreign, DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32, &hr), nullptr);
    EXPECT_EQ(hr, DXGI_ERROR_INVALID_CALL);
    ::DestroyWindow(foreign);
    EXPECT_EQ(bridge_->counters().swapchains_rejected, 1u);

    auto sc = swapchain(pf.Get(), guest_window());
    ASSERT_NE(sc, nullptr);
    EXPECT_EQ(bridge_->counters().swapchains_created, 1u);
    EXPECT_EQ(bridge_->counters().live_swapchain_proxies, 1u);
    ComPtr<IDXGIFactory2> sc_parent;
    ASSERT_EQ(sc->GetParent(IID_PPV_ARGS(&sc_parent)), S_OK);
    EXPECT_EQ(identity_of(sc_parent.Get()).Get(), fid.Get());

    ASSERT_EQ(clear_and_present(sc.Get(), {0.0f, 1.0f, 0.0f, 1.0f}), S_OK);
    const auto caps = captures_.captures();
    ASSERT_EQ(caps.size(), 1u);
    EXPECT_EQ(pixel(caps[0], 5, 5).g, 255);

    const auto obs = bridge_->observed_swapchains();
    ASSERT_EQ(obs.size(), 1u);
    EXPECT_EQ(obs[0].id, 1u);
    EXPECT_TRUE(obs[0].window_provider_owned);
    EXPECT_EQ(obs[0].width, 64u);
    EXPECT_EQ(obs[0].height, 32u);
    EXPECT_EQ(obs[0].dxgi_format, static_cast<std::uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM));
    EXPECT_EQ(obs[0].buffer_count, 2u);
    EXPECT_EQ(obs[0].swap_effect, static_cast<std::uint32_t>(DXGI_SWAP_EFFECT_FLIP_DISCARD));
    EXPECT_EQ(obs[0].flags, 0u);
    EXPECT_TRUE(obs[0].command_queue_recorded);
    EXPECT_EQ(obs[0].presents, 1u);
    EXPECT_EQ(obs[0].present_failures, 0u);

    // Windowed: no fullscreen target is reported.
    BOOL fs = TRUE;
    ComPtr<IDXGIOutput> target;
    EXPECT_TRUE(SUCCEEDED(sc->GetFullscreenState(&fs, &target)));
    EXPECT_FALSE(fs);
    EXPECT_EQ(target, nullptr);

    // Outputs reached through the swapchain are output proxies under an adapter proxy under the
    // factory proxy; handing one back to DXGI unwraps it.
    ComPtr<IDXGIOutput> containing;
    hr = sc->GetContainingOutput(&containing);
    if (SUCCEEDED(hr)) {
        ASSERT_NE(containing, nullptr);
        ComPtr<IDXGIAdapter> ca;
        ASSERT_EQ(containing->GetParent(IID_PPV_ARGS(&ca)), S_OK);
        ComPtr<IDXGIFactory> cf;
        ASSERT_EQ(ca->GetParent(IID_PPV_ARGS(&cf)), S_OK);
        EXPECT_EQ(identity_of(cf.Get()).Get(), fid.Get());

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = 16;
        sd.Height = 16;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> restricted;
        ASSERT_EQ(pf->CreateSwapChainForHwnd(queue_.Get(), guest_window(), &sd, nullptr, containing.Get(), &restricted),
                  S_OK);
        ComPtr<IDXGIOutput> ro;
        ASSERT_EQ(restricted->GetRestrictToOutput(&ro), S_OK);
        ASSERT_NE(ro, nullptr);
        EXPECT_EQ(identity_of(ro.Get()).Get(), identity_of(containing.Get()).Get());
    } else {
        EXPECT_EQ(containing, nullptr);
        RecordProperty("containing_output", "unavailable for the hidden window");
    }
}

TEST_F(DxgiBridgeTest, UnknownIidsAreRefusedWithOneDiagnosticPerIid) {
    attach();
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window());
    ASSERT_NE(sc, nullptr);
    ComPtr<IDXGIAdapter> a;
    ASSERT_EQ(f->EnumAdapters(0, &a), S_OK);
    const auto seq = last_diag_sequence();

    void* p = reinterpret_cast<void*>(1);
    EXPECT_EQ(f->QueryInterface(kUnknownIid, &p), E_NOINTERFACE);
    EXPECT_EQ(p, nullptr);
    p = reinterpret_cast<void*>(1);
    EXPECT_EQ(f->QueryInterface(kUnknownIid, &p), E_NOINTERFACE);
    EXPECT_EQ(p, nullptr);
    EXPECT_EQ(a->QueryInterface(kUnknownIid, &p), E_NOINTERFACE);
    EXPECT_EQ(sc->QueryInterface(kUnknownIid, &p), E_NOINTERFACE);
    // Interfaces of the host objects that the proxies do not implement are refused too, rather
    // than handing out a host interface with a different COM identity.
    EXPECT_EQ(sc->QueryInterface(__uuidof(IDXGISwapChainMedia), &p), E_NOINTERFACE);
    EXPECT_EQ(p, nullptr);
    EXPECT_EQ(a->QueryInterface(__uuidof(ID3D12Device), &p), E_NOINTERFACE);
    EXPECT_EQ(p, nullptr);

    const auto c = bridge_->counters();
    EXPECT_EQ(c.unknown_iid_refusals, 6u);
    EXPECT_EQ(c.distinct_refused_iids, 3u);
    EXPECT_EQ(diags_since(seq, "{12345678-9ABC-DEF0-1234-56789ABCDEF0}"), 1u);
    EXPECT_EQ(diags_since(seq, "QueryInterface refused (E_NOINTERFACE)"), 3u);

    // COM identity rules still hold for the implemented interfaces.
    ComPtr<IUnknown> u1;
    ComPtr<IUnknown> u2;
    ASSERT_EQ(sc->QueryInterface(IID_PPV_ARGS(&u1)), S_OK);
    ComPtr<IDXGISwapChain> sc0;
    ASSERT_EQ(sc.As(&sc0), S_OK);
    ASSERT_EQ(sc0->QueryInterface(IID_PPV_ARGS(&u2)), S_OK);
    EXPECT_EQ(u1.Get(), u2.Get());
}

TEST_F(DxgiBridgeTest, PresentCompletionIsReportedForDeliveredAndSkippedCaptures) {
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {0, 1, 3};
    attach(cfg);
    make_device();
    auto f = factory();
    auto a = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 16, 8);
    auto b = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R16G16B16A16_FLOAT, 16, 8);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_EQ(clear_and_present(a.Get(), {1.0f, 0.0f, 0.0f, 1.0f}), S_OK);  // 0: delivered
    ASSERT_EQ(clear_and_present(b.Get(), {1.0f, 0.0f, 0.0f, 1.0f}), S_OK);  // 1: skipped (FP16)
    ASSERT_EQ(clear_and_present(a.Get(), {1.0f, 0.0f, 0.0f, 1.0f}), S_OK);  // 2: not selected
    ASSERT_EQ(clear_and_present(b.Get(), {1.0f, 0.0f, 0.0f, 1.0f}), S_OK);  // 3: skipped (FP16)

    const auto done = captures_.completions();
    ASSERT_EQ(done.size(), 3u);
    const std::array<std::uint64_t, 3> idx = {0u, 1u, 3u};
    const std::array<std::uint32_t, 3> ids = {1u, 2u, 2u};
    for (std::size_t i = 0; i < done.size(); ++i) {
        EXPECT_EQ(done[i].present_index, idx[i]);
        EXPECT_EQ(done[i].swapchain_id, ids[i]);
        EXPECT_EQ(done[i].present_hresult, S_OK);
        EXPECT_EQ(done[i].device_removed_reason, S_OK);
        EXPECT_EQ(done[i].thread_id, GetCurrentThreadId());  // The presenting thread.
        EXPECT_EQ(done[i].captures_before, 1u);  // The delivered capture precedes its completion.
    }
    EXPECT_EQ(captures_.captures().size(), 1u);

    const auto skips = bridge_->capture_skips();
    ASSERT_EQ(skips.size(), 2u);
    EXPECT_EQ(skips[0].present_index, 1u);
    EXPECT_EQ(skips[0].swapchain_id, 2u);
    EXPECT_NE(skips[0].reason.find("unsupported back-buffer format"), std::string::npos) << skips[0].reason;
    EXPECT_EQ(skips[1].present_index, 3u);
    EXPECT_EQ(skips[1].swapchain_id, 2u);

    const auto obs = bridge_->observed_swapchains();
    ASSERT_EQ(obs.size(), 2u);
    EXPECT_EQ(obs[0].presents, 2u);
    EXPECT_EQ(obs[1].presents, 2u);
    EXPECT_EQ(obs[1].dxgi_format, static_cast<std::uint32_t>(DXGI_FORMAT_R16G16B16A16_FLOAT));
    const auto c = bridge_->counters();
    EXPECT_EQ(c.captures_delivered, 1u);
    EXPECT_EQ(c.captures_skipped, 2u);
    EXPECT_EQ(c.presents, 4u);
}

TEST_F(DxgiBridgeTest, SwapchainRecordsOutliveTheirProxyAndAreBounded) {
    DxgiBridgeConfig cfg{};
    cfg.max_swapchains = 1;
    attach(cfg);
    make_device();
    auto f = factory();
    {
        auto sc = swapchain(f.Get(), guest_window());
        ASSERT_NE(sc, nullptr);
        ASSERT_EQ(clear_and_present(sc.Get(), {0.0f, 0.0f, 1.0f, 1.0f}), S_OK);
        ASSERT_EQ(clear_and_present(sc.Get(), {0.0f, 0.0f, 1.0f, 1.0f}), S_OK);
    }
    EXPECT_EQ(bridge_->counters().live_swapchain_proxies, 0u);
    auto second = swapchain(f.Get(), guest_window());
    ASSERT_NE(second, nullptr);
    ASSERT_EQ(clear_and_present(second.Get(), {0.0f, 0.0f, 1.0f, 1.0f}), S_OK);
    const auto obs = bridge_->observed_swapchains();
    ASSERT_EQ(obs.size(), 1u);
    EXPECT_EQ(obs[0].id, 1u);
    EXPECT_EQ(obs[0].presents, 2u);
    EXPECT_EQ(bridge_->counters().observation_records_dropped, 1u);
    EXPECT_EQ(bridge_->counters().swapchains_created, 2u);
    EXPECT_EQ(bridge_->counters().presents, 3u);
}

TEST_F(DxgiBridgeTest, CommandQueuesAreCountedOncePerQueueObject) {
    attach();
    make_device();
    auto f = factory();
    auto a = swapchain(f.Get(), guest_window());
    auto b = swapchain(f.Get(), guest_window());
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(bridge_->counters().command_queues_seen, 1u);
    a.Reset();
    b.Reset();
    // Released and recreated queues (whose addresses may be reused) are distinct queues.
    for (int i = 0; i < 3; ++i) {
        queue_.Reset();
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ASSERT_EQ(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)), S_OK);
        auto sc = swapchain(f.Get(), guest_window());
        ASSERT_NE(sc, nullptr);
    }
    EXPECT_EQ(bridge_->counters().command_queues_seen, 4u);
    for (const auto& o : bridge_->observed_swapchains()) {
        EXPECT_TRUE(o.command_queue_recorded);
    }
}

TEST_F(DxgiBridgeTest, AdapterProxyLimitIsEnforcedAndConfigured) {
    auto w = WindowProvider::create();
    ASSERT_TRUE(w.has_value());
    DxgiBridgeConfig bad{};
    bad.max_adapter_proxies = 0;
    EXPECT_FALSE(DxgiBridge::create(bad, w->get()).has_value());
    bad.max_adapter_proxies = DxgiBridgeConfig::kHardMaxAdapterProxies + 1u;
    EXPECT_FALSE(DxgiBridge::create(bad, w->get()).has_value());
    bad = DxgiBridgeConfig{};
    bad.max_output_proxies = 0;
    EXPECT_FALSE(DxgiBridge::create(bad, w->get()).has_value());

    DxgiBridgeConfig cfg{};
    cfg.max_adapter_proxies = 1;
    attach(cfg);
    auto f1 = factory();
    auto f2 = factory();
    ComPtr<IDXGIAdapter> a;
    ASSERT_EQ(f1->EnumAdapters(0, &a), S_OK);
    // The adapter's own interface levels and parent do not take a slot.
    ComPtr<IDXGIAdapter1> a1;
    ASSERT_EQ(a.As(&a1), S_OK);
    ComPtr<IDXGIFactory> parent;
    ASSERT_EQ(a->GetParent(IID_PPV_ARGS(&parent)), S_OK);
    EXPECT_EQ(bridge_->counters().live_adapter_proxies, 1u);
    // A second live adapter object (from any factory) exceeds the limit.
    ComPtr<IDXGIAdapter> again;
    EXPECT_EQ(f1->EnumAdapters(0, &again), DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
    EXPECT_EQ(again, nullptr);
    ComPtr<IDXGIAdapter> other;
    EXPECT_EQ(f2->EnumAdapters(0, &other), DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
    EXPECT_EQ(other, nullptr);
    EXPECT_EQ(bridge_->counters().proxy_limit_rejections, 2u);
    EXPECT_EQ(bridge_->counters().live_adapter_proxies, 1u);
    a.Reset();
    a1.Reset();
    EXPECT_EQ(bridge_->counters().live_adapter_proxies, 0u);
    EXPECT_EQ(f2->EnumAdapters(0, &other), S_OK);
    EXPECT_EQ(bridge_->counters().live_adapter_proxies, 1u);
}

TEST_F(DxgiBridgeTest, ExitDetachesAdapterAndOutputProxies) {
    attach();
    auto f = factory();
    ComPtr<IDXGIAdapter1> a;
    ASSERT_EQ(f->EnumAdapters1(0, &a), S_OK);
    ComPtr<IDXGIAdapter> out_adapter;
    ComPtr<IDXGIOutput> out;
    find_output(f.Get(), out_adapter, out);
    IUnknown* const aid = identity_of(a.Get()).Get();  // Address only (no reference kept).
    // Factory, adapter, and (with a display output) the output's adapter and the output.
    const std::uint32_t expected_shells = 2u + (out != nullptr ? 2u : 0u);

    bridge_->on_guest_process_exit();
    auto c = bridge_->counters();
    EXPECT_EQ(c.live_factory_proxies, 0u);
    EXPECT_EQ(c.live_adapter_proxies, 0u);
    EXPECT_EQ(c.live_output_proxies, 0u);
    EXPECT_EQ(c.detached_proxy_shells, expected_shells);

    // Inert shells: calls fail deterministically, COM identity and Release still work.
    DXGI_ADAPTER_DESC1 d{};
    EXPECT_EQ(a->GetDesc1(&d), DXGI_ERROR_DEVICE_REMOVED);
    ComPtr<IDXGIOutput> o;
    EXPECT_EQ(a->EnumOutputs(0, &o), DXGI_ERROR_DEVICE_REMOVED);
    ComPtr<IDXGIFactory> p;
    EXPECT_EQ(a->GetParent(IID_PPV_ARGS(&p)), DXGI_ERROR_DEVICE_REMOVED);
    EXPECT_EQ(identity_of(a.Get()).Get(), aid);
    if (out != nullptr) {
        DXGI_OUTPUT_DESC od{};
        EXPECT_EQ(out->GetDesc(&od), DXGI_ERROR_DEVICE_REMOVED);
    }

    // After re-attaching, a shell handed to D3D12CreateDevice is refused instead of forwarded.
    windows_->on_guest_process_exit();
    registry_ = std::make_unique<exec::HostImportRegistry>();
    const AbiProviderContext ctx{registry_.get(), &ledger_, process_.get()};
    ASSERT_TRUE(windows_->attach(ctx).has_value());
    ASSERT_TRUE(bridge_->attach(ctx).has_value());
    ComPtr<ID3D12Device> dev;
    EXPECT_EQ(f_.D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), DXGI_ERROR_DEVICE_REMOVED);
    EXPECT_EQ(dev, nullptr);

    a.Reset();
    out.Reset();
    out_adapter.Reset();
    f.Reset();
    EXPECT_EQ(bridge_->counters().detached_proxy_shells, 0u);
}

TEST_F(DxgiBridgeTest, InMemoryCompileDiagnosticsNeverNameAHostPath) {
    attach();
    static const char kBad[] = "float4 main() : SV_Target { return undefined_symbol; }";
    static const char kPreBad[] = "#error pz-preprocess-failure\n";
    const std::string cwd = lower(std::filesystem::current_path().string());
    char null_name[64];
    std::snprintf(null_name, sizeof(null_name), "\\\\guest-package\\shader@0x%016llx",
                  static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(kBad)));
    struct Case {
        const char* name;
        std::string expect;
    };
    const std::vector<Case> cases = {
        {nullptr, null_name},
        {"shaders/bad.hlsl", "\\\\guest-package\\shaders\\bad.hlsl"},
        {"..\\..\\up.hlsl", "\\\\guest-package\\up.hlsl"},
        {"VS", "\\\\guest-package\\vs"},
        {"G:\\pkg\\abs.hlsl", "g:\\pkg\\abs.hlsl"},  // Absolute guest names are unchanged.
    };
    for (const auto& c : cases) {
        const std::string label = c.name != nullptr ? c.name : "(null)";
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errs;
        EXPECT_TRUE(FAILED(f_.D3DCompile(kBad, sizeof(kBad) - 1, c.name, nullptr, nullptr, "main", "ps_5_0", 0, 0,
                                         &code, &errs)))
            << label;
        ASSERT_NE(errs, nullptr) << label;
        const std::string text = lower(std::string(static_cast<const char*>(errs->GetBufferPointer()), errs->GetBufferSize()));
        EXPECT_NE(text.find(c.expect), std::string::npos) << label << ": " << text;
        EXPECT_EQ(text.find(cwd), std::string::npos) << label << ": " << text;
    }

    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errs;
    ASSERT_NE(f_.D3DCompile2, nullptr);
    EXPECT_TRUE(FAILED(f_.D3DCompile2(kBad, sizeof(kBad) - 1, "shaders/two.hlsl", nullptr, nullptr, "main", "ps_5_0", 0,
                                      0, 0, nullptr, 0, &code, &errs)));
    ASSERT_NE(errs, nullptr);
    std::string text = lower(std::string(static_cast<const char*>(errs->GetBufferPointer()), errs->GetBufferSize()));
    EXPECT_NE(text.find("\\\\guest-package\\shaders\\two.hlsl"), std::string::npos) << text;
    EXPECT_EQ(text.find(cwd), std::string::npos) << text;

    ComPtr<ID3DBlob> pre;
    errs.Reset();
    EXPECT_TRUE(FAILED(f_.D3DPreprocess(kPreBad, sizeof(kPreBad) - 1, "shaders/pre.hlsl", nullptr, nullptr, &pre, &errs)));
    ASSERT_NE(errs, nullptr);
    text = lower(std::string(static_cast<const char*>(errs->GetBufferPointer()), errs->GetBufferSize()));
    EXPECT_NE(text.find("\\\\guest-package\\shaders\\pre.hlsl"), std::string::npos) << text;
    EXPECT_EQ(text.find(cwd), std::string::npos) << text;
}

// --- D-3: guest exit inside guest code reached through the bridge (ADR-055), concurrency ----------

// A guest include handler whose Open ends the guest thread (ExitThread, or the last step of
// ExitProcess) from inside the host compiler's callback.
class ExitingInclude final : public ID3DInclude {
public:
    HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR, LPCVOID, LPCVOID*, UINT*) override { exit_guest_thread(7u); }
    HRESULT __stdcall Close(LPCVOID) override { return S_OK; }
};

enum class GuestCompile { FromFile, Compile, Compile2, Preprocess };

// Compiles shaders/main.hlsl (which #includes common/defs.hlsli) through `entry` with `inc`.
// Guest-style: raw pointers only, nothing that needs unwinding.
HRESULT guest_compile(const Fns& f, GuestCompile entry, ID3DInclude* inc) noexcept {
    ID3DBlob* out = nullptr;
    ID3DBlob* errs = nullptr;
    HRESULT hr = E_FAIL;
    switch (entry) {
        case GuestCompile::FromFile:
            hr = f.D3DCompileFromFile(L"shaders/main.hlsl", nullptr, inc, "main", "ps_5_0", 0, 0, &out, &errs);
            break;
        case GuestCompile::Compile:
            hr = f.D3DCompile(kMainHlsl, sizeof(kMainHlsl) - 1, "shaders/main.hlsl", nullptr, inc, "main", "ps_5_0", 0,
                              0, &out, &errs);
            break;
        case GuestCompile::Compile2:
            hr = f.D3DCompile2(kMainHlsl, sizeof(kMainHlsl) - 1, "shaders/main.hlsl", nullptr, inc, "main", "ps_5_0",
                               0, 0, 0, nullptr, 0, &out, &errs);
            break;
        case GuestCompile::Preprocess:
            hr = f.D3DPreprocess(kMainHlsl, sizeof(kMainHlsl) - 1, "shaders/main.hlsl", nullptr, inc, &out, &errs);
            break;
    }
    if (out != nullptr) out->Release();
    if (errs != nullptr) errs->Release();
    return hr;
}

struct IncludeExitRun {
    const Fns* f{nullptr};
    DxgiBridge* bridge{nullptr};
    GuestCompile entry{GuestCompile::FromFile};
    bool call_again_on_the_same_thread{false};
    bool returned{false};
    std::uint32_t held_after_exit{0};
    std::uint32_t held_after_next_call{0};
    HRESULT next_call_hr{E_FAIL};
};

// The guest thread body. The large frame places every frame the exit abandons deeper on the stack
// than any later call from the thread's base frame, as the frame markers require (ADR-055).
__declspec(noinline) void include_exit_body(void* arg) {
    volatile char pad[16384];
    pad[0] = 1;
    pad[sizeof(pad) - 1] = pad[0];
    auto* run = static_cast<IncludeExitRun*>(arg);
    ExitingInclude inc;
    (void)guest_compile(*run->f, run->entry, &inc);
    run->returned = true;  // Not reached: the include handler ends the thread.
}

// Runs on the guest thread's base frame after the exit (GuestThreadHooks::on_finish equivalent).
void include_exit_finish(void* arg, const AnchoredExit&) {
    auto* run = static_cast<IncludeExitRun*>(arg);
    run->held_after_exit = run->bridge->counters().held_references;
    if (run->call_again_on_the_same_thread) {
        CountingInclude inc;
        run->next_call_hr = guest_compile(*run->f, GuestCompile::FromFile, &inc);
        run->held_after_next_call = run->bridge->counters().held_references;
    }
}

TEST_F(DxgiBridgeTest, GuestIncludeThatEndsItsThreadLeavesNoHostReferenceOrLock) {
    const std::uint32_t states_before = DxgiBridge::live_state_objects();
    attach();
    process_->write_file("shaders/main.hlsl", kMainHlsl);

    // 1. D3DCompileFromFile: the source blob the bridge holds across the guest include is released
    //    by the next held call on the same thread (its frame marker shows the frame was abandoned).
    {
        IncludeExitRun run{&f_, bridge_.get(), GuestCompile::FromFile, true};
        AnchoredGuestThread t(&include_exit_body, &run, &include_exit_finish);
        const AnchoredExit how = t.join();
        EXPECT_TRUE(how.exited);
        EXPECT_EQ(how.exit_code, 7u);
        EXPECT_FALSE(run.returned);
        EXPECT_EQ(run.held_after_exit, 1u);
        EXPECT_EQ(run.next_call_hr, S_OK);
        EXPECT_EQ(run.held_after_next_call, 0u);
    }
    auto c = bridge_->counters();
    EXPECT_EQ(c.abandoned_holds_released, 1u);
    EXPECT_EQ(c.held_references, 0u);
    EXPECT_EQ(c.shader_compiles_succeeded, 1u);  // Only the compile that completed is counted.
    EXPECT_EQ(c.shader_compiles_failed, 0u);

    // 2. The thread ends right after the exit: its hold stays until the next held call on any
    //    thread or guest exit (step 5).
    {
        IncludeExitRun run{&f_, bridge_.get(), GuestCompile::FromFile, false};
        AnchoredGuestThread t(&include_exit_body, &run, &include_exit_finish);
        EXPECT_TRUE(t.join().exited);
        EXPECT_FALSE(run.returned);
        EXPECT_EQ(run.held_after_exit, 1u);
    }
    EXPECT_EQ(bridge_->counters().held_references, 1u);

    // 3. The in-memory entry points own nothing across a guest include.
    for (const GuestCompile e : {GuestCompile::Compile, GuestCompile::Compile2, GuestCompile::Preprocess}) {
        IncludeExitRun run{&f_, bridge_.get(), e, false};
        AnchoredGuestThread t(&include_exit_body, &run, &include_exit_finish);
        EXPECT_TRUE(t.join().exited);
        EXPECT_FALSE(run.returned);
        EXPECT_EQ(run.held_after_exit, 1u);  // Still only the hold of step 2.
    }

    // 4. The abandoned compiles left no lock behind: another thread compiles (bounded wait).
    struct Probe {
        Fns f{};
        HANDLE done{nullptr};
        HRESULT hr{E_FAIL};
        int opens{0};
    };
    auto probe = std::make_shared<Probe>();
    probe->f = f_;
    probe->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(probe->done, nullptr);
    std::thread other([probe] {
        CountingInclude inc;
        probe->hr = guest_compile(probe->f, GuestCompile::Compile, &inc);
        probe->opens = inc.opens;
        SetEvent(probe->done);
    });
    const DWORD waited = WaitForSingleObject(probe->done, 30000);
    if (waited == WAIT_OBJECT_0) {
        other.join();
        EXPECT_EQ(probe->hr, S_OK);
        EXPECT_EQ(probe->opens, 1);
    } else {
        other.detach();  // The probe owns everything it touches.
        ADD_FAILURE() << "a compile on another thread blocked after an abandoned compile";
    }

    // 5. Guest exit releases the ended thread's hold; nothing remains held.
    bridge_->on_guest_process_exit();
    c = bridge_->counters();
    EXPECT_EQ(c.held_references, 0u);
    EXPECT_EQ(c.abandoned_holds_released, 2u);

    // 6. Re-attached, a compile with a guest include works and is counted.
    windows_->on_guest_process_exit();
    registry_ = std::make_unique<exec::HostImportRegistry>();
    const AbiProviderContext ctx{registry_.get(), &ledger_, process_.get()};
    ASSERT_TRUE(windows_->attach(ctx).has_value());
    ASSERT_TRUE(bridge_->attach(ctx).has_value());
    CountingInclude inc;
    EXPECT_EQ(guest_compile(f_, GuestCompile::FromFile, &inc), S_OK);
    EXPECT_EQ(inc.opens, 1);
    c = bridge_->counters();
    EXPECT_EQ(c.shader_compiles_succeeded, 1u);
    EXPECT_EQ(c.held_references, 0u);
    EXPECT_EQ(c.abandoned_holds_released, 0u);

    // 7. No abandoned frame kept a bridge state alive.
    detach();
    EXPECT_EQ(DxgiBridge::live_state_objects(), states_before);
    if (waited == WAIT_OBJECT_0) {
        CloseHandle(probe->done);
    }
}

// Forwards to a collector; optionally blocks inside one on_frame_captured until released.
class BlockingSink final : public FrameCaptureSink {
public:
    BlockingSink()
        : entered(CreateEventW(nullptr, TRUE, FALSE, nullptr)), resume(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~BlockingSink() override {
        CloseHandle(entered);
        CloseHandle(resume);
    }
    BlockingSink(const BlockingSink&) = delete;
    BlockingSink& operator=(const BlockingSink&) = delete;

    void on_frame_captured(const FrameCapture& capture) noexcept override {
        inner.on_frame_captured(capture);
        if (block_next.exchange(false)) {
            SetEvent(entered);
            waited = WaitForSingleObject(resume, 10000);
        }
    }
    void on_present_completed(std::uint64_t present_index, std::uint32_t swapchain_id, std::int32_t present_hresult,
                              std::int32_t device_removed_reason) noexcept override {
        inner.on_present_completed(present_index, swapchain_id, present_hresult, device_removed_reason);
    }

    CaptureCollector inner{};
    std::atomic<bool> block_next{false};
    HANDLE entered{nullptr};
    HANDLE resume{nullptr};
    DWORD waited{WAIT_FAILED};
};

TEST_F(DxgiBridgeTest, ResizeBuffersOnAnotherThreadSucceedsWhileTheCaptureSinkRuns) {
    BlockingSink sink;
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {0, 1};
    cfg.capture_sink = &sink;
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 64, 32);
    ASSERT_NE(sc, nullptr);

    // While the presenting thread is inside the sink (the capture already released its back-buffer
    // reference), another thread resizes the swapchain: the host sees only the app's references.
    HRESULT resize_hr = E_FAIL;
    bool entered = false;
    std::thread resizer([&] {
        entered = WaitForSingleObject(sink.entered, 10000) == WAIT_OBJECT_0;
        if (entered) {
            resize_hr = sc->ResizeBuffers(0, 96, 48, DXGI_FORMAT_UNKNOWN, 0);
        }
        SetEvent(sink.resume);
    });
    sink.block_next = true;
    const HRESULT first = clear_and_present(sc.Get(), {1.0f, 0.0f, 0.0f, 1.0f});
    resizer.join();
    EXPECT_EQ(first, S_OK);
    EXPECT_TRUE(entered);
    EXPECT_EQ(sink.waited, static_cast<DWORD>(WAIT_OBJECT_0));
    EXPECT_EQ(resize_hr, S_OK);

    ASSERT_EQ(clear_and_present(sc.Get(), {0.0f, 0.0f, 1.0f, 1.0f}), S_OK);
    const auto caps = sink.inner.captures();
    ASSERT_EQ(caps.size(), 2u);
    EXPECT_EQ(caps[0].width, 64u);
    EXPECT_EQ(caps[0].height, 32u);
    EXPECT_EQ(pixel(caps[0], 63, 31).r, 255);
    EXPECT_EQ(caps[1].width, 96u);
    EXPECT_EQ(caps[1].height, 48u);
    const Rgba last = pixel(caps[1], 95, 47);
    EXPECT_EQ(last.r, 0);
    EXPECT_EQ(last.b, 255);
    const auto c = bridge_->counters();
    EXPECT_EQ(c.captures_delivered, 2u);
    EXPECT_EQ(c.captures_skipped, 0u);
    EXPECT_EQ(c.present_failures, 0u);
}

TEST_F(DxgiBridgeTest, CaptureFollowsResizeBuffers1ToLargerDimensions) {
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {0, 1, 2};
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 16, 8);
    ASSERT_NE(sc, nullptr);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.0f, 1.0f, 0.0f, 1.0f}), S_OK);
    const UINT masks[2] = {1u, 1u};
    IUnknown* const queues[2] = {queue_.Get(), queue_.Get()};
    ASSERT_EQ(sc->ResizeBuffers1(2, 128, 64, DXGI_FORMAT_UNKNOWN, 0, masks, queues), S_OK);
    ASSERT_EQ(clear_and_present(sc.Get(), {0.2f, 0.4f, 0.6f, 1.0f}), S_OK);
    // And back down with ResizeBuffers.
    ASSERT_EQ(sc->ResizeBuffers(0, 8, 4, DXGI_FORMAT_UNKNOWN, 0), S_OK);
    ASSERT_EQ(clear_and_present(sc.Get(), {1.0f, 1.0f, 1.0f, 1.0f}), S_OK);

    const auto caps = captures_.captures();
    ASSERT_EQ(caps.size(), 3u);
    const std::array<std::array<std::uint32_t, 2>, 3> dims = {{{16u, 8u}, {128u, 64u}, {8u, 4u}}};
    const std::array<Rgba, 3> colour = {Rgba{0, 255, 0, 255}, Rgba{51, 102, 153, 255}, Rgba{255, 255, 255, 255}};
    for (std::size_t i = 0; i < caps.size(); ++i) {
        EXPECT_EQ(caps[i].width, dims[i][0]);
        EXPECT_EQ(caps[i].height, dims[i][1]);
        ASSERT_EQ(caps[i].rgba8.size(), static_cast<std::size_t>(dims[i][0]) * dims[i][1] * 4u);
        EXPECT_EQ(caps[i].fnv1a64, fnv1a64(caps[i].rgba8));
        for (const auto& [x, y] : {std::array<std::uint32_t, 2>{0u, 0u}, std::array<std::uint32_t, 2>{dims[i][0] - 1u, dims[i][1] - 1u}}) {
            const Rgba p = pixel(caps[i], x, y);
            EXPECT_EQ(p.r, colour[i].r) << i;
            EXPECT_EQ(p.g, colour[i].g) << i;
            EXPECT_EQ(p.b, colour[i].b) << i;
            EXPECT_EQ(p.a, colour[i].a) << i;
        }
    }
    const auto obs = bridge_->observed_swapchains();
    ASSERT_EQ(obs.size(), 1u);
    EXPECT_EQ(obs[0].presents, 3u);
    EXPECT_EQ(bridge_->counters().captures_skipped, 0u);
}

TEST_F(DxgiBridgeTest, SwapchainKeepsPresentingAndCapturingAfterTheGuestReleasedItsQueue) {
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {0, 1, 2, 3};
    attach(cfg);
    make_device();
    auto f = factory();
    auto sc = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 32, 16);
    ASSERT_NE(sc, nullptr);
    ASSERT_EQ(clear_and_present(sc.Get(), {1.0f, 0.0f, 0.0f, 1.0f}), S_OK);
    ASSERT_EQ(clear_and_present(sc.Get(), {1.0f, 0.0f, 0.0f, 1.0f}), S_OK);

    // The guest drops its queue and device; the swapchain (which references its queue) remains.
    // `alive` is a non-owning harness pointer, valid while the swapchain keeps the queue alive.
    ID3D12CommandQueue* const alive = queue_.Get();
    queue_.Reset();
    device_.Reset();
    EXPECT_EQ(sc->Present(0, 0), S_OK);
    EXPECT_EQ(sc->Present(0, 0), S_OK);
    const auto caps = captures_.captures();
    ASSERT_EQ(caps.size(), 4u);
    for (const auto& cap : caps) {
        EXPECT_EQ(cap.width, 32u);
        EXPECT_EQ(cap.height, 16u);
        EXPECT_EQ(cap.swapchain_id, 1u);
    }
    // (Content of a FLIP_DISCARD buffer presented again without rendering is undefined: unchecked.)
    EXPECT_EQ(pixel(caps[0], 31, 15).r, 255);
    EXPECT_EQ(captures_.completions().size(), 4u);
    auto c = bridge_->counters();
    EXPECT_EQ(c.presents, 4u);
    EXPECT_EQ(c.present_failures, 0u);
    EXPECT_EQ(c.held_references, 0u);

    // Before the final release the presents must have finished (D3D12 rule; the debug layer
    // reports CORRUPTION otherwise, and the bridge does not hide that). The guest has no queue
    // reference left, so the harness waits for the queue to drain.
    {
        ComPtr<ID3D12CommandQueue> q(alive);
        ComPtr<ID3D12Device> d;
        ASSERT_EQ(q->GetDevice(IID_PPV_ARGS(&d)), S_OK);
        ComPtr<ID3D12Fence> fence;
        ASSERT_EQ(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), S_OK);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ASSERT_NE(ev, nullptr);
        ASSERT_EQ(q->Signal(fence.Get(), 1), S_OK);
        if (fence->GetCompletedValue() < 1) {
            ASSERT_EQ(fence->SetEventOnCompletion(1, ev), S_OK);
            EXPECT_EQ(WaitForSingleObject(ev, 10000), static_cast<DWORD>(WAIT_OBJECT_0));
        }
        CloseHandle(ev);
    }
    // Releasing the swapchain last releases the queue (and device) with it.
    sc.Reset();
    c = bridge_->counters();
    EXPECT_EQ(c.live_swapchain_proxies, 0u);
    const auto snap = bridge_->info_queue_snapshot();
    EXPECT_EQ(snap.corruption, 0u) << (snap.first_errors.empty() ? std::string() : snap.first_errors.front());
    EXPECT_EQ(snap.error, 0u) << (snap.first_errors.empty() ? std::string() : snap.first_errors.front());

    // A new device and queue work normally afterwards.
    make_device();
    auto again = swapchain(f.Get(), guest_window(), DXGI_FORMAT_R8G8B8A8_UNORM, 32, 16);
    ASSERT_NE(again, nullptr);
    EXPECT_EQ(clear_and_present(again.Get(), {0.0f, 1.0f, 0.0f, 1.0f}), S_OK);
    EXPECT_EQ(bridge_->counters().command_queues_seen, 2u);
}

TEST_F(DxgiBridgeTest, TwoSwapchainsOnTwoWindowsAreCapturedIndependently) {
    DxgiBridgeConfig cfg{};
    cfg.capture.present_indices = {0, 1, 2, 3};
    attach(cfg);
    make_device();
    auto f = factory();
    HWND w1 = guest_window();
    HWND w2 = guest_window();
    ASSERT_NE(w1, nullptr);
    ASSERT_NE(w2, nullptr);
    auto a = swapchain(f.Get(), w1, DXGI_FORMAT_R8G8B8A8_UNORM, 32, 16);
    auto b = swapchain(f.Get(), w2, DXGI_FORMAT_B8G8R8A8_UNORM, 48, 24);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    HWND ha = nullptr;
    HWND hb = nullptr;
    ComPtr<IDXGISwapChain1> a1;
    ComPtr<IDXGISwapChain1> b1;
    ASSERT_EQ(a.As(&a1), S_OK);
    ASSERT_EQ(b.As(&b1), S_OK);
    ASSERT_EQ(a1->GetHwnd(&ha), S_OK);
    ASSERT_EQ(b1->GetHwnd(&hb), S_OK);
    EXPECT_EQ(ha, w1);
    EXPECT_EQ(hb, w2);

    ASSERT_EQ(clear_and_present(a.Get(), {1.0f, 0.0f, 0.0f, 1.0f}), S_OK);  // 0
    ASSERT_EQ(clear_and_present(b.Get(), {0.0f, 1.0f, 0.0f, 1.0f}), S_OK);  // 1
    ASSERT_EQ(clear_and_present(a.Get(), {0.0f, 0.0f, 1.0f, 1.0f}), S_OK);  // 2
    ASSERT_EQ(clear_and_present(b.Get(), {1.0f, 1.0f, 1.0f, 1.0f}), S_OK);  // 3
    const auto caps = captures_.captures();
    ASSERT_EQ(caps.size(), 4u);
    const std::array<std::uint32_t, 4> ids = {1u, 2u, 1u, 2u};
    const std::array<Rgba, 4> colour = {Rgba{255, 0, 0, 255}, Rgba{0, 255, 0, 255}, Rgba{0, 0, 255, 255},
                                        Rgba{255, 255, 255, 255}};
    for (std::size_t i = 0; i < caps.size(); ++i) {
        EXPECT_EQ(caps[i].present_index, i);
        EXPECT_EQ(caps[i].swapchain_id, ids[i]);
        EXPECT_EQ(caps[i].width, ids[i] == 1u ? 32u : 48u);
        EXPECT_EQ(caps[i].height, ids[i] == 1u ? 16u : 24u);
        EXPECT_EQ(caps[i].dxgi_format, static_cast<std::uint32_t>(ids[i] == 1u ? DXGI_FORMAT_R8G8B8A8_UNORM
                                                                                : DXGI_FORMAT_B8G8R8A8_UNORM));
        const Rgba p = pixel(caps[i], caps[i].width - 1u, caps[i].height - 1u);
        EXPECT_EQ(p.r, colour[i].r) << i;
        EXPECT_EQ(p.g, colour[i].g) << i;
        EXPECT_EQ(p.b, colour[i].b) << i;
    }
    const auto obs = bridge_->observed_swapchains();
    ASSERT_EQ(obs.size(), 2u);
    EXPECT_EQ(obs[0].id, 1u);
    EXPECT_EQ(obs[1].id, 2u);
    EXPECT_EQ(obs[0].presents, 2u);
    EXPECT_EQ(obs[1].presents, 2u);
    EXPECT_TRUE(obs[0].window_provider_owned);
    EXPECT_TRUE(obs[1].window_provider_owned);

    // Releasing one swapchain leaves the other presenting.
    a.Reset();
    a1.Reset();
    EXPECT_EQ(bridge_->counters().live_swapchain_proxies, 1u);
    EXPECT_EQ(clear_and_present(b.Get(), {0.0f, 0.0f, 0.0f, 1.0f}), S_OK);
    EXPECT_EQ(bridge_->observed_swapchains()[1].presents, 3u);
}

TEST_F(DxgiBridgeTest, DevicesBeyondMaxDevicesAreCreatedButNotObserved) {
    DxgiBridgeConfig cfg{};
    cfg.max_devices = 1;
    attach(cfg);
    auto f = factory();
    ComPtr<IDXGIFactory4> f4;
    ASSERT_EQ(f.As(&f4), S_OK);
    make_device();  // Default adapter (null).
    ComPtr<IDXGIAdapter1> warp;
    ASSERT_EQ(f4->EnumWarpAdapter(IID_PPV_ARGS(&warp)), S_OK);
    ComPtr<ID3D12Device> warp_device;
    const std::uint64_t seq = last_diag_sequence();
    ASSERT_EQ(f_.D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&warp_device)), S_OK);
    ASSERT_NE(warp_device, nullptr);
    const auto c = bridge_->counters();
    EXPECT_EQ(c.devices_created, 2u);
    EXPECT_EQ(c.device_create_failures, 0u);
    EXPECT_EQ(c.observation_records_dropped, 1u);
    EXPECT_EQ(bridge_->observed_devices().size(), 1u);
    if (bridge_->observed_devices()[0].info_queue_available &&
        !same_luid(warp_device->GetAdapterLuid(), device_->GetAdapterLuid())) {
        EXPECT_GE(diags_since(seq, "beyond max_devices"), 1u);
    }
}

TEST_F(DxgiBridgeTest, ADeviceCreatedAgainIsObservedOnceSoMessagesAreCountedOnce) {
    if (!debug_layer_available()) {
        GTEST_SKIP() << "D3D12 debug layer (Graphics Tools) not installed";
    }
    DxgiBridgeConfig cfg{};
    cfg.enable_debug_layer = true;
    attach(cfg);
    make_device();
    auto invalid_call = [&] {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 0;  // Invalid.
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> bad;
        EXPECT_TRUE(FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&bad))));
    };
    const std::uint64_t e0 = bridge_->info_queue_snapshot().error;
    invalid_call();
    const std::uint64_t once = bridge_->info_queue_snapshot().error - e0;
    ASSERT_GE(once, 1u);

    // D3D12 hands out the existing device for the same adapter.
    ComPtr<ID3D12Device> again;
    ASSERT_EQ(f_.D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&again)), S_OK);
    ComPtr<ID3D12Device> third;
    ASSERT_EQ(f_.D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&third)), S_OK);
    RecordProperty("same_device_object", identity_of(again.Get()).Get() == identity_of(device_.Get()).Get() ? 1 : 0);
    const std::uint64_t e1 = bridge_->info_queue_snapshot().error;
    invalid_call();
    EXPECT_EQ(bridge_->info_queue_snapshot().error - e1, once);

    const auto devices = bridge_->observed_devices();
    ASSERT_EQ(devices.size(), 3u);
    for (const auto& d : devices) {
        EXPECT_TRUE(d.info_queue_available);
    }
    EXPECT_EQ(bridge_->counters().devices_created, 3u);
}

}  // namespace
}  // namespace pz::abi::test
