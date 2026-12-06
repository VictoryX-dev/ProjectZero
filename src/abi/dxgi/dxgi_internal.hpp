// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Internal to pz_abi_desktop (src/abi/dxgi/): shared state of the DXGI/D3D12/D3DCompiler bridge.

#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/frame_limiter.hpp"
#include "pz/abi/window_provider.hpp"
#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::abi {

namespace dxgi_detail {

inline constexpr std::string_view kSubsystemDxgi = "abi.dxgi";
inline constexpr std::string_view kSubsystemCompiler = "abi.d3dcompiler";

using PFN_CreateDXGIFactory = HRESULT(WINAPI*)(REFIID, void**);
using PFN_CreateDXGIFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
using PFN_D3D12CreateDevice_ = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_D3D12GetDebugInterface_ = HRESULT(WINAPI*)(REFIID, void**);
using PFN_D3DCompile2 = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                         LPCSTR, UINT, UINT, UINT, LPCVOID, SIZE_T, ID3DBlob**, ID3DBlob**);
using PFN_D3DCompile_ = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                         LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
using PFN_D3DPreprocess = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
                                           ID3DBlob**, ID3DBlob**);
using PFN_D3DCreateBlob = HRESULT(WINAPI*)(SIZE_T, ID3DBlob**);

// Host entry points, loaded once per host process from the system directory only.
struct HostApi {
    HMODULE dxgi{nullptr};
    HMODULE d3d12{nullptr};
    HMODULE d3dcompiler{nullptr};
    PFN_CreateDXGIFactory create_factory{nullptr};
    PFN_CreateDXGIFactory create_factory1{nullptr};
    PFN_CreateDXGIFactory2 create_factory2{nullptr};
    PFN_D3D12CreateDevice_ create_device{nullptr};
    PFN_D3D12GetDebugInterface_ get_debug_interface{nullptr};
    PFN_D3DCompile_ compile{nullptr};
    PFN_D3DCompile2 compile2{nullptr};
    PFN_D3DPreprocess preprocess{nullptr};
    PFN_D3DCreateBlob create_blob{nullptr};
};

[[nodiscard]] const HostApi* host_api() noexcept;

void diag(core::DiagnosticCategory cat, core::ErrorCategory ec, std::string_view subsystem, std::string_view detail,
          std::uint64_t code = 0) noexcept;

enum class ProxyKind : std::uint8_t { Factory = 0, Swapchain = 1, Adapter = 2, Output = 3 };
inline constexpr std::size_t kProxyKindCount = 4u;

// ---- V3B-17: host graphics objects the bridge created for or handed to the guest ("roots") ----------
// Every root carries a liveness sentinel: a bridge COM object attached with the documented
// SetPrivateDataInterface (ID3D12Object / IDXGIObject), which the host object AddRefs and releases
// when it is destroyed. The sentinel holds no reference to the host object, so tracking never
// extends a lifetime; its final Release marks the shared record dead. Records are process-wide
// (a root may outlive the bridge, e.g. the per-adapter D3D12 device singleton).
enum class RootKind : std::uint8_t { Device = 0, Factory = 1, Swapchain = 2, CommandQueue = 3, SwapchainBuffer = 4 };
inline constexpr std::size_t kRootKindCount = 5u;
[[nodiscard]] std::string_view root_kind_name(RootKind k) noexcept;

struct LivenessRecord {
    std::atomic<std::uint32_t> refs{1u};  // The sentinel's reference plus one per bridge list entry.
    std::atomic<bool> alive{true};
    std::uint32_t generation{0};          // Attachment generation (State::queue_generation) that attached it.
    const void* identity{nullptr};        // IUnknown identity of the host object (registry key while alive).
};
// Finds the record of `object` (any interface of a D3D12 or DXGI object) or attaches a new sentinel
// stamped with `generation`. Returns the record with one reference for the caller, or nullptr when
// the object takes no private-data interface or memory ran out.
[[nodiscard]] LivenessRecord* track_liveness(IUnknown* object, std::uint32_t generation) noexcept;
void release_liveness(LivenessRecord* r) noexcept;

