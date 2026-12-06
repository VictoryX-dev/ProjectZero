// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/overlay/overlay.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cfloat>
#include <cstdio>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <wrl/client.h>

#include "imgui.h"
#include "imgui_impl_dx12.h"

namespace pz::overlay {

namespace {

constexpr std::uint32_t kSrvHeapSize = 64;
constexpr std::uint64_t kRefreshIntervalNs = 100'000'000ULL;  // stats / metrics refresh: 10 Hz

constexpr ImVec4 kAccent{0x8B / 255.0F, 0x5C / 255.0F, 0xF6 / 255.0F, 1.0F};  // #8B5CF6
constexpr ImVec4 kPanelBg{0.070F, 0.074F, 0.086F, 0.90F};
constexpr ImVec4 kPanelBorder{0.200F, 0.205F, 0.240F, 0.95F};
constexpr ImVec4 kText{0.905F, 0.910F, 0.940F, 1.0F};
constexpr ImVec4 kTextDim{0.560F, 0.570F, 0.640F, 1.0F};
constexpr ImVec4 kBarBg{0.140F, 0.145F, 0.175F, 1.0F};
constexpr ImVec4 kTextDisabled{0.400F, 0.410F, 0.460F, 1.0F};
constexpr ImVec4 kWarn{0.950F, 0.560F, 0.250F, 1.0F};

struct SrvAllocator {
    ID3D12DescriptorHeap* heap{nullptr};
    UINT increment{0};
    std::array<bool, kSrvHeapSize> used{};

    static SrvAllocator& from(ImGui_ImplDX12_InitInfo* info) { return *static_cast<SrvAllocator*>(info->UserData); }

    static void alloc(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
        SrvAllocator& a = from(info);
        for (std::uint32_t i = 0; i < kSrvHeapSize; ++i) {
            if (!a.used[i]) {
                a.used[i] = true;
                *cpu = a.heap->GetCPUDescriptorHandleForHeapStart();
                cpu->ptr += static_cast<SIZE_T>(i) * a.increment;
                *gpu = a.heap->GetGPUDescriptorHandleForHeapStart();
                gpu->ptr += static_cast<UINT64>(i) * a.increment;
                return;
            }
        }
        *cpu = {};
        *gpu = {};
    }

    static void release(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
        SrvAllocator& a = from(info);
        const SIZE_T base = a.heap->GetCPUDescriptorHandleForHeapStart().ptr;
        if (cpu.ptr >= base && a.increment != 0) {
            const SIZE_T idx = (cpu.ptr - base) / a.increment;
            if (idx < kSrvHeapSize) {
                a.used[idx] = false;
            }
        }
    }
};

void kv(const char* key, const char* fmt, ...) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::TextUnformatted(key);
    ImGui::PopStyleColor();
    ImGui::TableSetColumnIndex(1);
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
}

void kv_accent(const char* key, const char* fmt, ...) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::TextUnformatted(key);
    ImGui::PopStyleColor();
    ImGui::TableSetColumnIndex(1);
    ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
    ImGui::PopStyleColor();
}

double gib(std::uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0); }

}  // namespace

struct Overlay::Impl {
    ID3D12Device* device{nullptr};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv_heap;
    SrvAllocator srv_alloc{};
    ImGuiContext* ctx{nullptr};
    bool backend_ready{false};

    std::atomic<bool> visible{false};
    std::atomic<OverlayMode> mode{OverlayMode::Detailed};
    std::atomic<OverlayPosition> position{OverlayPosition::TopLeft};
    std::atomic<std::uint32_t> opacity_percent{100};
    std::atomic<std::uint32_t> text_size_percent{100};

    FrameStats frame_stats;
    std::unique_ptr<SystemMetricsSampler> sampler;

