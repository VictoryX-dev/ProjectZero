// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/overlay/overlay_present_hook.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <new>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

namespace pz::overlay {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::uint32_t kSlots = 3;  // Frames in flight of the overlay's command allocators and buffers.

struct EventHandle {
    HANDLE h{nullptr};
    EventHandle() = default;
    EventHandle(const EventHandle&) = delete;
    EventHandle& operator=(const EventHandle&) = delete;
    ~EventHandle() {
        if (h != nullptr) CloseHandle(h);
    }
    HANDLE release() noexcept { return std::exchange(h, nullptr); }
};

// How the overlay (which draws with plain 8-bit UNORM colours) can address a back-buffer format.
enum class FormatClass : std::uint8_t { Unorm, Srgb, Unsupported };

struct FormatInfo {
    FormatClass cls{FormatClass::Unsupported};
    DXGI_FORMAT view{DXGI_FORMAT_UNKNOWN};  // UNORM render-target view format
    bool bgra{false};
};

[[nodiscard]] FormatInfo classify(DXGI_FORMAT f) noexcept {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return {FormatClass::Unorm, DXGI_FORMAT_R8G8B8A8_UNORM, false};
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return {FormatClass::Unorm, DXGI_FORMAT_B8G8R8A8_UNORM, true};
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return {FormatClass::Srgb, DXGI_FORMAT_R8G8B8A8_UNORM, false};
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return {FormatClass::Srgb, DXGI_FORMAT_B8G8R8A8_UNORM, true};
        default:
            return {};
    }
}

[[nodiscard]] std::string format_name(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
        case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
        default: return "DXGI_FORMAT " + std::to_string(static_cast<unsigned>(f));
    }
}

}  // namespace

std::optional<std::uint32_t> parse_overlay_hotkey(std::string_view name) noexcept {
    if (name.size() < 2 || name.size() > 3 || name[0] != 'F') {
        return std::nullopt;
    }
    std::uint32_t n = 0;
    for (std::size_t i = 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') return std::nullopt;
        n = n * 10u + static_cast<std::uint32_t>(name[i] - '0');
    }
    if (n < 1u || n > 12u || (name[1] == '0')) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(VK_F1) + (n - 1u);
}

// Everything the hook owns for one swap chain. The back buffers are never kept: a render target
// view is created per drawn present into the one RTV descriptor.
struct OverlayPresentHook::SwapState {
    ComPtr<ID3D12Device> device;
    std::unique_ptr<Overlay> overlay;
    DXGI_FORMAT view_format{DXGI_FORMAT_UNKNOWN};
    std::optional<DXGI_FORMAT> refused_format{};  // The refusal was already reported for this format.
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    std::array<ComPtr<ID3D12CommandAllocator>, kSlots> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    EventHandle event;
    std::uint64_t fence_value{0};
    std::array<std::uint64_t, kSlots> slot_value{};
    std::uint64_t drawn{0};

    // Waits until every submission of the hook completed (all of them when value == 0).
    [[nodiscard]] bool wait_for(std::uint64_t value, std::uint32_t timeout_ms) noexcept {
        if (fence == nullptr || value == 0u || fence->GetCompletedValue() >= value) {
            return true;
        }
        if (event.h == nullptr || FAILED(fence->SetEventOnCompletion(value, event.h))) {
            return false;
        }
        return WaitForSingleObject(event.h, timeout_ms) == WAIT_OBJECT_0;
    }

    // Deliberately leaks everything GPU work may still reference.
    void leak() noexcept {
        overlay.release();
        (void)device.Detach();
        (void)rtv_heap.Detach();
        for (auto& a : alloc) (void)a.Detach();
        (void)list.Detach();
        (void)fence.Detach();
        (void)event.release();
    }
};

