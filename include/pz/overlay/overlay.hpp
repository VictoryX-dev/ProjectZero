// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include <d3d12.h>
#include <dxgiformat.h>

#include "pz/core/error.hpp"
#include "pz/overlay/dialog.hpp"
#include "pz/overlay/frame_stats.hpp"
#include "pz/overlay/overlay_types.hpp"
#include "pz/overlay/quick_settings.hpp"
#include "pz/overlay/system_metrics.hpp"

namespace pz::overlay {

struct Resolution {
    std::uint32_t width{0};
    std::uint32_t height{0};
};

// Values the runtime cannot report on its own yet. The caller fills in what it knows; an absent
// field is shown as "n/a" in Developer mode and omitted in the other modes. String views only
// need to stay valid for the duration of the render() call.
struct OverlayStatus {
    std::optional<Resolution> render_resolution{};
    std::optional<Resolution> output_resolution{};
    std::optional<std::string_view> console_profile{};
    std::optional<std::string_view> upscaling{};
    std::optional<std::string_view> frame_generation_mode{};
    std::optional<bool> ray_tracing{};
    std::optional<bool> shader_compilation_active{};
    std::optional<bool> texture_streaming_active{};
};

struct OverlayCreateInfo {
    ID3D12Device* device{nullptr};
    // Queue the Dear ImGui D3D12 backend uses for its (rare) texture uploads: the first visible
    // render and glyph atlas growth block briefly on that queue.
    ID3D12CommandQueue* upload_queue{nullptr};
    DXGI_FORMAT render_target_format{DXGI_FORMAT_R8G8B8A8_UNORM};
    std::uint32_t frames_in_flight{2};
    OverlayMode initial_mode{OverlayMode::Detailed};
    bool initially_visible{false};
    // Appearance. Opacity multiplies the alpha of everything the panel draws (background, border,
    // text, graph); text size scales the whole panel (font, paddings, widths) on top of the scale
    // that follows the render-target height. Out-of-range values are clamped to the ranges above.
    OverlayPosition position{OverlayPosition::TopLeft};
    std::uint32_t opacity_percent{100};
    std::uint32_t text_size_percent{100};
    // How often the statistics and metrics shown by the overlay are refreshed (1..60 Hz; values
    // outside that range are clamped).
    std::uint32_t refresh_rate_hz{10};
    // Starts the background metrics sampler (2 Hz by default).
    bool start_metrics_sampler{true};
    SystemMetricsConfig metrics{};
    FrameStatsConfig frame_stats{};
};

struct OverlayRenderTarget {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    std::uint32_t width{0};
    std::uint32_t height{0};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};  // must equal OverlayCreateInfo::render_target_format
};

// Pixel rectangle covered by the overlay panel in the last visible render().
struct OverlayRect {
    float x{0.0F};
    float y{0.0F};
    float width{0.0F};
    float height{0.0F};
};

// In-game overlay (Dear ImGui, D3D12 backend, no windowing backend). The caller owns the swap
// chain, the render target and the command list. Use it from the presenting thread only (the
// metrics sampler has its own thread). The GPU must be idle with respect to the overlay's work
// before it is destroyed.
class Overlay {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<Overlay>> create(const OverlayCreateInfo& info) noexcept;

    ~Overlay();
    Overlay(const Overlay&) = delete;
    Overlay& operator=(const Overlay&) = delete;

    void set_visible(bool visible) noexcept;
    void toggle() noexcept;
    [[nodiscard]] bool visible() const noexcept;

    void set_mode(OverlayMode mode) noexcept;
    [[nodiscard]] OverlayMode mode() const noexcept;

    // Appearance (same meaning and clamping as in OverlayCreateInfo); applied from the next render().
    void set_position(OverlayPosition position) noexcept;
    [[nodiscard]] OverlayPosition position() const noexcept;
    void set_opacity_percent(std::uint32_t percent) noexcept;
    [[nodiscard]] std::uint32_t opacity_percent() const noexcept;
    void set_text_size_percent(std::uint32_t percent) noexcept;
    [[nodiscard]] std::uint32_t text_size_percent() const noexcept;

    // Records one presented frame (single writer: the presenting thread). Cheap and
    // allocation-free; call it for every frame, visible or not.
    void record_frame(FrameKind kind) noexcept;
    void record_frame(std::uint64_t timestamp_ns, FrameKind kind) noexcept;

    // Draws the overlay into `cl`. Does nothing (and costs one atomic load) when not visible and no
    // menu is open. When `menu` is open its panel is drawn (separate from the monitor panel, which
    // is drawn only while the overlay is visible); the menu must outlive the call. The menu is
    // drawn as it is: applying its changes is the menu's own business.
    // Preconditions: `cl` is open, `target` is in the RENDER_TARGET state, the caller expects the
    // overlay to bind `target.rtv` and a shader-visible CBV/SRV/UAV descriptor heap on `cl`
    // (re-set your own heap afterwards if you keep recording).
    //
    // A `dialog` queue with a dialog in it draws that dialog, centred, above everything else - also
    // while the overlay is hidden and no menu is open; the queue must outlive the call.
    [[nodiscard]] core::Status render(
        ID3D12GraphicsCommandList* cl,
        const OverlayRenderTarget& target,
        const OverlayStatus& status = {},
        const QuickSettingsMenu* menu = nullptr,
        const DialogQueue* dialog = nullptr) noexcept;

    // Panel rectangle of the last visible render() (empty before the first one).
    [[nodiscard]] OverlayRect last_panel_rect() const noexcept;
    // Rectangle of the quick settings panel of the last render() that drew it (empty before).
    [[nodiscard]] OverlayRect last_menu_rect() const noexcept;
    // Rectangle of the dialog of the last render() that drew one (empty before / when none was drawn).
    [[nodiscard]] OverlayRect last_dialog_rect() const noexcept;

    // Setters and current values of this overlay's own settings (visibility, mode, position,
    // opacity, text size) for a QuickSettingsMenu: changes are applied directly to this Overlay
    // and always succeed. The returned setters refer to this Overlay: the menu must not outlive it.
    [[nodiscard]] QuickSettingsOverlayControls overlay_controls() noexcept;

    [[nodiscard]] FrameStats& frame_stats() noexcept;
    // nullptr when start_metrics_sampler was false.
    [[nodiscard]] SystemMetricsSampler* metrics() noexcept;

private:
    struct Impl;
    explicit Overlay(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pz::overlay