    std::uint64_t last_frame_ns{0};
    std::uint64_t last_refresh_ns{0};
    std::uint64_t refresh_interval_ns{kRefreshIntervalNs};
    FrameStatsSnapshot stats{};
    SystemMetricsSnapshot metrics{};
    OverlayRect panel_rect{};
    OverlayRect menu_rect{};
    OverlayRect dialog_rect{};
    bool last_menu_open{false};
    bool last_dialog_shown{false};
    std::uint64_t last_dialog_id{0};
    bool last_monitor_shown{false};
    bool was_visible{false};
    OverlayMode last_mode{OverlayMode::Minimal};
    OverlayPosition last_position{OverlayPosition::TopLeft};
    std::uint32_t last_text_size{100};

    explicit Impl(const FrameStatsConfig& cfg) : frame_stats(cfg) {}

    ~Impl() {
        if (ctx != nullptr) {
            ImGui::SetCurrentContext(ctx);
            if (backend_ready) {
                ImGui_ImplDX12_Shutdown();
            }
            ImGui::DestroyContext(ctx);
        }
    }

    void build_ui(float scale, const OverlayStatus& status, OverlayMode m, OverlayPosition corner);
    void build_menu(float scale, const QuickSettingsMenu& menu);
    void build_dialog(float scale, const DialogQueue& dialog);
};

// The quick settings panel: one row per setting, the selected row highlighted, rows the runtime
// cannot change greyed out with the reason where the value would be.
void Overlay::Impl::build_menu(float scale, const QuickSettingsMenu& menu) {
    const float width = 540.0F * scale;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5F, display.y * 0.5F), ImGuiCond_Always, ImVec2(0.5F, 0.5F));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0F), ImGuiCond_Always);

    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                       ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                       ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs |
                                       ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, kPanelBg);
    ImGui::PushStyleColor(ImGuiCol_Border, kAccent);
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0F * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0F * scale, 12.0F * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0F);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0F * scale, 3.0F * scale));

    if (ImGui::Begin("##pz_quick_settings", nullptr, flags)) {
        ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
        ImGui::TextUnformatted("QUICK SETTINGS");
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Greyed settings are not supported and cannot be changed.");
        ImGui::PopStyleColor();

        if (ImGui::BeginTable("##qs", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 200.0F * scale);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
            const auto entries = menu.entries();
            for (std::size_t i = 0; i < entries.size(); ++i) {
                const QuickSettingEntry& e = entries[i];
                const bool selected = i == menu.selected();
                ImGui::TableNextRow();
                if (selected) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                           ImGui::GetColorU32(ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.35F)));
                }
                ImGui::TableSetColumnIndex(0);
                ImGui::PushStyleColor(ImGuiCol_Text, e.supported ? kText : kTextDisabled);
                ImGui::Text("%s%.*s", selected ? "> " : "  ", static_cast<int>(e.label.size()), e.label.data());
                ImGui::PopStyleColor();
                ImGui::TableSetColumnIndex(1);
                if (!e.supported) {
                    ImGui::PushStyleColor(ImGuiCol_Text, kTextDisabled);
                    ImGui::Text("%.*s", static_cast<int>(e.note.size()), e.note.data());
                    ImGui::PopStyleColor();
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Text, selected ? kText : kAccent);
                    ImGui::Text(selected ? "< %s >" : "%s", e.value.c_str());
                    ImGui::PopStyleColor();
                    if (e.failed) {
                        ImGui::SameLine();
                        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
                        ImGui::Text("(%.*s)", static_cast<int>(e.note.size()), e.note.data());
                        ImGui::PopStyleColor();
                    }
                }
            }
            ImGui::EndTable();
        }
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Up/Down select    Left/Right/Enter change    Esc close");
        ImGui::PopStyleColor();

        const ImVec2 pos = ImGui::GetWindowPos();
        const ImVec2 size = ImGui::GetWindowSize();
        menu_rect = OverlayRect{pos.x, pos.y, size.x, size.y};
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(3);
}

