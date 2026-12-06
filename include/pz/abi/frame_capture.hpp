// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-058: presentation-boundary frame capture. A swapchain proxy owned by pz::abi::DxgiBridge
// copies selected back buffers immediately before the host Present and hands them to the
// embedder as tightly packed RGBA8 pixels.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pz::abi {

// One captured back buffer. Pixels are tightly packed rows of 8-bit R, G, B, A (row pitch is
// width * 4). For *_SRGB formats the stored (encoded) byte values are delivered unchanged.
struct FrameCapture {
    std::uint64_t present_index{0};  // Bridge-wide 0-based count of non-test Present calls.
    std::uint32_t swapchain_id{0};   // 1-based creation ordinal of the swapchain proxy.
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t dxgi_format{0};    // DXGI_FORMAT of the back buffer that was captured.
    std::vector<std::uint8_t> rgba8{};
    std::uint64_t fnv1a64{0};        // FNV-1a 64-bit hash of rgba8.
};

// Receives captures. Called on the guest thread that called Present, with no Project Zero lock
// held. Must not call back into the swapchain.
class FrameCaptureSink {
public:
    virtual ~FrameCaptureSink() = default;

    // Called before the host Present for a selected present index whose capture succeeded.
    virtual void on_frame_captured(const FrameCapture& capture) noexcept = 0;

    // Called after the host Present/Present1 returned, for every present index selected for
    // capture, whether its capture was delivered or skipped (DxgiBridge::capture_skips() holds the
    // reason). `present_hresult` is what the host Present returned to the application;
    // `device_removed_reason` is ID3D12Device::GetDeviceRemovedReason() of the swapchain's device
    // (S_OK == 0 while the device is not removed).
    virtual void on_present_completed(std::uint64_t present_index, std::uint32_t swapchain_id,
                                      std::int32_t present_hresult, std::int32_t device_removed_reason) noexcept {
        (void)present_index;
        (void)swapchain_id;
        (void)present_hresult;
        (void)device_removed_reason;
    }
};

struct FrameCaptureConfig {
    static constexpr std::size_t kMaxPresentIndices = 64u;

    // Present indices to capture (bridge-wide, 0-based). At most kMaxPresentIndices entries;
    // DxgiBridge::create() rejects longer lists. Empty = capture nothing.
    std::vector<std::uint64_t> present_indices{};
    // Captures larger than this many RGBA8 bytes are skipped with a diagnostic.
    std::size_t max_capture_bytes{64u * 1024u * 1024u};
    // Maximum time to wait for the capture copy to complete on the application's queue.
    std::uint32_t gpu_wait_timeout_ms{10'000u};
};

// FNV-1a 64-bit (offset basis 14695981039346656037, prime 1099511628211).
[[nodiscard]] std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes) noexcept;

}  // namespace pz::abi