OverlayPresentHook::OverlayPresentHook(const OverlayPresentHookOptions& options, std::uint32_t hotkey_vk)
    : options_(options),
      hotkey_vk_(hotkey_vk),
      visible_(options.enabled_at_start),
      mode_(options.mode),
      position_(options.position),
      opacity_percent_(options.opacity_percent),
      text_size_percent_(options.text_size_percent) {
    // The menu's own settings are applied to the hook's state, which every overlay (one per swap
    // chain) follows at each present. Always accepted: they are the hook's own.
    QuickSettingsOverlayControls oc;
    oc.set_enabled = [this](bool v) {
        visible_ = v;
        return true;
    };
    oc.set_mode = [this](OverlayMode m) {
        mode_ = m;
        return true;
    };
    oc.set_position = [this](OverlayPosition p) {
        position_ = p;
        return true;
    };
    oc.set_opacity_percent = [this](std::uint32_t v) {
        opacity_percent_ = std::clamp(v, kOverlayMinOpacityPercent, kOverlayMaxOpacityPercent);
        return true;
    };
    oc.set_text_size_percent = [this](std::uint32_t v) {
        text_size_percent_ = std::clamp(v, kOverlayMinTextSizePercent, kOverlayMaxTextSizePercent);
        return true;
    };
    oc.enabled = visible_;
    oc.mode = mode_;
    oc.position = position_;
    oc.opacity_percent = opacity_percent_;
    oc.text_size_percent = text_size_percent_;
    menu_ = std::make_unique<QuickSettingsMenu>(options.quick_settings, std::move(oc), options.quick_settings_input);
}

core::Result<std::unique_ptr<OverlayPresentHook>> OverlayPresentHook::create(
    const OverlayPresentHookOptions& options) noexcept {
    const auto vk = parse_overlay_hotkey(options.hotkey);
    if (!vk.has_value()) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "overlay hotkey must be one of F1..F12"));
    }
    if (options.refresh_rate_hz < 1u || options.refresh_rate_hz > 60u) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "overlay refresh rate must be between 1 and 60 Hz"));
    }
    if (options.opacity_percent < kOverlayMinOpacityPercent || options.opacity_percent > kOverlayMaxOpacityPercent) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "overlay opacity must be between 20 and 100 percent"));
    }
    if (options.text_size_percent < kOverlayMinTextSizePercent ||
        options.text_size_percent > kOverlayMaxTextSizePercent) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "overlay text size must be between 50 and 250 percent"));
    }
    try {
        std::unique_ptr<OverlayPresentHook> hook(new OverlayPresentHook(options, *vk));
        hook->counters_.visible = options.enabled_at_start;
        return hook;
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "overlay hook: allocation failed"));
    }
}

OverlayPresentHook::~OverlayPresentHook() {
    on_guest_exit();
}

OverlayPresentHookCounters OverlayPresentHook::counters() const {
    std::lock_guard lk(mu_);
    OverlayPresentHookCounters c = counters_;
    c.visible = visible_;
    c.menu_open = menu_->open();
    c.dialog_open = dialog_count_.load() != 0u;
    c.dialogs_answered = dialogs_answered_.load();
    c.dialogs_refused = dialogs_refused_.load();
    c.dialogs_abandoned = dialogs_abandoned_.load();
    return c;
}

std::vector<QuickSettingEntry> OverlayPresentHook::quick_settings_entries() const {
    std::lock_guard lk(mu_);
    const auto e = menu_->entries();
    return std::vector<QuickSettingEntry>(e.begin(), e.end());
}

std::size_t OverlayPresentHook::quick_settings_selected() const {
    std::lock_guard lk(mu_);
    return menu_->selected();
}

std::size_t OverlayPresentHook::live_swapchains() const {
    std::lock_guard lk(mu_);
    return states_.size();
}

std::optional<OverlayReadback> OverlayPresentHook::take_readback() {
    std::lock_guard lk(mu_);
    return std::exchange(readback_, std::nullopt);
}

void OverlayPresentHook::skip_locked(const char* reason) noexcept {
    ++counters_.presents_skipped;
    if (dialog_count_.load() != 0u) {
        ++undrawable_presents_;
    }
    try {
        counters_.last_skip_reason = reason;
    } catch (...) {
    }
}