// The dialog at the head of the queue: title, wrapped text, one cell per button with the selected one
// marked. It is operated by the hook's key / pad handling, not by Dear ImGui.
void Overlay::Impl::build_dialog(float scale, const DialogQueue& dialog) {
    const DialogSpec* const d = dialog.current();
    if (d == nullptr) {
        dialog_rect = {};
        return;
    }
    const float width = 600.0F * scale;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5F, display.y * 0.5F), ImGuiCond_Always, ImVec2(0.5F, 0.5F));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0F), ImGuiCond_Always);

    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                       ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                       ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, kPanelBg);
    ImGui::PushStyleColor(ImGuiCol_Border, kAccent);
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0F * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0F * scale, 16.0F * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0F);

    if (ImGui::Begin("##pz_dialog", nullptr, flags)) {
        ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
        ImGui::TextUnformatted(d->title.c_str());
        ImGui::PopStyleColor();
        ImGui::Separator();
        ImGui::PushTextWrapPos(0.0F);
        ImGui::TextUnformatted(d->text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        ImGui::Separator();
        for (std::size_t i = 0; i < d->buttons.size(); ++i) {
            const bool selected = i == dialog.selected();
            if (i != 0) {
                ImGui::SameLine(0.0F, 28.0F * scale);
            }
            ImGui::PushStyleColor(ImGuiCol_Text, selected ? kAccent : kTextDim);
            ImGui::Text(selected ? "[ %s ]" : "  %s  ", d->buttons[i].c_str());
            ImGui::PopStyleColor();
        }
        if (dialog.waiting() != 0u) {
            ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
            ImGui::Text("%zu more waiting", dialog.waiting());
            ImGui::PopStyleColor();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted("Left/Right select    Enter / A choose    Esc / B cancel");
        ImGui::PopStyleColor();

        const ImVec2 pos = ImGui::GetWindowPos();
        const ImVec2 size = ImGui::GetWindowSize();
        dialog_rect = OverlayRect{pos.x, pos.y, size.x, size.y};
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(3);
}

void Overlay::Impl::build_ui(float scale, const OverlayStatus& status, OverlayMode m, OverlayPosition corner) {
    const bool developer = m == OverlayMode::Developer;
    const bool detailed = m != OverlayMode::Minimal;

    const float width = (developer ? 720.0F : (detailed ? 380.0F : 260.0F)) * scale;
    // The panel hangs on the chosen corner with a margin; the pivot makes a bottom / right corner
    // follow the panel's own (auto-fitted) size.
    const float margin = 16.0F * scale;
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const bool right = corner == OverlayPosition::TopRight || corner == OverlayPosition::BottomRight;
    const bool bottom = corner == OverlayPosition::BottomLeft || corner == OverlayPosition::BottomRight;
    ImGui::SetNextWindowPos(ImVec2(right ? display.x - margin : margin, bottom ? display.y - margin : margin),
                            ImGuiCond_Always, ImVec2(right ? 1.0F : 0.0F, bottom ? 1.0F : 0.0F));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0F), ImGuiCond_Always);

    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                       ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                       ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs |
                                       ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, kPanelBg);
    ImGui::PushStyleColor(ImGuiCol_Border, kPanelBorder);
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    ImGui::PushStyleColor(ImGuiCol_PlotLines, kAccent);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kAccent);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, kBarBg);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0F * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0F * scale, 12.0F * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0F);
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0F * scale, 2.0F * scale));

    if (ImGui::Begin("##pz_overlay", nullptr, flags)) {
        // Header: accent title and the mode.
        ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
        ImGui::TextUnformatted("PROJECT ZERO");
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::TextUnformatted(developer ? "developer" : (detailed ? "detailed" : "minimal"));
        ImGui::PopStyleColor();

        const ImGuiTableFlags tflags = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings;

        // --- performance -------------------------------------------------------------------
        if (ImGui::BeginTable("##perf", 2, tflags)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 118.0F * scale);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
            if (stats.has_data) {
                kv_accent("Base FPS", "%.1f", stats.base_fps);
                if (stats.frame_generation_active) {
                    kv_accent("Output FPS", "%.1f", stats.output_fps);
                } else if (detailed) {
                    kv("Output FPS", "n/a (frame generation not active)");
                }
                kv("Frame time", "%.2f ms", stats.last_frame_ms);
            } else {
                kv_accent("Base FPS", "--");
                kv("Frame time", "--");
            }
            if (detailed && stats.has_data) {
                kv("Avg frame time", "%.2f ms", stats.avg_frame_ms);
                if (stats.lows.valid_1pct) {
                    kv("1% low", "%.1f FPS", stats.lows.low_1pct_fps);
                } else {
                    kv("1% low", "collecting (%u/100 frames)", stats.lows.sample_count);
                }
                if (stats.lows.valid_0_1pct) {
                    kv("0.1% low", "%.1f FPS", stats.lows.low_0_1pct_fps);
                } else {
                    kv("0.1% low", "collecting (%u/1000 frames)", stats.lows.sample_count);
                }
            }
            if (developer && stats.has_data) {
                kv("Base frame time", "%.2f ms (avg %.2f ms)", stats.last_base_frame_ms, stats.avg_base_frame_ms);
                kv("Frames rendered", "%llu", static_cast<unsigned long long>(stats.total_rendered_frames));
                kv("Frames generated", "%llu", static_cast<unsigned long long>(stats.total_generated_frames));
            }
            ImGui::EndTable();
        }

        // --- frame-time graph -------------------------------------------------------------
        if (detailed && !stats.history_frame_ms.empty()) {
            float peak = 0.0F;
            for (float v : stats.history_frame_ms) {
                peak = std::max(peak, v);
            }
            const float scale_max = std::max(33.3F, peak * 1.15F);
            char caption[48];
            std::snprintf(caption, sizeof(caption), "0 - %.0f ms", static_cast<double>(scale_max));
            ImGui::PlotLines("##frametimes", stats.history_frame_ms.data(),
                             static_cast<int>(stats.history_frame_ms.size()), 0, caption, 0.0F, scale_max,
                             ImVec2(-FLT_MIN, 64.0F * scale));
        }

        // --- hardware ---------------------------------------------------------------------
        if (detailed) {
            if (ImGui::BeginTable("##hw", developer ? 3 : 2, tflags)) {
                ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 118.0F * scale);
                ImGui::TableSetupColumn("v", developer ? ImGuiTableColumnFlags_WidthFixed : ImGuiTableColumnFlags_WidthStretch,
                                        developer ? 150.0F * scale : 0.0F);
                if (developer) {
                    ImGui::TableSetupColumn("source", ImGuiTableColumnFlags_WidthStretch);
                }
                const auto row = [&](const char* name, bool avail, std::string_view note, const char* fmt, auto... a) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
                    ImGui::TextUnformatted(name);
                    ImGui::PopStyleColor();
                    ImGui::TableSetColumnIndex(1);
                    if (avail) {
                        ImGui::Text(fmt, a...);
                    } else {
                        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
                        ImGui::TextUnformatted("n/a");
                        ImGui::PopStyleColor();
                    }
                    if (developer) {
                        ImGui::TableSetColumnIndex(2);
                        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
                        ImGui::TextUnformatted(note.data(), note.data() + note.size());
                        ImGui::PopStyleColor();
                    }
                };
                const SystemMetricsSnapshot& s = metrics;
                row("GPU", s.gpu_utilization_percent.available, s.gpu_utilization_percent.note, "%.0f%%",
                    s.gpu_utilization_percent.value);
                row("VRAM", s.vram_usage_bytes.available && s.vram_budget_bytes.available,
                    s.vram_usage_bytes.note, "%.2f / %.2f GB", gib(s.vram_usage_bytes.value),
                    gib(s.vram_budget_bytes.value));
                row("CPU", s.cpu_utilization_percent.available, s.cpu_utilization_percent.note, "%.0f%%",
                    s.cpu_utilization_percent.value);
                row("RAM", s.ram_used_bytes.available && s.ram_total_bytes.available, s.ram_used_bytes.note,
                    "%.1f / %.1f GB", gib(s.ram_used_bytes.value), gib(s.ram_total_bytes.value));
                if (developer) {
                    row("Process CPU", s.process_cpu_percent.available, s.process_cpu_percent.note, "%.1f%%",
                        s.process_cpu_percent.value);
                    row("Working set", s.process_working_set_bytes.available, s.process_working_set_bytes.note,
                        "%.2f GB", gib(s.process_working_set_bytes.value));
                    row("Commit", s.process_commit_bytes.available, s.process_commit_bytes.note, "%.2f GB",
                        gib(s.process_commit_bytes.value));
                    row("GPU temp", s.gpu_temperature_c.available, s.gpu_temperature_c.note, "%.0f C",
                        s.gpu_temperature_c.value);
                    row("CPU temp", s.cpu_temperature_c.available, s.cpu_temperature_c.note, "%.0f C",
                        s.cpu_temperature_c.value);
                    row("Power draw", s.power_draw_w.available, s.power_draw_w.note, "%.0f W", s.power_draw_w.value);
                    row("Fan", s.fan_rpm.available, s.fan_rpm.note, "%.0f rpm", s.fan_rpm.value);
                }
                ImGui::EndTable();
            }
            // VRAM bar.
            if (metrics.vram_usage_bytes.available && metrics.vram_budget_bytes.available &&
                metrics.vram_budget_bytes.value > 0) {
                const float frac = std::clamp(static_cast<float>(static_cast<double>(metrics.vram_usage_bytes.value) /
                                                                 static_cast<double>(metrics.vram_budget_bytes.value)),
                                              0.0F, 1.0F);
                ImGui::ProgressBar(frac, ImVec2(-FLT_MIN, 6.0F * scale), "");
            }
        }

        // --- status -----------------------------------------------------------------------
        if (detailed) {
            const auto res_text = [](char* buf, std::size_t n, const std::optional<Resolution>& r) {
                std::snprintf(buf, n, "%ux%u", r->width, r->height);
            };
            const auto flag_text = [](const std::optional<bool>& b) { return *b ? "on" : "off"; };
            bool table_open = false;
            const auto begin = [&] {
                if (!table_open) {
                    ImGui::Separator();
                    table_open = ImGui::BeginTable("##status", 2, tflags);
                    if (table_open) {
                        ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 118.0F * scale);
                        ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
                    }
                }
                return table_open;
            };
            char buf[48] = {};
            const auto status_row = [&](const char* name, bool present, const char* text) {
                if (!present && !developer) {
                    return;
                }
                if (begin()) {
                    kv(name, "%s", present ? text : "n/a");
                }
            };
            if (status.render_resolution) {
                res_text(buf, sizeof(buf), status.render_resolution);
            }
            status_row("Render res", status.render_resolution.has_value(), buf);
            char buf2[48] = {};
            if (status.output_resolution) {
                res_text(buf2, sizeof(buf2), status.output_resolution);
            }
            status_row("Output res", status.output_resolution.has_value(), buf2);
            char prof[64] = {};
            std::snprintf(prof, sizeof(prof), "%.*s", static_cast<int>(status.console_profile.value_or("").size()),
                          status.console_profile.value_or("").data());
            status_row("Console profile", status.console_profile.has_value(), prof);
            char up[64] = {};
            std::snprintf(up, sizeof(up), "%.*s", static_cast<int>(status.upscaling.value_or("").size()),
                          status.upscaling.value_or("").data());
            status_row("Upscaling", status.upscaling.has_value(), up);
            char fg[64] = {};
            std::snprintf(fg, sizeof(fg), "%.*s", static_cast<int>(status.frame_generation_mode.value_or("").size()),
                          status.frame_generation_mode.value_or("").data());
            status_row("Frame gen mode", status.frame_generation_mode.has_value(), fg);
            status_row("Ray tracing", status.ray_tracing.has_value(),
                       status.ray_tracing ? flag_text(status.ray_tracing) : "");
            status_row("Shader compile", status.shader_compilation_active.has_value(),
                       status.shader_compilation_active ? (*status.shader_compilation_active ? "active" : "idle") : "");
            status_row("Tex streaming", status.texture_streaming_active.has_value(),
                       status.texture_streaming_active ? (*status.texture_streaming_active ? "active" : "idle") : "");
            if (table_open) {
                ImGui::EndTable();
            }
        }

        const ImVec2 pos = ImGui::GetWindowPos();
        const ImVec2 size = ImGui::GetWindowSize();
        panel_rect = OverlayRect{pos.x, pos.y, size.x, size.y};
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(6);
}

