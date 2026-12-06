// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace pz::overlay {

enum class OverlayMode : std::uint8_t {
    Minimal = 0,    // base FPS (+ output FPS when frame generation is active), frame time
    Detailed = 1,   // + lows, frame-time graph, GPU / CPU / VRAM / RAM
    Developer = 2,  // + every metric with its source, and all status fields
};

// Screen corner of the panel (overlay.position in the shared configuration).
enum class OverlayPosition : std::uint8_t {
    TopLeft = 0,
    TopRight = 1,
    BottomLeft = 2,
    BottomRight = 3,
};

// Ranges of the appearance settings (the shared schema's ranges).
inline constexpr std::uint32_t kOverlayMinOpacityPercent = 20;
inline constexpr std::uint32_t kOverlayMaxOpacityPercent = 100;
inline constexpr std::uint32_t kOverlayMinTextSizePercent = 50;
inline constexpr std::uint32_t kOverlayMaxTextSizePercent = 250;

}  // namespace pz::overlay