void OverlayPresentHook::poll_input(const abi::PresentHookFrame& frame) noexcept {
    if (options_.key_down) {
        handle_input(options_.key_down, true);
        return;
    }
    HWND hwnd = nullptr;
    if (FAILED(frame.swapchain->GetHwnd(&hwnd)) || hwnd == nullptr || GetForegroundWindow() != hwnd) {
        return;  // Only while the swap chain's window is the foreground window.
    }
    handle_input([](std::uint32_t vk) { return (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0; }, true);
}

// Input, once per present. Keyboard: the hotkey toggles visibility on its key-down edge, Shift + the hotkey
// opens / closes the menu; the arrow keys, Enter and Escape drive the menu (or the dialog on top of it).
// Controller: the chord opens / closes the menu; d-pad / left stick, A and B drive it. A press is an edge:
// what is held when navigation starts is not one. While the menu or a dialog is open the embedder withholds
// the title's input (OverlayPresentHookOptions::input_capture); this function itself reads the real keys
// and pads, not what the title is given.
void OverlayPresentHook::handle_input(const std::function<bool(std::uint32_t)>& down, bool allow_pad) noexcept {
    static constexpr std::array<std::uint32_t, 6> kNavVk = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_ESCAPE};
    static constexpr std::array<QuickSettingsKey, 6> kNavKey = {QuickSettingsKey::Up,    QuickSettingsKey::Down,
                                                                 QuickSettingsKey::Left,  QuickSettingsKey::Right,
                                                                 QuickSettingsKey::Enter, QuickSettingsKey::Escape};
    try {
        const std::uint64_t now = options_.now_ms
                                      ? options_.now_ms()
                                      : static_cast<std::uint64_t>(
                                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now().time_since_epoch())
                                                .count());
        const bool dialog_shown = dialog_count_.load() != 0u;
        const bool navigating = menu_->open() || dialog_shown;
        bool toggle_menu = false;

        const bool hot = down(hotkey_vk_);
        if (hot && !key_was_down_) {
            if (down(VK_SHIFT)) {
                toggle_menu = true;
            } else {
                visible_ = !visible_;
            }
        }
        key_was_down_ = hot;

        // Pads: read every slot once; navigation starts from what is held right now.
        std::array<abi::HostGamepadState, abi::kConsoleGamepadSlots> pads{};
        std::array<bool, abi::kConsoleGamepadSlots> connected{};
        if (allow_pad && options_.pad_state) {
            for (std::uint32_t i = 0; i < abi::kConsoleGamepadSlots; ++i) {
                connected[i] = options_.pad_state(i, pads[i]);
            }
        }
        if (navigating && !was_navigating_) {
            for (std::uint32_t i = 0; i < abi::kConsoleGamepadSlots; ++i) {
                pad_nav_[i].reset(connected[i] ? &pads[i] : nullptr);
            }
        }
        was_navigating_ = navigating;

        std::vector<QuickSettingsKey> events;
        for (std::uint32_t i = 0; i < abi::kConsoleGamepadSlots; ++i) {
            if (!allow_pad || !options_.pad_state) break;
            PadNavigator::Output o = pad_nav_[i].update(connected[i] ? &pads[i] : nullptr, now, navigating);
            toggle_menu = toggle_menu || o.chord;
            events.insert(events.end(), o.keys.begin(), o.keys.end());
        }
        // Keys are tracked on every present, so a key held while navigation starts is not a press.
        for (std::size_t i = 0; i < kNavVk.size(); ++i) {
            const bool d = down(kNavVk[i]);
            if (d && !nav_was_down_[i] && navigating) {
                events.push_back(kNavKey[i]);
            }
            nav_was_down_[i] = d;
        }

        if (toggle_menu && !dialog_shown) {
            // A dialog is modal: it is answered first.
            menu_->set_open(!menu_->open());
            if (menu_->open()) {
                visible_ = true;
            }
            events.clear();
        }
        for (const QuickSettingsKey key : events) {
            std::optional<DialogChoice> choice;
            bool in_dialog = false;
            {
                std::lock_guard dl(dialog_mu_);
                if (dialogs_.active()) {
                    in_dialog = true;
                    choice = dialogs_.handle_key(key);
                    if (choice.has_value()) {
                        const auto it = dialog_callbacks_.find(choice->id);
                        if (it != dialog_callbacks_.end()) {
                            deferred_.push_back([chosen = std::move(it->second), button = choice->button] {
                                chosen(button);
                            });
                            dialog_callbacks_.erase(it);
                        }
                        dialog_failed_.erase(choice->id);
                        dialog_count_.store(static_cast<std::uint32_t>(dialogs_.waiting() + (dialogs_.active() ? 1u : 0u)));
                        dialogs_answered_.fetch_add(1u);
                    }
                }
            }
            if (!in_dialog && menu_->open()) {
                (void)menu_->handle_key(key);
            }
        }
        menu_->sync_overlay_enabled(visible_);
        menu_open_mirror_.store(menu_->open());
        refresh_capture();
    } catch (...) {
    }
}