Overlay::Overlay(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Overlay::~Overlay() = default;

core::Result<std::unique_ptr<Overlay>> Overlay::create(const OverlayCreateInfo& info) noexcept {
    if (info.device == nullptr || info.upload_queue == nullptr || info.frames_in_flight == 0 ||
        info.render_target_format == DXGI_FORMAT_UNKNOWN) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "overlay: device, upload queue, format and frames in flight are required"));
    }
    std::unique_ptr<Impl> impl;
    try {
        impl = std::make_unique<Impl>(info.frame_stats);
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "overlay: allocation failed"));
    }
    impl->device = info.device;
    impl->format = info.render_target_format;
    impl->refresh_interval_ns = 1'000'000'000ULL / std::clamp<std::uint32_t>(info.refresh_rate_hz, 1u, 60u);
    impl->mode.store(info.initial_mode, std::memory_order_relaxed);
    impl->visible.store(info.initially_visible, std::memory_order_relaxed);
    impl->position.store(info.position, std::memory_order_relaxed);
    impl->opacity_percent.store(std::clamp(info.opacity_percent, kOverlayMinOpacityPercent, kOverlayMaxOpacityPercent),
                                std::memory_order_relaxed);
    impl->text_size_percent.store(
        std::clamp(info.text_size_percent, kOverlayMinTextSizePercent, kOverlayMaxTextSizePercent),
        std::memory_order_relaxed);

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kSrvHeapSize;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    const HRESULT hr = info.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&impl->srv_heap));
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32,
                                                 "overlay: CreateDescriptorHeap failed", static_cast<std::uint32_t>(hr)));
    }
    impl->srv_alloc.heap = impl->srv_heap.Get();
    impl->srv_alloc.increment = info.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    IMGUI_CHECKVERSION();
    impl->ctx = ImGui::CreateContext();
    if (impl->ctx == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "overlay: ImGui::CreateContext failed"));
    }
    ImGui::SetCurrentContext(impl->ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoKeyboard;
    ImGui::GetStyle().FontSizeBase = 17.0F;
    // Prefer the system UI font when present; fall back to the embedded default font.
    ImFont* font = nullptr;
    if (GetFileAttributesW(L"C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES) {
        font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 0.0F);
    }
    if (font == nullptr) {
        io.Fonts->AddFontDefault();
    }

    ImGui_ImplDX12_InitInfo init{};
    init.Device = info.device;
    init.CommandQueue = info.upload_queue;
    init.NumFramesInFlight = static_cast<int>(info.frames_in_flight);
    init.RTVFormat = info.render_target_format;
    init.DSVFormat = DXGI_FORMAT_UNKNOWN;
    init.UserData = &impl->srv_alloc;
    init.SrvDescriptorHeap = impl->srv_heap.Get();
    init.SrvDescriptorAllocFn = &SrvAllocator::alloc;
    init.SrvDescriptorFreeFn = &SrvAllocator::release;
    if (!ImGui_ImplDX12_Init(&init)) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "overlay: ImGui_ImplDX12_Init failed"));
    }
    impl->backend_ready = true;

    if (info.start_metrics_sampler) {
        try {
            impl->sampler = std::make_unique<SystemMetricsSampler>(info.metrics);
        } catch (...) {
            return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "overlay: metrics sampler failed"));
        }
    }
    return std::unique_ptr<Overlay>(new Overlay(std::move(impl)));
}

