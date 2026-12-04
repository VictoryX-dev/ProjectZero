// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/d3d12_device.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pz/memory/os_memory_interface.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

// Windows SDK 10.0.22621.0 predates D3D12_FEATURE_D3D12_OPTIONS16 (45) and
// D3D12_HEAP_TYPE_GPU_UPLOAD (5). Define the documented ABI structures locally.
struct D3d12FeatureDataOptions16Compat {
    BOOL DynamicDepthBiasSupported{FALSE};
    BOOL GPUUploadHeapSupported{FALSE};
};

constexpr auto kD3d12FeatureOptions16 = static_cast<D3D12_FEATURE>(45);

[[nodiscard]] std::string wide_to_utf8(const wchar_t* wstr) noexcept {
    if (wstr == nullptr || wstr[0] == L'\0') {
        return {};
    }
    try {
        const int needed = WideCharToMultiByte(
            CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
        if (needed <= 1) {
            return {};
        }
        std::string out(static_cast<std::size_t>(needed - 1), '\0');
        (void)WideCharToMultiByte(
            CP_UTF8, 0, wstr, -1, out.data(), needed - 1, nullptr, nullptr);
        return out;
    } catch (...) {
        return {};
    }
}

[[nodiscard]] AdapterCapabilities probe_adapter_capabilities(
    IDXGIAdapter1* adapter,
    ID3D12Device* device) noexcept {
    AdapterCapabilities caps{};
    if (adapter != nullptr) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            caps.adapter_name = wide_to_utf8(desc.Description);
            caps.vendor_id = desc.VendorId;
            caps.device_id = desc.DeviceId;
            caps.subsys_id = desc.SubSysId;
            caps.revision = desc.Revision;
            caps.dedicated_vram_bytes = static_cast<std::uint64_t>(desc.DedicatedVideoMemory);
            caps.shared_system_bytes = static_cast<std::uint64_t>(desc.SharedSystemMemory);
            caps.is_software_adapter = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        }
    }

    if (device == nullptr) {
        return caps;
    }

    // Max feature level
    constexpr std::array<D3D_FEATURE_LEVEL, 5> kLevels{
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_2,
    };
    D3D12_FEATURE_DATA_FEATURE_LEVELS fl_data{};
    fl_data.NumFeatureLevels = static_cast<UINT>(kLevels.size());
    fl_data.pFeatureLevelsRequested = kLevels.data();
    if (SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_FEATURE_LEVELS, &fl_data, sizeof(fl_data)))) {
        caps.max_feature_level = static_cast<std::uint32_t>(fl_data.MaxSupportedFeatureLevel);
    }

    // Max shader model (probe descending so older runtimes returning E_INVALIDARG degrade cleanly)
    constexpr std::array<std::uint32_t, 8> kShaderModels{
        0x67u, 0x66u, 0x65u, 0x64u, 0x63u, 0x62u, 0x61u, 0x60u,
    };
    for (const std::uint32_t sm : kShaderModels) {
        D3D12_FEATURE_DATA_SHADER_MODEL sm_data{};
        sm_data.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(sm);
        if (SUCCEEDED(device->CheckFeatureSupport(
                D3D12_FEATURE_SHADER_MODEL, &sm_data, sizeof(sm_data)))) {
            caps.max_shader_model = static_cast<std::uint32_t>(sm_data.HighestShaderModel);
            break;
        }
    }

    // GPU VA support
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT va_data{};
    if (SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &va_data, sizeof(va_data)))) {
        caps.max_gpu_va_bits_per_resource = va_data.MaxGPUVirtualAddressBitsPerResource;
        caps.max_gpu_va_bits_per_process = va_data.MaxGPUVirtualAddressBitsPerProcess;
    }

    // Architecture / UMA
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
    arch.NodeIndex = 0;
    if (SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)))) {
        caps.is_uma = (arch.UMA == TRUE);
        caps.is_cache_coherent_uma = (arch.CacheCoherentUMA == TRUE);
    }

    // Options (ResourceBindingTier, ResourceHeapTier, TiledResourcesTier)
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    if (SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)))) {
        caps.resource_binding_tier = static_cast<std::uint32_t>(opts.ResourceBindingTier);
        caps.resource_heap_tier = static_cast<std::uint32_t>(opts.ResourceHeapTier);
        caps.tiled_resources_tier = static_cast<std::uint32_t>(opts.TiledResourcesTier);
    }

    // Options5 (RaytracingTier: 0 = None, 10 = Tier_1_0, 11 = Tier_1_1)
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    if (SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5)))) {
        caps.raytracing_tier = static_cast<std::uint32_t>(opts5.RaytracingTier);
    }

    // Options6 (VariableShadingRateTier & ShadingRateImageTileSize)
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 opts6{};
    if (SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS6, &opts6, sizeof(opts6)))) {
        caps.variable_shading_rate_tier =
            static_cast<std::uint32_t>(opts6.VariableShadingRateTier);
        caps.shading_rate_image_tile_size = opts6.ShadingRateImageTileSize;
    }

    // Options7 (MeshShaderTier: 0/10, SamplerFeedbackTier: 0/90/100)
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 opts7{};
    if (SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS7, &opts7, sizeof(opts7)))) {
        caps.mesh_shader_tier = static_cast<std::uint32_t>(opts7.MeshShaderTier);
        caps.sampler_feedback_tier = static_cast<std::uint32_t>(opts7.SamplerFeedbackTier);
    }

    // Options12 (Enhanced Barriers)
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 opts12{};
    if (SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS12, &opts12, sizeof(opts12)))) {
        caps.enhanced_barriers_supported = (opts12.EnhancedBarriersSupported == TRUE);
    }

    // Options16 (GPUUploadHeapSupported — dynamic ABI probe for SDK 10.0.22621.0 compatibility)
    D3d12FeatureDataOptions16Compat opts16{};
    if (SUCCEEDED(device->CheckFeatureSupport(
            kD3d12FeatureOptions16, &opts16, sizeof(opts16)))) {
        caps.gpu_upload_heap_supported = (opts16.GPUUploadHeapSupported == TRUE);
    }

    // Probe ReBAR / CPU-visible L1 custom write-combined heap on discrete GPUs.
    if (!caps.is_uma) {
        D3D12_HEAP_DESC test_heap{};
        test_heap.SizeInBytes = 64ULL * 1024ULL;
        test_heap.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
        test_heap.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
        test_heap.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L1;
        test_heap.Properties.CreationNodeMask = 1;
        test_heap.Properties.VisibleNodeMask = 1;
        test_heap.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        test_heap.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;

        ComPtr<ID3D12Heap> probe_heap{};
        if (SUCCEEDED(device->CreateHeap(&test_heap, IID_PPV_ARGS(&probe_heap)))) {
            caps.rebar_custom_l1_cpu_visible = true;
            probe_heap.Reset();
        }
    }

    return caps;
}