// ---- V3B-17: D3D12 device children created and destroyed while a guest ran ---------------------------
// Counted from the debug layer's CREATE_* / DESTROY_* INFO messages of the observed devices (only
// when the debug layer and the bridge's observation are active).
inline constexpr std::size_t kD3d12ChildKindCount = 13u;
struct D3d12ChildKind {
    D3D12_MESSAGE_ID create;
    D3D12_MESSAGE_ID destroy;
    std::string_view name;
};
[[nodiscard]] const D3d12ChildKind* d3d12_child_kinds() noexcept;  // kD3d12ChildKindCount entries

class ProxyBase {
public:
    virtual ~ProxyBase() = default;
    // Releases every host object (and parent proxy) held by the proxy; afterwards every method
    // fails. Called with no bridge lock held.
    virtual void detach_host() noexcept = 0;
    virtual void retain() noexcept = 0;  // COM AddRef.
    virtual void drop() noexcept = 0;    // COM Release (may destroy the proxy).
    // AddRef only while the proxy is still alive (reference count > 0).
    [[nodiscard]] virtual bool try_retain() noexcept = 0;
    [[nodiscard]] virtual ProxyKind kind() const noexcept = 0;
    // The single interface pointer the proxy hands out (every implemented interface level shares
    // it through single inheritance), i.e. its COM identity.
    [[nodiscard]] virtual IUnknown* com_identity() noexcept = 0;
    // AddRef'd level-0 host interface (IDXGIFactory, IDXGISwapChain, IDXGIAdapter, IDXGIOutput),
    // or nullptr once detached. Must not call back into the bridge.
    [[nodiscard]] virtual IUnknown* host_object() noexcept = 0;
    // AddRef'd host command queue the proxy presents on (swapchain proxies), else nullptr. Called
    // with the bridge lock held, only for a proxy still listed as live: its final Release (which
    // unregisters under that lock before detaching) cannot have released the queue yet.
    [[nodiscard]] virtual ID3D12CommandQueue* host_queue() noexcept { return nullptr; }
    // Points the proxy at another bridge state (atomically; a call in flight keeps the state it
    // started with alive until it returns). Used only for detached shells, with the bridge lock
    // of the old state held and the proxy retained.
    virtual void rehome(std::shared_ptr<DxgiBridge::State> st) noexcept = 0;
};

}  // namespace dxgi_detail

struct DxgiBridge::State {
    State() noexcept { g_live_states.fetch_add(1u, std::memory_order_relaxed); }
    // The process-wide inert state (inert_bridge_state()): never attached, never destroyed, not
    // counted in live_state_objects(). Detached proxy shells that outlive their bridge refer to it.
    struct InertTag {};
    explicit State(InertTag) noexcept : inert(true) {}
    ~State() {
        // Holds kept for a live thread at exit stay leaked (their call may still be in flight);
        // only the bookkeeping handles are closed.
        for (const auto& r : held_refs) {
            if (r.thread != nullptr) {
                CloseHandle(r.thread);
            }
        }
        for (const auto& r : roots) {
            dxgi_detail::release_liveness(r.record);
        }
        if (!inert) {
            g_live_states.fetch_sub(1u, std::memory_order_relaxed);
        }
    }
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    static inline std::atomic<std::uint32_t> g_live_states{0};
    // Shells re-homed to the inert state when their bridge was destroyed and not yet released.
    static inline std::atomic<std::uint32_t> g_orphaned_shells{0};
    const bool inert{false};

    DxgiBridgeConfig cfg{};
    std::vector<std::uint64_t> capture_indices{};  // Sorted copy of cfg.capture.present_indices.
    const WindowOwnershipQuery* windows{nullptr};

    mutable std::mutex mu{};
    bool attached{false};
    GuestProcessServices* process{nullptr};
    ImportLedgerSink* ledger{nullptr};
    WindowMode mode{WindowMode::Headless};