void Overlay::set_visible(bool v) noexcept { impl_->visible.store(v, std::memory_order_relaxed); }
void Overlay::toggle() noexcept {
    impl_->visible.store(!impl_->visible.load(std::memory_order_relaxed), std::memory_order_relaxed);
}
bool Overlay::visible() const noexcept { return impl_->visible.load(std::memory_order_relaxed); }
void Overlay::set_mode(OverlayMode m) noexcept { impl_->mode.store(m, std::memory_order_relaxed); }
OverlayMode Overlay::mode() const noexcept { return impl_->mode.load(std::memory_order_relaxed); }
void Overlay::set_position(OverlayPosition p) noexcept { impl_->position.store(p, std::memory_order_relaxed); }
OverlayPosition Overlay::position() const noexcept { return impl_->position.load(std::memory_order_relaxed); }
void Overlay::set_opacity_percent(std::uint32_t percent) noexcept {
    impl_->opacity_percent.store(std::clamp(percent, kOverlayMinOpacityPercent, kOverlayMaxOpacityPercent),
                                 std::memory_order_relaxed);
}
std::uint32_t Overlay::opacity_percent() const noexcept { return impl_->opacity_percent.load(std::memory_order_relaxed); }
void Overlay::set_text_size_percent(std::uint32_t percent) noexcept {
    impl_->text_size_percent.store(std::clamp(percent, kOverlayMinTextSizePercent, kOverlayMaxTextSizePercent),
                                   std::memory_order_relaxed);
}
std::uint32_t Overlay::text_size_percent() const noexcept {
    return impl_->text_size_percent.load(std::memory_order_relaxed);
}

