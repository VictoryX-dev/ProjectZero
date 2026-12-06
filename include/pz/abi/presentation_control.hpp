// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Presentation settings that may change while a guest runs: graphics.vsync and graphics.fpsLimit, as
// the in-game quick settings menu changes them. A presenter that was given one
// (ConsoleRuntimeConfig::presentation_control, DxgiBridgeConfig::presentation_control) reads it
// before every host Present, after its present hook ran; while a value was never set here, the
// presenter's own configuration applies. Any thread may set; the object must outlive every presenter
// that was given it.

#include <atomic>
#include <cstdint>
#include <optional>

namespace pz::abi {

class PresentationControl {
public:
    static constexpr std::uint32_t kMaxFpsLimit = 1000u;  // as the presenters' configuration

    PresentationControl() = default;
    PresentationControl(const PresentationControl&) = delete;
    PresentationControl& operator=(const PresentationControl&) = delete;

    // graphics.vsync from the next host Present on. What "off" can do is decided by the swap chain
    // that exists: tearing presents only where it was made with the tearing flag.
    void set_vsync(bool on) noexcept { vsync_.store(on ? 1 : 0, std::memory_order_relaxed); }

    // graphics.fpsLimit from the next host Present on (0: none). false, and nothing changes, above
    // kMaxFpsLimit.
    [[nodiscard]] bool set_fps_limit(std::uint32_t fps) noexcept {
        if (fps > kMaxFpsLimit) {
            return false;
        }
        fps_.store(static_cast<std::int64_t>(fps), std::memory_order_relaxed);
        return true;
    }

    // What applies: the value set here, else `configured`.
    [[nodiscard]] std::optional<bool> vsync(std::optional<bool> configured) const noexcept {
        const int v = vsync_.load(std::memory_order_relaxed);
        return v < 0 ? configured : std::optional<bool>{v != 0};
    }
    [[nodiscard]] std::uint32_t fps_limit(std::uint32_t configured) const noexcept {
        const std::int64_t v = fps_.load(std::memory_order_relaxed);
        return v < 0 ? configured : static_cast<std::uint32_t>(v);
    }

private:
    std::atomic<int> vsync_{-1};         // -1: never set
    std::atomic<std::int64_t> fps_{-1};  // -1: never set
};

}  // namespace pz::abi
