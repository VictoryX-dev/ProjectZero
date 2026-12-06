// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-063 (application-driven console integration): the console runtime provider.
//
// A console title does not reach the system through KERNEL32 / USER32 / DXGI alone. It imports
// modules that exist on the console only - the game runtime (xgameruntime.dll) and the console
// graphics entry module (d3d12_xs.dll) - and its linked runtime stub loads xgameruntime.dll by name
// and looks the runtime's entry points up with GetProcAddress. This provider answers those modules.
// No host DLL stands behind them (src/abi/core/guest_runtime.cpp, is_provider_only_module).
//
// What is served is what a workload demonstrably calls, and nothing is substituted silently: an
// entry point or runtime area that is not implemented fails with an explicit status and is recorded
// (counters below, CompatibilityDiagnostics), so a run lists what the title still needs.
//
// Provenance: module names, entry-point names and their argument shapes follow the game-runtime
// module of ReVIctory (https://github.com/ReTerryDavis/ReVIctory, GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/modules/xgameruntime.rs and d3d12x.rs), adapted to C++ for this runtime.
// No file of that project is copied. Reuse policy: ADR-064 (docs/architecture/decisions.md).
//
// One provider may be attached in a host process at a time (guest imports are context-free
// function pointers).

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/console_input.hpp"
#include "pz/abi/frame_capture.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/abi/present_hook.hpp"
#include "pz/abi/presentation_control.hpp"
#include "pz/core/config.hpp"
#include "pz/core/error.hpp"

namespace pz::abi {

// DIAGNOSTIC (diagnostics.textureSwizzle): explicitly supplied parameters for addressing console textures in the pipe
// / bank XOR swizzle modes - the GPU's pipes and packers (log2; pz/graphics/console_texture_layout.hpp PipeConfig)
// and one base pipe / bank XOR for every such texture. The console GPUs' configuration and a title's base XOR are not
// established by any source this project may use: these values come from whoever runs the runtime, are not verified
// against console hardware, and are never derived from the console profile.
struct ConsoleDiagnosticSwizzle {
    std::uint32_t pipes_log2{0};
    std::uint32_t packers_log2{0};
    std::uint32_t pipe_bank_xor{0};
    [[nodiscard]] bool operator==(const ConsoleDiagnosticSwizzle&) const noexcept = default;
};

// How the provider presents a console title's frames (console_frame.cpp). A console title has no
// window and no DXGI swap chain: it presents with its command queue's PresentX. On the first present
// the provider makes a top-level window of its own ("Project Zero", client size = the presented
// plane's size) and a flip-model swap chain on the host queue behind the presenting console queue.
struct ConsoleRuntimeConfig {
    static constexpr std::uint32_t kHardMaxErrorTexts = 64u;