void Overlay::record_frame(FrameKind kind) noexcept { impl_->frame_stats.record(monotonic_now_ns(), kind); }
void Overlay::record_frame(std::uint64_t timestamp_ns, FrameKind kind) noexcept {
    impl_->frame_stats.record(timestamp_ns, kind);
}

FrameStats& Overlay::frame_stats() noexcept { return impl_->frame_stats; }
SystemMetricsSampler* Overlay::metrics() noexcept { return impl_->sampler.get(); }
OverlayRect Overlay::last_panel_rect() const noexcept { return impl_->panel_rect; }
OverlayRect Overlay::last_menu_rect() const noexcept { return impl_->menu_rect; }
OverlayRect Overlay::last_dialog_rect() const noexcept { return impl_->dialog_rect; }

QuickSettingsOverlayControls Overlay::overlay_controls() noexcept {
    QuickSettingsOverlayControls c;
    c.set_enabled = [this](bool v) {
        set_visible(v);
        return true;
    };
    c.set_mode = [this](OverlayMode m) {
        set_mode(m);
        return true;
    };
    c.set_position = [this](OverlayPosition p) {
        set_position(p);
        return true;
    };
    c.set_opacity_percent = [this](std::uint32_t v) {
        set_opacity_percent(v);
        return true;
    };
    c.set_text_size_percent = [this](std::uint32_t v) {
        set_text_size_percent(v);
        return true;
    };
    c.enabled = visible();
    c.mode = mode();
    c.position = position();
    c.opacity_percent = opacity_percent();
    c.text_size_percent = text_size_percent();
    return c;
}