    struct DeviceObservation {
        ID3D12InfoQueue* queue{nullptr};
        ID3D12InfoQueue1* queue1{nullptr};
        DWORD cookie{0};
        UINT64 harvested{0};  // Storage mode: stored messages already counted.
        // Storage mode: the bridge's filter state right after it pushed its storage filter.
        UINT64 filter_depth{0};
        SIZE_T filter_bytes{0};
        UINT64 count_limit{0};
        bool lost{false};  // Observation found removed or altered (counted once per device).
    };
    std::vector<DeviceObservation> devices{};
    std::vector<dxgi_detail::ProxyBase*> live_proxies{};
    std::vector<dxgi_detail::ProxyBase*> detached_proxies{};  // Still referenced by the guest at exit.

    // Adapter/output proxy identity: one proxy per (parent proxy identity, host object identity).
    struct WrapEntry {
        const void* parent{nullptr};
        const void* host_identity{nullptr};
        dxgi_detail::ProxyBase* proxy{nullptr};
    };
    std::vector<WrapEntry> wrappers{};

    // Distinct command queues passed to swapchain creation are identified by a bridge-private
    // ID3D12Object private-data tag {attachment generation, ordinal} stored on the queue itself
    // (stable for the queue's lifetime; no address reuse, no lifetime extension). Guarded by mu.
    std::uint32_t queue_generation{0};
    std::uint32_t next_queue_ordinal{1};
    std::uint32_t next_swapchain_id{1};

    // Observation records (structure guarded by mu; record counters are atomics).
    struct SwapchainRecord {
        ObservedSwapchain fixed{};  // presents / present_failures are taken from the atomics.
        std::atomic<std::uint64_t> presents{0};
        std::atomic<std::uint64_t> present_failures{0};
        std::atomic<std::uint32_t> last_sync_interval{0};
        std::atomic<std::uint32_t> last_present_flags{0};
        std::atomic<std::uint64_t> presents_vsync_overridden{0};
        std::atomic<std::uint64_t> presents_tearing{0};
    };
    std::deque<SwapchainRecord> swapchain_records{};  // Element addresses are stable.
    std::vector<ObservedDevice> device_records{};
    std::vector<CaptureSkipRecord> capture_skip_records{};

    mutable std::mutex errors_mu{};
    std::vector<std::string> first_errors{};
    std::vector<GUID> refused_iids{};  // Guarded by errors_mu; bounded by kMaxRefusedIids.
    static constexpr std::size_t kMaxRefusedIids = 64u;

    std::atomic<std::uint64_t> severity_counts[5]{};
    std::atomic<std::uint64_t> pso_creations{0};
    std::atomic<std::uint64_t> library_creations{0};
    std::atomic<std::uint64_t> discarded{0};
    std::atomic<bool> callback_mode{false};
    std::atomic<bool> info_available{false};

    std::atomic<std::uint64_t> present_counter{0};

    // graphics.fpsLimit (cfg.fps_limit): one limiter for every swapchain of the guest. exit_event is the
    // process's exit-requested event while attached (nullptr otherwise); the limiter ends its wait on it.
    FrameLimiter limiter{};
    std::atomic<void*> exit_event{nullptr};
    std::atomic<std::uint64_t> limiter_waits{0};
    std::atomic<std::uint64_t> limiter_waited_us{0};
    std::atomic<std::uint64_t> limiter_interrupted{0};

    std::atomic<std::uint64_t> factories_created{0};
    std::atomic<std::uint64_t> devices_created{0};
    std::atomic<std::uint64_t> device_create_failures{0};
    std::atomic<std::uint64_t> command_queues_seen{0};
    std::atomic<std::uint64_t> swapchains_created{0};
    std::atomic<std::uint64_t> swapchains_rejected{0};
    std::atomic<std::uint64_t> compiles_ok{0};
    std::atomic<std::uint64_t> compiles_failed{0};
    std::atomic<std::uint64_t> presents{0};
    std::atomic<std::uint64_t> present_failures{0};
    std::atomic<std::uint64_t> captures_delivered{0};
    std::atomic<std::uint64_t> captures_skipped{0};
    std::atomic<std::uint64_t> present_hook_calls{0};
    std::atomic<std::uint64_t> present_hook_skips{0};
    std::atomic<std::uint64_t> fullscreen_refusals{0};
    std::atomic<std::uint64_t> sandbox_rejections{0};
    std::atomic<std::uint64_t> adapter_proxies_created{0};
    std::atomic<std::uint64_t> output_proxies_created{0};
    std::atomic<std::uint64_t> proxy_limit_rejections{0};
    std::atomic<std::uint64_t> unknown_iid_refusals{0};
    std::atomic<std::uint64_t> distinct_refused_iids{0};
    std::atomic<std::uint64_t> output_calls_refused{0};
    std::atomic<std::uint64_t> observation_records_dropped{0};
    std::atomic<std::uint32_t> live_by_kind[dxgi_detail::kProxyKindCount]{};
    std::atomic<std::uint32_t> detached_shells{0};
    std::atomic<std::uint64_t> exit_drain_passes{0};
    std::atomic<std::uint64_t> exit_drained_queues{0};
    std::atomic<std::uint64_t> exit_drain_timeouts{0};
    std::atomic<std::uint64_t> exit_drain_failures{0};