void OverlayPresentHook::refresh_capture() noexcept {
    try {
        std::lock_guard lk(capture_mu_);
        const bool captured = menu_open_mirror_.load() || dialog_count_.load() != 0u;
        if (captured == captured_) {
            return;
        }
        captured_ = captured;
        if (options_.input_capture) {
            options_.input_capture(captured);
        }
    } catch (...) {
    }
}

bool OverlayPresentHook::show_message_dialog(std::uint64_t id, abi::GameUiMessageDialog dialog, Chosen chosen,
                                             Failed failed) noexcept {
    try {
        if (!chosen) {
            dialogs_refused_.fetch_add(1u);
            return false;
        }
        DialogSpec spec;
        spec.id = id;
        spec.title = std::move(dialog.title);
        spec.text = std::move(dialog.text);
        spec.buttons = std::move(dialog.buttons);
        spec.default_button = dialog.default_button;
        spec.cancel_button = dialog.cancel_button;
        {
            std::lock_guard dl(dialog_mu_);
            if (closed_flag_.load() || !dialogs_.push(std::move(spec))) {
                dialogs_refused_.fetch_add(1u);
                return false;
            }
            dialog_callbacks_[id] = std::move(chosen);
            if (failed) {
                dialog_failed_[id] = std::move(failed);
            }
            dialog_count_.fetch_add(1u);
        }
        refresh_capture();
        return true;
    } catch (...) {
        return false;
    }
}

void OverlayPresentHook::withdraw_dialog(std::uint64_t id) noexcept {
    try {
        {
            std::lock_guard dl(dialog_mu_);
            if (dialogs_.withdraw(id)) {
                dialog_callbacks_.erase(id);
                dialog_failed_.erase(id);
                dialog_count_.fetch_sub(1u);
            }
        }
        refresh_capture();
    } catch (...) {
    }
}

void OverlayPresentHook::abandon_dialogs_locked() noexcept {
    try {
        std::vector<std::uint64_t> ids;
        {
            std::lock_guard dl(dialog_mu_);
            // A dialog no one saw is neither answered nor chosen for: it fails, and the title's call with it.
            while (dialogs_.active()) {
                ids.push_back(dialogs_.current()->id);
                (void)dialogs_.withdraw(dialogs_.current()->id);
            }
            for (const std::uint64_t id : ids) {
                dialog_callbacks_.erase(id);
                const auto it = dialog_failed_.find(id);
                if (it != dialog_failed_.end()) {
                    deferred_.push_back(std::move(it->second));
                    dialog_failed_.erase(it);
                }
            }
            dialog_count_.store(0u);
        }
        dialogs_abandoned_.fetch_add(ids.size());
        undrawable_presents_ = 0;
        menu_open_mirror_.store(menu_->open());
        refresh_capture();
    } catch (...) {
    }
}

void OverlayPresentHook::before_present(const abi::PresentHookFrame& frame) noexcept {
    if (frame.queue == nullptr || frame.swapchain == nullptr) {
        return;
    }
    try {
        std::vector<std::function<void()>> deliver;
        {
            std::lock_guard lk(mu_);
            if (closed_) {
                return;
            }
            ++counters_.presents_seen;
            present_locked(frame);
            if (dialog_count_.load() == 0u) {
                undrawable_presents_ = 0;
            } else if (undrawable_presents_ >= kUndrawableDialogPresents) {
                abandon_dialogs_locked();
            }
            deliver.swap(deferred_);
        }
        // The answers of dialogs run with no lock held: they complete a guest's async call.
        for (const auto& f : deliver) {
            f();
        }
    } catch (...) {
        try {
            std::lock_guard lk(mu_);
            skip_locked("overlay hook: unexpected exception");
        } catch (...) {
        }
    }
}

