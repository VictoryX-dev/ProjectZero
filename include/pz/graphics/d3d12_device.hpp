// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/graphics_types.hpp"

namespace pz::graphics {

struct D3d12DeviceConfig {
    bool enable_debug_layer{false};
    bool enable_gpu_based_validation{false};
    bool enable_dred{false};
    bool allow_software_warp_fallback{false};
    std::uint32_t preferred_adapter_index{(std::numeric_limits<std::uint32_t>::max)()};
};

class D3d12DeviceContext {
public:
    [[nodiscard]] static core::Result<std::vector<AdapterCapabilities>>
    enumerate_adapters() noexcept;

    [[nodiscard]] static core::Result<std::unique_ptr<D3d12DeviceContext>> create(
        const D3d12DeviceConfig& cfg = {}) noexcept;

    ~D3d12DeviceContext() noexcept;

    D3d12DeviceContext(const D3d12DeviceContext&) = delete;
    D3d12DeviceContext& operator=(const D3d12DeviceContext&) = delete;

    [[nodiscard]] const AdapterCapabilities& capabilities() const noexcept;

    [[nodiscard]] core::Result<DxgiMemoryBudgetInfo> query_dxgi_memory_budget() const noexcept;

    [[nodiscard]] DeviceLossReport check_device_health() noexcept;
    [[nodiscard]] bool is_device_lost() const noexcept;
    void mark_device_lost(std::uint32_t reason_hresult) noexcept;

    [[nodiscard]] bool debug_layer_active() const noexcept;
    [[nodiscard]] bool gbv_active() const noexcept;
    [[nodiscard]] bool dred_active() const noexcept;

    [[nodiscard]] std::uint64_t info_queue_error_count() const noexcept;
    [[nodiscard]] std::vector<std::string> drain_info_queue_messages() noexcept;

    // Returns the count of leaked live child D3D12 objects (excluding ID3D12Device itself)
    // when the debug layer is enabled; returns 0 when clean or debug layer is disabled.
    [[nodiscard]] std::uint64_t report_live_device_objects_summary() const noexcept;

    [[nodiscard]] ID3D12Device* native_device() const noexcept;
    [[nodiscard]] ID3D12Device2* native_device2() const noexcept;
    [[nodiscard]] ID3D12Device5* native_device5() const noexcept;
    [[nodiscard]] ID3D12Device8* native_device8() const noexcept;
    [[nodiscard]] IDXGIAdapter3* native_adapter() const noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit D3d12DeviceContext(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
