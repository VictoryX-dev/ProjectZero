// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A WP-G2: application gates G1..G7 from a real guest run (see app_gate_guest_run.hpp).

#include "pz/app/app_gate_guest_run.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>
#include <utility>

#include "pz/abi/console_input.hpp"
#include "pz/abi/console_runtime.hpp"
#include "pz/abi/game_ui_host.hpp"
#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/frame_capture.hpp"
#include "pz/abi/window_provider.hpp"
#include "pz/core/compatibility_diagnostics.hpp"
#if defined(PZ_HAS_OVERLAY)
#include "pz/overlay/overlay_present_hook.hpp"
#endif

namespace pz::app {

namespace {

// ---- Process-wide debug-layer bookkeeping -------------------------------------------------------------

// The D3D12 debug layer is enabled process-wide and irreversibly by the first device a bridge with
// enable_debug_layer creates. Gate runs always request it; this records whether an earlier gate run
// of this host process already had it enabled, so every report states the scope explicitly.
std::atomic<std::uint32_t> g_gate_runs{0};
std::atomic<bool> g_debug_layer_enabled_by_gate_run{false};

// WP-G3 (W2B-6): set when a run left stranded guest threads. Its GuestProcess runtime stays active
// (a second GuestProcess cannot activate while it is) and its providers are leaked, so every later
// run in this host process is refused rather than attempted.
std::atomic<std::size_t> g_stranded_by_earlier_run{0};

// ---- Dynamic-lookup misses (W2B-3) -----------------------------------------------------------------------

// Diagnostics subsystem under which the KERNEL32 provider's GetProcAddress records lookups of names
// the host module does not export natively either (src/abi/core/kernel32_provider.cpp).
constexpr std::string_view kDynamicLookupMissSubsystem = "pz.abi.kernel32.dynamic_lookup_miss";
constexpr std::size_t kMaxListedLookupMisses = 8;
// The console provider's one swap chain (ConsoleRuntimeConfig: `swapchain_id` 1).
constexpr std::uint32_t kConsoleSwapchainId = 1u;

struct LookupMisses {
    std::uint64_t count{0};
    std::vector<std::string> names{};
    bool lower_bound{false};
};

// Misses recorded after `baseline` (CompatibilityDiagnostics::total_count() before the run).
LookupMisses collect_lookup_misses(std::uint64_t baseline) {
    LookupMisses m{};
    const auto& diag = core::CompatibilityDiagnostics::instance();
    const std::uint64_t total = diag.total_count();
    std::uint64_t retained_since_baseline = 0;
    for (const auto& rec : diag.snapshot_records()) {
        if (rec.sequence_id <= baseline) {
            continue;
        }
        ++retained_since_baseline;
        if (rec.subsystem != kDynamicLookupMissSubsystem) {
            continue;
        }
        ++m.count;
        if (m.names.size() < kMaxListedLookupMisses) {
            m.names.push_back(rec.detail);
        }
    }
    // Records written since the baseline that are no longer in the ring were evicted: some misses
    // may be among them.
    m.lower_bound = total > baseline && (total - baseline) > retained_since_baseline;
    return m;
}

// ---- Execution permit ----------------------------------------------------------------------------------

// Only issue_execution_permit() can create a permit, and only for a report in which G1 and G2
// passed; execute_guest() (the only code path that maps or runs guest code) requires one.
class ExecutionPermit {
public:
    ExecutionPermit(const ExecutionPermit&) = delete;
    ExecutionPermit& operator=(const ExecutionPermit&) = delete;
    ExecutionPermit(ExecutionPermit&&) = default;

private:
    ExecutionPermit() = default;
    friend std::optional<ExecutionPermit> issue_execution_permit(const AppGateReport& report) noexcept;
};

std::optional<ExecutionPermit> issue_execution_permit(const AppGateReport& report) noexcept {
    // G1 explicitly first: a G2 result stored behind a Failed G1 (the static audit, see
    // AppGateReport::record_static_audit_after_failed_g1) never leads to an execution, whatever it says.
    if (report.gates[static_cast<std::size_t>(GateId::G1)].state != GateState::Passed ||
        !report.passed_through(GateId::G2)) {
        return std::nullopt;
    }
    return ExecutionPermit{};
}

// ---- Frame capture sink -----------------------------------------------------------------------------------

class GateCaptureSink final : public abi::FrameCaptureSink {
public:
    struct Entry {
        std::optional<abi::FrameCapture> capture{};
        bool completed{false};
        std::uint32_t swapchain_id{0};
        std::optional<std::uint32_t> capture_swapchain_id{};  // from the capture record
        std::optional<std::uint32_t> present_swapchain_id{};  // from on_present_completed
        std::int32_t present_hresult{-1};
        std::int32_t device_removed_reason{0};
        std::uint64_t errors_at_completion{0};
    };

    void set_bridge(const abi::DxgiBridge* bridge) noexcept { bridge_.store(bridge, std::memory_order_release); }
    // The sink of the console provider: the debug-layer errors at a present's completion are its own.
    void set_console(const abi::ConsoleRuntimeProvider* console) noexcept {
        console_.store(console, std::memory_order_release);
    }