core::Status Overlay::render(ID3D12GraphicsCommandList* cl, const OverlayRenderTarget& target,
                             const OverlayStatus& status, const QuickSettingsMenu* menu,
                             const DialogQueue* dialog) noexcept {
    Impl& s = *impl_;
    const bool show_monitor = s.visible.load(std::memory_order_relaxed);
    const bool show_menu = menu != nullptr && menu->open();
    const bool show_dialog = dialog != nullptr && dialog->active();
    if (!show_monitor && !show_menu && !show_dialog) {
        s.was_visible = false;
        s.last_menu_open = false;
        s.last_dialog_shown = false;
        s.last_monitor_shown = false;
        return {};
    }
    if (cl == nullptr || target.width == 0 || target.height == 0 || target.rtv.ptr == 0) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "overlay: command list and render target are required"));
    }
    if (target.format != s.format) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "overlay: render target format differs from the creation format"));
    }

    const std::uint64_t now = monotonic_now_ns();
    if (s.last_refresh_ns == 0 || now - s.last_refresh_ns >= s.refresh_interval_ns) {
        s.last_refresh_ns = now;
        try {
            s.stats = s.frame_stats.snapshot(now);
        } catch (...) {
            return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "overlay: snapshot allocation failed"));
        }
        if (s.sampler) {
            s.metrics = s.sampler->snapshot();
        }
    }

    ImGui::SetCurrentContext(s.ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(target.width), static_cast<float>(target.height));
    io.DisplayFramebufferScale = ImVec2(1.0F, 1.0F);
    const double dt = s.last_frame_ns == 0 ? (1.0 / 60.0) : static_cast<double>(now - s.last_frame_ns) * 1e-9;
    io.DeltaTime = static_cast<float>(std::clamp(dt, 1e-5, 0.25));
    s.last_frame_ns = now;

    const std::uint32_t text_size_now = s.text_size_percent.load(std::memory_order_relaxed);
    const float scale = std::clamp(static_cast<float>(target.height) / 1440.0F, 1.0F, 3.0F) *
                        (static_cast<float>(text_size_now) / 100.0F);
    ImGui::GetStyle().FontScaleMain = scale;
    // Style.Alpha multiplies the alpha of every colour Dear ImGui emits.
    ImGui::GetStyle().Alpha = static_cast<float>(s.opacity_percent.load(std::memory_order_relaxed)) / 100.0F;
    const OverlayPosition position_now = s.position.load(std::memory_order_relaxed);

    ImGui_ImplDX12_NewFrame();
    const OverlayMode mode_now = s.mode.load(std::memory_order_relaxed);
    // Dear ImGui auto-fits a window over a couple of frames and hides it meanwhile: lay out
    // silently (no draw data) after the overlay appears or the mode changes, so the first drawn
    // frame already has its final size.
    const auto build = [&] {
        if (show_monitor) {
            s.build_ui(scale, status, mode_now, position_now);
        } else {
            s.panel_rect = {};
        }
        if (show_menu) {
            s.build_menu(scale, *menu);
        } else {
            s.menu_rect = {};
        }
        if (show_dialog) {
            s.build_dialog(scale, *dialog);
        } else {
            s.dialog_rect = {};
        }
    };
    if (!s.was_visible || mode_now != s.last_mode || position_now != s.last_position ||
        text_size_now != s.last_text_size || show_menu != s.last_menu_open || show_dialog != s.last_dialog_shown ||
        (show_dialog && dialog->current()->id != s.last_dialog_id) ||
        show_monitor != s.last_monitor_shown) {
        for (int i = 0; i < 2; ++i) {
            ImGui::NewFrame();
            build();
            ImGui::EndFrame();
        }
    }
    s.was_visible = true;
    s.last_menu_open = show_menu;
    s.last_dialog_shown = show_dialog;
    s.last_dialog_id = show_dialog ? dialog->current()->id : 0u;
    s.last_monitor_shown = show_monitor;
    s.last_mode = mode_now;
    s.last_position = position_now;
    s.last_text_size = text_size_now;
    ImGui::NewFrame();
    build();
    ImGui::Render();

    ID3D12DescriptorHeap* heaps[] = {s.srv_heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->OMSetRenderTargets(1, &target.rtv, FALSE, nullptr);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cl);
    return {};
}

}  // namespace pz::overlay