void OverlayPresentHook::present_locked(const abi::PresentHookFrame& frame) {
    poll_input(frame);

    auto it = states_.find(frame.swapchain_id);
    if (it == states_.end()) {
        auto fresh = std::make_unique<SwapState>();
        if (FAILED(frame.queue->GetDevice(IID_PPV_ARGS(&fresh->device)))) {
            if (wants_draw()) skip_locked("overlay: the queue's device is not available");
            return;
        }
        it = states_.emplace(frame.swapchain_id, std::move(fresh)).first;
    }
    SwapState& st = *it->second;

    // The current back buffer: a reference held only until this function returns.
    ComPtr<ID3D12Resource> bb;
    const UINT index = frame.swapchain->GetCurrentBackBufferIndex();
    if (FAILED(frame.swapchain->GetBuffer(index, IID_PPV_ARGS(&bb))) || bb == nullptr) {
        if (wants_draw()) skip_locked("overlay: the back buffer is not an ID3D12Resource");
        return;
    }
    const D3D12_RESOURCE_DESC desc = bb->GetDesc();
    FormatInfo fi = classify(desc.Format);
    std::string refusal;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1u) {
        fi = {};
        refusal = "back buffer is not a single-sample 2D texture";
    } else if (fi.cls == FormatClass::Srgb) {
        // An sRGB-typed resource can only be drawn to through its UNORM view where the device
        // allows casting fully typed formats; drawing through the sRGB view would re-encode the
        // overlay's colours.
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3{};
        if (FAILED(st.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3))) ||
            o3.CastingFullyTypedFormatSupported == FALSE) {
            fi = {};
            refusal = "sRGB-typed back buffer cannot be viewed as UNORM on this device";
        }
    }
    if (fi.cls == FormatClass::Unsupported) {
        if (refusal.empty()) {
            refusal = "back-buffer format " + format_name(desc.Format) +
                      " is not an 8-bit RGBA/BGRA UNORM format; the overlay is not drawn";
        }
        if (!st.refused_format.has_value() || *st.refused_format != desc.Format) {
            st.refused_format = desc.Format;
            ++counters_.unsupported_format_refusals;
            counters_.unsupported_format_reason = refusal;
        }
        if (wants_draw()) skip_locked("overlay: back-buffer format not supported");
        return;
    }
    st.refused_format.reset();

    // The overlay and its GPU objects, created lazily for the back-buffer format.
    if (st.overlay != nullptr && st.view_format != fi.view) {
        if (!st.wait_for(st.fence_value, options_.gpu_wait_timeout_ms)) {
            ++counters_.leaked_swapchains;
            st.leak();
            states_.erase(it);
            skip_locked("overlay: GPU work did not finish before a format change");
            return;
        }
        st.overlay.reset();
    }
    if (st.list == nullptr) {
        const D3D12_COMMAND_QUEUE_DESC qd = frame.queue->GetDesc();
        if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            if (wants_draw()) skip_locked("overlay: the swap chain's queue is not a direct queue");
            return;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        bool ok = SUCCEEDED(st.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&st.rtv_heap)));
        for (auto& a : st.alloc) {
            ok = ok && SUCCEEDED(st.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)));
        }
        ok = ok && SUCCEEDED(st.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, st.alloc[0].Get(), nullptr,
                                                          IID_PPV_ARGS(&st.list)));
        if (ok) {
            st.list->Close();
            ok = SUCCEEDED(st.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&st.fence)));
            st.event.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            ok = ok && st.event.h != nullptr;
        }
        if (!ok) {
            st.list.Reset();  // Retried at the next present.
            st.fence.Reset();
            if (wants_draw()) skip_locked("overlay: could not create command objects");
            return;
        }
        st.rtv_heap->SetName(L"pz.overlay.rtv");
        st.list->SetName(L"pz.overlay.list");
        st.fence->SetName(L"pz.overlay.fence");
        for (auto& a : st.alloc) a->SetName(L"pz.overlay.allocator");
    }
    if (st.overlay == nullptr) {
        OverlayCreateInfo ci{};
        ci.device = st.device.Get();
        ci.upload_queue = frame.queue;
        ci.render_target_format = fi.view;
        ci.frames_in_flight = kSlots;
        ci.initial_mode = mode_;
        ci.initially_visible = visible_;
        ci.position = position_;
        ci.opacity_percent = opacity_percent_;
        ci.text_size_percent = text_size_percent_;
        ci.start_metrics_sampler = true;
        ci.refresh_rate_hz = options_.refresh_rate_hz;
        ci.metrics.sample_hz = static_cast<double>(options_.refresh_rate_hz);
        const LUID luid = st.device->GetAdapterLuid();
        ci.metrics.adapter_luid = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(luid.HighPart)) << 32) |
                                  static_cast<std::uint64_t>(luid.LowPart);
        auto created = Overlay::create(ci);
        if (!created.has_value()) {
            if (wants_draw()) skip_locked("overlay: creating the overlay failed");
            return;
        }
        st.overlay = std::move(*created);
        st.view_format = fi.view;
    }

    Overlay& overlay = *st.overlay;
    overlay.record_frame(FrameKind::Rendered);
    overlay.set_visible(visible_);
    overlay.set_mode(mode_);
    overlay.set_position(position_);
    overlay.set_opacity_percent(opacity_percent_);
    overlay.set_text_size_percent(text_size_percent_);
    if (!wants_draw()) {
        return;
    }

    // Reuse a slot only after the work submitted with it completed.
    const std::uint32_t slot = static_cast<std::uint32_t>(st.drawn % kSlots);
    if (!st.wait_for(st.slot_value[slot], options_.gpu_wait_timeout_ms)) {
        skip_locked("overlay: earlier overlay work did not complete in time");
        return;
    }
    if (FAILED(st.alloc[slot]->Reset()) || FAILED(st.list->Reset(st.alloc[slot].Get(), nullptr))) {
        skip_locked("overlay: command list reset failed");
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = bb.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    st.list->ResourceBarrier(1, &barrier);

    D3D12_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = fi.view;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = st.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    st.device->CreateRenderTargetView(bb.Get(), &rd, rtv);

    OverlayRenderTarget target{};
    target.rtv = rtv;
    target.width = static_cast<std::uint32_t>(desc.Width);
    target.height = desc.Height;
    target.format = fi.view;
    OverlayStatus status{};
    status.output_resolution = Resolution{target.width, target.height};
    // A copy of the dialogs for this frame: guest threads add and withdraw dialogs meanwhile.
    DialogQueue dialog_view;
    if (dialog_count_.load() != 0u) {
        std::lock_guard dl(dialog_mu_);
        dialog_view = dialogs_;
    }
    const core::Status rendered = overlay.render(st.list.Get(), target, status, menu_.get(), &dialog_view);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    st.list->ResourceBarrier(1, &barrier);
    const bool closed = SUCCEEDED(st.list->Close());
    if (!rendered.has_value() || !closed) {
        // Nothing was executed: the back buffer stays in the PRESENT state.
        skip_locked(!rendered.has_value() ? "overlay: recording the overlay failed" : "overlay: command list close failed");
        return;
    }
    ID3D12CommandList* lists[1] = {st.list.Get()};
    frame.queue->ExecuteCommandLists(1, lists);
    const std::uint64_t value = st.fence_value + 1u;
    if (FAILED(frame.queue->Signal(st.fence.Get(), value))) {
        skip_locked("overlay: queue Signal failed");
        return;
    }
    st.fence_value = value;
    st.slot_value[slot] = value;
    ++st.drawn;
    ++counters_.frames_drawn;
    undrawable_presents_ = 0;

    if (options_.readback_after_drawn_frame != 0u && counters_.frames_drawn == options_.readback_after_drawn_frame) {
        // Test support: a copy of the back buffer as the overlay left it (same queue, after the
        // overlay's work). Everything it creates is gone again before this returns.
        const D3D12_RESOURCE_DESC bd = bb->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows = 0;
        UINT64 row_bytes = 0;
        UINT64 total = 0;
        st.device->GetCopyableFootprints(&bd, 0, 1, 0, &fp, &rows, &row_bytes, &total);
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rb{};
        rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rb.Width = total;
        rb.Height = 1;
        rb.DepthOrArraySize = 1;
        rb.MipLevels = 1;
        rb.SampleDesc.Count = 1;
        rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readback;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cl;
        if (total == 0u ||
            FAILED(st.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, IID_PPV_ARGS(&readback))) ||
            FAILED(st.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
            FAILED(st.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                                IID_PPV_ARGS(&cl)))) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = bb.Get();
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = bb.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cl->ResourceBarrier(1, &b);
        ID3D12CommandList* rl[1] = {cl.Get()};
        if (FAILED(cl->Close())) {
            return;
        }
        frame.queue->ExecuteCommandLists(1, rl);
        const std::uint64_t rv = st.fence_value + 1u;
        if (FAILED(frame.queue->Signal(st.fence.Get(), rv))) {
            return;
        }
        st.fence_value = rv;
        if (!st.wait_for(rv, options_.gpu_wait_timeout_ms)) {
            // The copy may still be running: keep its objects alive for good.
            (void)readback.Detach();
            (void)alloc.Detach();
            (void)cl.Detach();
            return;
        }
        void* mapped = nullptr;
        const D3D12_RANGE range{0, static_cast<SIZE_T>(total)};
        if (FAILED(readback->Map(0, &range, &mapped)) || mapped == nullptr) {
            return;
        }
        OverlayReadback out{};
        out.width = static_cast<std::uint32_t>(bd.Width);
        out.height = bd.Height;
        out.drawn_frame = counters_.frames_drawn;
        out.rgba8.resize(static_cast<std::size_t>(out.width) * out.height * 4u);
        const auto* base = static_cast<const std::uint8_t*>(mapped) + fp.Offset;
        for (std::uint32_t y = 0; y < out.height; ++y) {
            const std::uint8_t* row = base + static_cast<std::size_t>(y) * fp.Footprint.RowPitch;
            std::uint8_t* o = out.rgba8.data() + static_cast<std::size_t>(y) * out.width * 4u;
            for (std::uint32_t x = 0; x < out.width; ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * 4u;
                o[x * 4u + 0u] = fi.bgra ? p[2] : p[0];
                o[x * 4u + 1u] = p[1];
                o[x * 4u + 2u] = fi.bgra ? p[0] : p[2];
                o[x * 4u + 3u] = p[3];
            }
        }
        const D3D12_RANGE none{0, 0};
        readback->Unmap(0, &none);
        readback_ = std::move(out);
    }
}