    // Called for every present that reaches the host after the copy into the back buffer and the
    // frame capture, immediately before the host Present (present_hook.hpp; `queue` is the host
    // queue behind the presenting console queue, `swapchain` the provider's swap chain,
    // `swapchain_id` 1). on_guest_exit() runs at guest exit after the GPU was drained and before any
    // device object is released. Not owned; must outlive the attachment.
    PresentHook* present_hook{nullptr};
    // Present indices (0-based count of PresentX calls) whose back buffer is captured after the
    // copy into it and before the hook (frame_capture.hpp). create() rejects more than
    // FrameCaptureConfig::kMaxPresentIndices.
    FrameCaptureConfig capture{};
    FrameCaptureSink* capture_sink{nullptr};  // Not owned; must outlive the attachment.
    // The host D3D12 debug layer before the console host device is made (process-wide and
    // irreversible, a D3D12 property), and the device's info queue observed.
    bool enable_debug_layer{false};
    std::uint32_t max_error_texts{8u};  // first ERROR / CORRUPTION texts kept (0..kHardMaxErrorTexts)
    // The window is never shown (tests). Otherwise it is shown without taking focus.
    bool hidden_window{false};
    // The window takes the focus when it is shown (a play run). Default: it never does.
    bool activate_window{false};
    // The console the title is told it runs on (console.profile in the shared configuration). What
    // follows it today: the device form of the system analytics information ("Xbox Series X" /
    // "Xbox Series S"). Nothing else is derived from it yet.
    core::TargetConsoleProfile profile{core::TargetConsoleProfile::SeriesX};
    // The title's id as its own manifest states it (console_title.hpp; the game area reports it).
    // 0: not known - the game area then reports the runtime's neutral value, which belongs to no title.
    std::uint32_t title_id{0};
    // Persistent data of the title (persistent local storage; saves later): a host directory in which
    // the runtime creates the title's folders. Empty: no persistent storage - the storage areas then
    // answer with their explicit failure. Never a directory of the title's package.
    std::filesystem::path data_root{};
    // What else the title's manifest states (console_title.hpp): the store id and the size of the
    // persistent local storage it asks for, in bytes (0: none).
    std::string store_id{};
    std::uint64_t persistent_storage_bytes{0};
    // graphics.vsync. Empty: not configured; the host Present is made with sync interval 0 and no
    // flags, as without this member. true: sync interval 1. false: sync interval 0, with
    // DXGI_PRESENT_ALLOW_TEARING when the swap chain was made with the tearing flag, which is only
    // done when this is false and the factory reports tearing support.
    std::optional<bool> vsync{};
    // graphics.fpsLimit, 0..1000 (create() rejects more): at least 1/N s between two host Presents
    // (frame_limiter.hpp). 0: no limit.
    std::uint32_t fps_limit{0};
    // Changes of the two settings above while the guest runs (presentation_control.hpp; the in-game
    // quick settings). Null: none. Not owned; must outlive the provider.
    PresentationControl* presentation_control{nullptr};
    // Where a title's controller input comes from (console_input.hpp). Null: the default source,
    // XInput on the host's controllers. Not owned; must outlive the attachment.
    ConsoleInputSource* input_source{nullptr};
    // DIAGNOSTIC, off when empty (as without this member: the pipe / bank XOR layouts stay unaddressable - sizes
    // only - so title render / depth targets of the default layout keep their contents on the host and xg_xs.dll
    // refuses copies in those modes). When set, every single-sampled layout in a pipe / bank XOR mode (the device's
    // layout answers, textures in the title's own memory, xg_xs.dll texture computers) is addressed with these
    // parameters; a line saying so is recorded once with the graphics gaps. Still unsupported, each recorded: a
    // configuration addrlib has no RB+ patterns for (nothing applied), a base XOR outside a mode's own mask (that
    // texture), multisampled layouts, 4 KiB R_X, 3D 64 KiB D_X with 8- or 16-byte elements under 4 pipes or more,
    // the stencil plane of a depth / stencil texture (no stencil-plane XOR is taken; such a texture in the title's
    // memory stays on the host), layout value 3. Bits 12 to 15 of a layout value are not interpreted.
    std::optional<ConsoleDiagnosticSwizzle> diagnostic_swizzle{};
};

// A selected present index whose capture was not delivered, and why.
struct ConsoleCaptureSkip {
    std::uint64_t present_index{0};
    std::string reason{};
};

// What the console host device and the presentation did (ConsoleRuntimeProvider::presentation()).
// Readable during the run and after on_guest_process_exit() until the next attach().
struct ConsolePresentation {
    // ---- host device ----
    bool host_device_created{false};       // D3D12XboxCreateDevice made the host device
    std::string adapter_description{};     // UTF-8 DXGI_ADAPTER_DESC1::Description of its adapter
    std::uint32_t adapter_vendor_id{0};
    std::uint32_t adapter_device_id{0};
    // DXGI_ADAPTER_FLAG_SOFTWARE, or the Microsoft Basic Render Driver ids (0x1414 / 0x8c).
    bool software_adapter{false};
    std::uint32_t requested_feature_level{0};  // minimum D3D_FEATURE_LEVEL the host device was created with
    bool debug_layer_requested{false};     // ConsoleRuntimeConfig::enable_debug_layer
    bool debug_layer_active{false};        // the debug layer was on and the device's info queue observed
    std::uint64_t debug_errors{0};         // info-queue messages of severity ERROR or CORRUPTION
    std::uint64_t debug_warnings{0};       // info-queue messages of severity WARNING
    std::uint64_t debug_messages_discarded{0};  // messages the info queue dropped at its limit
    std::vector<std::string> debug_error_texts{};  // first max_error_texts of them
    // GetDeviceRemovedReason() was a failure at a failed present or at guest exit.
    bool device_removed{false};
    std::int32_t device_removed_reason{0};
    // ---- the output (window and swap chain) ----
    bool output_established{false};        // window and swap chain made by a present
    bool window_visible{false};
    std::uint32_t swapchain_width{0};
    std::uint32_t swapchain_height{0};
    std::uint32_t swapchain_format{0};     // DXGI_FORMAT of the back buffers
    std::uint32_t swapchain_buffers{0};
    std::uint32_t swapchain_swap_effect{0};  // DXGI_SWAP_EFFECT of the swap chain
    std::uint64_t window_close_requests{0};  // WM_CLOSE from the user: each asks the guest process to end
    std::string output_failure{};          // why the output could not be made (empty if it was or never tried)
    // ---- presents (queue PresentX) ----
    std::uint64_t presents_attempted{0};   // every PresentX call
    std::uint64_t presents_succeeded{0};   // host Present returned a success code
    std::uint64_t presents_failed{0};      // refused, or a host step / the host Present failed
    std::uint64_t presents_refused{0};     // ... of those: refused before the host (reason in the gaps)
    std::uint64_t presents_occluded{0};    // host Present returned DXGI_STATUS_OCCLUDED (counted as succeeded)
    std::uint64_t latency_wait_timeouts{0};  // frame-latency waits that ran out (the present went on)
    // ---- presentation settings (ConsoleRuntimeConfig::vsync / fps_limit) ----
    bool vsync_configured{false};
    bool vsync_enabled{false};             // the configured value (false when not configured)
    bool tearing_supported{false};         // the host factory reports DXGI_FEATURE_PRESENT_ALLOW_TEARING
    bool swapchain_allows_tearing{false};  // the swap chain was made with DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
    std::uint32_t last_sync_interval{0};   // sync interval of the last host Present
    std::uint32_t last_present_flags{0};   // DXGI_PRESENT flags of the last host Present
    std::uint64_t presents_tearing{0};     // host Presents made with DXGI_PRESENT_ALLOW_TEARING
    std::uint32_t fps_limit{0};            // the limit in force (0: none)
    std::uint64_t limiter_waits{0};        // presents the limiter held back
    std::uint64_t limiter_waited_us{0};    // ... for this long in total
    std::uint64_t limiter_interrupted{0};  // ... of those, waits ended early by the exit request
    std::int32_t last_present_failure{0};  // HRESULT of the last failed present
    // ---- capture ----
    std::uint64_t captures_delivered{0};
    std::uint64_t captures_skipped{0};
    std::vector<ConsoleCaptureSkip> capture_skips{};  // first FrameCaptureConfig::kMaxPresentIndices
    // ---- present hook ----
    std::uint64_t present_hook_calls{0};
    std::uint64_t present_hook_skips{0};   // presents that reached the host without the hook being called
    bool present_hook_exit_notified{false};  // on_guest_exit() was called
    // ---- pacing (device SetFrameIntervalX / WaitFrameEventX, queue SuspendX / ResumeX) ----
    std::uint32_t frame_interval_us{0};    // the title's last frame interval (0: never set)
    std::uint64_t frame_event_waits{0};    // WaitFrameEventX calls
    std::uint64_t frame_event_timeouts{0}; // ... that returned at their time-out
    std::uint64_t frames_begun{0};         // frame tokens handed out (origin waits)
    std::uint64_t queue_suspends{0};
    std::uint64_t queue_resumes{0};
    // ---- guest exit ----
    bool torn_down{false};                 // the provider's teardown ran (GPU drained, objects released)
    // External references to the host device left after the provider released its own (0: none);
    // and host objects deliberately left alive because the GPU did not finish with them in time.
    std::uint32_t host_device_references_left{0};
    std::uint32_t host_objects_abandoned{0};
};

// The coherency of textures in the title's own memory (0x428 / 0x230 textures) between the title's CPU and their
// host copies: subresources uploaded (CPU -> GPU) and read back (GPU -> CPU), what each direction cost, the
// ownership transitions, the protection of their pages, the faults that synchronised them, and what was spared.
struct ConsoleTitleTextureCoherency {
    std::uint64_t textures{0};              // title textures made coherent (registered)
    std::uint64_t uploads{0};               // subresources uploaded
    std::uint64_t bytes_uploaded{0};
    std::uint64_t upload_ns{0};
    std::uint64_t uploads_avoided{0};       // subresources a submission depended on that were already synchronised
    std::uint64_t readbacks{0};             // subresources read back into the title's memory
    std::uint64_t bytes_read_back{0};
    std::uint64_t readback_ns{0};           // readbacks, including their staging copies
    std::uint64_t readbacks_avoided{0};     // GPU writes never read back (superseded or freed)
    std::uint64_t fence_waits{0};           // waits for GPU writes before a readback
    std::uint64_t fence_wait_ns{0};
    std::uint64_t to_gpu_owned{0};          // ownership transitions: GPU wrote it
    std::uint64_t to_cpu_owned{0};          // ... read back into memory
    std::uint64_t cpu_dirtied{0};           // ... the CPU changed a synchronised one
    std::uint64_t cpu_synchronised{0};      // ... an upload completed
    std::uint64_t protection_changes{0};    // VirtualProtect calls on their pages
    std::uint64_t faults{0};                // CPU faults on closed pages that synchronised
    std::uint64_t fault_waits{0};           // ... resolved by another thread's synchronisation
    std::uint64_t cpu_access_prepared{0};   // host-API accesses that synchronised something
    std::uint64_t stalled_waits{0};         // GPU writes found stalled behind a CPU-signalled wait
    std::uint64_t alias_synchronisations{0};  // GPU data read back because a submission read an alias of it
    std::uint64_t protect_ns{0};            // spent in those protection changes (unclaims included)
    std::uint64_t claims{0};                // claims of title pages before they closed (the title keeps its protection)
    std::uint64_t claim_ns{0};
    std::uint64_t claims_refused{0};        // pages the runtime did not claim (protected without a claim)
    std::uint64_t pages_write_watched{0};   // pages whose CPU writes the kernel's write watch finds
    std::uint64_t pages_hashed{0};          // ... a contents hash finds (memory write watch cannot cover)
    std::uint64_t host_views_mapped{0};     // 64 KiB host views of physical pages mapped for readbacks
    std::uint64_t host_views_unmapped{0};   // ... unmapped again (equal once the guest process ended)
};

struct ConsoleRuntimeCounters {
    std::uint64_t runtime_initialize_calls{0};    // XGameRuntimeInitialize
    std::uint64_t runtime_uninitialize_calls{0};  // XGameRuntimeUninitialize
    std::uint64_t api_initialize_calls{0};        // InitializeApiImpl / Ex / Ex2
    std::uint64_t api_uninitialize_calls{0};      // UninitializeApiImpl
    std::uint64_t api_queries{0};                 // QueryApiImpl, every call
    std::uint64_t api_queries_unimplemented{0};   // QueryApiImpl calls answered "not supported"
    std::uint64_t api_queries_served{0};          // QueryApiImpl calls answered with an area object
    std::uint64_t service_method_gap_calls{0};    // calls to a runtime-area method not implemented
    std::uint64_t error_reports{0};               // XErrorReport
    std::uint64_t device_create_calls{0};         // D3D12XboxCreateDevice, every call
    std::uint64_t device_create_refused{0};       // ... that failed (reason: device_refusal_reason())
    std::uint64_t devices_created{0};             // ... that handed out the console device
    std::uint64_t fences_created{0};              // console device CreateFence
    std::uint64_t queues_created{0};              // console device CreateCommandQueue / CreateCommandQueueX
    std::uint64_t allocators_created{0};          // console device CreateCommandAllocator
    std::uint64_t lists_created{0};               // console device CreateCommandList / CreateCommandListX
    std::uint64_t resources_created{0};           // console device CreateCommittedResource
    std::uint64_t descriptor_heaps_created{0};    // console device CreateDescriptorHeap
    std::uint64_t root_signatures_created{0};     // console device CreateRootSignature
    std::uint64_t pipelines_created{0};           // console device CreateGraphics/ComputePipelineState, CreatePipelineState
    std::uint64_t pipeline_create_refused{0};     // ... that failed (reason in unimplemented_device_methods())
    std::uint64_t shaders_path_a_plain{0};        // pipeline shaders path A passed on as plain DXIL containers
    std::uint64_t shaders_path_a_additions{0};    // ... console containers whose additions were honoured
    std::uint64_t shaders_refused{0};             // pipeline shaders path A refused (reason in console_shader_paths())
    std::uint64_t draws_recorded{0};              // command list draws and dispatches recorded on the host
    std::uint64_t graphics_method_gap_calls{0};   // calls to a console graphics slot not implemented
    std::uint64_t heaps_created{0};               // console device CreateHeap
    std::uint64_t placed_resources_created{0};    // console device CreatePlacedResource
    std::uint64_t resources_at_address{0};        // console device 0x428 (a resource over the title's memory)
    std::uint64_t placed_views_created{0};        // console device 0x230 / 0x238 (views of placed memory)
    std::uint64_t texture_computers_created{0};   // xg_xs.dll XGCreateTextureComputer
    std::uint64_t texture_copies{0};              // xg_xs.dll texture computer copies (into / out of)
    // Texture layouts (the device's layout answers, title textures, texture computers) made addressable by the
    // DIAGNOSTIC pipe / bank XOR parameters (ConsoleRuntimeConfig::diagnostic_swizzle); 0 without them.
    std::uint64_t diagnostic_swizzle_layouts{0};
    std::uint64_t dispatches_recorded{0};         // command list dispatches recorded (also in draws_recorded)
    // The host adapter's memory, classified at console device creation: 0 unknown, 1 discrete, 2 UMA, 3 cache-
    // coherent UMA. Buffers at title addresses (0x428) are zero copy only on UMA; on a discrete adapter they
    // spare staging copies, but every GPU access crosses PCIe to system memory.
    std::uint32_t host_adapter_memory{0};
    std::uint64_t title_buffer_bytes_in_place{0};  // 0x428 buffer bytes on a UMA / cache-coherent UMA adapter
    std::uint64_t title_buffer_bytes_over_bus{0};  // 0x428 buffer bytes on a discrete adapter
    ConsoleTitleTextureCoherency title_textures{};  // textures in the title's own memory kept coherent
    std::uint64_t input_interface_requests{0};    // gameinput.dll GameInputCreate calls
    std::uint64_t input_readings_handed{0};       // current-reading calls answered with a reading
    std::uint64_t input_no_reading_results{0};    // ... answered "no reading" / "device disconnected"
    std::uint64_t input_method_gap_calls{0};      // calls to an input method not implemented
    std::uint64_t input_readings_open{0};         // references to readings the title still held (at exit: leaked)
    std::uint64_t memory_virtual_allocations{0};  // xmem.dll XMemVirtualAlloc calls that handed out memory
    std::uint64_t memory_virtual_refused{0};      // ... that failed
    std::uint64_t memory_blocks_allocated{0};     // XMemAllocDefault blocks handed out
    std::uint64_t memory_blocks_open{0};          // ... not freed by the title (freed by the runtime at exit)
    std::uint64_t memory_allocation_hook_calls{0};  // XMemAlloc / XMemFree calls served by the title's own hooks
    std::uint64_t memory_working_set_queries{0};  // XMemGetWorkingSetStatistics calls answered
    std::uint64_t memory_method_gap_calls{0};     // xmem.dll calls refused as not implemented
};

// One runtime area a title asked QueryApiImpl for: the (provider, interface) identifier pair.
struct ConsoleApiQuery {
    std::array<std::uint8_t, 16> provider{};
    std::array<std::uint8_t, 16> interface_id{};
    [[nodiscard]] bool operator==(const ConsoleApiQuery&) const noexcept = default;
};

// "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" of 16 identifier bytes in memory order.
[[nodiscard]] std::string console_guid_text(const std::array<std::uint8_t, 16>& bytes);

class ConsoleRuntimeProvider final : public AbiProvider, public HostObjectRetentionReporter {
public:
    static constexpr std::string_view kProviderName = "pz.abi.console";
    static constexpr std::string_view kGameRuntimeModule = "xgameruntime.dll";
    static constexpr std::string_view kGraphicsModule = "d3d12_xs.dll";
    // The input module: the title imports GameInputCreate by ordinal 1 only.
    static constexpr std::string_view kInputModule = "gameinput.dll";
    static constexpr std::uint16_t kInputCreateOrdinal = 1u;

