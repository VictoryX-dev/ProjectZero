// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay as a present hook: the hook against a real swap chain (format handling, release) and
// end to end through the DXGI bridge with the in-tree windowed D3D12 guest (run_application_gates).

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <optional>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "pz/abi/console_input.hpp"
#include "pz/abi/game_ui_host.hpp"
#include "pz/abi/present_hook.hpp"
#include "pz/app/app_compat_gate.hpp"
#include "pz/app/app_gate_guest_run.hpp"
#include "pz/overlay/overlay_present_hook.hpp"

namespace {

using Microsoft::WRL::ComPtr;
using pz::app::GateId;
using pz::overlay::OverlayPresentHook;
using pz::overlay::OverlayPresentHookOptions;

// ---- hotkey / options ---------------------------------------------------------------------------

TEST(OverlayPresentHook, HotkeyNamesAreExactlyF1ToF12) {
    for (unsigned n = 1; n <= 12; ++n) {
        const auto vk = pz::overlay::parse_overlay_hotkey("F" + std::to_string(n));
        ASSERT_TRUE(vk.has_value()) << n;
        EXPECT_EQ(*vk, static_cast<std::uint32_t>(VK_F1) + n - 1u);
    }
    for (const char* bad : {"", "F", "F0", "F13", "F01", "f1", "Ctrl+F1", "Insert", "F100", "1"}) {
        EXPECT_FALSE(pz::overlay::parse_overlay_hotkey(bad).has_value()) << bad;
    }
}

TEST(OverlayPresentHook, CreateRefusesAnUnknownHotkeyAndAnOutOfRangeRefreshRate) {
    OverlayPresentHookOptions o{};
    EXPECT_TRUE(OverlayPresentHook::create(o).has_value());
    o.hotkey = "Home";
    EXPECT_FALSE(OverlayPresentHook::create(o).has_value());
    o.hotkey = "F5";
    o.refresh_rate_hz = 0;
    EXPECT_FALSE(OverlayPresentHook::create(o).has_value());
    o.refresh_rate_hz = 61;
    EXPECT_FALSE(OverlayPresentHook::create(o).has_value());
}

TEST(OverlayPresentHook, CreateRefusesAppearanceValuesOutsideTheSchemaRanges) {
    for (const std::uint32_t opacity : {20u, 85u, 100u}) {
        OverlayPresentHookOptions o{};
        o.opacity_percent = opacity;
        EXPECT_TRUE(OverlayPresentHook::create(o).has_value()) << opacity;
    }
    for (const std::uint32_t opacity : {0u, 19u, 101u}) {
        OverlayPresentHookOptions o{};
        o.opacity_percent = opacity;
        EXPECT_FALSE(OverlayPresentHook::create(o).has_value()) << opacity;
    }
    for (const std::uint32_t size : {50u, 100u, 250u}) {
        OverlayPresentHookOptions o{};
        o.text_size_percent = size;
        EXPECT_TRUE(OverlayPresentHook::create(o).has_value()) << size;
    }
    for (const std::uint32_t size : {0u, 49u, 251u}) {
        OverlayPresentHookOptions o{};
        o.text_size_percent = size;
        EXPECT_FALSE(OverlayPresentHook::create(o).has_value()) << size;
    }
}

// ---- the hook against a real flip-model swap chain ------------------------------------------------

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

struct Rig {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swapchain;
    ComPtr<ID3D12InfoQueue> info;
    HWND hwnd{nullptr};
    std::wstring cls;
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};

    // The queue must be idle before the swap chain, queue and device are released.
    void wait_idle() {
        if (!device || !queue) return;
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev == nullptr) return;
        if (SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, ev))) {
            WaitForSingleObject(ev, 10000);
        }
        CloseHandle(ev);
    }

    ~Rig() {
        wait_idle();
        swapchain.Reset();
        queue.Reset();
        info.Reset();
        device.Reset();
        if (hwnd != nullptr) DestroyWindow(hwnd);
        if (!cls.empty()) UnregisterClassW(cls.c_str(), GetModuleHandleW(nullptr));
    }

    bool init(DXGI_FORMAT fmt) {
        format = fmt;
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            adapter->GetDesc1(&d);
            if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
                break;
            }
        }
        if (!device) {
            ComPtr<IDXGIAdapter> warp;
            if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
                FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
                return false;
            }
        }
        device.As(&info);
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;
        cls = L"pz_overlay_present_test_" + std::to_wstring(GetCurrentProcessId());
        WNDCLASSW wc{};
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = cls.c_str();
        RegisterClassW(&wc);
        hwnd = CreateWindowExW(0, cls.c_str(), L"pz", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, nullptr, nullptr,
                               wc.hInstance, nullptr);
        if (hwnd == nullptr) return false;
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = 640;
        sd.Height = 360;
        sd.Format = fmt;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> sc1;
        if (FAILED(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1))) return false;
        return SUCCEEDED(sc1.As(&swapchain));
    }

    // Stored CORRUPTION / ERROR messages (info and warning messages are not counted); printed.
    [[nodiscard]] UINT64 error_messages() const {
        if (!info) return 0;
        UINT64 n = 0;
        const UINT64 total = info->GetNumStoredMessagesAllowedByRetrievalFilter();
        for (UINT64 i = 0; i < total; ++i) {
            SIZE_T len = 0;
            if (FAILED(info->GetMessage(i, nullptr, &len)) || len == 0) continue;
            std::vector<std::uint8_t> buf(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            if (FAILED(info->GetMessage(i, m, &len))) continue;
            if (m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || m->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                ++n;
                std::printf("[ d3d12 ] %s\n", m->pDescription);
            }
        }
        return n;
    }
};

pz::abi::PresentHookFrame frame_of(Rig& r, std::uint32_t id, std::uint64_t index) {
    return pz::abi::PresentHookFrame{r.queue.Get(), r.swapchain.Get(), id, index};
}

