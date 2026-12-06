// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-058 / M11-A spec section 2.5: DXGI / D3D12 / D3DCompiler bridge.
//  * CreateDXGIFactory{,1,2} return a factory proxy (IDXGIFactory..IDXGIFactory7, as far as the
//    host factory supports them); swapchain creation returns a swapchain proxy
//    (IDXGISwapChain..IDXGISwapChain4) bound to a WindowProvider-owned window. Every adapter
//    (IDXGIAdapter..4) and output (IDXGIOutput..6) the guest reaches is a proxy too, so GetParent
//    chains always lead back to the factory proxy; proxies are unwrapped before host calls.
//    QueryInterface for an IID a proxy does not implement fails with E_NOINTERFACE.
//  * The swapchain proxy counts presents and performs presentation-boundary capture
//    (frame_capture.hpp) on the application's own queue, invisible to the application.
//  * d3d12.dll entry points are forwarded; D3D12CreateDevice is interposed to enable the debug
//    layer / GPU-based validation on request and to observe the device's info queue.
//  * D3DCompiler in-memory entry points are forwarded; D3DCompileFromFile and every
//    D3D_COMPILE_STANDARD_FILE_INCLUDE use read through SandboxedFileSystem.
//
// Lock level: DxgiBridge state lock is a leaf (Level 5.6). It is never held across Present,
// ExecuteCommandLists, fence waits, guest callbacks or frame-capture sink calls.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/frame_capture.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/abi/present_hook.hpp"
#include "pz/abi/presentation_control.hpp"
#include "pz/core/error.hpp"

namespace pz::abi {

class WindowOwnershipQuery;

struct DxgiBridgeConfig {
    static constexpr std::uint32_t kHardMaxErrorTexts = 64u;
    static constexpr std::uint32_t kHardMaxDevices = 16u;
    static constexpr std::uint32_t kHardMaxSwapchains = 64u;

    // Enable the D3D12 debug layer (and optionally GPU-based validation) immediately before the
    // first device the guest creates through the bridge. Process-wide and irreversible
    // (a D3D12 property, not a bridge choice).
    bool enable_debug_layer{false};
    bool enable_gpu_based_validation{false};  // Requires enable_debug_layer.

    FrameCaptureConfig capture{};
    FrameCaptureSink* capture_sink{nullptr};  // Not owned; must outlive the attachment.

    // Called for every guest present after the frame capture and before the host Present (see
    // present_hook.hpp). Not owned; must outlive the attachment. nullptr: no hook, no cost.
    PresentHook* present_hook{nullptr};

    std::uint32_t max_error_texts{8u};    // 0..kHardMaxErrorTexts first ERROR/CORRUPTION texts kept.
    std::uint32_t max_devices{4u};        // 1..kHardMaxDevices devices observed via info queue.
    std::uint32_t max_swapchains{8u};     // 1..kHardMaxSwapchains live swapchain proxies.
    std::size_t max_shader_source_bytes{16u * 1024u * 1024u};  // D3DCompileFromFile + includes.
    std::uint32_t max_include_depth{32u};

    static constexpr std::uint32_t kHardMaxAdapterProxies = 256u;
    static constexpr std::uint32_t kHardMaxOutputProxies = 256u;
    // Live adapter / output proxies (1..kHardMax*). At most one proxy exists per (parent proxy,
    // host object) pair; host DXGI returns a new adapter/output object per enumeration call, so
    // (as on Windows) every enumeration result the guest still holds is a distinct object and
    // counts. Beyond the limit enumeration fails with DXGI_ERROR_NOT_CURRENTLY_AVAILABLE.
    std::uint32_t max_adapter_proxies{32u};
    std::uint32_t max_output_proxies{32u};

    // Total time (all queues together) the guest-exit GPU drain waits for work the guest submitted
    // (on_guest_exit_begin / on_guest_process_exit). 0..kHardMaxExitDrainTimeoutMs.
    static constexpr std::uint32_t kHardMaxExitDrainTimeoutMs = 60000u;
    std::uint32_t exit_drain_timeout_ms{5000u};

    // Observe debug-layer messages in storage mode (storage filter + harvest) even when the device
    // offers ID3D12InfoQueue1 message callbacks. Diagnostics and tests of the storage path.
    bool force_storage_mode_observation{false};