[[nodiscard]] const char* breadcrumb_op_name(D3D12_AUTO_BREADCRUMB_OP op) noexcept {
    switch (op) {
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED:
            return "DrawInstanced";
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED:
            return "DrawIndexedInstanced";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCH:
            return "Dispatch";
        case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION:
            return "CopyBufferRegion";
        case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION:
            return "CopyTextureRegion";
        case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE:
            return "CopyResource";
        case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER:
            return "ResourceBarrier";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW:
            return "ClearRenderTargetView";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW:
            return "ClearDepthStencilView";
        default:
            return "D3D12Op";
    }
}

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct D3d12DeviceContext::Impl {
    // Level 0.3 lock (ADR-023): protects device-loss report extraction and info queue reads.
    mutable memory::ContentionMutex lifecycle_mutex_{};

    ComPtr<IDXGIFactory6> factory{};
    ComPtr<IDXGIAdapter3> adapter{};
    ComPtr<ID3D12Device> device{};
    ComPtr<ID3D12Device2> device2{};
    ComPtr<ID3D12Device5> device5{};
    ComPtr<ID3D12Device8> device8{};
    ComPtr<ID3D12DebugDevice> debug_device{};
    ComPtr<ID3D12InfoQueue> info_queue{};

    AdapterCapabilities caps{};
    bool debug_layer_active{false};
    bool gbv_active{false};
    bool dred_active{false};

    std::atomic<bool> device_lost{false};
    std::atomic<std::uint32_t> device_lost_reason{0};
    mutable std::uint64_t cumulative_drained_errors{0};

    ~Impl() noexcept {
        // Release in clean reverse dependency order.
        info_queue.Reset();
        debug_device.Reset();
        device8.Reset();
        device5.Reset();
        device2.Reset();
        device.Reset();
        adapter.Reset();
        factory.Reset();
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void D3d12DeviceContext::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

D3d12DeviceContext::D3d12DeviceContext(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

D3d12DeviceContext::~D3d12DeviceContext() noexcept = default;

core::Result<std::vector<AdapterCapabilities>> D3d12DeviceContext::enumerate_adapters() noexcept {
    ComPtr<IDXGIFactory6> factory{};
    const HRESULT fhr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(fhr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateDXGIFactory2 failed during adapter enumeration",
            static_cast<std::uint32_t>(fhr)));
    }

    std::vector<AdapterCapabilities> result{};
    try {
        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> adapter{};
            const HRESULT ahr = factory->EnumAdapterByGpuPreference(
                idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
            if (ahr == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(ahr)) {
                break;
            }

            ComPtr<ID3D12Device> probe_dev{};
            const HRESULT dhr = D3D12CreateDevice(
                adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&probe_dev));
            if (FAILED(dhr)) {
                (void)D3D12CreateDevice(
                    adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&probe_dev));
            }
            result.push_back(probe_adapter_capabilities(adapter.Get(), probe_dev.Get()));
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate adapter list"));
    }

    return result;
}