TEST(OverlayPresentHook, RefusesHdrAndTenBitFormatsOnceAndDrawsNothing) {
    for (const DXGI_FORMAT fmt : {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        Rig rig;
        if (!rig.init(fmt)) GTEST_SKIP() << "no D3D12 device / swap chain for format " << fmt;
        auto hook = OverlayPresentHook::create({});
        ASSERT_TRUE(hook.has_value());
        for (std::uint64_t i = 0; i < 4; ++i) {
            (*hook)->before_present(frame_of(rig, 1, i));
            ASSERT_TRUE(SUCCEEDED(rig.swapchain->Present(0, 0)));
        }
        const auto c = (*hook)->counters();
        EXPECT_EQ(c.presents_seen, 4u);
        EXPECT_EQ(c.frames_drawn, 0u);
        EXPECT_EQ(c.unsupported_format_refusals, 1u) << "reported once, not once per present";
        EXPECT_NE(c.unsupported_format_reason.find("not an 8-bit RGBA/BGRA UNORM"), std::string::npos)
            << c.unsupported_format_reason;
        EXPECT_EQ(c.presents_skipped, 4u);  // the overlay is visible but not drawn
        EXPECT_EQ(rig.error_messages(), 0u);
        (*hook)->on_guest_exit();
        EXPECT_EQ((*hook)->live_swapchains(), 0u);
    }
}

TEST(OverlayPresentHook, DrawsOnRgba8AndBgra8ThenReleasesEverythingWithoutDebugLayerMessages) {
    for (const DXGI_FORMAT fmt : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM}) {
        Rig rig;
        if (!rig.init(fmt)) GTEST_SKIP() << "no D3D12 device / swap chain for format " << fmt;
        OverlayPresentHookOptions o{};
        o.mode = pz::overlay::OverlayMode::Detailed;
        o.readback_after_drawn_frame = 3;
        auto hook = OverlayPresentHook::create(o);
        ASSERT_TRUE(hook.has_value());
        for (std::uint64_t i = 0; i < 6; ++i) {
            (*hook)->before_present(frame_of(rig, 7, i));
            ASSERT_TRUE(SUCCEEDED(rig.swapchain->Present(0, 0)));
        }
        auto c = (*hook)->counters();
        EXPECT_EQ(c.presents_seen, 6u);
        EXPECT_EQ(c.frames_drawn, 6u) << c.last_skip_reason;
        EXPECT_EQ(c.presents_skipped, 0u) << c.last_skip_reason;
        EXPECT_EQ(c.unsupported_format_refusals, 0u);
        EXPECT_EQ((*hook)->live_swapchains(), 1u);

        const auto rb = (*hook)->take_readback();
        ASSERT_TRUE(rb.has_value());
        EXPECT_EQ(rb->width, 640u);
        EXPECT_EQ(rb->height, 360u);
        EXPECT_EQ(rb->drawn_frame, 3u);
        // The cleared back buffer is black; the overlay panel draws non-black pixels.
        std::uint64_t lit = 0;
        for (std::size_t p = 0; p + 3 < rb->rgba8.size(); p += 4) {
            if (rb->rgba8[p] != 0 || rb->rgba8[p + 1] != 0 || rb->rgba8[p + 2] != 0) ++lit;
        }
        EXPECT_GT(lit, 500u);
        EXPECT_FALSE((*hook)->take_readback().has_value());

        (*hook)->on_swapchain_released(7);  // also what a ResizeBuffers triggers
        EXPECT_EQ((*hook)->live_swapchains(), 0u);
        (*hook)->on_swapchain_released(7);  // unknown id: harmless
        // The hook created no object that is still alive on the device after the release.
        (*hook)->before_present(frame_of(rig, 7, 99));  // lazily recreated after a resize
        EXPECT_EQ((*hook)->counters().frames_drawn, 7u);
        (*hook)->on_guest_exit();
        EXPECT_EQ((*hook)->live_swapchains(), 0u);
        (*hook)->before_present(frame_of(rig, 7, 100));  // ignored after the guest exit
        EXPECT_EQ((*hook)->counters().presents_seen, 7u);
        EXPECT_EQ(rig.error_messages(), 0u);
    }
}

// ---- the quick settings menu through the hook, with an injected key source -----------------------------

// A scripted keyboard: the keys in `down` are down at the next present. The real keyboard is never read.
struct ScriptedKeys {
    std::set<std::uint32_t> down;
};

struct MenuRig {
    Rig rig;
    ScriptedKeys keys;
    std::vector<std::string> calls;
    bool accept{true};
    std::unique_ptr<OverlayPresentHook> hook;
    std::uint64_t present_index{0};

    bool init(bool visible_at_start) {
        if (!rig.init(DXGI_FORMAT_R8G8B8A8_UNORM)) return false;
        OverlayPresentHookOptions o{};
        o.enabled_at_start = visible_at_start;
        o.key_down = [this](std::uint32_t vk) { return keys.down.count(vk) != 0; };
        o.quick_settings.set_vsync = [this](bool v) {
            calls.push_back(std::string("vsync:") + (v ? "1" : "0"));
            return accept;
        };
        o.quick_settings.set_fps_limit = [this](std::uint32_t v) {
            calls.push_back("fps:" + std::to_string(v));
            return accept;
        };
        o.quick_settings.vsync = true;
        o.quick_settings.fps_limit = 0;
        auto h = OverlayPresentHook::create(o);
        if (!h.has_value()) return false;
        hook = std::move(*h);
        return true;
    }

    // One present with exactly `held` down, then one with nothing down (a key press: down edge, release).
    void press(std::initializer_list<std::uint32_t> held) {
        keys.down = held;
        present();
        keys.down.clear();
        present();
    }
    void present() {
        hook->before_present(frame_of(rig, 1, present_index++));
        ASSERT_TRUE(SUCCEEDED(rig.swapchain->Present(0, 0)));
    }
    [[nodiscard]] const pz::overlay::QuickSettingEntry* entry(std::string_view key,
                                                              const std::vector<pz::overlay::QuickSettingEntry>& all) {
        for (const auto& e : all) {
            if (e.key == key) return &e;
        }
        return nullptr;
    }
};

