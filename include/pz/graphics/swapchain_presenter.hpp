// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/graphics_types.hpp"

struct IDXGISwapChain3;

namespace pz::graphics {

struct SwapchainConfig {
    std::uint32_t width{1280};
    std::uint32_t height{720};
    std::uint32_t buffer_count{3};        // 2 or 3 (DXGI_SWAP_EFFECT_FLIP_DISCARD)
    std::uint32_t max_frame_latency{2};   // 1..3 (SetMaximumFrameLatency)
    std::uint32_t dxgi_format{28};        // DXGI_FORMAT_R8G8B8A8_UNORM = 28
    bool vsync{true};
    bool allow_tearing{true};             // Capability-gated DXGI_PRESENT_ALLOW_TEARING
    bool create_visible_window{false};    // Uses SW_SHOWNOACTIVATE (never exclusive fullscreen)
    bool headless_offscreen_fallback{false};  // Explicit opt-in only for headless tests
    void* external_hwnd{nullptr};         // Optional caller-provided HWND
    std::string window_title{"Project Zero v0.6.0 — Synthetic D3D12 Workload"};
};

struct BackBufferTarget {
    std::uint32_t buffer_index{0};
    ID3D12Resource* resource{nullptr};
    CpuDescriptorHandle rtv_handle{};
    std::uint32_t width{0};
    std::uint32_t height{0};
    bool is_headless_offscreen{false};
};

// Distinct presentation timing telemetry (ADR-030):
// (a) GPU render completion is tracked via Direct queue fence/timestamps,
// (b) present_call_ns tracks CPU IDXGISwapChain3::Present() duration,
// (c) observed_sync_qpc_ns tracks IDXGISwapChain::GetFrameStatistics() display refresh.
struct PresentTimings {
    std::uint64_t present_call_ns{0};
    std::uint64_t observed_sync_qpc_ns{0};
    std::uint32_t present_count{0};
    std::uint32_t present_refresh_count{0};
    std::uint32_t sync_refresh_count{0};
    bool frame_statistics_valid{false};
    bool occluded{false};
    bool device_lost{false};
    bool tearing_used{false};
};

class SwapchainPresenter {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<SwapchainPresenter>> create(
        D3d12DeviceContext& device,
        GpuQueueContext& direct_queue,
        DescriptorSystem& descriptors,
        const SwapchainConfig& config = {}) noexcept;

    ~SwapchainPresenter() noexcept;

    SwapchainPresenter(const SwapchainPresenter&) = delete;
    SwapchainPresenter& operator=(const SwapchainPresenter&) = delete;

    // Pumps pending Win32 messages for an owned HWND. Returns false if WM_QUIT/WM_CLOSE received.
    [[nodiscard]] bool pump_window_messages() noexcept;

    [[nodiscard]] bool is_minimized() const noexcept;
    [[nodiscard]] bool is_occluded() const noexcept;
    [[nodiscard]] bool is_headless_offscreen() const noexcept;
    [[nodiscard]] bool tearing_supported() const noexcept;

    [[nodiscard]] bool consume_pending_resize(
        std::uint32_t& out_width,
        std::uint32_t& out_height) noexcept;

    // Waits on DXGI GetFrameLatencyWaitableObject strictly outside all internal locks.
    [[nodiscard]] core::Status wait_for_frame_latency(
        core::Duration timeout = core::Duration{5'000'000'000ULL}) noexcept;

    [[nodiscard]] core::Result<BackBufferTarget> acquire_back_buffer() noexcept;

    // Presents the current back buffer. Handles DXGI_STATUS_OCCLUDED and device-loss
    // cleanly and queries IDXGISwapChain::GetFrameStatistics().
    [[nodiscard]] core::Result<PresentTimings> present(
        std::uint64_t submitted_direct_epoch,
        bool override_vsync = false,
        bool vsync_value = true) noexcept;

    // Drains all swapchain epochs on Direct queue and releases ALL back-buffer ComPtrs
    // and RTVs BEFORE invoking IDXGISwapChain::ResizeBuffers.
    [[nodiscard]] core::Status resize(
        std::uint32_t new_width,
        std::uint32_t new_height) noexcept;

    [[nodiscard]] std::uint32_t width() const noexcept;
    [[nodiscard]] std::uint32_t height() const noexcept;
    [[nodiscard]] std::uint32_t buffer_count() const noexcept;
    [[nodiscard]] std::uint32_t dxgi_format() const noexcept;
    [[nodiscard]] void* native_hwnd() const noexcept;
    [[nodiscard]] IDXGISwapChain3* native_swapchain() const noexcept;
    [[nodiscard]] void* frame_latency_waitable_handle() const noexcept;

    // Native Windows Imaging Component (windowscodecs.lib) lossless RGBA8 PNG encoder.
    [[nodiscard]] static core::Status save_rgba8_png(
        std::string_view file_path,
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t row_pitch_bytes,
        std::span<const std::byte> rgba8_pixels) noexcept;

    // Copies a 2D RGBA8 D3D12 texture (e.g. off-screen render target or swapchain back-buffer)
    // to a readback buffer on direct_queue, waits for completion, restores current_state,
    // and encodes a lossless PNG via WIC.
    [[nodiscard]] static core::Status capture_resource_to_png(
        D3d12DeviceContext& device,
        GpuMemoryManager& gpu_memory,
        GpuQueueContext& direct_queue,
        CommandContextPool& command_pool,
        ID3D12Resource* src_texture,
        std::uint32_t width,
        std::uint32_t height,
        GpuResourceState current_state,
        std::string_view file_path) noexcept;

    [[nodiscard]] core::Status shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit SwapchainPresenter(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
