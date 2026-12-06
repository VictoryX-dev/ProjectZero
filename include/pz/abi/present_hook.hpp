// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Present hook seam of the DXGI bridge (DxgiBridgeConfig::present_hook).
//
// The bridge calls the hook on the presenting thread for every guest Present / Present1 that is not
// a DXGI_PRESENT_TEST, after the optional frame capture (the application gates keep judging the
// guest's own frame) and immediately before the host Present. No bridge lock is held.
//
// Contract of before_present():
//  * `queue` is the guest's command queue of the swap chain, `swapchain` the host swap chain. The
//    hook may fetch the current back buffer, record and execute commands on `queue`, and must leave
//    the back buffer in the state it found it (PRESENT). It must not present, resize or release the
//    swap chain, and must not keep a reference to a back buffer after it returns.
//  * It is skipped (and counted in DxgiBridgeCounters::present_hook_skips) for a present when it
//    cannot be called safely: a concurrent present on the same swap chain, a ResizeBuffers in
//    progress on another thread, or a host swap chain without IDXGISwapChain3.
// on_swapchain_released() runs before ResizeBuffers / ResizeBuffers1 reaches the host (the hook must
// drop everything tied to the swap chain's buffers) and when the swap chain proxy is destroyed; it
// may be called for a swap chain the hook never saw and from a thread other than the presenting one.
// on_guest_exit() runs at guest exit after the bridge drained the guest's GPU work and before it
// evaluates which host objects the guest left alive: the hook releases everything it created on the
// guest's device. After it returned the hook must ignore further before_present calls.

#include <cstdint>

struct ID3D12CommandQueue;
struct IDXGISwapChain3;

namespace pz::abi {

struct PresentHookFrame {
    ID3D12CommandQueue* queue{nullptr};
    IDXGISwapChain3* swapchain{nullptr};
    std::uint32_t swapchain_id{0};   // Stable for the life of the swap chain (ObservedSwapchain::id).
    std::uint64_t present_index{0};  // Bridge-wide present counter (FrameCapture::present_index).
};

class PresentHook {
public:
    virtual ~PresentHook() = default;
    virtual void before_present(const PresentHookFrame& frame) noexcept = 0;
    virtual void on_swapchain_released(std::uint32_t swapchain_id) noexcept = 0;
    virtual void on_guest_exit() noexcept = 0;
};

}  // namespace pz::abi