TEST(OverlayPresentMenu, ShiftHotkeyOpensTheMenuNavigatesAndTheSinkSeesExactlyTheExpectedCalls) {
    MenuRig m;
    if (!m.init(false)) GTEST_SKIP() << "no D3D12 device / swap chain";

    // Nothing pressed: hidden overlay, closed menu, nothing drawn.
    m.present();
    EXPECT_FALSE(m.hook->counters().visible);
    EXPECT_FALSE(m.hook->counters().menu_open);
    EXPECT_EQ(m.hook->counters().frames_drawn, 0u);
    // Navigation keys while the menu is closed do nothing.
    m.press({VK_DOWN});
    m.press({VK_RIGHT});
    EXPECT_TRUE(m.calls.empty());
    EXPECT_EQ(m.hook->quick_settings_selected(), 0u);

    // Shift + F10 opens the menu and makes the overlay visible.
    m.press({VK_SHIFT, VK_F10});
    auto c = m.hook->counters();
    EXPECT_TRUE(c.menu_open);
    EXPECT_TRUE(c.visible);
    EXPECT_GT(c.frames_drawn, 0u) << c.last_skip_reason;
    const auto before = m.hook->quick_settings_entries();
    ASSERT_NE(m.entry("overlay.enabled", before), nullptr);
    EXPECT_EQ(m.entry("overlay.enabled", before)->value, "on");  // the real state, not the state at start
    EXPECT_EQ(m.entry("graphics.fpsLimit", before)->value, "unlimited");
    EXPECT_EQ(m.entry("graphics.vsync", before)->value, "on");
    EXPECT_FALSE(m.entry("graphics.frameGeneration", before)->supported);

    // A held navigation key is one press, not one per present.
    m.keys.down = {VK_RIGHT};
    m.present();
    m.present();
    m.present();
    m.keys.down.clear();
    m.present();
    EXPECT_EQ(m.calls, (std::vector<std::string>{"fps:30"}));

    // Down to VSync, Enter flips it; Down to frame generation (unsupported): Right / Enter do nothing.
    m.press({VK_DOWN});
    EXPECT_EQ(m.hook->quick_settings_selected(), 1u);
    m.press({VK_RETURN});
    m.press({VK_DOWN});
    EXPECT_EQ(m.hook->quick_settings_selected(), 2u);
    m.press({VK_RIGHT});
    m.press({VK_RETURN});
    m.press({VK_LEFT});
    EXPECT_EQ(m.calls, (std::vector<std::string>{"fps:30", "vsync:0"}));
    const auto after = m.hook->quick_settings_entries();
    EXPECT_EQ(m.entry("graphics.fpsLimit", after)->value, "30 FPS");
    EXPECT_EQ(m.entry("graphics.vsync", after)->value, "off");
    EXPECT_TRUE(m.entry("graphics.frameGeneration", after)->value.empty());

    // A rejected change: the value shown stays the old one.
    m.accept = false;
    m.press({VK_UP});
    m.press({VK_UP});
    ASSERT_EQ(m.hook->quick_settings_selected(), 0u);
    m.press({VK_RIGHT});
    EXPECT_EQ(m.calls.back(), "fps:60");
    const auto rejected = m.hook->quick_settings_entries();
    EXPECT_EQ(m.entry("graphics.fpsLimit", rejected)->value, "30 FPS");
    EXPECT_TRUE(m.entry("graphics.fpsLimit", rejected)->failed);

    // The overlay's own entries are applied to the overlay without any sink: opacity down.
    for (int i = 0; i < 12; ++i) m.press({VK_DOWN});  // opacity is the 13th entry (the vibration row sits before the overlay's)
    m.press({VK_LEFT});
    EXPECT_EQ(m.entry("overlay.opacity", m.hook->quick_settings_entries())->value, "95%");

    // Escape closes the menu; the overlay stays visible; keys no longer reach the menu.
    const auto calls_before_close = m.calls;
    m.press({VK_ESCAPE});
    c = m.hook->counters();
    EXPECT_FALSE(c.menu_open);
    EXPECT_TRUE(c.visible);
    m.press({VK_LEFT});
    m.press({VK_RETURN});
    EXPECT_EQ(m.calls, calls_before_close);
    EXPECT_EQ(m.hook->counters().presents_skipped, 0u) << m.hook->counters().last_skip_reason;
    EXPECT_EQ(m.rig.error_messages(), 0u);
}

TEST(OverlayPresentMenu, PlainHotkeyStillTogglesVisibilityAndShiftHotkeyClosesTheMenu) {
    MenuRig m;
    if (!m.init(true)) GTEST_SKIP() << "no D3D12 device / swap chain";
    m.present();
    EXPECT_TRUE(m.hook->counters().visible);
    m.press({VK_F10});
    EXPECT_FALSE(m.hook->counters().visible);
    EXPECT_FALSE(m.hook->counters().menu_open) << "the plain hotkey never opens the menu";
    const std::uint64_t drawn = m.hook->counters().frames_drawn;
    m.present();
    EXPECT_EQ(m.hook->counters().frames_drawn, drawn) << "hidden: nothing drawn";
    m.press({VK_F10});
    EXPECT_TRUE(m.hook->counters().visible);

    m.press({VK_SHIFT, VK_F10});
    EXPECT_TRUE(m.hook->counters().menu_open);
    // The plain hotkey hides the monitor but the menu stays open and is still drawn.
    m.press({VK_F10});
    auto c = m.hook->counters();
    EXPECT_FALSE(c.visible);
    EXPECT_TRUE(c.menu_open);
    EXPECT_EQ(m.entry("overlay.enabled", m.hook->quick_settings_entries())->value, "off");
    const std::uint64_t drawn_open = c.frames_drawn;
    m.present();
    EXPECT_GT(m.hook->counters().frames_drawn, drawn_open) << "the menu is drawn on a hidden overlay";
    m.press({VK_SHIFT, VK_F10});
    c = m.hook->counters();
    EXPECT_FALSE(c.menu_open);
    EXPECT_FALSE(c.visible);
    EXPECT_EQ(m.hook->counters().presents_skipped, 0u) << c.last_skip_reason;
    EXPECT_TRUE(m.calls.empty());
    EXPECT_EQ(m.rig.error_messages(), 0u);
}