core::Result<std::unique_ptr<D3d12DeviceContext>> D3d12DeviceContext::create(
    const D3d12DeviceConfig& cfg) noexcept {
    std::unique_ptr<Impl, ImplDeleter> impl(new (std::nothrow) Impl{});
    if (!impl) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate D3d12DeviceContext::Impl"));
    }

    // 1. Enable D3D12 Debug Layer / GBV BEFORE creating DXGI factory or device.
    if (cfg.enable_debug_layer || cfg.enable_gpu_based_validation) {
        ComPtr<ID3D12Debug> debug0{};
        const HRESULT dhr = D3D12GetDebugInterface(IID_PPV_ARGS(&debug0));
        if (FAILED(dhr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "D3D12 Debug Layer requested but D3D12GetDebugInterface failed",
                static_cast<std::uint32_t>(dhr)));
        }
        debug0->EnableDebugLayer();
        impl->debug_layer_active = true;

        if (cfg.enable_gpu_based_validation) {
            ComPtr<ID3D12Debug1> debug1{};
            const HRESULT gbv_hr = debug0.As(&debug1);
            if (FAILED(gbv_hr)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::UnsupportedFeature,
                    "GPU-Based Validation requested but ID3D12Debug1 is unavailable",
                    static_cast<std::uint32_t>(gbv_hr)));
            }
            debug1->SetEnableGPUBasedValidation(TRUE);
            debug1->SetEnableSynchronizedCommandQueueValidation(TRUE);
            impl->gbv_active = true;
        }
    }

    // 2. Enable DRED BEFORE device creation so auto-breadcrumbs & page-fault data are captured.
    if (cfg.enable_dred) {
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> dred1{};
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred1)))) {
            dred1->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred1->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            impl->dred_active = true;
        } else {
            ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred0{};
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred0)))) {
                dred0->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred0->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                impl->dred_active = true;
            }
        }
    }

    // 3. Create DXGI Factory.
    const UINT factory_flags = impl->debug_layer_active ? DXGI_CREATE_FACTORY_DEBUG : 0u;
    const HRESULT fhr = CreateDXGIFactory2(factory_flags, IID_PPV_ARGS(&impl->factory));
    if (FAILED(fhr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateDXGIFactory2 failed",
            static_cast<std::uint32_t>(fhr)));
    }

    // 4. Vendor-neutral high-performance adapter selection.
    ComPtr<IDXGIAdapter1> chosen_adapter{};
    ComPtr<ID3D12Device> created_device{};
    HRESULT last_device_hr = DXGI_ERROR_NOT_FOUND;

    if (cfg.preferred_adapter_index != (std::numeric_limits<std::uint32_t>::max)()) {
        const HRESULT ahr = impl->factory->EnumAdapterByGpuPreference(
            cfg.preferred_adapter_index,
            DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
            IID_PPV_ARGS(&chosen_adapter));
        if (FAILED(ahr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "preferred_adapter_index not found",
                static_cast<std::uint32_t>(ahr)));
        }
        DXGI_ADAPTER_DESC1 desc{};
        (void)chosen_adapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 && !cfg.allow_software_warp_fallback) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "preferred adapter is software WARP and allow_software_warp_fallback is false"));
        }
        last_device_hr = D3D12CreateDevice(
            chosen_adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&created_device));
        if (FAILED(last_device_hr)) {
            last_device_hr = D3D12CreateDevice(
                chosen_adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&created_device));
        }
    } else {
        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> candidate{};
            const HRESULT ahr = impl->factory->EnumAdapterByGpuPreference(
                idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate));
            if (ahr == DXGI_ERROR_NOT_FOUND || FAILED(ahr)) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(candidate->GetDesc1(&desc))) {
                continue;
            }
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
                continue;
            }
            ComPtr<ID3D12Device> dev{};
            HRESULT dhr = D3D12CreateDevice(
                candidate.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
            if (FAILED(dhr)) {
                dhr = D3D12CreateDevice(
                    candidate.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
            }
            if (SUCCEEDED(dhr)) {
                chosen_adapter = std::move(candidate);
                created_device = std::move(dev);
                last_device_hr = S_OK;
                break;
            }
            last_device_hr = dhr;
        }

        if (!created_device && cfg.allow_software_warp_fallback) {
            ComPtr<IDXGIAdapter1> warp{};
            if (SUCCEEDED(impl->factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
                last_device_hr = D3D12CreateDevice(
                    warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&created_device));
                if (SUCCEEDED(last_device_hr)) {
                    chosen_adapter = std::move(warp);
                }
            }
        }
    }

    if (!created_device || !chosen_adapter) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "D3D12CreateDevice failed on all eligible adapters",
            static_cast<std::uint32_t>(last_device_hr)));
    }

    const HRESULT a3hr = chosen_adapter.As(&impl->adapter);
    if (FAILED(a3hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "failed to query IDXGIAdapter3 on selected adapter",
            static_cast<std::uint32_t>(a3hr)));
    }
    impl->device = std::move(created_device);
    (void)impl->device.As(&impl->device2);
    (void)impl->device.As(&impl->device5);
    (void)impl->device.As(&impl->device8);
    impl->caps = probe_adapter_capabilities(chosen_adapter.Get(), impl->device.Get());

    // 5. Attach ID3D12InfoQueue & ID3D12DebugDevice when Debug Layer is active.
    if (impl->debug_layer_active) {
        (void)impl->device.As(&impl->debug_device);
        if (SUCCEEDED(impl->device.As(&impl->info_queue))) {
            (void)impl->info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
            (void)impl->info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE);
            (void)impl->info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, FALSE);
            impl->info_queue->ClearStoredMessages();
        }
    }

    try {
        return std::unique_ptr<D3d12DeviceContext>(new D3d12DeviceContext(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate D3d12DeviceContext"));
    }
}

const AdapterCapabilities& D3d12DeviceContext::capabilities() const noexcept {
    return impl_->caps;
}

core::Result<DxgiMemoryBudgetInfo> D3d12DeviceContext::query_dxgi_memory_budget() const noexcept {
    if (!impl_ || !impl_->adapter) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "D3D12 adapter is not initialized"));
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO local_info{};
    const HRESULT lhr = impl_->adapter->QueryVideoMemoryInfo(
        0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local_info);
    if (FAILED(lhr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "QueryVideoMemoryInfo(LOCAL) failed",
            static_cast<std::uint32_t>(lhr)));
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO non_local_info{};
    const HRESULT nlhr = impl_->adapter->QueryVideoMemoryInfo(
        0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &non_local_info);
    if (FAILED(nlhr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "QueryVideoMemoryInfo(NON_LOCAL) failed",
            static_cast<std::uint32_t>(nlhr)));
    }

    return DxgiMemoryBudgetInfo{
        .local_budget_bytes = static_cast<std::uint64_t>(local_info.Budget),
        .local_current_usage_bytes = static_cast<std::uint64_t>(local_info.CurrentUsage),
        .non_local_budget_bytes = static_cast<std::uint64_t>(non_local_info.Budget),
        .non_local_current_usage_bytes = static_cast<std::uint64_t>(non_local_info.CurrentUsage),
    };
}