    // V3B-17: roots of this attachment (guarded by mu; each entry holds one record reference).
    struct RootEntry {
        dxgi_detail::RootKind kind{dxgi_detail::RootKind::Device};
        dxgi_detail::LivenessRecord* record{nullptr};
    };
    std::vector<RootEntry> roots{};
    std::atomic<std::uint64_t> roots_untracked{0};  // A sentinel could not be attached (object or memory).
    // Records `object` as a root of `kind` (no-op for an object already listed). Takes no reference
    // to the host object. Must not be called with mu held.
    void track_root(dxgi_detail::RootKind kind, IUnknown* object) noexcept;
    // D3D12 device children seen created / destroyed by the debug layer during this attachment.
    std::atomic<std::uint64_t> d3d12_created[dxgi_detail::kD3d12ChildKindCount]{};
    std::atomic<std::uint64_t> d3d12_destroyed[dxgi_detail::kD3d12ChildKindCount]{};
    // Result of the last on_guest_process_exit() (guarded by mu): what the dead guest still kept alive.
    HostObjectRetention retention{};

    [[nodiscard]] bool headless() const noexcept { return mode == WindowMode::Headless; }
    [[nodiscard]] bool should_capture(std::uint64_t present_index) const noexcept;
    [[nodiscard]] std::uint32_t live(dxgi_detail::ProxyKind k) const noexcept {
        return live_by_kind[static_cast<std::size_t>(k)].load(std::memory_order_relaxed);
    }

    // Proxy bookkeeping (thread-safe). For adapters/outputs `parent`/`host_identity` key the
    // identity table: if an equivalent live proxy already exists it is returned retained in
    // *existing (Existing) and `p` is not registered. Limit applies to adapters/outputs only.
    enum class RegisterResult : std::uint8_t { Registered, Existing, Limit, OutOfMemory };
    [[nodiscard]] RegisterResult register_proxy(dxgi_detail::ProxyBase* p, const void* parent = nullptr,
                                                const void* host_identity = nullptr,
                                                dxgi_detail::ProxyBase** existing = nullptr) noexcept;
    // Retained live proxy for (parent, host identity), or nullptr.
    [[nodiscard]] dxgi_detail::ProxyBase* find_wrapper(const void* parent, const void* host_identity) noexcept;
    // Called from a proxy's final Release: unregisters it and adjusts the live/detached counters.
    void on_proxy_final_release(dxgi_detail::ProxyBase* p) noexcept;
    // If `candidate` is one of this bridge's proxies: *was_proxy = true and the AddRef'd host object
    // (nullptr for a detached shell) is returned. Otherwise *was_proxy = false and nullptr.
    [[nodiscard]] IUnknown* host_of(IUnknown* candidate, bool* was_proxy) noexcept;

    // QueryInterface refusal: E_NOINTERFACE plus one diagnostic per distinct IID.
    [[nodiscard]] HRESULT refuse_iid(REFIID riid, std::string_view proxy_kind) noexcept;

    void record_capture_skip(std::uint64_t present_index, std::uint32_t swapchain_id, std::string_view why) noexcept;