TEST(OverlayPresentMenu, WithoutAPresenterSinkVsyncAndFpsLimitAreShownUnsupported) {
    Rig rig;
    if (!rig.init(DXGI_FORMAT_R8G8B8A8_UNORM)) GTEST_SKIP() << "no D3D12 device / swap chain";
    std::set<std::uint32_t> down;
    OverlayPresentHookOptions o{};
    o.key_down = [&](std::uint32_t vk) { return down.count(vk) != 0; };
    auto hook = OverlayPresentHook::create(o);
    ASSERT_TRUE(hook.has_value());
    down = {VK_SHIFT, VK_F10};
    (*hook)->before_present(frame_of(rig, 1, 0));
    ASSERT_TRUE(SUCCEEDED(rig.swapchain->Present(0, 0)));
    EXPECT_TRUE((*hook)->counters().menu_open);
    const auto entries = (*hook)->quick_settings_entries();
    for (const auto& e : entries) {
        if (e.key == "graphics.vsync" || e.key == "graphics.fpsLimit") {
            EXPECT_FALSE(e.supported) << e.key;
            EXPECT_TRUE(e.value.empty()) << e.key;
        }
        if (e.key == "overlay.opacity") EXPECT_TRUE(e.supported);
    }
    (*hook)->on_guest_exit();
}

// ---- controller navigation, dialogs and input isolation through the hook -----------------------------------------

namespace hb = pz::abi::host_pad_button;

// MenuRig with scripted pads, a scripted clock and the capture signal.
struct PadRig {
    Rig rig;
    std::array<std::optional<pz::abi::HostGamepadState>, pz::abi::kConsoleGamepadSlots> pads{};
    std::uint64_t now{1000};
    std::vector<bool> captures;
    std::vector<std::string> calls;
    ScriptedKeys keys;
    std::unique_ptr<OverlayPresentHook> hook;
    std::uint64_t present_index{0};

    bool init(bool visible_at_start, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM) {
        if (!rig.init(format)) return false;
        OverlayPresentHookOptions o{};
        o.enabled_at_start = visible_at_start;
        o.key_down = [this](std::uint32_t vk) { return keys.down.count(vk) != 0; };
        o.pad_state = [this](std::uint32_t slot, pz::abi::HostGamepadState& out) {
            if (!pads[slot].has_value()) return false;
            out = *pads[slot];
            return true;
        };
        o.now_ms = [this] { return now; };
        o.input_capture = [this](bool captured) { captures.push_back(captured); };
        o.quick_settings.set_vsync = [this](bool v) {
            calls.push_back(std::string("vsync:") + (v ? "1" : "0"));
            return true;
        };
        o.quick_settings.set_fps_limit = [this](std::uint32_t v) {
            calls.push_back("fps:" + std::to_string(v));
            return true;
        };
        o.quick_settings.vsync = true;
        o.quick_settings.fps_limit = 0;
        auto h = OverlayPresentHook::create(o);
        if (!h.has_value()) return false;
        hook = std::move(*h);
        return true;
    }
    // One present with pad 0 showing `buttons` (and the clock advanced by `dt`).
    void present(std::uint16_t buttons, std::uint64_t dt = 16) {
        pads[0] = pz::abi::HostGamepadState{};
        pads[0]->buttons = buttons;
        step(dt);
    }
    void step(std::uint64_t dt = 16) {
        now += dt;
        hook->before_present(frame_of(rig, 1, present_index++));
        ASSERT_TRUE(SUCCEEDED(rig.swapchain->Present(0, 0)));
    }
    void press(std::uint16_t buttons) {
        present(buttons);
        present(0);
    }
};

TEST(OverlayPresentPad, TheChordOpensAndClosesTheMenuAndTheTitleIsToldItsInputIsHeldOnlyWhileItIsOpen) {
    PadRig p;
    if (!p.init(false)) GTEST_SKIP() << "no D3D12 device / swap chain";
    p.present(0);
    // Three of the four buttons: nothing.
    p.present(hb::kLeftShoulder | hb::kRightShoulder | hb::kBack);
    EXPECT_FALSE(p.hook->counters().menu_open);
    EXPECT_TRUE(p.captures.empty());
    p.present(pz::overlay::kOverlayPadChord);
    EXPECT_TRUE(p.hook->counters().menu_open);
    EXPECT_TRUE(p.hook->counters().visible);
    EXPECT_EQ(p.captures, (std::vector<bool>{true}));
    // The chord still held, then let go: the menu stays open and nothing was pressed inside it.
    p.present(pz::overlay::kOverlayPadChord);
    p.present(0);
    EXPECT_TRUE(p.hook->counters().menu_open);
    EXPECT_EQ(p.hook->quick_settings_selected(), 0u);
    EXPECT_TRUE(p.calls.empty());
    // The chord again closes it.
    p.present(pz::overlay::kOverlayPadChord);
    EXPECT_FALSE(p.hook->counters().menu_open);
    EXPECT_EQ(p.captures, (std::vector<bool>{true, false}));
    p.present(0);
    // A pad that is not connected is no input.
    p.pads[0].reset();
    p.step();
    EXPECT_EQ(p.hook->counters().presents_skipped, 0u) << p.hook->counters().last_skip_reason;
    EXPECT_EQ(p.rig.error_messages(), 0u);
}