DeviceLossReport D3d12DeviceContext::check_device_health() noexcept {
    DeviceLossReport report{};
    if (!impl_ || !impl_->device) {
        report.device_lost = true;
        return report;
    }

    std::unique_lock lock{impl_->lifecycle_mutex_};
    const HRESULT reason = impl_->device->GetDeviceRemovedReason();
    if (reason == S_OK && !impl_->device_lost.load(std::memory_order_acquire)) {
        report.device_lost = false;
        return report;
    }

    const std::uint32_t hr_code =
        (reason != S_OK)
            ? static_cast<std::uint32_t>(reason)
            : impl_->device_lost_reason.load(std::memory_order_acquire);

    impl_->device_lost.store(true, std::memory_order_release);
    impl_->device_lost_reason.store(hr_code, std::memory_order_release);

    report.device_lost = true;
    report.removed_reason_hresult = hr_code;

    // Attempt DRED 1.1+ diagnostics extraction when device is removed.
    ComPtr<ID3D12DeviceRemovedExtendedData1> dred{};
    if (SUCCEEDED(impl_->device.As(&dred))) {
        D3D12_DRED_PAGE_FAULT_OUTPUT1 pf_out{};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&pf_out))) {
            report.page_fault_gpu_va = static_cast<std::uint64_t>(pf_out.PageFaultVA);
        }

        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bc_out{};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&bc_out))) {
            try {
                for (const D3D12_AUTO_BREADCRUMB_NODE1* node = bc_out.pHeadAutoBreadcrumbNode;
                     node != nullptr;
                     node = node->pNext) {
                    const UINT completed =
                        (node->pLastBreadcrumbValue != nullptr) ? *node->pLastBreadcrumbValue : 0u;
                    std::string entry = "CmdList=";
                    entry += (node->pCommandListDebugNameA != nullptr)
                                 ? std::string(node->pCommandListDebugNameA)
                                 : std::string("<unnamed>");
                    entry += " completed=" + std::to_string(completed) + "/" +
                             std::to_string(node->BreadcrumbCount);
                    if (node->pCommandHistory != nullptr && completed < node->BreadcrumbCount) {
                        entry += " next_op=";
                        entry += breadcrumb_op_name(node->pCommandHistory[completed]);
                    }
                    report.dred_breadcrumbs.push_back(std::move(entry));
                }
            } catch (...) {
                // Keep partial diagnostics safely without throwing from noexcept.
            }
        }
    }

    return report;
}