    // Bounds of what one guest process can make the provider remember.
    static constexpr std::size_t kMaxRecordedQueries = 256u;
    static constexpr std::size_t kMaxRecordedErrorReports = 64u;
    static constexpr std::size_t kMaxErrorReportLength = 512u;

    // The no-argument form is create(ConsoleRuntimeConfig{}): visible window, no hook, no capture, no
    // debug layer. InvalidArgument for more than FrameCaptureConfig::kMaxPresentIndices capture indices
    // or max_error_texts above kHardMaxErrorTexts.
    [[nodiscard]] static core::Result<std::unique_ptr<ConsoleRuntimeProvider>> create() noexcept;
    [[nodiscard]] static core::Result<std::unique_ptr<ConsoleRuntimeProvider>> create(
        const ConsoleRuntimeConfig& config) noexcept;

    ~ConsoleRuntimeProvider() override;
    ConsoleRuntimeProvider(const ConsoleRuntimeProvider&) = delete;
    ConsoleRuntimeProvider& operator=(const ConsoleRuntimeProvider&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override { return kProviderName; }

    // Registers the entry points of xgameruntime.dll and d3d12_xs.dll. A second concurrent attach
    // in the host process fails with InvalidState.
    [[nodiscard]] core::Status attach(const AbiProviderContext& ctx) noexcept override;

    // Detaches. The counters and records of the run stay readable until the next attach().
    void on_guest_process_exit() noexcept override;

    [[nodiscard]] ConsoleRuntimeCounters counters() const noexcept;
    // Distinct areas asked for and not implemented, in first-asked order (first kMaxRecordedQueries).
    [[nodiscard]] std::vector<ConsoleApiQuery> unimplemented_api_queries() const;
    // "0x<status>: <message>" of each XErrorReport call (first kMaxRecordedErrorReports).
    [[nodiscard]] std::vector<std::string> error_reports() const;
    // Console graphics methods / interfaces / feature queries the guest asked for and that are not
    // implemented, e.g. "d3d12_xs device method at table offset 0x80 not implemented" (also "command
    // queue", "command allocator", "command list", "resource", "descriptor heap" methods); first-asked
    // order, each once (bounded).
    [[nodiscard]] std::vector<std::string> unimplemented_device_methods() const;
    // Methods of served runtime areas the guest called and that are not implemented, e.g.
    // "task queue method at table offset 0x.. not implemented"; first-asked order, each once (bounded).
    [[nodiscard]] std::vector<std::string> unimplemented_service_methods() const;
    // Input methods (gameinput.dll interface, device and reading objects) the guest called and that are
    // not implemented, e.g. "input method at table offset 0x48 not implemented"; first-called order,
    // each once (bounded).
    [[nodiscard]] std::vector<std::string> unimplemented_input_methods() const;
    // Console memory calls (xmem.dll) the guest made that are refused as not implemented, e.g.
    // "xmem.dll XMemAllocatePhysicalPages: allocating physical pages is not implemented"; first-asked
    // order, each once (bounded).
    [[nodiscard]] std::vector<std::string> unimplemented_memory_calls() const;
    // Why the last refused D3D12XboxCreateDevice was refused (empty if none was).
    [[nodiscard]] std::string device_refusal_reason() const;
    // Which path each shader of each console pipeline took (or why it was refused), creation order,
    // e.g. "pipeline 1 (CreateGraphicsPipelineState) vertex shader: path A, plain DXIL container passed
    // to the host unchanged (bitcode-passthrough 1)" (bounded).
    [[nodiscard]] std::vector<std::string> console_shader_paths() const;
    // The host device, the output and the presents of the run (ConsolePresentation).
    [[nodiscard]] ConsolePresentation presentation() const;

    // V3B-17: evaluated only for a run that made a console host device. Counts an ID3D12Device when
    // external references to the host device were left after the provider released its own, and
    // the host objects it abandoned because the GPU did not finish with them. D3D12 device children
    // are not counted from the debug layer (d3d12_children_complete is false): the provider owns
    // every host child it made and releases each at guest exit.
    [[nodiscard]] HostObjectRetention unreleased_host_objects() const override;

    struct State;

private:
    explicit ConsoleRuntimeProvider(std::shared_ptr<State> state) noexcept;
    std::shared_ptr<State> state_;
};

}  // namespace pz::abi