    // D3D12 info-queue observation.
    void on_info_message(D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, const char* description) noexcept;
    void harvest_storage_mode() noexcept;
    // Caller holds mu. Sets *lost_reason (if non-null and empty) when an observation was found lost.
    void harvest_locked(std::string* lost_reason) noexcept;
    // W2B-10: verifies every observed device's observation with a canary message; records losses.
    void verify_observation() noexcept;
    // Records that the observation of `dev` (an entry of `devices`, or a copy being detached) was
    // lost. Caller holds mu (or owns `dev` exclusively).
    // Returns true when this call recorded the loss (false: already recorded). No diagnostic is
    // raised here (mu is a leaf lock); the caller raises it after unlocking.
    bool mark_lost_locked(DeviceObservation& dev, std::string_view reason) noexcept;
    std::atomic<std::uint64_t> observation_lost{0};
    std::vector<std::string> observation_loss_reasons{};  // Guarded by errors_mu.
    // Canary in flight (0: none). The message text carries this nonce; the observation that
    // receives it sets canary_hit. canary_mu serializes verifications.
    std::mutex canary_mu{};
    std::atomic<std::uint64_t> canary_nonce{0};
    std::atomic<bool> canary_hit{false};
    std::uint64_t canary_counter{0};  // Guarded by canary_mu.

    // ADR-055: a COM reference a bridge frame owns across a host call that can reach guest code
    // (DXGI may call the guest's window procedure synchronously, e.g. during a fullscreen
    // transition or swapchain creation). The guest can end the thread there without unwinding, so
    // the reference is recorded here rather than only in the frame: the frame releases it on
    // return; otherwise the next held call on the same thread whose frame lies above the recorded
    // one (larger marker) releases it as abandoned, and guest exit releases whatever remains.
    // A hold of a thread that has ended is released by the next hold on any thread; the thread
    // is identified by a SYNCHRONIZE handle (not only its id, which Windows reuses).
    struct HeldRef {
        DWORD tid{0};
        std::uintptr_t marker{0};  // Address of the holding frame's return-address slot.
        IUnknown* object{nullptr};
        HANDLE thread{nullptr};    // SYNCHRONIZE handle of the holding thread (nullptr: unavailable).
    };
    static constexpr std::size_t kMaxHeldRefs = 64u;
    std::vector<HeldRef> held_refs{};  // Guarded by mu.
    std::atomic<std::uint64_t> abandoned_holds{0};
    // Takes ownership of one reference to `object` (nullptr is a no-op returning true). False when
    // the bounded table is full: the reference is released and the call must fail.
    [[nodiscard]] bool hold_ref(IUnknown* object, std::uintptr_t marker) noexcept;
    // Ends a hold taken by hold_ref from the same frame: releases the reference, or (release ==
    // false) hands it back to the frame. False if the hold was already ended (guest exit released
    // it concurrently): the frame then owns nothing.
    bool drop_ref(IUnknown* object, std::uintptr_t marker, bool release = true) noexcept;
    void release_all_held() noexcept;
};

namespace dxgi_detail {

using BridgeState = DxgiBridge::State;

// Factory proxy creation (dxgi_proxies.cpp). `host` is any interface of the host factory; the
// proxy takes its own references. Returns the requested interface of the proxy.
[[nodiscard]] HRESULT create_factory_proxy(const std::shared_ptr<BridgeState>& st, IUnknown* host, REFIID riid,
                                           void** out) noexcept;

// Host argument for a guest-supplied DXGI object: nullptr stays nullptr; a proxy of this bridge
// becomes its (AddRef'd) host object and *release is set; any other object is forwarded unchanged
// and uncalled (as on Windows), *release false. A detached proxy shell yields
// DXGI_ERROR_DEVICE_REMOVED.
[[nodiscard]] HRESULT unwrap_arg(BridgeState& st, IUnknown* guest_object, IUnknown** host, bool* release) noexcept;

// D3DCompiler bridge (d3dcompiler_bridge.cpp).
[[nodiscard]] std::shared_ptr<BridgeState> active_bridge_state() noexcept;

// The process-wide inert state (created once, deliberately never destroyed); nullptr only if it
// could not be allocated.
[[nodiscard]] std::shared_ptr<BridgeState> inert_bridge_state() noexcept;

}  // namespace dxgi_detail

}  // namespace pz::abi