TEST(OverlayPresentPad, TheDpadMovesRepeatsAAndChangesAndBCloses) {
    PadRig p;
    if (!p.init(true)) GTEST_SKIP() << "no D3D12 device / swap chain";
    p.present(0);
    p.press(pz::overlay::kOverlayPadChord);  // open (the chord closes at its edge only when held: opens here)
    ASSERT_TRUE(p.hook->counters().menu_open);
    // Down once: VSync. Held down for a second: repeats (400 ms, then every 100 ms) - fps limit row is 0, vsync 1.
    p.present(hb::kDpadDown);
    EXPECT_EQ(p.hook->quick_settings_selected(), 1u);
    for (int i = 0; i < 9; ++i) p.present(hb::kDpadDown, 50);  // 450 ms: the delay passed once (at 400), the interval not yet
    EXPECT_EQ(p.hook->quick_settings_selected(), 2u) << "one repeat after the delay";
    p.present(0);
    // A changes the selected value: back up to VSync, A flips it.
    p.press(hb::kDpadUp);
    ASSERT_EQ(p.hook->quick_settings_selected(), 1u);
    p.press(hb::kA);
    EXPECT_EQ(p.calls, (std::vector<std::string>{"vsync:0"}));
    // The left stick moves too: down is negative Y.
    p.pads[0] = pz::abi::HostGamepadState{};
    p.pads[0]->left_y = -30000;
    p.step();
    EXPECT_EQ(p.hook->quick_settings_selected(), 2u);
    p.present(0);
    // B closes.
    p.press(hb::kB);
    EXPECT_FALSE(p.hook->counters().menu_open);
    EXPECT_EQ(p.captures, (std::vector<bool>{true, false}));
    // Closed: A and the d-pad do nothing.
    p.press(hb::kA);
    p.press(hb::kDpadDown);
    EXPECT_EQ(p.calls, (std::vector<std::string>{"vsync:0"}));
    EXPECT_EQ(p.rig.error_messages(), 0u);
}

TEST(OverlayPresentPad, AButtonHeldWhenTheMenuOpensIsNotAPressInsideIt) {
    PadRig p;
    if (!p.init(true)) GTEST_SKIP() << "no D3D12 device / swap chain";
    p.present(0);
    // A is held while the chord is completed (and stays held after).
    p.present(pz::overlay::kOverlayPadChord | hb::kA);
    ASSERT_TRUE(p.hook->counters().menu_open);
    p.present(hb::kA);
    p.present(hb::kA);
    EXPECT_TRUE(p.calls.empty()) << "the A that was down when the menu opened did not change a setting";
    p.present(0);
    p.press(hb::kA);
    EXPECT_EQ(p.calls.size(), 1u);
}

// A scripted `GameUiHost` client: the hook as the console services use it.
TEST(OverlayPresentPad, ADialogIsModalAnsweredByControllerOrKeyboardAndOnlyThenTheCallbackRuns) {
    PadRig p;
    if (!p.init(false)) GTEST_SKIP() << "no D3D12 device / swap chain";
    p.present(0);
    std::vector<std::pair<std::uint64_t, std::uint32_t>> answers;
    const auto make = [](std::vector<std::string> buttons, std::uint32_t def, std::uint32_t cancel) {
        pz::abi::GameUiMessageDialog d;
        d.title = "T";
        d.text = "body";
        d.buttons = std::move(buttons);
        d.default_button = def;
        d.cancel_button = cancel;
        return d;
    };
    // Malformed: refused, counted, no capture.
    EXPECT_FALSE(p.hook->show_message_dialog(1, make({}, 0, 0), [](std::uint32_t) {}));
    EXPECT_FALSE(p.hook->show_message_dialog(1, make({"A"}, 3, 0), [](std::uint32_t) {}));
    EXPECT_FALSE(p.hook->show_message_dialog(1, make({"A"}, 0, 0), nullptr));
    EXPECT_EQ(p.hook->counters().dialogs_refused, 3u);
    EXPECT_TRUE(p.captures.empty());

    ASSERT_TRUE(p.hook->show_message_dialog(10, make({"Yes", "No", "Later"}, 0, 2),
                                            [&](std::uint32_t b) { answers.emplace_back(10, b); }));
    ASSERT_TRUE(p.hook->show_message_dialog(11, make({"OK"}, 0, 0), [&](std::uint32_t b) { answers.emplace_back(11, b); }));
    EXPECT_EQ(p.captures, (std::vector<bool>{true})) << "the input is held from the moment a dialog is queued";
    EXPECT_TRUE(p.hook->counters().dialog_open);
    p.present(0);  // drawn on a hidden overlay
    EXPECT_GT(p.hook->counters().frames_drawn, 0u) << p.hook->counters().last_skip_reason;
    EXPECT_FALSE(p.hook->counters().visible);
    EXPECT_TRUE(answers.empty()) << "nothing answers a dialog on its own";

    // The chord does not open the menu behind a dialog.
    p.press(pz::overlay::kOverlayPadChord);
    EXPECT_FALSE(p.hook->counters().menu_open);
    EXPECT_TRUE(answers.empty());
    // Controller: Right twice, A -> the third button.
    p.press(hb::kDpadRight);
    p.press(hb::kDpadRight);
    p.press(hb::kA);
    ASSERT_EQ(answers.size(), 1u);
    EXPECT_EQ(answers[0], (std::pair<std::uint64_t, std::uint32_t>{10, 2u}));
    EXPECT_TRUE(p.hook->counters().dialog_open) << "the second dialog is now shown";
    EXPECT_EQ(p.captures, (std::vector<bool>{true}));
    // Keyboard: Escape is that dialog's cancel button (its only one).
    p.keys.down = {VK_ESCAPE};
    p.step();
    p.keys.down.clear();
    p.step();
    ASSERT_EQ(answers.size(), 2u);
    EXPECT_EQ(answers[1], (std::pair<std::uint64_t, std::uint32_t>{11, 0u}));
    EXPECT_FALSE(p.hook->counters().dialog_open);
    EXPECT_EQ(p.hook->counters().dialogs_answered, 2u);
    EXPECT_EQ(p.captures, (std::vector<bool>{true, false}));
    EXPECT_EQ(p.hook->counters().presents_skipped, 0u) << p.hook->counters().last_skip_reason;

    // A withdrawn dialog gets no answer, and the hook lets the input go.
    ASSERT_TRUE(p.hook->show_message_dialog(12, make({"X", "Y"}, 1, 0), [&](std::uint32_t b) { answers.emplace_back(12, b); }));
    EXPECT_EQ(p.captures, (std::vector<bool>{true, false, true}));
    p.hook->withdraw_dialog(12);
    EXPECT_EQ(p.captures, (std::vector<bool>{true, false, true, false}));
    p.press(hb::kA);
    EXPECT_EQ(answers.size(), 2u);
    // At guest exit open dialogs are dropped unanswered.
    ASSERT_TRUE(p.hook->show_message_dialog(13, make({"X"}, 0, 0), [&](std::uint32_t b) { answers.emplace_back(13, b); }));
    p.hook->on_guest_exit();
    EXPECT_EQ(answers.size(), 2u);
    EXPECT_EQ(p.captures.back(), false);
    EXPECT_FALSE(p.hook->show_message_dialog(14, make({"X"}, 0, 0), [](std::uint32_t) {})) << "a closed hook takes no dialog";
    EXPECT_EQ(p.rig.error_messages(), 0u);
}