void OverlayPresentHook::destroy_state_locked(SwapState& st) noexcept {
    if (!st.wait_for(st.fence_value, options_.gpu_wait_timeout_ms)) {
        ++counters_.leaked_swapchains;
        st.leak();
        return;
    }
    st.overlay.reset();
    st.list.Reset();
    for (auto& a : st.alloc) a.Reset();
    st.fence.Reset();
    st.rtv_heap.Reset();
    st.device.Reset();
}

void OverlayPresentHook::on_swapchain_released(std::uint32_t swapchain_id) noexcept {
    try {
        std::lock_guard lk(mu_);
        const auto it = states_.find(swapchain_id);
        if (it == states_.end()) {
            return;
        }
        destroy_state_locked(*it->second);
        states_.erase(it);
    } catch (...) {
    }
}

void OverlayPresentHook::on_guest_exit() noexcept {
    try {
        std::lock_guard lk(mu_);
        closed_ = true;
        closed_flag_.store(true);
        for (auto& [id, st] : states_) {
            destroy_state_locked(*st);
        }
        states_.clear();
        // The guest is gone: its dialogs are withdrawn unanswered, and nothing holds the input any more.
        {
            std::lock_guard dl(dialog_mu_);
            dialogs_ = DialogQueue{};
            dialog_callbacks_.clear();
            dialog_failed_.clear();
            dialog_count_.store(0u);
        }
        deferred_.clear();
        menu_->set_open(false);
        menu_open_mirror_.store(false);
    } catch (...) {
    }
    refresh_capture();
}

}  // namespace pz::overlay