bool D3d12DeviceContext::is_device_lost() const noexcept {
    return impl_ != nullptr && impl_->device_lost.load(std::memory_order_acquire);
}

void D3d12DeviceContext::mark_device_lost(std::uint32_t reason_hresult) noexcept {
    if (!impl_) {
        return;
    }
    impl_->device_lost_reason.store(reason_hresult, std::memory_order_release);
    impl_->device_lost.store(true, std::memory_order_release);
}

bool D3d12DeviceContext::debug_layer_active() const noexcept {
    return impl_ != nullptr && impl_->debug_layer_active;
}

bool D3d12DeviceContext::gbv_active() const noexcept {
    return impl_ != nullptr && impl_->gbv_active;
}

bool D3d12DeviceContext::dred_active() const noexcept {
    return impl_ != nullptr && impl_->dred_active;
}

std::uint64_t D3d12DeviceContext::info_queue_error_count() const noexcept {
    if (!impl_ || !impl_->info_queue) {
        return 0;
    }
    std::unique_lock lock{impl_->lifecycle_mutex_};
    std::uint64_t current_errors = 0;
    const UINT64 count = impl_->info_queue->GetNumStoredMessagesAllowedByRetrievalFilter();
    std::vector<std::byte> storage{};
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T msg_len = 0;
        if (FAILED(impl_->info_queue->GetMessage(i, nullptr, &msg_len)) || msg_len == 0) {
            continue;
        }
        try {
            storage.resize(msg_len);
        } catch (...) {
            break;
        }
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (SUCCEEDED(impl_->info_queue->GetMessage(i, msg, &msg_len))) {
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                ++current_errors;
            }
        }
    }
    return impl_->cumulative_drained_errors + current_errors;
}