// A dialog the overlay took and then cannot draw (an HDR back buffer is not drawn to) must not hold the title's
// input: after a few presents with nothing drawn the hook withdraws it, runs its failure callback instead of
// the answer, and gives the input back. A person's later presses answer nothing.
TEST(OverlayPresentPad, ADialogThatCannotBeDrawnIsWithdrawnWithAFailureAndTheInputIsGivenBack) {
    PadRig p;
    if (!p.init(false, DXGI_FORMAT_R16G16B16A16_FLOAT)) GTEST_SKIP() << "no D3D12 device / swap chain";
    std::vector<std::string> events;
    pz::abi::GameUiMessageDialog d;
    d.title = "T";
    d.text = "body";
    d.buttons = {"Yes", "No"};
    ASSERT_TRUE(p.hook->show_message_dialog(
        7, d, [&](std::uint32_t b) { events.push_back("chosen:" + std::to_string(b)); },
        [&] { events.push_back("failed"); }));
    EXPECT_EQ(p.captures, (std::vector<bool>{true}));
    // The first presents cannot draw it; the input stays held for a few, then not any longer.
    for (std::uint32_t i = 0; i + 1u < OverlayPresentHook::kUndrawableDialogPresents; ++i) {
        p.present(0);
        EXPECT_TRUE(events.empty());
        EXPECT_TRUE(p.hook->counters().dialog_open);
    }
    p.present(0);
    EXPECT_EQ(events, (std::vector<std::string>{"failed"}));
    EXPECT_FALSE(p.hook->counters().dialog_open);
    EXPECT_EQ(p.hook->counters().dialogs_abandoned, 1u);
    EXPECT_EQ(p.hook->counters().frames_drawn, 0u);
    EXPECT_EQ(p.captures, (std::vector<bool>{true, false}));
    // Scripted input afterwards (A, Enter, Escape) answers nothing and takes nothing.
    p.press(hb::kA);
    p.keys.down = {VK_RETURN};
    p.step();
    p.keys.down = {VK_ESCAPE};
    p.step();
    p.keys.down.clear();
    p.step();
    EXPECT_EQ(events, (std::vector<std::string>{"failed"}));
    EXPECT_EQ(p.hook->counters().dialogs_answered, 0u);
    EXPECT_EQ(p.captures, (std::vector<bool>{true, false}));
    // A dialog queued behind the first would have failed with it: two at once both fail, once each.
    ASSERT_TRUE(p.hook->show_message_dialog(8, d, [&](std::uint32_t) { events.push_back("chosen:8"); },
                                            [&] { events.push_back("failed:8"); }));
    ASSERT_TRUE(p.hook->show_message_dialog(9, d, [&](std::uint32_t) { events.push_back("chosen:9"); },
                                            [&] { events.push_back("failed:9"); }));
    for (std::uint32_t i = 0; i < OverlayPresentHook::kUndrawableDialogPresents; ++i) p.present(0);
    EXPECT_EQ(events.size(), 3u);
    EXPECT_EQ(p.hook->counters().dialogs_abandoned, 3u);
    EXPECT_EQ(p.captures, (std::vector<bool>{true, false, true, false}));
    // A withdrawn dialog is not reported failed.
    ASSERT_TRUE(p.hook->show_message_dialog(10, d, [&](std::uint32_t) {}, [&] { events.push_back("failed:10"); }));
    p.hook->withdraw_dialog(10);
    for (std::uint32_t i = 0; i < OverlayPresentHook::kUndrawableDialogPresents; ++i) p.present(0);
    EXPECT_EQ(events.size(), 3u);
}

// ---- end to end through the DXGI bridge -----------------------------------------------------------

const std::filesystem::path kWindowedDir{PZ_M11_WINDOWED_DIR};

const std::string* evidence(const pz::app::GateResult& g, const std::string& key) {
    for (const auto& [k, v] : g.evidence) {
        if (k == key) return &v;
    }
    return nullptr;
}

std::string evidence_or(const pz::app::GateResult& g, const std::string& key) {
    const std::string* v = evidence(g, key);
    return v != nullptr ? *v : std::string("<absent>");
}

pz::app::GuestGateRunOptions windowed_options() {
    pz::app::GuestGateRunOptions o{};
    o.exe = kWindowedDir / "m11_md_windowed_d3d12_app.exe";
    o.guest_arguments = {L"--frames", L"3"};
    o.timeout = std::chrono::seconds{60};
    o.runtime_baseline_commit = "test";
    o.frames_to_capture = {1};
    return o;
}

std::string describe(const pz::app::AppGateReport& r) {
    std::string s;
    for (const auto& g : r.gates) {
        s += std::string(pz::app::to_string(g.id)) + " " + std::string(pz::app::to_string(g.state)) + ": " + g.summary + "\n";
    }
    return s;
}