    void on_frame_captured(const abi::FrameCapture& capture) noexcept override {
        try {
            std::lock_guard lock{mu_};
            Entry& e = entries_[capture.present_index];
            e.capture = capture;
            e.swapchain_id = capture.swapchain_id;
            e.capture_swapchain_id = capture.swapchain_id;
        } catch (...) {
            dropped_.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    void on_present_completed(std::uint64_t present_index, std::uint32_t swapchain_id, std::int32_t present_hresult,
                              std::int32_t device_removed_reason) noexcept override {
        std::uint64_t errors = 0;
        if (const abi::DxgiBridge* b = bridge_.load(std::memory_order_acquire); b != nullptr) {
            try {
                const abi::InfoQueueSnapshot snap = b->info_queue_snapshot();
                errors = snap.error + snap.corruption;
            } catch (...) {
            }
        } else if (const abi::ConsoleRuntimeProvider* c = console_.load(std::memory_order_acquire); c != nullptr) {
            try {
                errors = c->presentation().debug_errors;
            } catch (...) {
            }
        }
        try {
            std::lock_guard lock{mu_};
            Entry& e = entries_[present_index];
            e.completed = true;
            e.present_swapchain_id = swapchain_id;
            if (!e.capture_swapchain_id.has_value()) {
                e.swapchain_id = swapchain_id;
            }
            e.present_hresult = present_hresult;
            e.device_removed_reason = device_removed_reason;
            e.errors_at_completion = errors;
        } catch (...) {
            dropped_.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] std::map<std::uint64_t, Entry> entries() const {
        std::lock_guard lock{mu_};
        return entries_;
    }

private:
    mutable std::mutex mu_{};
    std::map<std::uint64_t, Entry> entries_{};
    std::atomic<const abi::DxgiBridge*> bridge_{nullptr};
    std::atomic<const abi::ConsoleRuntimeProvider*> console_{nullptr};
    std::atomic<std::uint64_t> dropped_{0};
};

// ---- Helpers ------------------------------------------------------------------------------------------------

[[nodiscard]] bool imports_module(const exec::ParsedPeImage& pe, std::string_view lower_name) {
    const auto check = [&](const auto& modules) {
        for (const auto& m : modules) {
            std::string lower = m.module_name;
            for (char& c : lower) {
                c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
            }
            if (lower == lower_name) {
                return true;
            }
        }
        return false;
    };
    return check(pe.imports) || check(pe.delay_imports);
}

[[nodiscard]] std::string png_path_for(const std::filesystem::path& report_path, std::uint64_t present_index,
                                       std::filesystem::path& out) {
    std::filesystem::path p = report_path;
    p.replace_filename(report_path.stem().wstring() + L".frame" + std::to_wstring(present_index) + L".png");
    out = p;
    return path_to_utf8(p);
}

// Everything the run observed, collected before teardown.
struct Observations {
    abi::GuestRunFacts facts{};
    abi::WindowProviderStats window{};
    abi::DxgiBridgeCounters counters{};
    abi::ConsoleRuntimeCounters console{};                       // ADR-063
    std::vector<abi::ConsoleApiQuery> console_unimplemented{};  // distinct runtime areas asked for and not served
    std::vector<std::string> console_graphics_gaps{};           // console graphics methods asked for and not implemented
    std::string console_device_refusal{};                       // why console device creation was refused
    std::vector<std::string> console_service_gaps{};            // runtime-area methods called and not implemented
    std::vector<std::string> console_input_gaps{};              // gameinput.dll methods called and not implemented
    std::vector<std::string> console_memory_gaps{};             // xmem.dll calls refused as not implemented
    // The console provider's host device, output and presents (taken after teardown: complete).
    abi::ConsolePresentation console_presentation{};
    // The guest asked for the console device and made no desktop D3D12 device: G5..G7 judge the
    // console provider's device, swap chain and presents; `frames` and `skips` are the console's.
    bool console_graphics{false};
    abi::InfoQueueSnapshot info{};
    std::vector<abi::ObservedDevice> devices{};
    std::vector<abi::ObservedSwapchain> swapchains{};
    std::vector<abi::CaptureSkipRecord> skips{};
    std::map<std::uint64_t, GateCaptureSink::Entry> frames{};
    LookupMisses lookup_misses{};
    std::size_t stranded_threads{0};
    bool providers_leaked{false};
};

struct ExecutionResult {
    bool loaded{false};
    bool executed{false};
    std::optional<abi::GuestLoadError> load_error{};
    std::optional<abi::GuestExitStatus> exit{};
    std::string error{};
};

// The only code path that maps the image (static-TLS callbacks) or runs guest code.
ExecutionResult execute_guest(const ExecutionPermit& /*permit*/, abi::GuestProcess& gp) {
    ExecutionResult r{};
    auto loaded = gp.load();
    r.loaded = true;  // load() was entered: mapping may have run guest TLS callbacks
    if (!loaded.has_value()) {
        r.load_error = loaded.error();
        return r;
    }
    auto st = gp.run();
    r.executed = true;
    if (!st.has_value()) {
        r.error = std::string{"GuestProcess::run failed: "} + std::string{st.error().message};
        return r;
    }
    r.exit = *st;
    return r;
}

// True when `pe` imports _initterm or _initterm_e (eagerly) from the C runtime: ucrtbase.dll or an
// api-ms-win-crt-* API set (the names the guest-private runtime binds to ucrtbase).
[[nodiscard]] bool imports_initializer_tables(const exec::ParsedPeImage& pe) {
    for (const auto& im : pe.imports) {
        std::string m = im.module_name;
        std::transform(m.begin(), m.end(), m.begin(),
                       [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; });
        if (!m.starts_with("api-ms-win-crt-") && m != "ucrtbase.dll" && m != "ucrtbase") {
            continue;
        }
        for (const auto& s : im.symbols) {
            if (!s.by_ordinal && (s.name == "_initterm" || s.name == "_initterm_e")) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] GuestRunObserver build_observer(const Observations& o, const exec::ParsedPeImage& pe,
                                              const GuestGateRunOptions& opt, const ExecutionResult& ex,
                                              std::vector<CapturedFrame>& frames_out) {
    GuestRunObserver obs{};
    const abi::GuestRunFacts& f = o.facts;
    const bool window_activity = o.window.classes_registered != 0u || o.window.windows_created != 0u;
    const bool graphics_activity =
        o.counters.factories_created != 0u || o.counters.devices_created != 0u || o.counters.swapchains_created != 0u;
    // Calls into the console runtime modules (xgameruntime.dll, d3d12_xs.dll): service activity.
    const std::uint64_t console_calls = o.console.runtime_initialize_calls + o.console.api_initialize_calls +
                                        o.console.api_queries + o.console.device_create_calls;

    // ---- G3 ------------------------------------------------------------------------------------------
    EntryFacts e{};
    e.entry_invoked = f.entry_invoked;
    e.guest_thread_id = f.main_thread_host_id;
    e.on_guest_main_thread =
        f.main_thread_started && f.main_thread_host_id != 0u && f.main_thread_host_id != f.embedder_thread_host_id;
    e.image_has_static_tls = f.image_has_static_tls;
    e.static_tls_initialized = f.static_tls_initialized;
    e.tls_slot = f.static_tls_slot;
    e.tls_callbacks_observable = f.tls_callbacks_observable;
    e.tls_callbacks_in_image = f.tls_callbacks_in_image;
    e.tls_callbacks_run = f.tls_process_attach_callbacks_run;
    e.tls_callbacks_thread_id = f.tls_process_attach_host_thread_id;
    e.initializer_tables_started = f.initializer_tables_started;
    e.initializer_tables_completed = f.initializer_tables_completed;
    e.initializer_entries_run = static_cast<std::uint32_t>(std::min<std::uint64_t>(f.initializer_entries_run, 0xFFFFFFFFu));
    e.image_imports_initializers = imports_initializer_tables(pe);
    e.first_service_event_reached =
        f.first_service_event_reached || window_activity || graphics_activity || console_calls != 0u;
    e.exited_normally = f.exited_normally;
    if (f.exit.has_value()) {
        e.exit_reason = std::string{abi::to_string(f.exit->reason)};
        e.exit_code = f.exit->exit_code;
    } else if (ex.load_error.has_value()) {
        e.exit_reason = "not started (load failed)";
    }
    obs.entry = e;
    if (f.fault.has_value()) {
        obs.fault = GuestFaultFacts{f.fault->code, f.fault->address, f.fault->description};
    }
    obs.stranded_threads = o.stranded_threads;
    obs.providers_leaked = o.providers_leaked;
    obs.exit_reason = e.exit_reason;
    if (!f.main_thread_started) {
        return obs;  // nothing ran: G4..G7 have no facts
    }

    // ---- G4 ------------------------------------------------------------------------------------------
    ServiceFacts s{};
    s.windowed_application = AppCompatGate::image_creates_windows(pe);
    s.heap_calls = f.heap_calls;
    s.file_calls = f.file_calls;
    s.thread_calls = f.thread_calls;
    s.other_service_calls = f.other_service_calls;
    s.console_runtime_calls = console_calls;
    s.window_classes_registered = o.window.classes_registered;
    s.windows_created = o.window.windows_created;
    for (const auto& r : f.refusals) {
        s.rejections.push_back(ServiceRejection{r.module, r.function, r.detail});
    }
    if (f.refusals_total > f.refusals.size()) {
        s.rejections.push_back(ServiceRejection{
            "", "", std::format("{} more runtime refusal(s) not listed", f.refusals_total - f.refusals.size()),
            f.refusals_total - f.refusals.size()});
    }
    if (f.refusals_total != 0u) {
        s.list_totals.emplace_back("services.runtime_refusals",
                                   std::format("{} total, {} listed", f.refusals_total, f.refusals.size()));
    }
    const auto aggregate = [&](std::uint64_t n, const char* module, const char* what, std::string message) {
        if (n != 0u) {
            s.rejections.push_back(ServiceRejection{module, what, std::format("{} ({} call(s))", message, n)});
        }
    };
    aggregate(o.window.rejected_calls, "USER32.dll", "(window provider)",
              "the window provider refused the call (foreign window or unsupported feature)");
    aggregate(o.window.quota_rejections, "USER32.dll", "(window provider)",
              "window/class quota exhausted (ERROR_NOT_ENOUGH_QUOTA)");
    aggregate(o.counters.sandbox_rejections, "D3DCOMPILER_47.dll", "D3DCompileFromFile",
              "shader file or include path outside the guest package refused");
    aggregate(o.counters.swapchains_rejected, "dxgi.dll", "CreateSwapChain*",
              "swapchain creation refused (target window not owned by the window provider)");
    aggregate(o.counters.fullscreen_refusals, "dxgi.dll", "SetFullscreenState", "exclusive fullscreen refused");
    aggregate(o.counters.output_calls_refused, "dxgi.dll", "IDXGIOutput*",
              "desktop duplication / display ownership refused");
    aggregate(o.counters.proxy_limit_rejections, "dxgi.dll", "EnumAdapters*/EnumOutputs",
              "adapter/output proxy limit reached");
    // ADR-063: what a console title asked for and the console runtime provider does not have yet.
    for (const auto& q : o.console_unimplemented) {
        s.rejections.push_back(ServiceRejection{
            "xgameruntime.dll", "QueryApiImpl",
            std::format("game runtime area not implemented: provider {}, interface {}", abi::console_guid_text(q.provider),
                        abi::console_guid_text(q.interface_id))});
    }
    aggregate(o.console.device_create_refused, "d3d12_xs.dll", "D3D12XboxCreateDevice",
              "console device creation refused: " + o.console_device_refusal);
    for (const auto& gap : o.console_graphics_gaps) {
        s.rejections.push_back(ServiceRejection{"d3d12_xs.dll", "console device", gap});
    }
    aggregate(o.console.graphics_method_gap_calls, "d3d12_xs.dll", "console device",
              "calls to console graphics methods not implemented");
    for (const auto& gap : o.console_service_gaps) {
        s.rejections.push_back(ServiceRejection{"xgameruntime.dll", "runtime area", gap});
    }
    aggregate(o.console.service_method_gap_calls, "xgameruntime.dll", "runtime area",
              "calls to runtime-area methods not implemented");
    for (const auto& gap : o.console_input_gaps) {
        s.rejections.push_back(ServiceRejection{"gameinput.dll", "console input", gap});
    }
    aggregate(o.console.input_method_gap_calls, "gameinput.dll", "console input",
              "calls to input methods not implemented");
    // The memory lines already name their call ("xmem.dll XMemAllocatePhysicalPages: ... is not implemented").
    for (const auto& gap : o.console_memory_gaps) {
        s.rejections.push_back(ServiceRejection{"xmem.dll", "console memory", gap});
    }
    aggregate(o.console.memory_method_gap_calls, "xmem.dll", "console memory",
              "calls to memory methods not implemented");
    // The console provider's lists of what it does not implement are bounded by the provider, each distinct entry
    // once; the true number of calls is in the aggregate rows above (N call(s)). Said next to the lists.
    const auto bounded_list = [&](const char* key, std::size_t listed, const char* cap_note) {
        if (listed != 0u) {
            s.list_totals.emplace_back(key, std::format("{} distinct listed; {}", listed, cap_note));
        }
    };
    constexpr const char* kProviderBounded =
        "the provider bounds this list and reports no total of distinct entries (calls: see the aggregate rows)";
    if (o.console_unimplemented.size() >= abi::ConsoleRuntimeProvider::kMaxRecordedQueries) {
        s.list_totals.emplace_back(
            "services.console_unimplemented_api_queries",
            std::format("{} distinct listed; the provider's cap of {} was reached, more may exist",
                        o.console_unimplemented.size(), abi::ConsoleRuntimeProvider::kMaxRecordedQueries));
    }
    bounded_list("services.console_graphics_gaps", o.console_graphics_gaps.size(), kProviderBounded);
    bounded_list("services.console_service_gaps", o.console_service_gaps.size(), kProviderBounded);
    bounded_list("services.console_input_gaps", o.console_input_gaps.size(), kProviderBounded);
    bounded_list("services.console_memory_gaps", o.console_memory_gaps.size(), kProviderBounded);
    s.dynamic_lookup_misses = o.lookup_misses.count;
    s.dynamic_lookup_miss_names = o.lookup_misses.names;
    s.dynamic_lookup_misses_lower_bound = o.lookup_misses.lower_bound;
    obs.services = std::move(s);

    // ---- G5..G7 ---------------------------------------------------------------------------------------
    const bool graphics_image =
        imports_module(pe, "d3d12.dll") || imports_module(pe, "dxgi.dll") || imports_module(pe, "d3d12_xs.dll");
    if (!graphics_image && !graphics_activity && !o.console_graphics) {
        obs.graphics_absent_reason =
            "not a graphics application: the image imports none of d3d12.dll, dxgi.dll and d3d12_xs.dll and the "
            "guest created no DXGI factory, D3D12 device or console device";
        return obs;
    }
    // The frame G7 judges is chosen first: G5's swapchain facts must describe the swapchain that
    // produced that frame (multi-swapchain guests), not merely the first swapchain created.
    FrameFacts fr{};
    std::vector<std::uint64_t> selected = opt.frames_to_capture;
    std::sort(selected.begin(), selected.end());
    selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
    std::optional<std::uint64_t> chosen;
    std::optional<std::uint64_t> first_delivered;
    for (const std::uint64_t idx : selected) {
        const auto it = o.frames.find(idx);
        if (it == o.frames.end() || !it->second.capture.has_value()) {
            continue;
        }
        if (!first_delivered) {
            first_delivered = idx;
        }
        if (it->second.completed && it->second.present_hresult == 0) {
            chosen = idx;
            break;
        }
    }
    if (!chosen) {
        chosen = first_delivered;
    }
    // Write every delivered capture next to the report.
    for (const auto& [idx, entry] : o.frames) {
        CapturedFrame cf{};
        cf.present_index = idx;
        cf.swapchain_id = entry.swapchain_id;
        cf.present_completed = entry.completed;
        cf.present_hresult = entry.present_hresult;
        cf.device_removed_reason = entry.device_removed_reason;
        cf.debug_layer_errors_at_completion = entry.errors_at_completion;
        if (entry.capture.has_value()) {
            cf.width = entry.capture->width;
            cf.height = entry.capture->height;
            cf.fnv1a64 = entry.capture->fnv1a64;
            if (!opt.report_path.empty()) {
                std::filesystem::path png;
                const std::string utf8 = png_path_for(opt.report_path, idx, png);
                RgbaImage img{entry.capture->width, entry.capture->height, entry.capture->rgba8};
                if (write_png_rgba8(png, img).has_value()) {
                    cf.png_path = utf8;
                }
            }
        }
        frames_out.push_back(std::move(cf));
    }
    std::optional<std::uint32_t> frame_swapchain;
    if (chosen) {
        const GateCaptureSink::Entry& entry = o.frames.at(*chosen);
        fr.capture = RgbaImage{entry.capture->width, entry.capture->height, entry.capture->rgba8};
        fr.present_index = *chosen;
        fr.reported_fnv1a64 = entry.capture->fnv1a64;
        fr.present_completed = entry.completed;
        fr.present_hresult = entry.completed ? entry.present_hresult : -1;
        fr.device_removed_reason = entry.device_removed_reason;
        fr.device_removed = entry.device_removed_reason != 0;
        fr.debug_layer_error_count = entry.errors_at_completion;
        fr.capture_swapchain_id = entry.capture_swapchain_id;
        fr.present_swapchain_id = entry.present_swapchain_id;
        frame_swapchain = entry.capture_swapchain_id;
        for (const auto& cf : frames_out) {
            if (cf.present_index == *chosen) {
                fr.capture_png_path = cf.png_path;
            }
        }
    } else {
        // No selected capture was delivered: report the bridge's skip reason when it has one.
        for (const auto& skip : o.skips) {
            if (std::binary_search(selected.begin(), selected.end(), skip.present_index)) {
                fr.capture_skip_reason = std::format("present {}: {}", skip.present_index, skip.reason);
                fr.present_index = skip.present_index;
                frame_swapchain = skip.swapchain_id;
                if (const auto it = o.frames.find(skip.present_index); it != o.frames.end()) {
                    fr.present_completed = it->second.completed;
                    fr.present_hresult = it->second.present_hresult;
                    fr.device_removed_reason = it->second.device_removed_reason;
                    fr.device_removed = it->second.device_removed_reason != 0;
                    fr.debug_layer_error_count = it->second.errors_at_completion;
                    fr.present_swapchain_id = it->second.present_swapchain_id;
                }
                break;
            }
        }
    }

    GraphicsFacts g{};
    if (o.console_graphics) {
        // ---- Console path: the console provider's host device, its own window and swap chain, and the
        // title's PresentX calls. The provider made the device itself (it stands where the bridge
        // stands for a desktop guest) and owns the window the swap chain targets.
        const abi::ConsolePresentation& cp = o.console_presentation;
        g.device_created = cp.host_device_created;
        g.created_through_bridge = cp.host_device_created;
        g.devices_created = cp.host_device_created ? 1u : 0u;
        g.swapchains_created = cp.output_established ? 1u : 0u;
        if (cp.host_device_created) {
            g.devices.push_back(GraphicsDeviceFacts{cp.adapter_description, cp.software_adapter, cp.debug_layer_active,
                                                    cp.debug_layer_active, cp.requested_feature_level});
        }
        g.debug_layer_enabled = cp.host_device_created && cp.debug_layer_active;
        g.adapter_description = cp.adapter_description;
        g.feature_level = cp.requested_feature_level;
        g.software_adapter = cp.software_adapter;
        g.software_adapter_allowed = opt.allow_software_adapter;
        g.command_queue_created = o.console.queues_created != 0u;
        if (cp.output_established) {
            g.swapchain_created = true;
            g.swapchain_id = kConsoleSwapchainId;
            g.swapchain_window_provider_owned = true;
            g.swapchain_width = cp.swapchain_width;
            g.swapchain_height = cp.swapchain_height;
            g.swapchain_format = cp.swapchain_format;
            g.swapchain_buffer_count = cp.swapchain_buffers;
            g.swapchain_swap_effect = cp.swapchain_swap_effect;
        }
        g.frame_swapchain_id = frame_swapchain;
        g.info_queue_error_messages = cp.debug_errors;  // ERROR and CORRUPTION together (the provider's count)
        g.info_queue_warning_messages = cp.debug_warnings;
        if (cp.debug_messages_discarded != 0u) {
            // Messages the host info queue dropped before the provider read them may have been errors.
            g.info_queue_observation_lost = 1u;
            g.info_queue_observation_loss_reasons.push_back(
                std::format("{} debug message(s) were discarded at the host info queue's storage limit before they "
                            "were read",
                            cp.debug_messages_discarded));
        }
        obs.graphics = g;

        PipelineFacts p{};
        p.debug_layer_enabled = g.debug_layer_enabled;
        // A console title brings compiled shaders: each shader of each pipeline is taken in (path A)
        // or refused with a recorded reason.
        p.shader_compiles_succeeded = o.console.shaders_path_a_plain + o.console.shaders_path_a_additions;
        p.shader_compiles_requested = p.shader_compiles_succeeded + o.console.shaders_refused;
        p.pipeline_creation_messages = o.console.pipelines_created;  // host pipeline states made by the provider
        p.info_queue_error_messages = cp.debug_errors;
        p.info_queue_observation_lost = g.info_queue_observation_lost;
        p.info_queue_observation_loss_reasons = g.info_queue_observation_loss_reasons;
        obs.pipeline = p;

        obs.frame = std::move(fr);
        return obs;
    }
    g.device_created = o.counters.devices_created != 0u;
    // The bridge's own counter is the proof that the device was created through it; devices it
    // counted but could not record are G5_DEVICE_NOT_OBSERVED, not "not through the bridge".
    g.created_through_bridge = g.device_created;
    g.devices_created = o.counters.devices_created;
    g.swapchains_created = o.counters.swapchains_created;
    // Every observed device must have the debug layer and an info queue (W2B-7).
    bool all_debug = !o.devices.empty();
    bool software = false;
    for (const auto& dev : o.devices) {
        g.devices.push_back(GraphicsDeviceFacts{dev.adapter_description, dev.software_adapter, dev.debug_layer_enabled,
                                                dev.info_queue_available, dev.requested_feature_level});
        all_debug = all_debug && dev.debug_layer_enabled && dev.info_queue_available;
        software = software || dev.software_adapter;
    }
    g.debug_layer_enabled = all_debug;
    if (!o.devices.empty()) {
        g.adapter_description = o.devices.front().adapter_description;
        g.feature_level = o.devices.front().requested_feature_level;
    }
    g.software_adapter = software;
    g.software_adapter_allowed = opt.allow_software_adapter;
    bool queue_recorded = false;
    for (const auto& sc : o.swapchains) {
        queue_recorded = queue_recorded || sc.command_queue_recorded;
    }
    g.command_queue_created = o.counters.command_queues_seen != 0u || queue_recorded;
    // The swapchain that produced the judged frame; the first one only when no frame identifies one.
    const abi::ObservedSwapchain* judged = nullptr;
    if (frame_swapchain.has_value()) {
        for (const auto& sc : o.swapchains) {
            if (sc.id == *frame_swapchain) {
                judged = &sc;
                break;
            }
        }
    }
    if (judged == nullptr && !o.swapchains.empty()) {
        judged = &o.swapchains.front();  // G5 reports the mismatch when frame_swapchain is set
    }
    if (judged != nullptr) {
        g.swapchain_created = true;
        g.swapchain_id = judged->id;
        g.swapchain_window_provider_owned = judged->window_provider_owned;
        g.swapchain_width = judged->width;
        g.swapchain_height = judged->height;
        g.swapchain_format = judged->dxgi_format;
        g.swapchain_buffer_count = judged->buffer_count;
        g.swapchain_swap_effect = judged->swap_effect;
    }
    g.frame_swapchain_id = frame_swapchain;
    g.info_queue_error_messages = o.info.error;
    g.info_queue_corruption_messages = o.info.corruption;
    g.info_queue_warning_messages = o.info.warning;
    g.info_queue_info_messages = o.info.info;
    // W2B-10: devices whose debug-message observation the bridge found removed or altered. The
    // snapshot is taken after the guest ended and before teardown; the bridge's check is sticky.
    const std::uint64_t observation_lost = o.info.observation_lost;
    const std::vector<std::string>& observation_loss_reasons = o.info.observation_loss_reasons;
    g.info_queue_observation_lost = observation_lost;
    g.info_queue_observation_loss_reasons = observation_loss_reasons;
    obs.graphics = g;

    PipelineFacts p{};
    p.debug_layer_enabled = g.debug_layer_enabled;
    p.shader_compiles_succeeded = o.counters.shader_compiles_succeeded;
    p.shader_compiles_requested = o.counters.shader_compiles_succeeded + o.counters.shader_compiles_failed;
    p.pipeline_creation_messages = o.info.pipeline_state_creations;
    p.info_queue_error_messages = o.info.error;
    p.info_queue_corruption_messages = o.info.corruption;
    p.info_queue_observation_lost = observation_lost;  // same observation as G5 (the marked line above)
    p.info_queue_observation_loss_reasons = observation_loss_reasons;
    obs.pipeline = p;

    obs.frame = std::move(fr);
    return obs;
}

void label_audit_only(AppGateReport& report) {
    for (std::size_t i = static_cast<std::size_t>(GateId::G3); i <= static_cast<std::size_t>(GateId::G7); ++i) {
        GateResult& g = report.gates[i];
        if (g.state == GateState::NotReached) {
            g.summary = "audit only: the guest was not executed";
        }
    }
}

// diagnostics.textureSwizzle supplied: the report's diagnostic marker (AppGateReport::diagnostic_marker). Not a gate
// condition: it never fails a gate, it keeps the run from being read as verified console compatibility.
std::string diagnostic_marker_text(const abi::ConsoleDiagnosticSwizzle& d, std::uint64_t layouts) {
    return std::format("DIAGNOSTIC RUN: diagnostics.textureSwizzle supplied (pipes log2 {}, packers log2 {}, base pipe / "
                       "bank XOR {:#x}); these values are explicitly supplied and not verified against console "
                       "hardware, {} texture layout(s) were addressed with them, and this run is not evidence of "
                       "console compatibility",
                       d.pipes_log2, d.packers_log2, d.pipe_bank_xor, layouts);
}

}  // namespace

bool gate_runs_refused_in_this_process() noexcept {
    return g_stranded_by_earlier_run.load(std::memory_order_acquire) != 0u;
}

GuestGateRunOutcome run_application_gates(const GuestGateRunOptions& opt) {
    GuestGateRunOutcome out{};
    AppGateReport& report = out.report;
    report = AppGateReport::begin(path_to_utf8(opt.exe), opt.runtime_baseline_commit);
    if (!opt.pinned_sha256.has_value()) {  // a production run (pinned digest) has no manifest to name
        report.manifest_path = path_to_utf8(opt.manifest.has_value() ? *opt.manifest : default_manifest_path(opt.exe));
    }
    if (opt.diagnostic_swizzle.has_value()) {
        // Set on every path, including a run that ends before the guest executes (then no layout was addressed).
        report.diagnostic_marker = diagnostic_marker_text(*opt.diagnostic_swizzle, 0u);
    }

    // ---- W2B-6: refused after a run that left stranded guest threads ------------------------------------
    // That run's GuestProcess runtime is still active and its WindowProvider / DxgiBridge / capture sink
    // are leaked and may still be called by the stranded threads. A new GuestProcess could not activate
    // its runtime, and a new WindowProvider would share the process with the old one, so nothing is
    // attempted: not even G1 (the report stays "not evaluated").
    if (const std::size_t stranded = g_stranded_by_earlier_run.load(std::memory_order_acquire); stranded != 0u) {
        out.error = std::format(
            "gate run refused: an earlier gate run in this host process left {} stranded guest thread(s); its guest "
            "runtime and providers were deliberately leaked and stay active, so no further guest can be evaluated in "
            "this process (run the gates in a new process)",
            stranded);
        AppCompatGate::complete_report(report, nullptr);
        return out;
    }

    // ---- G1 ----------------------------------------------------------------------------------------------
    G1Output g1 = opt.pinned_sha256.has_value() ? AppCompatGate::evaluate_g1_pinned(opt.exe, *opt.pinned_sha256)
                                                : AppCompatGate::evaluate_g1(opt.exe, opt.manifest);
    report.record(g1.result);
    if (opt.after_g1_for_testing) {
        opt.after_g1_for_testing();
    }
    if (!g1.image.has_value() || (opt.pinned_sha256.has_value() && !report.passed_through(GateId::G1))) {
        // (A production run whose validation failed stops here: no provider is created for it.)
        // The file did not parse as a PE32+ image: there is nothing to audit, G2 stays "blocked by G1".
        AppCompatGate::complete_report(report, nullptr);
        return out;
    }
    // G1 failed although the image parsed (for example the authorization manifest is missing or does not match):
    // G2 is still evaluated, as the static audit it is (the real import ledger, nothing mapped, nothing run), so
    // one run reports the G1 failures AND the G2 failures. This is the existing audit-only path; it ends before
    // execution exactly like --audit-only does, and the reason the guest was not executed stays "G1 failed"
    // (G3..G7 are "blocked by G1: Failed"), never "audit only".
    const bool g1_failed = !report.passed_through(GateId::G1);
    if (!g1_failed && opt.frames_to_capture.size() > abi::FrameCaptureConfig::kMaxPresentIndices) {
        out.error = "too many frames to capture (at most 64 present indices)";
        AppCompatGate::complete_report(report, nullptr);
        return out;
    }

    // ---- Providers and guest process (declaration order = reverse teardown order) -----------------------
    // Heap objects: when the run strands guest threads they are released (leaked) instead of destroyed,
    // because the stranded threads may still call into them (W2B-6).
    auto windows_created = abi::WindowProvider::create();
    if (!windows_created.has_value()) {
        out.error = "WindowProvider::create failed: " + std::string{windows_created.error().message};
        AppCompatGate::complete_report(report, nullptr);
        return out;
    }
    std::unique_ptr<abi::WindowProvider> windows = std::move(*windows_created);
    auto sink = std::make_unique<GateCaptureSink>();
    auto console_sink = std::make_unique<GateCaptureSink>();  // presents of the console provider
    // Declared before the bridge: it outlives the bridge's attachment (it is released with the
    // providers when the run strands guest threads). The console provider gets a hook of its own:
    // each provider tells its hook about guest exit after draining its own queues only.
    // graphics.vsync / graphics.fpsLimit as the in-game quick settings change them: both presenters
    // read this before every host Present. Same lifetime rule as the hooks (released with them).
    auto presentation_control = std::make_unique<abi::PresentationControl>();
    // The host's controllers. The title reads them through a gate that hands it a neutral pad while the
    // overlay (quick settings menu, a dialog) holds the input; the overlay reads the same source itself,
    // ungated, for its own navigation. Declared before the providers: they use both until they end.
    std::string input_backend_note = "xinput";
    std::unique_ptr<abi::ConsoleInputSource> host_input;
    if (opt.input_backend == "sdl3") {
        std::string why;
        host_input = abi::ConsoleInputSource::create_sdl(&why);
        input_backend_note = host_input ? "sdl3" : "xinput (sdl3 not used: " + why + ")";
    }
    if (!host_input) {
        host_input = abi::ConsoleInputSource::create_host_default();
    }
    // input.controllerBindings: the physical controllers' buttons as the title sees them. Below the keyboard
    // stand-in pad (its layout has its own bindings), and the overlay reads host_input, so it keeps the
    // physical buttons.
    std::string controller_bindings_note = "none (every button reads itself)";
    std::unique_ptr<abi::RemappedConsoleInputSource> remapped_input;
    if (!opt.controller_bindings.empty()) {
        std::vector<std::string> binding_problems;
        abi::ControllerButtonMapping buttons =
            abi::ControllerButtonMapping::from_bindings(opt.controller_bindings, &binding_problems);
        remapped_input = std::make_unique<abi::RemappedConsoleInputSource>(host_input.get(), buttons);
        controller_bindings_note = std::format("{} binding(s) given, {} not usable{}", opt.controller_bindings.size(),
                                               binding_problems.size(), buttons.is_identity() ? " (identity)" : "");
    }
    abi::ConsoleInputSource* const physical_input = remapped_input ? remapped_input.get() : host_input.get();
    std::unique_ptr<abi::ConsoleInputSource> keyboard_input;
    std::string keyboard_note = "disabled";
    if (opt.keyboard_mouse) {
        std::vector<std::string> problems;
        abi::KeyboardMouseMapping mapping =
            abi::KeyboardMouseMapping::from_bindings(opt.keyboard_bindings, &problems);
        keyboard_input = std::make_unique<abi::KeyboardMouseInputSource>(
            physical_input, std::move(mapping), abi::KeyboardMouseInputSource::host_keyboard_probe());
        keyboard_note = std::format("enabled, {} binding override(s) given, {} not usable", opt.keyboard_bindings.size(),
                                    problems.size());
    }
    // The user's vibration strength and stick dead zones (all neutral by default: full strength, raw sticks).
    abi::ConsoleInputTuning tuning{};
    tuning.vibration_percent = (std::min)(opt.vibration_strength, 100u);
    tuning.left_stick_deadzone_percent = opt.left_stick_deadzone;
    tuning.right_stick_deadzone_percent = opt.right_stick_deadzone;
    tuning.left_trigger_deadzone_percent = opt.left_trigger_deadzone;
    tuning.right_trigger_deadzone_percent = opt.right_trigger_deadzone;
    auto tuned_input = std::make_unique<abi::TunedConsoleInputSource>(
        keyboard_input ? keyboard_input.get() : physical_input, tuning);
    auto title_input = std::make_unique<abi::GatedConsoleInputSource>(tuned_input.get());
#if defined(PZ_HAS_OVERLAY)
    std::unique_ptr<overlay::OverlayPresentHook> overlay_hook;
    std::unique_ptr<overlay::OverlayPresentHook> console_overlay_hook;
#endif
    abi::DxgiBridgeConfig bcfg{};
    bcfg.presentation_control = presentation_control.get();
    bcfg.enable_debug_layer = true;  // G5..G7 are evaluated under the D3D12 debug layer only
    bcfg.capture.present_indices = opt.frames_to_capture;
    bcfg.capture_sink = sink.get();
    bcfg.vsync = opt.vsync;
    bcfg.fps_limit = opt.fps_limit;
    if (opt.overlay.enabled && !g1_failed) {  // nothing is drawn or run behind a failed G1
#if defined(PZ_HAS_OVERLAY)
        overlay::OverlayPresentHookOptions hopt{};
        hopt.enabled_at_start = true;
        hopt.mode = opt.overlay.mode == "developer" ? overlay::OverlayMode::Developer
                    : opt.overlay.mode == "detailed" ? overlay::OverlayMode::Detailed
                                                     : overlay::OverlayMode::Minimal;
        hopt.hotkey = opt.overlay.shortcut;
        hopt.refresh_rate_hz = opt.overlay.refresh_rate_hz;
        hopt.position = opt.overlay.position == "top-right"      ? overlay::OverlayPosition::TopRight
                        : opt.overlay.position == "bottom-left"  ? overlay::OverlayPosition::BottomLeft
                        : opt.overlay.position == "bottom-right" ? overlay::OverlayPosition::BottomRight
                                                                 : overlay::OverlayPosition::TopLeft;
        hopt.opacity_percent = opt.overlay.opacity_percent;
        hopt.text_size_percent = opt.overlay.text_size_percent;
        hopt.readback_after_drawn_frame = opt.overlay.readback_after_drawn_frame;
        // Controller navigation of the quick settings menu and the dialogs (chord: pad_navigation.hpp). It reads the
        // physical pad: the buttons are not remapped (the menu keeps A / B / the d-pad whatever the title sees), but
        // the left stick goes through the stick dead zone the user configured, so a drifting stick does not move the
        // selection (the menu navigates with the left stick).
        abi::ConsoleInputSource* const pads = host_input.get();
        const std::uint32_t nav_stick_deadzone = opt.left_stick_deadzone;
        hopt.pad_state = [pads, nav_stick_deadzone](std::uint32_t slot, abi::HostGamepadState& out) {
            if (!pads->poll_gamepad(slot, out)) {
                return false;
            }
            abi::apply_stick_deadzone(out.left_x, out.left_y, nav_stick_deadzone);
            return true;
        };
        if (opt.overlay.position != "top-left" && opt.overlay.position != "top-right" &&
            opt.overlay.position != "bottom-left" && opt.overlay.position != "bottom-right") {
            out.error = "overlay position must be top-left, top-right, bottom-left or bottom-right";
            AppCompatGate::complete_report(report, nullptr);
            return out;
        }
        if (opt.overlay.mode != "minimal" && opt.overlay.mode != "detailed" && opt.overlay.mode != "developer") {
            out.error = "overlay mode must be minimal, detailed or developer";
            AppCompatGate::complete_report(report, nullptr);
            return out;
        }
        // The quick settings menu (Shift + the overlay shortcut): the FPS limit and vsync go to the
        // presenters through presentation_control; the menu shows a change only once it was accepted.
        abi::PresentationControl* const control = presentation_control.get();
        hopt.quick_settings.set_fps_limit = [control](std::uint32_t fps) { return control->set_fps_limit(fps); };
        hopt.quick_settings.fps_limit = opt.fps_limit;
        hopt.quick_settings.set_vsync = [control](bool on) {
            control->set_vsync(on);
            return true;
        };
        // A desktop guest without graphics.vsync presents with its own interval, frame by frame: there
        // is no one value to show, so the row stays disabled there.
        hopt.quick_settings.vsync = opt.vsync;
        // Input isolation. A desktop guest's window procedure gets no keyboard / mouse messages while the menu or
        // a dialog is open (a guest that polls the keyboard, the mouse or XInput itself is not stopped: it is
        // not behind the window provider or the console input area).
        abi::WindowProvider* const guest_windows = windows.get();
        hopt.input_capture = [guest_windows](bool captured) { guest_windows->set_input_withheld(captured); };
        auto hook_created = overlay::OverlayPresentHook::create(hopt);
        if (!hook_created.has_value()) {
            out.error = "OverlayPresentHook::create failed: " + std::string{hook_created.error().message};
            AppCompatGate::complete_report(report, nullptr);
            return out;
        }
        overlay_hook = std::move(*hook_created);
        bcfg.present_hook = overlay_hook.get();
        // The console provider without graphics.vsync presents with sync interval 0: that is "off".
        hopt.quick_settings.vsync = opt.vsync.value_or(false);
        // A console title: its gamepad reads neutral while the overlay holds the input.
        abi::GatedConsoleInputSource* const gate = title_input.get();
        hopt.input_capture = [gate](bool captured) { gate->set_title_input_blocked(captured); };
        // The menu's vibration row is the same control as input.vibrationStrength, changed for the running title.
        abi::TunedConsoleInputSource* const tuned = tuned_input.get();
        hopt.quick_settings_input.set_vibration_percent = [tuned](std::uint32_t percent) {
            tuned->set_vibration_percent(percent);
            return true;
        };
        hopt.quick_settings_input.vibration_percent = tuned->vibration_percent();
        auto console_hook_created = overlay::OverlayPresentHook::create(hopt);
        if (!console_hook_created.has_value()) {
            out.error = "OverlayPresentHook::create failed: " + std::string{console_hook_created.error().message};
            AppCompatGate::complete_report(report, nullptr);
            return out;
        }
        console_overlay_hook = std::move(*console_hook_created);
#else
        out.error = "the overlay is enabled but this build has no overlay library";
        AppCompatGate::complete_report(report, nullptr);
        return out;
#endif
    }
    auto bridge_created = abi::DxgiBridge::create(bcfg, windows.get());
    if (!bridge_created.has_value()) {
        out.error = "DxgiBridge::create failed: " + std::string{bridge_created.error().message};
        AppCompatGate::complete_report(report, nullptr);
        return out;
    }
    std::unique_ptr<abi::DxgiBridge> bridge = std::move(*bridge_created);
    sink->set_bridge(bridge.get());
    // ADR-063: console-only modules (xgameruntime.dll, d3d12_xs.dll). Costs a desktop guest nothing:
    // its imports never name them.
    abi::ConsoleRuntimeConfig ccfg{};
    ccfg.enable_debug_layer = true;  // as for the bridge: G5..G7 are evaluated under the debug layer only
    ccfg.capture.present_indices = opt.frames_to_capture;
    ccfg.capture_sink = console_sink.get();
    ccfg.hidden_window = !opt.show_window;
    ccfg.activate_window = opt.activate_window;
    ccfg.vsync = opt.vsync;
    ccfg.fps_limit = opt.fps_limit;
    ccfg.presentation_control = presentation_control.get();
    ccfg.input_source = title_input.get();
    ccfg.diagnostic_swizzle = opt.diagnostic_swizzle;  // DIAGNOSTIC only; never derived from the profile below
    ccfg.profile = opt.console_profile == "series-s" ? core::TargetConsoleProfile::SeriesS
                                                     : core::TargetConsoleProfile::SeriesX;
    {
        // The title's own manifest beside its executable: the title id the game area reports.
        std::error_code manifest_ec;
        const std::filesystem::path exe_path = std::filesystem::absolute(opt.exe, manifest_ec);
        out.title_manifest = abi::load_console_title_manifest((manifest_ec ? opt.exe : exe_path).parent_path() /
                                                              abi::kConsoleTitleManifestName);
        if (out.title_manifest.has_value()) {
            ccfg.title_id = out.title_manifest->title_id;
            ccfg.store_id = out.title_manifest->store_id;
            ccfg.persistent_storage_bytes = out.title_manifest->persistent_storage_bytes;
        }
        ccfg.data_root = opt.data_root;
    }
#if defined(PZ_HAS_OVERLAY)
    ccfg.present_hook = console_overlay_hook.get();
#endif
    auto console_created = abi::ConsoleRuntimeProvider::create(ccfg);
    if (!console_created.has_value()) {
        out.error = "ConsoleRuntimeProvider::create failed: " + std::string{console_created.error().message};
        AppCompatGate::complete_report(report, nullptr);
        return out;
    }
    std::unique_ptr<abi::ConsoleRuntimeProvider> console = std::move(*console_created);
    console_sink->set_console(console.get());
#if defined(PZ_HAS_OVERLAY)
    // The console game UI's message and error dialogs are shown by the console path's overlay, which a person
    // answers. Removed again when this run ends (unless threads are stranded: they may still call the services).
    struct GameUiHostScope {
        bool armed{false};
        ~GameUiHostScope() {
            if (armed) abi::set_console_game_ui_host(nullptr);
        }
    } game_ui_scope;
    if (console_overlay_hook != nullptr) {
        abi::set_console_game_ui_host(console_overlay_hook.get());
        game_ui_scope.armed = true;
    }
#endif

    abi::GuestProcessConfig gcfg{};
    std::error_code ec;
    const std::filesystem::path exe_abs = std::filesystem::absolute(opt.exe, ec);
    gcfg.host_package_root = (ec ? opt.exe : exe_abs).parent_path();
    gcfg.exe_relative_path = opt.exe.filename();
    gcfg.arguments = opt.guest_arguments;
    gcfg.timeout = opt.timeout;
    gcfg.window_mode = opt.show_window ? abi::WindowMode::Visible : abi::WindowMode::Headless;
    gcfg.providers = {windows.get(), bridge.get(), console.get()};
    gcfg.image_bytes = g1.image->file_bytes;  // the bytes G1 hashed, never a second read of the file
    auto created = abi::GuestProcess::create(std::move(gcfg));
    if (!created.has_value()) {
        out.error = "GuestProcess::create failed: " + std::string{created.error().message};
        AppCompatGate::complete_report(report, nullptr);
        return out;
    }
    std::unique_ptr<abi::GuestProcess> gp = std::move(*created);

    // ---- G2: the real import ledger, nothing mapped ------------------------------------------------------
    const auto record_g2 = [&](GateResult g2) {
        if (g1_failed) {
            g2.add_evidence("g2.evaluated_after_failed_g1",
                            "G1 failed; G2 is the static import audit of the parsed image (nothing mapped or run), "
                            "evaluated so that every failed check is reported; the guest is not executed");
            report.record_static_audit_after_failed_g1(std::move(g2));
        } else {
            report.record(std::move(g2));
        }
    };
    auto resolved = gp->resolve_imports();
    if (!resolved.has_value()) {
        GateResult g2;
        g2.id = GateId::G2;
        g2.state = GateState::Failed;
        g2.summary = "import resolution failed: " + resolved.error().detail;
        g2.add_diagnostic("G2_RESOLUTION_FAILED",
                          std::string{resolved.error().error.message} + ": " + resolved.error().detail,
                          resolved.error().module, resolved.error().symbol);
        record_g2(std::move(g2));
    } else {
        out.imports = *resolved;
        out.disposition_conflicts = gp->ledger().disposition_conflicts();
        const auto resolved_sha = sha256_hex(gp->image_bytes());
        record_g2(AppCompatGate::evaluate_g2_ledger(*resolved, out.disposition_conflicts, g1.image->sha256,
                                                    resolved_sha.has_value() ? *resolved_sha : std::string{"(hash failed)"},
                                                    opt.g2));
    }

    // A failed G1 ends the run here, explicitly and before any permit is asked for (the permit is refused for it
    // as well): the guest of a G1-failed image is never loaded and never executed.
    if (g1_failed) {
        gp->teardown();
        AppCompatGate::complete_report(report, nullptr);
        return out;
    }
    const std::optional<ExecutionPermit> permit = issue_execution_permit(report);
    if (!permit.has_value() || opt.audit_only) {
        gp->teardown();
        AppCompatGate::complete_report(report, nullptr);
        if (opt.audit_only && report.passed_through(GateId::G2)) {
            label_audit_only(report);
        }
        return out;
    }

    // ---- Execute (G1 and G2 passed) ------------------------------------------------------------------------
    out.debug_layer.gate_runs_in_process = g_gate_runs.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    out.debug_layer.already_enabled_by_earlier_run = g_debug_layer_enabled_by_gate_run.load(std::memory_order_acquire);
    // Dynamic-lookup misses of this run are the diagnostics records written after this point.
    const std::uint64_t diagnostics_baseline = core::CompatibilityDiagnostics::instance().total_count();
    const ExecutionResult ex = execute_guest(*permit, *gp);
    out.guest_loaded = ex.loaded;
    out.guest_executed = ex.executed;
    report.guest_executed = ex.executed;
    out.exit = ex.exit;

    Observations o{};
    o.facts = gp->run_facts();
    o.window = windows->stats();
    o.counters = bridge->counters();
    o.console = console->counters();
    o.console_unimplemented = console->unimplemented_api_queries();
    o.console_graphics_gaps = console->unimplemented_device_methods();
    o.console_device_refusal = console->device_refusal_reason();
    o.console_service_gaps = console->unimplemented_service_methods();
    o.console_input_gaps = console->unimplemented_input_methods();
    o.console_memory_gaps = console->unimplemented_memory_calls();
    o.info = bridge->info_queue_snapshot();
    o.devices = bridge->observed_devices();
    o.swapchains = bridge->observed_swapchains();
    o.skips = bridge->capture_skips();
    o.frames = sink->entries();
    o.console_graphics = o.console.device_create_calls != 0u && o.counters.devices_created == 0u;
    if (o.console_graphics) {
        o.frames = console_sink->entries();
        o.skips.clear();
        for (auto& skip : console->presentation().capture_skips) {
            o.skips.push_back(abi::CaptureSkipRecord{skip.present_index, kConsoleSwapchainId, std::move(skip.reason)});
        }
    }
    for (const auto& d : o.devices) {
        if (d.debug_layer_enabled) {
            g_debug_layer_enabled_by_gate_run.store(true, std::memory_order_release);
        }
    }

    // Deterministic teardown before the report is completed: guest threads, windows, classes,
    // D3D12/DXGI objects and host DLL references of this run are released here - unless guest
    // threads could not be cancelled (stranded, ADR-020: never terminated).
    gp->teardown();
    out.facts = o.facts;
    // The console provider's teardown read the host debug messages a last time and released the
    // device: its observations are complete only now (they stay readable until the next attach).
    o.console_presentation = console->presentation();
    if (o.console_presentation.debug_layer_active) {
        g_debug_layer_enabled_by_gate_run.store(true, std::memory_order_release);
    }
    // V3B-17: teardown() determined which host objects the guest still kept alive.
    if (const abi::GuestRunFacts after = gp->run_facts(); after.exit.has_value()) {
        if (out.exit.has_value()) {
            out.exit->unreleased_host_objects = after.exit->unreleased_host_objects;
        }
        if (out.facts.has_value() && out.facts->exit.has_value()) {
            out.facts->exit->unreleased_host_objects = after.exit->unreleased_host_objects;
        }
    }
#if defined(PZ_HAS_OVERLAY)
    if (overlay_hook != nullptr) {
        // teardown() ran the guest-exit path of the bridge and of the console provider, which released
        // everything of their hooks. The run is reported from the hook of the path the guest used.
        overlay::OverlayPresentHook* const used = o.console_graphics ? console_overlay_hook.get() : overlay_hook.get();
        const overlay::OverlayPresentHookCounters hc = used->counters();
        OverlayRunOutcome ov{};
        ov.presents_seen = hc.presents_seen;
        ov.frames_drawn = hc.frames_drawn;
        ov.presents_skipped = hc.presents_skipped;
        ov.last_skip_reason = hc.last_skip_reason;
        ov.unsupported_format_refusals = hc.unsupported_format_refusals;
        ov.unsupported_format_reason = hc.unsupported_format_reason;
        ov.leaked_swapchains = hc.leaked_swapchains;
        ov.bridge_hook_calls = o.console_graphics ? o.console_presentation.present_hook_calls
                                                  : bridge->counters().present_hook_calls;
        ov.bridge_hook_skips = o.console_graphics ? o.console_presentation.present_hook_skips
                                                  : bridge->counters().present_hook_skips;
        ov.swapchains_held_after_exit = overlay_hook->live_swapchains() + console_overlay_hook->live_swapchains();
        if (auto rb = used->take_readback(); rb.has_value()) {
            ov.readback_width = rb->width;
            ov.readback_height = rb->height;
            ov.readback_rgba8 = std::move(rb->rgba8);
        }
        out.overlay = std::move(ov);
    }
#endif
    o.lookup_misses = collect_lookup_misses(diagnostics_baseline);
    std::size_t stranded = gp->metrics().stranded_threads;
    if (ex.exit.has_value()) {
        stranded = std::max(stranded, ex.exit->stranded_threads);
    }
    if (stranded != 0u) {
        // W2B-6: the stranded threads may still call into the providers (interposed USER32/DXGI/D3D12
        // entry points) and the capture sink, so they live as long as the host process. The
        // GuestProcess keeps its own runtime alive (leak_on_destroy). Every later gate run in this
        // process is refused (see the top of this function).
        (void)windows.release();
        (void)bridge.release();
        (void)console.release();
        (void)sink.release();
        (void)console_sink.release();
        (void)presentation_control.release();
        (void)title_input.release();
        (void)tuned_input.release();
        (void)keyboard_input.release();
        (void)host_input.release();
#if defined(PZ_HAS_OVERLAY)
        game_ui_scope.armed = false;  // the hook is leaked with the services: stay registered
        (void)overlay_hook.release();
        (void)console_overlay_hook.release();
#endif
        out.providers_leaked = true;
        g_stranded_by_earlier_run.store(stranded, std::memory_order_release);
    }
    out.stranded_threads = stranded;
    o.stranded_threads = stranded;
    o.providers_leaked = out.providers_leaked;

    const GuestRunObserver obs = build_observer(o, g1.image->pe, opt, ex, out.frames);
    AppCompatGate::complete_report(report, &obs);
    if (!ex.error.empty()) {
        out.error = ex.error;
    }

    // Evidence that only the orchestration knows.
    GateResult& g3 = report.gates[static_cast<std::size_t>(GateId::G3)];
    if (ex.load_error.has_value() && g3.state == GateState::Failed) {
        const abi::GuestLoadError& le = *ex.load_error;
        g3.diagnostics.insert(g3.diagnostics.begin(),
                              GateDiagnostic{"G3_LOAD_FAILED", "mapping the image failed: " + le.detail, le.module,
                                             le.symbol});
        g3.summary = "the image could not be mapped: " + le.detail;
    }
    GateResult& g5 = report.gates[static_cast<std::size_t>(GateId::G5)];
    {
        // diagnostics.textureSwizzle: a run with it is never read as a run without it. The report-level marker
        // (AppGateReport::diagnostic_marker, a classification and not a gap or a failure), and the same text as
        // evidence on G5, or on G4 when G5 was not reached. Genuine unsupported operations under the setting are
        // still recorded gaps that fail G4.
        std::string swizzle_note = "off";
        if (opt.diagnostic_swizzle.has_value()) {
            report.diagnostic_marker = diagnostic_marker_text(*opt.diagnostic_swizzle, o.console.diagnostic_swizzle_layouts);
            swizzle_note = report.diagnostic_marker;
        }
        GateResult& g4 = report.gates[static_cast<std::size_t>(GateId::G4)];
        if (g5.state != GateState::NotReached) {
            g5.add_evidence("graphics.diagnostic_swizzle", swizzle_note);
        } else if (g4.state != GateState::NotReached) {
            g4.add_evidence("graphics.diagnostic_swizzle", swizzle_note);
        }
    }
    if (g5.state != GateState::NotReached) {
        g5.add_evidence("input.backend", input_backend_note);
        g5.add_evidence("input.keyboard_mouse", keyboard_note);
        {
            const std::uint32_t pct = tuned_input->vibration_percent();
            g5.add_evidence("input.vibration",
                            pct == 0u ? std::format("off: {} rumble request(s) of the title accepted, nothing sent to the "
                                                    "controller",
                                                    tuned_input->rumble_withheld())
                                      : std::format("{}% ({} rumble request(s) sent to the controller)", pct,
                                                    tuned_input->rumble_sent()));
            g5.add_evidence("input.stick_deadzone",
                            std::format("left {}%, right {}% (0 = raw: the title applies its own); the overlay's "
                                        "pad navigation reads the left stick through the left zone",
                                        opt.left_stick_deadzone, opt.right_stick_deadzone));
            g5.add_evidence("input.trigger_deadzone",
                            std::format("left {}%, right {}% (0 = raw; a full pull still reads full)",
                                        opt.left_trigger_deadzone, opt.right_trigger_deadzone));
            g5.add_evidence("input.controller_bindings", controller_bindings_note);
        }
        g5.add_evidence("debug_layer.scope",
                        out.debug_layer.already_enabled_by_earlier_run
                            ? "process-wide and irreversible: already enabled by an earlier gate run in this host process"
                            : "process-wide and irreversible: requested by this run");
        g5.add_evidence("debug_layer.gate_runs_in_process", std::to_string(out.debug_layer.gate_runs_in_process));
        if (o.console_graphics) {
            const abi::ConsolePresentation& cp = o.console_presentation;
            g5.add_evidence("graphics.path", "console device (d3d12_xs.dll) on a host D3D12 device made by the console "
                                             "provider; its own window and swap chain");
            g5.add_evidence("devices.created", std::to_string(o.console.devices_created));
            {
                // Buffers at title addresses: zero copy only on a UMA adapter.
                const std::uint32_t m = o.console.host_adapter_memory;
                const char* const kind = m == 3u ? "cache-coherent UMA: zero copy, the GPU reaches the title's memory in place"
                                         : m == 2u ? "UMA: zero copy, the GPU reaches the title's memory in place"
                                         : m == 1u ? "discrete: no staging copies, but every GPU access crosses PCIe to "
                                                     "system memory (residency may cost)"
                                                   : "unknown";
                g5.add_evidence("graphics.title_address_buffers",
                                std::format("adapter {}; {} bytes in place, {} bytes over the bus", kind,
                                            o.console.title_buffer_bytes_in_place, o.console.title_buffer_bytes_over_bus));
            }
            {
                // Textures in the title's own memory: what their coherency transferred and what it cost.
                const auto& t = o.console.title_textures;
                g5.add_evidence(
                    "graphics.title_textures",
                    std::format("{} coherent; {} uploads ({} B, {} ns), {} avoided; {} readbacks ({} B, {} ns), {} "
                                "avoided; {} to GPU, {} to CPU, {} CPU-dirtied; {} protection changes, {} faults, {} "
                                "stalled waits, {} alias synchronisations",
                                t.textures, t.uploads, t.bytes_uploaded, t.upload_ns, t.uploads_avoided, t.readbacks,
                                t.bytes_read_back, t.readback_ns, t.readbacks_avoided, t.to_gpu_owned, t.to_cpu_owned,
                                t.cpu_dirtied, t.protection_changes, t.faults, t.stalled_waits,
                                t.alias_synchronisations));
            }
            g5.add_evidence("presents", std::to_string(cp.presents_attempted));
            g5.add_evidence("presents.succeeded", std::to_string(cp.presents_succeeded));
            g5.add_evidence("presents.failed", std::to_string(cp.presents_failed));
            g5.add_evidence("window.visible", cp.window_visible ? "true" : "false");
            for (std::size_t i = 0; i < cp.debug_error_texts.size(); ++i) {
                g5.add_evidence(std::format("infoqueue.error_text.{}", i + 1u), cp.debug_error_texts[i]);
            }
        } else {
            g5.add_evidence("devices.created", std::to_string(o.counters.devices_created));
            g5.add_evidence("presents", std::to_string(o.counters.presents));
        }
    }
    return out;
}

}  // namespace pz::app