    // graphics.vsync, applied to the sync interval the guest passes to Present / Present1. Empty:
    // not configured, the guest's own interval and flags reach the host Present unchanged. true: the
    // interval is raised to at least 1 (a guest interval of 2..4 is kept) and
    // DXGI_PRESENT_ALLOW_TEARING is dropped (DXGI accepts it with interval 0 only). false: the
    // interval is 0, and DXGI_PRESENT_ALLOW_TEARING is added when the swap chain the guest created
    // has DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING (the guest's own choice of a tearing-capable chain);
    // without that flag DXGI would refuse it.
    std::optional<bool> vsync{};
    // graphics.fpsLimit, 0..1000 (create() rejects more): at least 1/N s between two host Presents of
    // the guest process (frame_limiter.hpp). 0: no limit.
    std::uint32_t fps_limit{0};
    // Changes of the two settings above while the guest runs (presentation_control.hpp; the in-game
    // quick settings). Null: none. Not owned; must outlive the bridge.
    PresentationControl* presentation_control{nullptr};
};

// Why a capture selected by FrameCaptureConfig::present_indices was not delivered.
struct CaptureSkipRecord {
    std::uint64_t present_index{0};
    std::uint32_t swapchain_id{0};
    std::string reason{};
};

// One record per D3D12 device the guest actually created through the bridge (capability queries
// with a null out-pointer are not recorded). Bounded by DxgiBridgeConfig::max_devices.
struct ObservedDevice {
    std::string adapter_description{};  // UTF-8 DXGI_ADAPTER_DESC1::Description.
    std::uint32_t vendor_id{0};
    std::uint32_t device_id{0};
    // DXGI_ADAPTER_FLAG_SOFTWARE, or the Microsoft Basic Render Driver ids (0x1414 / 0x8c).
    bool software_adapter{false};
    std::uint32_t requested_feature_level{0};  // D3D_FEATURE_LEVEL passed by the guest.
    bool debug_layer_enabled{false};           // The D3D12 debug layer was active for this device.
    bool gpu_based_validation_requested{false};
    bool info_queue_available{false};          // The bridge observes this device's info queue.
};

// One record per swapchain proxy ever created (kept after release). Bounded by
// DxgiBridgeConfig::max_swapchains records per attachment.
struct ObservedSwapchain {
    std::uint32_t id{0};  // FrameCapture::swapchain_id.
    bool window_provider_owned{false};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t dxgi_format{0};
    std::uint32_t buffer_count{0};
    std::uint32_t swap_effect{0};  // DXGI_SWAP_EFFECT.
    std::uint32_t flags{0};        // DXGI_SWAP_CHAIN_FLAG bits.
    // The swapchain's command queue carries the bridge's identity tag (bridge-private
    // ID3D12Object private data), i.e. it is counted exactly once in command_queues_seen.
    bool command_queue_recorded{false};
    std::uint64_t presents{0};           // Successful non-test presents on this swapchain.
    std::uint64_t present_failures{0};
    // The sync interval and DXGI_PRESENT flags of the last non-test host Present on this swapchain
    // (after DxgiBridgeConfig::vsync was applied), and how many of its presents the setting changed.
    std::uint32_t last_sync_interval{0};
    std::uint32_t last_present_flags{0};
    std::uint64_t presents_vsync_overridden{0};
    std::uint64_t presents_tearing{0};   // host Presents made with DXGI_PRESENT_ALLOW_TEARING
};

// Aggregated D3D12 debug-layer messages of every device created through the bridge.
struct InfoQueueSnapshot {
    bool available{false};       // At least one device exposes ID3D12InfoQueue.
    bool callback_mode{false};   // ID3D12InfoQueue1 callback (filter-independent, app-invisible).
    std::uint64_t corruption{0};
    std::uint64_t error{0};
    std::uint64_t warning{0};
    std::uint64_t info{0};
    std::uint64_t message{0};
    std::uint64_t pipeline_state_creations{0};  // D3D12_MESSAGE_ID_CREATE_PIPELINESTATE (559).
    std::uint64_t pipeline_library_creations{0};  // D3D12_MESSAGE_ID_CREATE_PIPELINELIBRARY (966).
    std::uint64_t discarded{0};  // Storage-mode only: messages lost to the count limit.
    std::vector<std::string> first_errors{};  // First N ERROR/CORRUPTION descriptions.
    // Observation integrity (W2B-10). Checked by info_queue_snapshot() and at
    // on_guest_process_exit(); sticky until the next attach(). The bridge sends its own canary
    // message through each observed info queue and requires its observation to receive it
    // (callback mode: the registered callback; storage mode: the stored messages, with the
    // bridge's storage filter, message count limit and stored-message count unchanged). Canary
    // messages are never counted above. Limit: an in-process guest holds the raw host device and
    // can defeat any in-process observer (e.g. by patching memory, W2B-8); this turns removal or
    // alteration of the observation through the public D3D12 API into a detected failure, it does
    // not make the observation tamper-proof.
    std::uint64_t observation_lost{0};  // Devices whose debug-message observation was found removed or altered.
    std::vector<std::string> observation_loss_reasons{};  // One short reason per detection (bounded, same cap as first_errors).
};

struct DxgiBridgeCounters {
    std::uint64_t factories_created{0};
    std::uint64_t devices_created{0};
    std::uint64_t device_create_failures{0};
    // Distinct queues passed to swapchain creation (identified by a private-data tag on the queue,
    // so a released queue's reused address is not mistaken for the same queue).
    std::uint64_t command_queues_seen{0};
    std::uint64_t swapchains_created{0};
    std::uint64_t swapchains_rejected{0};
    std::uint64_t shader_compiles_succeeded{0};
    std::uint64_t shader_compiles_failed{0};
    std::uint64_t presents{0};
    std::uint64_t present_failures{0};
    // DxgiBridgeConfig::fps_limit: presents the limiter held back, for how long in total, and the
    // waits ended early by the exit request.
    std::uint64_t limiter_waits{0};
    std::uint64_t limiter_waited_us{0};
    std::uint64_t limiter_interrupted{0};
    std::uint64_t captures_delivered{0};
    std::uint64_t captures_skipped{0};
    std::uint64_t fullscreen_refusals{0};
    std::uint64_t sandbox_rejections{0};    // Shader file / include paths refused.
    std::uint32_t live_factory_proxies{0};
    std::uint32_t live_swapchain_proxies{0};
    std::uint32_t detached_proxy_shells{0};  // Proxies the guest still referenced at exit.
    std::uint64_t adapter_proxies_created{0};
    std::uint64_t output_proxies_created{0};
    std::uint32_t live_adapter_proxies{0};
    std::uint32_t live_output_proxies{0};
    std::uint64_t proxy_limit_rejections{0};   // Adapter/output proxy limit reached.
    std::uint64_t unknown_iid_refusals{0};     // QueryInterface calls refused with E_NOINTERFACE.
    std::uint64_t distinct_refused_iids{0};    // Distinct refused IIDs (one diagnostic each).
    std::uint64_t output_calls_refused{0};     // Desktop duplication / display ownership refused.
    std::uint64_t observation_records_dropped{0};  // Device/swapchain records beyond the bounds.
    // ADR-055 exit path: host references that bridge frames held across a host call reaching
    // guest code (window procedure, ID3DInclude) and that were released after the frame was
    // abandoned; and such references still held (in flight, or kept for a live thread at exit).
    std::uint64_t abandoned_holds_released{0};
    std::uint32_t held_references{0};
    // Guest-exit GPU drain (see DxgiBridge::on_guest_exit_begin): command queues whose submitted
    // work was waited for to completion, queues whose wait ran out of the exit_drain_timeout_ms
    // budget, and queues that could not be drained (fence/event creation or Signal failed).
    std::uint64_t exit_drain_passes{0};
    std::uint64_t exit_drained_queues{0};
    std::uint64_t exit_drain_timeouts{0};
    std::uint64_t exit_drain_failures{0};
    // V3B-17: host objects created for / handed to the guest whose liveness could not be tracked
    // (the object took no private-data interface, or memory ran out); they are not in
    // unreleased_host_objects().
    std::uint64_t untracked_roots{0};
    // DxgiBridgeConfig::present_hook: presents on which it was called / on which it had to be
    // skipped (concurrent present, ResizeBuffers in progress, no IDXGISwapChain3).
    std::uint64_t present_hook_calls{0};
    std::uint64_t present_hook_skips{0};
};

class DxgiBridge final : public AbiProvider, public HostObjectRetentionReporter {
public:
    static constexpr std::string_view kProviderName = "pz.abi.dxgi";