TEST(OverlayPresent, WindowedGuestGatesEndAsWithoutTheOverlayAndTheFrameCaptureIsUnchanged) {
    const auto base = pz::app::run_application_gates(windowed_options());
    ASSERT_TRUE(base.error.empty()) << base.error;
    ASSERT_TRUE(base.report.passed_through(GateId::G7)) << describe(base.report);
    EXPECT_FALSE(base.overlay.has_value());

    auto opt = windowed_options();
    opt.overlay.enabled = true;
    opt.overlay.mode = "developer";
    opt.overlay.shortcut = "F10";
    opt.overlay.refresh_rate_hz = 10;
    opt.overlay.readback_after_drawn_frame = 3;
    const auto with = pz::app::run_application_gates(opt);
    ASSERT_TRUE(with.error.empty()) << with.error;
    ASSERT_TRUE(with.report.passed_through(GateId::G7)) << describe(with.report);

    // G1..G7 end exactly as without the overlay.
    for (std::size_t i = 0; i <= static_cast<std::size_t>(GateId::G7); ++i) {
        EXPECT_EQ(with.report.gates[i].state, base.report.gates[i].state) << i;
    }
    EXPECT_EQ(with.report.highest_passed_gate(), base.report.highest_passed_gate());
    const auto& g7 = with.report.gates[static_cast<std::size_t>(GateId::G7)];
    const auto& g7_base = base.report.gates[static_cast<std::size_t>(GateId::G7)];
    // The capture happens before the hook: the judged frame is the guest's own.
    EXPECT_EQ(evidence_or(g7, "image.fnv1a64"), evidence_or(g7_base, "image.fnv1a64"));
    EXPECT_NE(evidence_or(g7, "image.fnv1a64"), "<absent>");
    EXPECT_EQ(evidence_or(g7, "debug_layer.error_count"), "0");
    EXPECT_EQ(evidence_or(with.report.gates[static_cast<std::size_t>(GateId::G5)], "infoqueue.errors"), "0");
    EXPECT_EQ(evidence_or(with.report.gates[static_cast<std::size_t>(GateId::G5)], "infoqueue.corruption"), "0");

    ASSERT_TRUE(with.overlay.has_value());
    const auto& ov = *with.overlay;
    EXPECT_GT(ov.frames_drawn, 0u) << ov.last_skip_reason;
    EXPECT_EQ(ov.presents_seen, ov.frames_drawn + ov.presents_skipped);
    EXPECT_EQ(ov.presents_skipped, 0u) << ov.last_skip_reason;
    EXPECT_EQ(ov.unsupported_format_refusals, 0u) << ov.unsupported_format_reason;
    EXPECT_EQ(ov.bridge_hook_calls, ov.presents_seen);
    EXPECT_EQ(ov.bridge_hook_skips, 0u);
    EXPECT_EQ(ov.leaked_swapchains, 0u);
    EXPECT_EQ(ov.swapchains_held_after_exit, 0u);

    // Nothing of the hook is counted as the guest's, and nothing is left on the device.
    ASSERT_TRUE(with.exit.has_value());
    ASSERT_TRUE(base.exit.has_value());
    EXPECT_TRUE(with.exit->unreleased_host_objects.evaluated);
    EXPECT_EQ(with.exit->unreleased_host_objects.total, base.exit->unreleased_host_objects.total);
    EXPECT_EQ(with.exit->unreleased_host_objects.total, 0u);

    // A real guest frame with the overlay on it, for a human to look at.
    ASSERT_EQ(ov.readback_rgba8.size(), static_cast<std::size_t>(ov.readback_width) * ov.readback_height * 4u);
    ASSERT_GT(ov.readback_width, 0u);
    pz::app::RgbaImage img{};
    img.width = ov.readback_width;
    img.height = ov.readback_height;
    img.rgba = ov.readback_rgba8;
    std::filesystem::path out_dir{PZ_OVERLAY_PRESENT_OUTPUT_DIR};
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    const auto png = out_dir / "overlay_on_guest_frame.png";
    const auto st = pz::app::write_png_rgba8(png, img);
    EXPECT_TRUE(st.has_value());
    std::printf("[ overlay ] guest frame with overlay: %s (%ux%u)\n", png.string().c_str(), img.width, img.height);
}

