// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Milestone 11-A, work package G2: application gates G1..G7 from a real guest run (ADR-059).
//
//   G1  authorized executable validation (the image file, its manifest and digest)
//   G2  the GuestProcess import ledger joined with the image (resolve_imports(): nothing mapped,
//       no guest code run), plus the identity of the resolved bytes with the G1 bytes
//   --- only if G1 and G2 passed: the guest is loaded and executed ---
//   G3..G7 facts observed while the guest ran through GuestProcess + WindowProvider + DxgiBridge
//       (debug layer on, presentation-boundary capture)
//
// The guest is never executed unless G1 and G2 passed: execution requires a permit that only the
// G2 step can issue, and only for a report in which G1 and G2 passed.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/console_runtime.hpp"
#include "pz/abi/console_title.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/abi/import_ledger.hpp"
#include "pz/app/app_compat_gate.hpp"

namespace pz::app {

// In-game overlay of a gate run (the overlay is a present hook of the DXGI bridge and of the console
// provider, drawn after the frame capture so the gates keep judging the guest's own frame).
// Disabled: a gate run is exactly what it is without this struct.
struct OverlayRunOptions {
    bool enabled{false};
    std::string mode{"minimal"};     // minimal | detailed | developer
    std::string shortcut{"F10"};     // F1..F12, toggles visibility while the guest's window has focus
    std::uint32_t refresh_rate_hz{4};
    std::string position{"top-left"};  // top-left | top-right | bottom-left | bottom-right
    std::uint32_t opacity_percent{100};    // 20..100
    std::uint32_t text_size_percent{100};  // 50..250
    // Test support: copy the back buffer after the N-th drawn overlay frame (1-based, 0: never).
    std::uint64_t readback_after_drawn_frame{0};
};

struct GuestGateRunOptions {
    std::filesystem::path exe{};
    std::optional<std::filesystem::path> manifest{};  // default: default_manifest_path(exe)
    // Where the JSON report will be written. Captured frames are written next to it as
    // "<report stem>.frame<present index>.png". Empty: no PNG is written.
    std::filesystem::path report_path{};
    std::vector<std::wstring> guest_arguments{};  // argv[1..] of the guest
    // Wall-clock limit of the guest run. std::chrono::milliseconds::max() means no limit at all (the production run).
    std::chrono::milliseconds timeout{std::chrono::seconds{60}};
    // Adapter policy (G5): a device on a software adapter fails G5 unless this is set; when set,
    // every G5..G7 result is labelled adapter.class = software and the report software_rasterized.
    bool allow_software_adapter{false};
    // Bridge-wide present indices captured at the presentation boundary; G7 uses the first one
    // whose capture was delivered and whose Present completed with S_OK.
    std::vector<std::uint64_t> frames_to_capture{0};
    // G1 and G2 only, never execute the guest.
    bool audit_only{false};
    // Show the guest's window on the desktop (WindowMode::Visible for a desktop guest; the console
    // provider's own window for a console guest). Default: nothing is ever shown (gate evaluation).
    bool show_window{false};
    // The shown window takes the focus (a play run; console guests only). Default: it never does.
    bool activate_window{false};
    // The console a console guest is told it runs on: series-x | series-s (anything else: series-x).
    std::string console_profile{"series-x"};
    // Host directory for a console title's persistent data (ConsoleRuntimeConfig::data_root; the
    // runner's --data-dir). Empty: none - the title gets no persistent storage.
    std::filesystem::path data_root{};
    // graphics.vsync / graphics.fpsLimit (shared configuration). vsync empty: the presentation of the
    // guest and of the console provider is untouched. fps_limit 0: no limit, else 1..1000 (the bridge
    // and the console provider refuse more).
    std::optional<bool> vsync{};
    std::uint32_t fps_limit{0};
    // Where a console title's controllers come from: "xinput" (the default) or "sdl3" (SDL's gamepad API:
    // DualSense, DualShock 4 and others). "sdl3" falls back to XInput when SDL3 is not part of the build or
    // cannot start; the report's G5 evidence `input.backend` says which one was used and why.
    std::string input_backend{"xinput"};
    // The keyboard (and mouse buttons) as controller slot 0 of a console title, merged with a physical pad
    // (input.keyboardMouse); keyboard_bindings are the {action, key} overrides of the default layout
    // (input.keyboardBindings; see KeyboardMouseMapping::from_bindings). Only while a window of the run is
    // the foreground window.
    bool keyboard_mouse{false};
    std::vector<std::pair<std::string, std::string>> keyboard_bindings{};
    // input.vibrationStrength (0..100, percent of a title's rumble levels; 0 = off: the title's requests are
    // accepted and nothing is sent to the controller) and input.leftStickDeadzone / input.rightStickDeadzone
    // (0..50 percent, radial rescale; 0 = raw, titles apply their own). Console titles only. The strength can
    // also be changed while the title runs, from the quick settings menu.
    std::uint32_t vibration_strength{100};
    std::uint32_t left_stick_deadzone{0};
    std::uint32_t right_stick_deadzone{0};
    // input.leftTriggerDeadzone / input.rightTriggerDeadzone (0..50 percent; rescaled so a full pull still
    // reaches full; 0 = raw) and input.controllerBindings ({title button, physical button}: the physical
    // controller's buttons as the title sees them; the overlay keeps the physical buttons, and the keyboard
    // stand-in pad is not remapped). Console titles only.
    std::uint32_t left_trigger_deadzone{0};
    std::uint32_t right_trigger_deadzone{0};
    std::vector<std::pair<std::string, std::string>> controller_bindings{};
    // diagnostics.textureSwizzle: DIAGNOSTIC pipe / bank XOR parameters for a console title's textures
    // (ConsoleRuntimeConfig::diagnostic_swizzle; explicitly supplied, not verified against console hardware). Empty:
    // off, the run is what it is without this member. G5 evidence `graphics.diagnostic_swizzle` says which.
    std::optional<abi::ConsoleDiagnosticSwizzle> diagnostic_swizzle{};
    std::string runtime_baseline_commit{"unknown"};
    // Production run (pz_app_gate_runner --play, app_play.hpp): when set, G1 is evaluate_g1_pinned with this digest
    // instead of the manifest-based G1 (no manifest is looked for), and a failed G1 ends the run before any provider
    // is created. Everything after G1 is the one run path, behind the one execution permit.
    std::optional<std::string> pinned_sha256{};
    G2Options g2{};
    OverlayRunOptions overlay{};
    // Test hook: called after G1 was evaluated and before the import resolution reads anything
    // (used to prove that the bytes G1 hashed are the bytes that are resolved and executed).
    std::function<void()> after_g1_for_testing{};
};

// Process-wide D3D12 debug-layer state as seen by the gate runs of this host process.
struct DebugLayerScope {
    // The debug layer is a process-wide, irreversible D3D12 property: once a gate run enabled it,
    // every later run (and every other D3D12 user) in this host process runs with it.
    bool already_enabled_by_earlier_run{false};
    std::uint32_t gate_runs_in_process{0};  // including this one
};

struct CapturedFrame {
    std::uint64_t present_index{0};
    std::uint32_t swapchain_id{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint64_t fnv1a64{0};
    bool present_completed{false};
    std::int32_t present_hresult{-1};
    std::int32_t device_removed_reason{0};
    std::uint64_t debug_layer_errors_at_completion{0};
    std::string png_path{};  // empty when no PNG was written
};

// What the overlay did during a run (present only when OverlayRunOptions::enabled).
struct OverlayRunOutcome {
    std::uint64_t presents_seen{0};
    std::uint64_t frames_drawn{0};
    std::uint64_t presents_skipped{0};
    std::string last_skip_reason{};
    std::uint64_t unsupported_format_refusals{0};
    std::string unsupported_format_reason{};
    std::uint64_t leaked_swapchains{0};
    // DxgiBridgeCounters::present_hook_calls / present_hook_skips; for a console guest the console
    // provider's (ConsolePresentation::present_hook_calls / present_hook_skips).
    std::uint64_t bridge_hook_calls{0};
    std::uint64_t bridge_hook_skips{0};
    std::size_t swapchains_held_after_exit{0};  // Must be 0: nothing of the hook outlives the guest.
    // Test support (OverlayRunOptions::readback_after_drawn_frame): the back buffer as drawn.
    std::uint32_t readback_width{0};
    std::uint32_t readback_height{0};
    std::vector<std::uint8_t> readback_rgba8{};
};

struct GuestGateRunOutcome {
    AppGateReport report{};
    // True iff GuestProcess::load() was called (static-TLS callbacks may run) and run() executed
    // the entry point. Never true unless report.passed_through(G2).
    bool guest_loaded{false};
    bool guest_executed{false};
    std::optional<abi::ImageImportReport> imports{};  // G2 ledger join (when resolution ran)
    std::size_t disposition_conflicts{0};
    std::optional<abi::GuestRunFacts> facts{};
    std::optional<abi::GuestExitStatus> exit{};
    std::vector<CapturedFrame> frames{};
    std::optional<OverlayRunOutcome> overlay{};
    // The title's own manifest (MicrosoftGame.config beside the executable), when there is one. Its
    // title id (if not 0) is what the console game area reported to the guest.
    std::optional<abi::ConsoleTitleManifest> title_manifest{};
    DebugLayerScope debug_layer{};
    // Guest threads that could not be cancelled when the run ended (max of run() and teardown()).
    // When non-zero the WindowProvider, DxgiBridge and capture sink of the run are deliberately
    // leaked for the life of the host process (providers_leaked; the GuestProcess leaks its runtime
    // itself), because the stranded threads may still call into them. Also in report.stranded_threads
    // / report.providers_leaked.
    std::size_t stranded_threads{0};
    bool providers_leaked{false};
    // Infrastructure failure of the runner itself (not a gate result); empty on success.
    std::string error{};
};

// Evaluates G1..G7 for one executable as described above and completes the report (G8..G10
// NotReached). Deterministic teardown: every guest thread, window, class, D3D12 object and host
// DLL reference of the run is released before this returns, so it can be called again - unless
// the run left stranded guest threads (outcome.stranded_threads != 0). Then the run's runtime and
// providers stay alive (leaked) and every later call in this host process is refused: it returns
// with `error` set, evaluates no gate and creates or executes nothing (a new host process is
// required). Calls are not safe to run concurrently.
[[nodiscard]] GuestGateRunOutcome run_application_gates(const GuestGateRunOptions& options);

// True once a gate run of this host process left stranded guest threads: run_application_gates
// then refuses every later call (see above).
[[nodiscard]] bool gate_runs_refused_in_this_process() noexcept;

}  // namespace pz::app