std::vector<std::string> D3d12DeviceContext::drain_info_queue_messages() noexcept {
    std::vector<std::string> out{};
    if (!impl_ || !impl_->info_queue) {
        return out;
    }
    std::unique_lock lock{impl_->lifecycle_mutex_};
    const UINT64 count = impl_->info_queue->GetNumStoredMessagesAllowedByRetrievalFilter();
    std::vector<std::byte> storage{};
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T msg_len = 0;
        if (FAILED(impl_->info_queue->GetMessage(i, nullptr, &msg_len)) || msg_len == 0) {
            continue;
        }
        try {
            storage.resize(msg_len);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(impl_->info_queue->GetMessage(i, msg, &msg_len))) {
                if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                    msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                    ++impl_->cumulative_drained_errors;
                }
                if (msg->pDescription != nullptr) {
                    out.emplace_back(msg->pDescription);
                }
            }
        } catch (...) {
            break;
        }
    }
    impl_->info_queue->ClearStoredMessages();
    return out;
}

std::uint64_t D3d12DeviceContext::report_live_device_objects_summary() const noexcept {
    if (!impl_ || !impl_->debug_device) {
        return 0;
    }
    std::unique_lock lock{impl_->lifecycle_mutex_};
    const UINT64 before_count =
        impl_->info_queue ? impl_->info_queue->GetNumStoredMessagesAllowedByRetrievalFilter() : 0u;

    (void)impl_->debug_device->ReportLiveDeviceObjects(
        D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL);

    if (!impl_->info_queue) {
        return 0;
    }

    const UINT64 after_count = impl_->info_queue->GetNumStoredMessagesAllowedByRetrievalFilter();
    std::uint64_t leaked_children = 0;
    std::vector<std::byte> storage{};
    for (UINT64 i = before_count; i < after_count; ++i) {
        SIZE_T msg_len = 0;
        if (FAILED(impl_->info_queue->GetMessage(i, nullptr, &msg_len)) || msg_len == 0) {
            continue;
        }
        try {
            storage.resize(msg_len);
        } catch (...) {
            break;
        }
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (SUCCEEDED(impl_->info_queue->GetMessage(i, msg, &msg_len)) &&
            msg->pDescription != nullptr) {
            const std::string_view text{msg->pDescription};
            const bool is_live_line = (text.find("Live ID3D12") != std::string_view::npos);
            const bool is_root_device = (text.find("Live ID3D12Device ") != std::string_view::npos);
            const bool zero_ext_ref = (text.find("Refcount: 0") != std::string_view::npos);
            if (is_live_line && !is_root_device && !zero_ext_ref) {
                ++leaked_children;
            }
        }
    }
    return leaked_children;
}

ID3D12Device* D3d12DeviceContext::native_device() const noexcept {
    return impl_ ? impl_->device.Get() : nullptr;
}

ID3D12Device2* D3d12DeviceContext::native_device2() const noexcept {
    return impl_ ? impl_->device2.Get() : nullptr;
}

ID3D12Device5* D3d12DeviceContext::native_device5() const noexcept {
    return impl_ ? impl_->device5.Get() : nullptr;
}

ID3D12Device8* D3d12DeviceContext::native_device8() const noexcept {
    return impl_ ? impl_->device8.Get() : nullptr;
}

IDXGIAdapter3* D3d12DeviceContext::native_adapter() const noexcept {
    return impl_ ? impl_->adapter.Get() : nullptr;
}

}  // namespace pz::graphics