// The same seam on the console path: a console guest presents with PresentX into the console
// provider's swap chain, and the overlay is drawn there after the capture.
TEST(OverlayPresent, ConsoleGuestFramesCarryTheOverlayAndTheGatesEndAsWithoutIt) {
    const std::filesystem::path exe = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR} / "console_frame_app.exe";
    if (!std::filesystem::exists(exe)) {
        GTEST_SKIP() << "console_frame_app.exe was not built (no dxc.exe with dxil.dll at build time)";
    }
    pz::app::GuestGateRunOptions base_opt{};
    base_opt.exe = exe;
    base_opt.timeout = std::chrono::seconds{60};
    base_opt.runtime_baseline_commit = "test";
    base_opt.frames_to_capture = {7};
    const auto base = pz::app::run_application_gates(base_opt);
    ASSERT_TRUE(base.error.empty()) << base.error;
    ASSERT_TRUE(base.report.passed_through(GateId::G7)) << describe(base.report);
    EXPECT_FALSE(base.overlay.has_value());

    auto opt = base_opt;
    opt.overlay.enabled = true;
    opt.overlay.mode = "developer";
    opt.overlay.shortcut = "F10";
    opt.overlay.refresh_rate_hz = 10;
    opt.overlay.readback_after_drawn_frame = 20;
    const auto with = pz::app::run_application_gates(opt);
    ASSERT_TRUE(with.error.empty()) << with.error;
    ASSERT_TRUE(with.report.passed_through(GateId::G7)) << describe(with.report);

    for (std::size_t i = 0; i <= static_cast<std::size_t>(GateId::G7); ++i) {
        EXPECT_EQ(with.report.gates[i].state, base.report.gates[i].state) << i;
    }
    const auto& g7 = with.report.gates[static_cast<std::size_t>(GateId::G7)];
    const auto& g7_base = base.report.gates[static_cast<std::size_t>(GateId::G7)];
    EXPECT_EQ(evidence_or(g7, "image.fnv1a64"), evidence_or(g7_base, "image.fnv1a64"));
    EXPECT_NE(evidence_or(g7, "image.fnv1a64"), "<absent>");
    EXPECT_EQ(evidence_or(g7, "debug_layer.error_count"), "0");
    EXPECT_EQ(evidence_or(with.report.gates[static_cast<std::size_t>(GateId::G5)], "infoqueue.errors"), "0");

    ASSERT_TRUE(with.overlay.has_value());
    const auto& ov = *with.overlay;
    EXPECT_EQ(ov.presents_seen, 30u);
    EXPECT_EQ(ov.frames_drawn, 30u) << ov.last_skip_reason;
    EXPECT_EQ(ov.presents_skipped, 0u) << ov.last_skip_reason;
    EXPECT_EQ(ov.unsupported_format_refusals, 0u) << ov.unsupported_format_reason;
    EXPECT_EQ(ov.bridge_hook_calls, 30u);
    EXPECT_EQ(ov.bridge_hook_skips, 0u);
    EXPECT_EQ(ov.leaked_swapchains, 0u);
    EXPECT_EQ(ov.swapchains_held_after_exit, 0u);

    ASSERT_TRUE(with.exit.has_value());
    EXPECT_TRUE(with.exit->unreleased_host_objects.evaluated);
    EXPECT_EQ(with.exit->unreleased_host_objects.total, 0u);

    ASSERT_EQ(ov.readback_rgba8.size(), static_cast<std::size_t>(ov.readback_width) * ov.readback_height * 4u);
    ASSERT_GT(ov.readback_width, 0u);
    pz::app::RgbaImage img{};
    img.width = ov.readback_width;
    img.height = ov.readback_height;
    img.rgba = ov.readback_rgba8;
    std::filesystem::path out_dir{PZ_OVERLAY_PRESENT_OUTPUT_DIR};
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    const auto png = out_dir / "overlay_on_console_frame.png";
    EXPECT_TRUE(pz::app::write_png_rgba8(png, img).has_value());
    std::printf("[ overlay ] console frame with overlay: %s (%ux%u)\n", png.string().c_str(), img.width, img.height);
}

// The appearance settings reach the console path's hook through the run options: the same guest,
// the same frame, the panel in the top-left corner in one run and in the bottom-right in the other.
TEST(OverlayPresent, ConsoleGuestPanelFollowsTheConfiguredCorner) {
    const std::filesystem::path exe = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR} / "console_frame_app.exe";
    if (!std::filesystem::exists(exe)) {
        GTEST_SKIP() << "console_frame_app.exe was not built (no dxc.exe with dxil.dll at build time)";
    }
    const auto run_in = [&](const char* position) {
        pz::app::GuestGateRunOptions opt{};
        opt.exe = exe;
        opt.timeout = std::chrono::seconds{60};
        opt.runtime_baseline_commit = "test";
        opt.frames_to_capture = {7};
        opt.overlay.enabled = true;
        opt.overlay.mode = "minimal";
        opt.overlay.position = position;
        opt.overlay.opacity_percent = 100;
        opt.overlay.text_size_percent = 100;
        opt.overlay.readback_after_drawn_frame = 20;
        return pz::app::run_application_gates(opt);
    };
    const auto top_left = run_in("top-left");
    const auto bottom_right = run_in("bottom-right");
    ASSERT_TRUE(top_left.error.empty()) << top_left.error;
    ASSERT_TRUE(bottom_right.error.empty()) << bottom_right.error;
    ASSERT_TRUE(top_left.overlay.has_value());
    ASSERT_TRUE(bottom_right.overlay.has_value());
    const auto& a = *top_left.overlay;
    const auto& b = *bottom_right.overlay;
    EXPECT_EQ(a.frames_drawn, 30u) << a.last_skip_reason;
    EXPECT_EQ(b.frames_drawn, 30u) << b.last_skip_reason;
    ASSERT_GT(a.readback_width, 0u);
    ASSERT_EQ(a.readback_width, b.readback_width);
    ASSERT_EQ(a.readback_height, b.readback_height);
    ASSERT_EQ(a.readback_rgba8.size(), b.readback_rgba8.size());
    ASSERT_EQ(a.readback_rgba8.size(), static_cast<std::size_t>(a.readback_width) * a.readback_height * 4u);

    // Pixels that differ between the two runs, split into the upper-left and the lower-right quarter:
    // the panel is in the first of them in one run and in the other in the second.
    std::size_t upper_left = 0;
    std::size_t lower_right = 0;
    for (std::uint32_t y = 0; y < a.readback_height; ++y) {
        for (std::uint32_t x = 0; x < a.readback_width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * a.readback_width + x) * 4u;
            if (!std::equal(a.readback_rgba8.begin() + static_cast<std::ptrdiff_t>(i),
                            a.readback_rgba8.begin() + static_cast<std::ptrdiff_t>(i) + 4,
                            b.readback_rgba8.begin() + static_cast<std::ptrdiff_t>(i))) {
                if (x < a.readback_width / 2u && y < a.readback_height / 2u) {
                    ++upper_left;
                } else if (x >= a.readback_width / 2u && y >= a.readback_height / 2u) {
                    ++lower_right;
                }
            }
        }
    }
    EXPECT_GT(upper_left, 500u);
    EXPECT_GT(lower_right, 500u);

    pz::app::RgbaImage img{};
    img.width = b.readback_width;
    img.height = b.readback_height;
    img.rgba = b.readback_rgba8;
    std::filesystem::path out_dir{PZ_OVERLAY_PRESENT_OUTPUT_DIR};
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    const auto png = out_dir / "overlay_on_console_frame_bottom_right.png";
    EXPECT_TRUE(pz::app::write_png_rgba8(png, img).has_value());
    std::printf("[ overlay ] console frame with the overlay bottom-right: %s\n", png.string().c_str());
}

}  // namespace