    // `windows` (not owned) answers which HWNDs a swapchain may target; it must outlive the
    // attachment. Fails with InvalidArgument for out-of-range configuration.
    [[nodiscard]] static core::Result<std::unique_ptr<DxgiBridge>> create(
        const DxgiBridgeConfig& config,
        const WindowOwnershipQuery* windows) noexcept;

    ~DxgiBridge() override;
    DxgiBridge(const DxgiBridge&) = delete;
    DxgiBridge& operator=(const DxgiBridge&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override { return kProviderName; }

    // Loads dxgi.dll, d3d12.dll and D3DCOMPILER_47.dll from the system directory only and
    // registers their entry points. Only one DxgiBridge may be attached in a host process at a
    // time; a second concurrent attach fails with InvalidState. Must run after any registration
    // it supersedes (e.g. Win32ShimContext::register_into with the ADR-052 COM bridge), because
    // HostImportRegistry keeps the last registration of a symbol.
    [[nodiscard]] core::Status attach(const AbiProviderContext& ctx) noexcept override;

    // Releases every host object the bridge holds: info-queue references and callbacks, and the
    // host factory/swapchain/queue/capture resources of any proxy the guest still references
    // (such proxies become inert shells that fail every call with DXGI_ERROR_DEVICE_REMOVED).
    // First drains the GPU like on_guest_exit_begin(): on the fault and timeout paths that hook
    // is not called, and the host objects released here may still be referenced by GPU work.
    void on_guest_process_exit() noexcept override;

    // Guest exit (exit/quick_exit/ExitProcess/abort) was claimed; the guest's atexit handlers and
    // static destructors run next and release D3D12 objects that GPU work submitted just before
    // the exit may still reference. In a native process the process ends with them; here the host
    // process and the D3D12 device singleton survive, so such releases corrupt the device for the
    // next guest. The bridge signals a fence on every command queue it knows and waits (bounded by
    // exit_drain_timeout_ms in total) until each has completed the work submitted before.
    // Known queues: the host queues of the swapchain proxies still live at this point. Not known
    // (not drained): queues never passed to swapchain creation (e.g. compute/copy queues) and the
    // queue of a swapchain the guest already released - the D3D12 device and its queues are not
    // proxied. A guest that exits with work pending only on such queues is not protected.
    void on_guest_exit_begin() noexcept override;

    // V3B-17 (see HostObjectRetention): what the guest of the last on_guest_process_exit() still kept
    // alive. The bridge knows every root host object it created for or handed to the guest - D3D12
    // devices, the host factories and swapchains behind its proxies, the command queues passed to
    // swapchain creation and the swapchain buffers returned by GetBuffer - and checks which are still
    // alive after it released its own references (liveness sentinels, see dxgi_internal.hpp). With the
    // debug layer observed it also counts every D3D12 device child created and not destroyed. It does
    // not release the guest's references: the D3D12 device and its children are not proxied, so the
    // bridge cannot know which other holders (the embedder shares the per-adapter device singleton,
    // DXGI holds the queue and the buffers) a reference belongs to. Not evaluated before the first
    // exit or after a quarantine (on_guest_process_exit() is not called then).
    [[nodiscard]] HostObjectRetention unreleased_host_objects() const override;

    [[nodiscard]] InfoQueueSnapshot info_queue_snapshot() const;
    [[nodiscard]] DxgiBridgeCounters counters() const noexcept;

    // Gate evidence (read-only; reset by attach(), still readable after on_guest_process_exit()).
    [[nodiscard]] std::vector<ObservedDevice> observed_devices() const;
    [[nodiscard]] std::vector<ObservedSwapchain> observed_swapchains() const;
    // Selected present indices whose capture was skipped, with the reason (bounded by
    // FrameCaptureConfig::kMaxPresentIndices).
    [[nodiscard]] std::vector<CaptureSkipRecord> capture_skips() const;

    // Number of bridge state objects alive in this host process (leak evidence for tests).
    [[nodiscard]] static std::uint32_t live_state_objects() noexcept;
    // Detached proxy shells whose bridge was destroyed while the guest still referenced them.
    // Such a shell no longer refers to its bridge's state (it is not counted above); it stays
    // allocated (a few hundred bytes) until the guest releases it, because a stranded guest thread
    // may still call it. Every call on it fails (DXGI_ERROR_DEVICE_REMOVED / E_NOINTERFACE).
    [[nodiscard]] static std::uint32_t orphaned_proxy_shells() noexcept;

    struct State;  // Implementation detail (src/abi/dxgi/).

private:
    explicit DxgiBridge(std::shared_ptr<State> state) noexcept;
    std::shared_ptr<State> state_;
};

}  // namespace pz::abi
