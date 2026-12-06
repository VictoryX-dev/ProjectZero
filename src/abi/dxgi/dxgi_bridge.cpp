// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-058 / M11-A spec section 2.5: DXGI / D3D12 / D3DCompiler bridge — registration, device
// observation (debug layer, info queue) and guest-process lifetime.

#include "dxgi_internal.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <new>
#include <string>
#include <type_traits>
#include <utility>

#include "pz/core/log.hpp"
#include "pz/exec/host_imports.hpp"

namespace pz::abi {

namespace dxgi_detail {

void diag(core::DiagnosticCategory cat, core::ErrorCategory ec, std::string_view subsystem, std::string_view detail,
          std::uint64_t code) noexcept {
    core::CompatibilityDiagnostics::instance().record(cat, ec, subsystem, detail, code);
}

const HostApi* host_api() noexcept {
    // Loaded once per host process from the system directory only; never freed (host objects
    // handed to the guest must stay valid for the process lifetime).
    static const HostApi api = [] {
        HostApi a{};
        a.dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        a.d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        a.d3dcompiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto get = [](HMODULE m, const char* n) -> FARPROC { return m != nullptr ? GetProcAddress(m, n) : nullptr; };
        a.create_factory = reinterpret_cast<PFN_CreateDXGIFactory>(get(a.dxgi, "CreateDXGIFactory"));
        a.create_factory1 = reinterpret_cast<PFN_CreateDXGIFactory>(get(a.dxgi, "CreateDXGIFactory1"));
        a.create_factory2 = reinterpret_cast<PFN_CreateDXGIFactory2>(get(a.dxgi, "CreateDXGIFactory2"));
        a.create_device = reinterpret_cast<PFN_D3D12CreateDevice_>(get(a.d3d12, "D3D12CreateDevice"));
        a.get_debug_interface = reinterpret_cast<PFN_D3D12GetDebugInterface_>(get(a.d3d12, "D3D12GetDebugInterface"));
        a.compile = reinterpret_cast<PFN_D3DCompile_>(get(a.d3dcompiler, "D3DCompile"));
        a.compile2 = reinterpret_cast<PFN_D3DCompile2>(get(a.d3dcompiler, "D3DCompile2"));
        a.preprocess = reinterpret_cast<PFN_D3DPreprocess>(get(a.d3dcompiler, "D3DPreprocess"));
        a.create_blob = reinterpret_cast<PFN_D3DCreateBlob>(get(a.d3dcompiler, "D3DCreateBlob"));
        return a;
    }();
    return &api;
}

namespace {

SRWLOCK g_active_lock = SRWLOCK_INIT;
std::shared_ptr<BridgeState>* g_active_slot = nullptr;  // Heap-held; process lifetime.

[[nodiscard]] bool set_active(const std::shared_ptr<BridgeState>& st) noexcept {
    AcquireSRWLockExclusive(&g_active_lock);
    bool ok = true;
    if (g_active_slot == nullptr) {
        g_active_slot = new (std::nothrow) std::shared_ptr<BridgeState>();
    }
    if (g_active_slot == nullptr || (*g_active_slot != nullptr && *g_active_slot != st)) {
        ok = false;
    } else {
        *g_active_slot = st;
    }
    ReleaseSRWLockExclusive(&g_active_lock);
    return ok;
}

void clear_active(const BridgeState* expected) noexcept {
    AcquireSRWLockExclusive(&g_active_lock);
    if (g_active_slot != nullptr && g_active_slot->get() == expected) {
        g_active_slot->reset();
    }
    ReleaseSRWLockExclusive(&g_active_lock);
}

// Process-wide: the D3D12 debug layer cannot be disabled once enabled.
std::atomic<bool> g_debug_layer_enabled{false};
std::atomic<bool> g_gbv_enabled{false};

// Attachment generation for command-queue tags (process-wide so tags never collide across bridges).
std::atomic<std::uint32_t> g_queue_generation{0};

// W2B-10 observation canary: an application message the bridge adds to an observed info queue;
// the text is this prefix followed by the verification nonce in hexadecimal.
constexpr char kCanaryPrefix[] = "pz.abi.dxgi observation canary ";
constexpr std::size_t kCanaryPrefixLength = sizeof(kCanaryPrefix) - 1u;

void __stdcall info_queue_callback(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
                                   LPCSTR description, void* context) {
    if (context != nullptr) {
        static_cast<BridgeState*>(context)->on_info_message(severity, id, description);
    }
}

void apply_debug_layer(BridgeState& st, const HostApi& api) noexcept {
    if (!st.cfg.enable_debug_layer) {
        return;
    }
    const bool need_layer = !g_debug_layer_enabled.load(std::memory_order_acquire);
    const bool need_gbv = st.cfg.enable_gpu_based_validation && !g_gbv_enabled.load(std::memory_order_acquire);
    if (!need_layer && !need_gbv) {
        return;
    }
    ID3D12Debug* debug = nullptr;
    if (api.get_debug_interface == nullptr ||
        FAILED(api.get_debug_interface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(&debug))) || debug == nullptr) {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
             kSubsystemDxgi, "D3D12 debug layer requested but unavailable (Graphics Tools not installed?)");
        core::DiagnosticsSystem::log(core::LogLevel::Warn, kSubsystemDxgi, "D3D12 debug layer unavailable");
        return;
    }
    if (need_layer) {
        debug->EnableDebugLayer();
        g_debug_layer_enabled.store(true, std::memory_order_release);
    }
    if (need_gbv) {
        ID3D12Debug1* debug1 = nullptr;
        if (SUCCEEDED(debug->QueryInterface(__uuidof(ID3D12Debug1), reinterpret_cast<void**>(&debug1))) &&
            debug1 != nullptr) {
            debug1->SetEnableGPUBasedValidation(TRUE);
            debug1->Release();
            g_gbv_enabled.store(true, std::memory_order_release);
        } else {
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
                 kSubsystemDxgi, "GPU-based validation requested but ID3D12Debug1 is unavailable");
        }
    }
    debug->Release();
}

constexpr UINT64 kStorageModeMessageLimit = 65536u;

// Whether `queue` / `queue1` (references held by the caller) is already observed. D3D12 returns
// the existing device when a device is created again for the same adapter: observing it twice
// would register a second callback (or push a second storage filter) and count every message
// twice. The observation holds its queue reference, so a matching address is the same object.
[[nodiscard]] bool already_observed(BridgeState& st, const void* queue, const void* queue1) noexcept {
    std::lock_guard lk(st.mu);
    for (const auto& d : st.devices) {
        if ((queue1 != nullptr && d.queue1 == queue1) || (queue != nullptr && d.queue == queue)) {
            return true;
        }
    }
    return false;
}

// Returns whether the device's info queue is observed by the bridge.
[[nodiscard]] bool observe_device(BridgeState& st, IUnknown* device) noexcept {
    BridgeState::DeviceObservation obs{};
    {
        ID3D12InfoQueue1* q1 = nullptr;
        ID3D12InfoQueue* q = nullptr;
        if (FAILED(device->QueryInterface(__uuidof(ID3D12InfoQueue1), reinterpret_cast<void**>(&q1)))) {
            q1 = nullptr;
        }
        if (FAILED(device->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(&q)))) {
            q = nullptr;
        }
        const bool dup = already_observed(st, q, q1);
        if (q1 != nullptr) q1->Release();
        if (q != nullptr) q->Release();
        if (dup) {
            return true;  // Same device as an observed one: its messages are already counted.
        }
    }
    bool full = false;
    {
        std::lock_guard lk(st.mu);
        full = st.devices.size() >= st.cfg.max_devices;
    }
    if (full) {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::OutOfBounds,
             kSubsystemDxgi, "device created beyond max_devices: its info queue is not observed");
        return false;
    }
    if (!st.cfg.force_storage_mode_observation &&
        SUCCEEDED(device->QueryInterface(__uuidof(ID3D12InfoQueue1), reinterpret_cast<void**>(&obs.queue1))) &&
        obs.queue1 != nullptr) {
        // Filter-independent callback: sees INFO messages without touching the application-
        // visible storage filter or message limit.
        if (FAILED(obs.queue1->RegisterMessageCallback(&info_queue_callback, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS,
                                                       &st, &obs.cookie))) {
            obs.queue1->Release();
            obs.queue1 = nullptr;
            obs.cookie = 0;
        }
    }
    if (obs.queue1 == nullptr) {
        if (FAILED(device->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(&obs.queue))) ||
            obs.queue == nullptr) {
            return false;  // No debug layer on this device.
        }
        // Storage-mode fallback: the default storage filter denies INFO; allow everything and set
        // the count limit to exactly kStorageModeMessageLimit (documented visibility): high enough
        // that creation messages are retained between presents, and a bound on the host memory
        // the now-unfiltered queue can grow to (an unlimited queue is capped as well).
        obs.queue->PushEmptyStorageFilter();
        if (obs.queue->GetMessageCountLimit() != kStorageModeMessageLimit) {
            obs.queue->SetMessageCountLimit(kStorageModeMessageLimit);
        }
        obs.queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_INFO, FALSE);
        obs.queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_MESSAGE, FALSE);
        obs.harvested = 0;
        // The state the bridge established; any later change is a loss of observation (W2B-10).
        obs.filter_depth = obs.queue->GetStorageFilterStackSize();
        obs.filter_bytes = 0;
        (void)obs.queue->GetStorageFilter(nullptr, &obs.filter_bytes);
        obs.count_limit = obs.queue->GetMessageCountLimit();
    } else {
        st.callback_mode.store(true, std::memory_order_relaxed);
    }
    st.info_available.store(true, std::memory_order_relaxed);
    bool dup = false;
    {
        std::lock_guard lk(st.mu);
        // Re-checked here: devices created concurrently on other threads may have filled the table
        // since the check above (the bound is exact, not approximate), and the same device may
        // have been observed by a concurrent creation of it.
        for (const auto& d : st.devices) {
            dup = dup || (obs.queue1 != nullptr && d.queue1 == obs.queue1) || (obs.queue != nullptr && d.queue == obs.queue);
        }
        if (dup) {
            full = false;  // Observed by the other creation: undo this observation only.
        } else if (st.devices.size() < st.cfg.max_devices) {
            try {
                st.devices.push_back(obs);
                return true;
            } catch (...) {
            }
        } else {
            full = true;
        }
    }
    if (full) {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::OutOfBounds,
             kSubsystemDxgi, "device created beyond max_devices: its info queue is not observed");
    }
    if (obs.queue1 != nullptr) {
        (void)obs.queue1->UnregisterMessageCallback(obs.cookie);  // Registered just above by this call.
        obs.queue1->Release();
    }
    if (obs.queue != nullptr) {
        obs.queue->PopStorageFilter();
        obs.queue->Release();
    }
    return dup;
}

[[nodiscard]] std::string utf8_of(const WCHAR* w, std::size_t max_chars) {
    const std::size_t len = wcsnlen(w, max_chars);
    if (len == 0u) {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), out.data(), n, nullptr, nullptr);
    return out;
}

// Observation record of a created device. `host_adapter` is the (unwrapped) adapter the guest
// passed, or nullptr (default adapter): then the adapter is resolved from the device's LUID.
void record_device(BridgeState& st, const HostApi& api, IUnknown* device, IUnknown* host_adapter,
                   D3D_FEATURE_LEVEL level, bool info_queue_available) noexcept {
    {
        std::lock_guard lk(st.mu);
        if (st.device_records.size() >= st.cfg.max_devices) {
            st.observation_records_dropped.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
    }
    ObservedDevice rec{};
    rec.requested_feature_level = static_cast<std::uint32_t>(level);
    rec.debug_layer_enabled = g_debug_layer_enabled.load(std::memory_order_acquire);
    rec.gpu_based_validation_requested = st.cfg.enable_gpu_based_validation;
    rec.info_queue_available = info_queue_available;

    IDXGIAdapter1* adapter = nullptr;
    if (host_adapter != nullptr) {
        if (FAILED(host_adapter->QueryInterface(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter)))) {
            adapter = nullptr;
        }
    } else {
        ID3D12Device* d3d = nullptr;
        IDXGIFactory4* factory = nullptr;
        if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&d3d))) &&
            d3d != nullptr && api.create_factory1 != nullptr &&
            SUCCEEDED(api.create_factory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory))) &&
            factory != nullptr) {
            if (FAILED(factory->EnumAdapterByLuid(d3d->GetAdapterLuid(), __uuidof(IDXGIAdapter1),
                                                  reinterpret_cast<void**>(&adapter)))) {
                adapter = nullptr;
            }
        }
        if (factory != nullptr) factory->Release();
        if (d3d != nullptr) d3d->Release();
    }
    if (adapter != nullptr) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            try {
                rec.adapter_description = utf8_of(desc.Description, std::size(desc.Description));
            } catch (...) {
            }
            rec.vendor_id = desc.VendorId;
            rec.device_id = desc.DeviceId;
            rec.software_adapter = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u ||
                                   (desc.VendorId == 0x1414u && desc.DeviceId == 0x8cu);
        }
        adapter->Release();
    } else {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
             kSubsystemDxgi, "device observation: the device's adapter could not be resolved");
    }
    std::lock_guard lk(st.mu);
    if (st.device_records.size() >= st.cfg.max_devices) {
        st.observation_records_dropped.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    try {
        st.device_records.push_back(std::move(rec));
    } catch (...) {
        st.observation_records_dropped.fetch_add(1u, std::memory_order_relaxed);
    }
}

}  // namespace

// ---- V3B-17: liveness sentinels --------------------------------------------------------------------

std::string_view root_kind_name(RootKind k) noexcept {
    switch (k) {
        case RootKind::Device:
            return "ID3D12Device";
        case RootKind::Factory:
            return "IDXGIFactory";
        case RootKind::Swapchain:
            return "IDXGISwapChain";
        case RootKind::CommandQueue:
            return "ID3D12CommandQueue";
        case RootKind::SwapchainBuffer:
            return "ID3D12Resource";
    }
    return "?";
}

const D3d12ChildKind* d3d12_child_kinds() noexcept {
    static constexpr D3d12ChildKind kKinds[kD3d12ChildKindCount] = {
        {D3D12_MESSAGE_ID_CREATE_COMMANDQUEUE, D3D12_MESSAGE_ID_DESTROY_COMMANDQUEUE, "ID3D12CommandQueue"},
        {D3D12_MESSAGE_ID_CREATE_COMMANDALLOCATOR, D3D12_MESSAGE_ID_DESTROY_COMMANDALLOCATOR, "ID3D12CommandAllocator"},
        {D3D12_MESSAGE_ID_CREATE_PIPELINESTATE, D3D12_MESSAGE_ID_DESTROY_PIPELINESTATE, "ID3D12PipelineState"},
        {D3D12_MESSAGE_ID_CREATE_COMMANDLIST12, D3D12_MESSAGE_ID_DESTROY_COMMANDLIST12, "ID3D12GraphicsCommandList"},
        {D3D12_MESSAGE_ID_CREATE_RESOURCE, D3D12_MESSAGE_ID_DESTROY_RESOURCE, "ID3D12Resource"},
        {D3D12_MESSAGE_ID_CREATE_DESCRIPTORHEAP, D3D12_MESSAGE_ID_DESTROY_DESCRIPTORHEAP, "ID3D12DescriptorHeap"},
        {D3D12_MESSAGE_ID_CREATE_ROOTSIGNATURE, D3D12_MESSAGE_ID_DESTROY_ROOTSIGNATURE, "ID3D12RootSignature"},
        {D3D12_MESSAGE_ID_CREATE_LIBRARY, D3D12_MESSAGE_ID_DESTROY_LIBRARY, "ID3D12PipelineLibrary"},
        {D3D12_MESSAGE_ID_CREATE_PIPELINELIBRARY, D3D12_MESSAGE_ID_DESTROY_PIPELINELIBRARY, "ID3D12PipelineLibrary"},
        {D3D12_MESSAGE_ID_CREATE_HEAP, D3D12_MESSAGE_ID_DESTROY_HEAP, "ID3D12Heap"},
        {D3D12_MESSAGE_ID_CREATE_MONITOREDFENCE, D3D12_MESSAGE_ID_DESTROY_MONITOREDFENCE, "ID3D12Fence"},
        {D3D12_MESSAGE_ID_CREATE_QUERYHEAP, D3D12_MESSAGE_ID_DESTROY_QUERYHEAP, "ID3D12QueryHeap"},
        {D3D12_MESSAGE_ID_CREATE_COMMANDSIGNATURE, D3D12_MESSAGE_ID_DESTROY_COMMANDSIGNATURE, "ID3D12CommandSignature"},
    };
    return kKinds;
}

namespace {

// Private-data slot of the bridge's sentinel: {6B1C3A52-8E0D-4F7B-9C21-5A3E7D4F1B90}.
constexpr GUID kLivenessGuid = {0x6b1c3a52, 0x8e0d, 0x4f7b, {0x9c, 0x21, 0x5a, 0x3e, 0x7d, 0x4f, 0x1b, 0x90}};

// Records of host objects that are alive (keyed by IUnknown identity). A record leaves the list in
// the sentinel's final Release, i.e. while its host object is being destroyed and before the address
// can be reused. Process lifetime (never freed: a sentinel may be released at any time).
SRWLOCK g_liveness_lock = SRWLOCK_INIT;
std::vector<LivenessRecord*>* g_liveness = nullptr;

void mark_dead(LivenessRecord* r) noexcept {
    AcquireSRWLockExclusive(&g_liveness_lock);
    if (g_liveness != nullptr) {
        std::erase(*g_liveness, r);
    }
    r->alive.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_liveness_lock);
    release_liveness(r);
}

// Held only by the host object's private data. Never calls into D3D12/DXGI.
class LivenessSentinel final : public IUnknown {
public:
    explicit LivenessSentinel(LivenessRecord* r) noexcept : record_(r) {}
    LivenessSentinel(const LivenessSentinel&) = delete;
    LivenessSentinel& operator=(const LivenessSentinel&) = delete;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown)) {
            *ppv = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) {
            mark_dead(record_);
            delete this;
        }
        return r;
    }

private:
    ~LivenessSentinel() = default;
    LivenessRecord* record_;
    std::atomic<ULONG> refs_{1u};
};

}  // namespace

void release_liveness(LivenessRecord* r) noexcept {
    if (r != nullptr && r->refs.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
        delete r;
    }
}

LivenessRecord* track_liveness(IUnknown* object, std::uint32_t generation) noexcept {
    if (object == nullptr) {
        return nullptr;
    }
    IUnknown* ident = nullptr;
    if (FAILED(object->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&ident))) || ident == nullptr) {
        return nullptr;
    }
    const void* key = ident;
    ident->Release();  // The caller's reference keeps the object (and so the key) alive.

    auto* fresh = new (std::nothrow) LivenessRecord();
    if (fresh == nullptr) {
        return nullptr;
    }
    fresh->generation = generation;
    fresh->identity = key;
    fresh->refs.store(2u, std::memory_order_relaxed);  // Sentinel + caller.
    LivenessRecord* found = nullptr;
    bool inserted = false;
    AcquireSRWLockExclusive(&g_liveness_lock);
    if (g_liveness == nullptr) {
        g_liveness = new (std::nothrow) std::vector<LivenessRecord*>();
    }
    if (g_liveness != nullptr) {
        for (LivenessRecord* r : *g_liveness) {
            if (r->identity == key && r->alive.load(std::memory_order_acquire)) {
                r->refs.fetch_add(1u, std::memory_order_relaxed);
                found = r;
                break;
            }
        }
        if (found == nullptr) {
            try {
                g_liveness->push_back(fresh);
                inserted = true;
            } catch (...) {
            }
        }
    }
    ReleaseSRWLockExclusive(&g_liveness_lock);
    if (found != nullptr) {
        delete fresh;
        return found;
    }
    if (!inserted) {
        delete fresh;
        return nullptr;
    }
    auto* sentinel = new (std::nothrow) LivenessSentinel(fresh);
    HRESULT hr = E_OUTOFMEMORY;
    if (sentinel != nullptr) {
        ID3D12Object* d3d = nullptr;
        IDXGIObject* dxgi = nullptr;
        if (SUCCEEDED(object->QueryInterface(__uuidof(ID3D12Object), reinterpret_cast<void**>(&d3d))) && d3d != nullptr) {
            hr = d3d->SetPrivateDataInterface(kLivenessGuid, sentinel);
            d3d->Release();
        } else if (SUCCEEDED(object->QueryInterface(__uuidof(IDXGIObject), reinterpret_cast<void**>(&dxgi))) &&
                   dxgi != nullptr) {
            hr = dxgi->SetPrivateDataInterface(kLivenessGuid, sentinel);
            dxgi->Release();
        } else {
            hr = E_NOINTERFACE;
        }
    }
    if (FAILED(hr)) {
        if (sentinel != nullptr) {
            sentinel->Release();  // Final: marks the record dead and drops the sentinel's reference.
        } else {
            mark_dead(fresh);
        }
        release_liveness(fresh);  // The caller's reference.
        return nullptr;
    }
    sentinel->Release();  // The host object's private data holds it now.
    return fresh;
}

std::shared_ptr<BridgeState> active_bridge_state() noexcept {
    AcquireSRWLockShared(&g_active_lock);
    std::shared_ptr<BridgeState> out = (g_active_slot != nullptr) ? *g_active_slot : nullptr;
    ReleaseSRWLockShared(&g_active_lock);
    return out;
}

std::shared_ptr<BridgeState> inert_bridge_state() noexcept {
    // Thread-safe one-time initialization; the holder is deliberately never destroyed (a re-homed
    // shell may be released by a stranded guest thread at any time, even during host shutdown).
    static std::shared_ptr<BridgeState>* const holder = []() noexcept -> std::shared_ptr<BridgeState>* {
        auto* slot = new (std::nothrow) std::shared_ptr<BridgeState>();
        if (slot == nullptr) {
            return nullptr;
        }
        auto* inert = new (std::nothrow) BridgeState(BridgeState::InertTag{});
        if (inert == nullptr) {
            delete slot;
            return nullptr;
        }
        try {
            *slot = std::shared_ptr<BridgeState>(inert);
        } catch (...) {  // The shared_ptr constructor deleted `inert`.
            delete slot;
            return nullptr;
        }
        return slot;
    }();
    return holder != nullptr ? *holder : nullptr;
}

}  // namespace dxgi_detail

// --- State ---------------------------------------------------------------------------------------

using namespace dxgi_detail;

bool DxgiBridge::State::should_capture(std::uint64_t present_index) const noexcept {
    return std::binary_search(capture_indices.begin(), capture_indices.end(), present_index);
}

DxgiBridge::State::RegisterResult DxgiBridge::State::register_proxy(ProxyBase* p, const void* parent,
                                                                    const void* host_identity,
                                                                    ProxyBase** existing) noexcept {
    const ProxyKind k = p->kind();
    const bool keyed = parent != nullptr && host_identity != nullptr;
    std::lock_guard lk(mu);
    WrapEntry* dead = nullptr;
    if (keyed) {
        for (auto& e : wrappers) {
            if (e.parent == parent && e.host_identity == host_identity) {
                if (e.proxy->try_retain()) {
                    if (existing != nullptr) *existing = e.proxy;
                    return RegisterResult::Existing;
                }
                dead = &e;  // Being destroyed (final Release pending): this entry is reused.
                break;
            }
        }
    }
    std::uint32_t limit = 0xFFFFFFFFu;
    if (k == ProxyKind::Adapter) {
        limit = cfg.max_adapter_proxies;
    } else if (k == ProxyKind::Output) {
        limit = cfg.max_output_proxies;
    }
    if (live(k) >= limit) {
        return RegisterResult::Limit;
    }
    try {
        live_proxies.reserve(live_proxies.size() + 1u);
        if (keyed && dead == nullptr) {
            wrappers.reserve(wrappers.size() + 1u);
        }
    } catch (...) {
        return RegisterResult::OutOfMemory;
    }
    live_proxies.push_back(p);
    if (keyed) {
        if (dead != nullptr) {
            dead->proxy = p;
        } else {
            wrappers.push_back(WrapEntry{parent, host_identity, p});
        }
    }
    live_by_kind[static_cast<std::size_t>(k)].fetch_add(1u, std::memory_order_relaxed);
    return RegisterResult::Registered;
}

ProxyBase* DxgiBridge::State::find_wrapper(const void* parent, const void* host_identity) noexcept {
    std::lock_guard lk(mu);
    for (auto& e : wrappers) {
        if (e.parent == parent && e.host_identity == host_identity) {
            return e.proxy->try_retain() ? e.proxy : nullptr;
        }
    }
    return nullptr;
}

void DxgiBridge::State::on_proxy_final_release(ProxyBase* p) noexcept {
    if (inert) {  // Only re-homed shells refer to the inert state.
        g_orphaned_shells.fetch_sub(1u, std::memory_order_relaxed);
        return;
    }
    const ProxyKind k = p->kind();
    std::lock_guard lk(mu);
    if (auto it = std::find(live_proxies.begin(), live_proxies.end(), p); it != live_proxies.end()) {
        live_proxies.erase(it);
        live_by_kind[static_cast<std::size_t>(k)].fetch_sub(1u, std::memory_order_relaxed);
    } else if (auto dt = std::find(detached_proxies.begin(), detached_proxies.end(), p); dt != detached_proxies.end()) {
        detached_proxies.erase(dt);
        detached_shells.fetch_sub(1u, std::memory_order_relaxed);
    }
    std::erase_if(wrappers, [p](const WrapEntry& e) { return e.proxy == p; });
}

void DxgiBridge::State::track_root(RootKind kind, IUnknown* object) noexcept {
    if (object == nullptr) {
        return;
    }
    std::uint32_t generation = 0;
    {
        std::lock_guard lk(mu);
        generation = queue_generation;
    }
    LivenessRecord* rec = track_liveness(object, generation);
    if (rec == nullptr) {
        if (roots_untracked.fetch_add(1u, std::memory_order_relaxed) == 0u) {
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
                 kSubsystemDxgi,
                 "host object handed to the guest cannot be tracked (no private-data interface or out of memory): "
                 "whether it outlives the guest is not reported");
        }
        return;
    }
    bool keep = false;
    {
        std::lock_guard lk(mu);
        const bool listed = std::any_of(roots.begin(), roots.end(), [&](const RootEntry& e) { return e.record == rec; });
        if (!listed) {
            try {
                roots.push_back(RootEntry{kind, rec});
                keep = true;
            } catch (...) {
                roots_untracked.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }
    if (!keep) {
        release_liveness(rec);
    }
}

IUnknown* DxgiBridge::State::host_of(IUnknown* candidate, bool* was_proxy) noexcept {
    // Address comparison only: `candidate` is never dereferenced unless it is a registered proxy.
    std::lock_guard lk(mu);
    for (auto* p : live_proxies) {
        if (p->com_identity() == candidate) {
            *was_proxy = true;
            return p->host_object();
        }
    }
    for (auto* p : detached_proxies) {
        if (p->com_identity() == candidate) {
            *was_proxy = true;
            return nullptr;
        }
    }
    *was_proxy = false;
    return nullptr;
}

HRESULT DxgiBridge::State::refuse_iid(REFIID riid, std::string_view proxy_kind) noexcept {
    unknown_iid_refusals.fetch_add(1u, std::memory_order_relaxed);
    bool first = false;
    {
        std::lock_guard lk(errors_mu);
        const bool known = std::find(refused_iids.begin(), refused_iids.end(), riid) != refused_iids.end();
        if (!known && refused_iids.size() < kMaxRefusedIids) {
            try {
                refused_iids.push_back(riid);
                first = true;
            } catch (...) {
            }
        }
    }
    if (first) {
        distinct_refused_iids.fetch_add(1u, std::memory_order_relaxed);
        char text[160];
        const int n = std::snprintf(
            text, sizeof(text),
            "QueryInterface refused (E_NOINTERFACE) by DXGI %.*s proxy: IID {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
            static_cast<int>(proxy_kind.size()), proxy_kind.data(), static_cast<unsigned long>(riid.Data1),
            static_cast<unsigned>(riid.Data2), static_cast<unsigned>(riid.Data3), riid.Data4[0], riid.Data4[1],
            riid.Data4[2], riid.Data4[3], riid.Data4[4], riid.Data4[5], riid.Data4[6], riid.Data4[7]);
        if (n > 0) {
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
                 kSubsystemDxgi, std::string_view(text, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(text) - 1u)));
        }
    }
    return E_NOINTERFACE;
}

void DxgiBridge::State::record_capture_skip(std::uint64_t present_index, std::uint32_t swapchain_id,
                                            std::string_view why) noexcept {
    std::lock_guard lk(mu);
    if (capture_skip_records.size() >= FrameCaptureConfig::kMaxPresentIndices) {
        return;
    }
    try {
        capture_skip_records.push_back(CaptureSkipRecord{present_index, swapchain_id, std::string(why)});
    } catch (...) {
    }
}

void DxgiBridge::State::on_info_message(D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id,
                                        const char* description) noexcept {
    if (description != nullptr && std::strncmp(description, kCanaryPrefix, kCanaryPrefixLength) == 0) {
        // The bridge's own observation canary: never counted. It proves the observation only
        // when it carries the nonce of the verification in flight.
        const std::uint64_t expected = canary_nonce.load(std::memory_order_acquire);
        if (expected != 0u && std::strtoull(description + kCanaryPrefixLength, nullptr, 16) == expected) {
            canary_hit.store(true, std::memory_order_release);
        }
        return;
    }
    const auto idx = static_cast<std::size_t>(sev);
    if (idx < 5u) {
        severity_counts[idx].fetch_add(1u, std::memory_order_relaxed);
    }
    if (id == D3D12_MESSAGE_ID_CREATE_PIPELINESTATE) {
        pso_creations.fetch_add(1u, std::memory_order_relaxed);
    } else if (id == D3D12_MESSAGE_ID_CREATE_PIPELINELIBRARY) {
        library_creations.fetch_add(1u, std::memory_order_relaxed);
    }
    if (sev == D3D12_MESSAGE_SEVERITY_INFO) {
        const D3d12ChildKind* kinds = d3d12_child_kinds();
        for (std::size_t i = 0; i < kD3d12ChildKindCount; ++i) {
            if (id == kinds[i].create) {
                d3d12_created[i].fetch_add(1u, std::memory_order_relaxed);
                break;
            }
            if (id == kinds[i].destroy) {
                d3d12_destroyed[i].fetch_add(1u, std::memory_order_relaxed);
                break;
            }
        }
    }
    if (sev == D3D12_MESSAGE_SEVERITY_ERROR || sev == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
        std::lock_guard lk(errors_mu);
        if (first_errors.size() < cfg.max_error_texts) {
            try {
                std::string text = description != nullptr ? description : "";
                if (text.size() > 1024u) {
                    text.resize(1024u);
                }
                first_errors.push_back(std::move(text));
            } catch (...) {
            }
        }
    }
}

void DxgiBridge::State::harvest_storage_mode() noexcept {
    if (callback_mode.load(std::memory_order_relaxed)) {
        return;  // Every observed device uses a message callback (devices of one host share a mode).
    }
    std::string lost_reason;
    {
        std::lock_guard lk(mu);
        harvest_locked(&lost_reason);
    }
    if (!lost_reason.empty()) {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::InvalidState,
             kSubsystemDxgi, lost_reason);
    }
}

void DxgiBridge::State::harvest_locked(std::string* lost_reason) noexcept {
    std::uint64_t discarded_total = 0;
    for (auto& dev : devices) {  // Storage-mode devices only (callback-mode devices have no queue).
        if (dev.queue == nullptr) {
            continue;
        }
        dev.queue->PushEmptyRetrievalFilter();
        const UINT64 stored = dev.queue->GetNumStoredMessages();
        if (stored < dev.harvested) {
            // The application cleared the stored messages: those not harvested yet are lost.
            if (mark_lost_locked(dev, "storage mode: stored messages were cleared between harvests") &&
                lost_reason != nullptr && lost_reason->empty()) {
                try {
                    *lost_reason = "D3D12 debug-message observation lost: storage mode: stored messages were cleared";
                } catch (...) {
                }
            }
            dev.harvested = 0;
        }
        for (UINT64 i = dev.harvested; i < stored; ++i) {
            SIZE_T len = 0;
            if (FAILED(dev.queue->GetMessage(i, nullptr, &len)) || len == 0u || len > (1u << 20u)) {
                continue;
            }
            auto* msg = static_cast<D3D12_MESSAGE*>(::operator new(len, std::nothrow));
            if (msg == nullptr) {
                continue;
            }
            if (SUCCEEDED(dev.queue->GetMessage(i, msg, &len))) {
                on_info_message(msg->Severity, msg->ID, msg->pDescription);
            }
            ::operator delete(msg);
        }
        dev.harvested = stored;
        dev.queue->PopRetrievalFilter();
        discarded_total += dev.queue->GetNumMessagesDiscardedByMessageCountLimit();
    }
    discarded.store(discarded_total, std::memory_order_relaxed);
}

bool DxgiBridge::State::mark_lost_locked(DeviceObservation& dev, std::string_view reason) noexcept {
    if (dev.lost) {
        return false;
    }
    dev.lost = true;
    observation_lost.fetch_add(1u, std::memory_order_relaxed);
    std::lock_guard lk(errors_mu);
    if (observation_loss_reasons.size() < cfg.max_error_texts) {
        try {
            observation_loss_reasons.emplace_back(reason);
        } catch (...) {
        }
    }
    return true;
}

void DxgiBridge::State::verify_observation() noexcept {
    std::lock_guard canary_lock(canary_mu);
    struct Probe {
        DeviceObservation snapshot;  // Queue pointers AddRef'd below.
        std::size_t index;
    };
    std::vector<Probe> probes;
    {
        std::lock_guard lk(mu);
        try {
            probes.reserve(devices.size());
        } catch (...) {
            return;
        }
        for (std::size_t i = 0; i < devices.size(); ++i) {
            const DeviceObservation& d = devices[i];
            if (d.lost) {
                continue;  // Sticky; reported once.
            }
            if (d.queue1 != nullptr) d.queue1->AddRef();
            if (d.queue != nullptr) d.queue->AddRef();
            probes.push_back(Probe{d, i});
        }
    }
    // No bridge lock is held while D3D12 delivers the canary (it calls the callback, which only
    // takes errors_mu, or the harvest below takes mu itself).
    for (Probe& p : probes) {
        const DeviceObservation& d = p.snapshot;
        const char* reason = nullptr;
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        std::uint64_t nonce = (static_cast<std::uint64_t>(qpc.QuadPart) * 0x9E3779B97F4A7C15ULL) ^
                              (++canary_counter << 1u) ^ reinterpret_cast<std::uintptr_t>(this);
        if (nonce == 0u) {
            nonce = 1u;
        }
        char text[96];
        std::snprintf(text, sizeof(text), "%s%016llx", kCanaryPrefix, static_cast<unsigned long long>(nonce));
        canary_hit.store(false, std::memory_order_release);
        canary_nonce.store(nonce, std::memory_order_release);
        if (d.queue1 != nullptr) {
            // Callback mode. D3D12 delivers a message to the registered callbacks on the thread that
            // generated it, before AddApplicationMessage returns (measured on Windows 11 26300).
            if (FAILED(d.queue1->AddApplicationMessage(D3D12_MESSAGE_SEVERITY_MESSAGE, text))) {
                reason = "callback mode: the canary message could not be added to the info queue";
            } else if (!canary_hit.load(std::memory_order_acquire)) {
                reason = "callback mode: the bridge's message callback no longer receives messages "
                         "(unregistered or replaced)";
            }
        } else if (d.queue != nullptr) {
            SIZE_T bytes = 0;
            (void)d.queue->GetStorageFilter(nullptr, &bytes);
            if (d.queue->GetStorageFilterStackSize() != d.filter_depth) {
                reason = "storage mode: the storage filter stack was changed (filter pushed or popped)";
            } else if (bytes != d.filter_bytes) {
                reason = "storage mode: entries were added to the bridge's storage filter";
            } else if (d.queue->GetMessageCountLimit() != d.count_limit) {
                reason = "storage mode: the message count limit was changed";
            } else if (FAILED(d.queue->AddApplicationMessage(D3D12_MESSAGE_SEVERITY_MESSAGE, text))) {
                reason = "storage mode: the canary message could not be added to the info queue";
            } else {
                harvest_storage_mode();
                if (!canary_hit.load(std::memory_order_acquire)) {
                    reason = "storage mode: the canary message was not stored or not retrieved";
                }
            }
        }
        canary_nonce.store(0u, std::memory_order_release);
        if (reason != nullptr) {
            bool newly = false;
            {
                std::lock_guard lk(mu);
                if (p.index < devices.size() && devices[p.index].queue == d.queue && devices[p.index].queue1 == d.queue1) {
                    newly = mark_lost_locked(devices[p.index], reason);
                }
            }
            if (newly) {
                diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::InvalidState,
                     kSubsystemDxgi, reason);
            }
        }
        if (d.queue1 != nullptr) d.queue1->Release();
        if (d.queue != nullptr) d.queue->Release();
    }
}
namespace {

// Whether the thread that made `r` has ended (zero-timeout poll; never blocks).
[[nodiscard]] bool holder_ended(const DxgiBridge::State::HeldRef& r) noexcept {
    return r.thread != nullptr && WaitForSingleObject(r.thread, 0) == WAIT_OBJECT_0;
}

// Removes the records `pred` selects from `refs` (caller holds the state lock) and returns their
// objects for release outside the lock; their thread handles are closed here.
template <typename Pred>
[[nodiscard]] std::vector<IUnknown*> take_held(std::vector<DxgiBridge::State::HeldRef>& refs, Pred&& pred) noexcept {
    std::vector<IUnknown*> out;
    for (auto it = refs.begin(); it != refs.end();) {
        if (pred(*it)) {
            try {
                out.push_back(it->object);
            } catch (...) {
                it->object->Release();  // Host COM Release (queue/output/blob): never reaches guest code.
            }
            if (it->thread != nullptr) {
                CloseHandle(it->thread);
            }
            it = refs.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

}  // namespace

bool DxgiBridge::State::hold_ref(IUnknown* object, std::uintptr_t marker) noexcept {
    if (object == nullptr) {
        return true;
    }
    const DWORD tid = GetCurrentThreadId();
    HANDLE self = OpenThread(SYNCHRONIZE, FALSE, tid);  // nullptr tolerated: id-only record.
    std::vector<IUnknown*> abandoned;
    bool held = false;
    {
        std::lock_guard lk(mu);
        // Abandoned by the exit path: a record of a thread that has ended, or a record of this
        // thread made by a frame below this one (smaller marker), which no longer exists.
        abandoned = take_held(held_refs, [&](const HeldRef& r) {
            return holder_ended(r) || (r.tid == tid && r.marker < marker);
        });
        if (held_refs.size() < kMaxHeldRefs) {
            try {
                held_refs.push_back(HeldRef{tid, marker, object, self});
                held = true;
            } catch (...) {
            }
        }
    }
    abandoned_holds.fetch_add(abandoned.size(), std::memory_order_relaxed);
    for (IUnknown* o : abandoned) {
        o->Release();
    }
    if (!held) {
        if (self != nullptr) {
            CloseHandle(self);
        }
        object->Release();
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::OutOfBounds,
             kSubsystemDxgi, "bridge call refused: too many host references held across guest callbacks");
    }
    return held;
}

bool DxgiBridge::State::drop_ref(IUnknown* object, std::uintptr_t marker, bool release) noexcept {
    if (object == nullptr) {
        return true;
    }
    const DWORD tid = GetCurrentThreadId();
    bool found = false;
    HANDLE thread = nullptr;
    {
        std::lock_guard lk(mu);
        for (auto it = held_refs.begin(); it != held_refs.end(); ++it) {
            if (it->tid == tid && it->marker == marker && it->object == object && !holder_ended(*it)) {
                thread = it->thread;
                held_refs.erase(it);
                found = true;
                break;
            }
        }
    }
    if (thread != nullptr) {
        CloseHandle(thread);
    }
    if (found && release) {
        object->Release();
    }
    return found;
}

void DxgiBridge::State::release_all_held() noexcept {
    // A hold of a thread that has ended (or of this thread, which is not inside a bridge call) was
    // abandoned: release it. A hold of a live thread may belong to a call still in flight on a
    // stranded thread: it is left in place (leaked, diagnosed) rather than released under it.
    const DWORD self = GetCurrentThreadId();
    std::vector<IUnknown*> release;
    std::size_t kept = 0;
    {
        std::lock_guard lk(mu);
        release = take_held(held_refs, [&](const HeldRef& r) {
            if (r.tid == self || holder_ended(r)) {
                return true;
            }
            if (r.thread != nullptr) {
                return false;  // Live thread (its handle is not signaled).
            }
            // No handle was available at hold time: poll by id (a reused id reads as live: kept).
            HANDLE t = OpenThread(SYNCHRONIZE, FALSE, r.tid);
            const bool dead = t == nullptr || WaitForSingleObject(t, 0) == WAIT_OBJECT_0;
            if (t != nullptr) {
                CloseHandle(t);
            }
            return dead;
        });
        kept = held_refs.size();
    }
    abandoned_holds.fetch_add(release.size(), std::memory_order_relaxed);
    for (IUnknown* o : release) {
        o->Release();
    }
    if (kept != 0u) {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::InvalidState,
             kSubsystemDxgi, "guest exit: host references held by bridge calls of live threads were left in place",
             kept);
    }
}

namespace {

// --- Exported entry points ----------------------------------------------------------------------

template <typename Create>
HRESULT make_factory(Create&& create_host, REFIID riid, void** out) noexcept {
    if (out == nullptr) {
        return DXGI_ERROR_INVALID_CALL;
    }
    *out = nullptr;
    std::shared_ptr<BridgeState> st = active_bridge_state();
    if (st == nullptr) {
        return E_UNEXPECTED;
    }
    IUnknown* host = nullptr;
    const HRESULT hr = create_host(&host);
    if (FAILED(hr) || host == nullptr) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    const HRESULT pr = create_factory_proxy(st, host, riid, out);
    host->Release();
    return pr;
}

HRESULT WINAPI pz_CreateDXGIFactory(REFIID riid, void** out) {
    const HostApi* api = host_api();
    return make_factory(
        [&](IUnknown** host) {
            return api->create_factory != nullptr
                       ? api->create_factory(__uuidof(IDXGIFactory), reinterpret_cast<void**>(host))
                       : E_NOTIMPL;
        },
        riid, out);
}

HRESULT WINAPI pz_CreateDXGIFactory1(REFIID riid, void** out) {
    const HostApi* api = host_api();
    return make_factory(
        [&](IUnknown** host) {
            return api->create_factory1 != nullptr
                       ? api->create_factory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(host))
                       : E_NOTIMPL;
        },
        riid, out);
}

HRESULT WINAPI pz_CreateDXGIFactory2(UINT flags, REFIID riid, void** out) {
    const HostApi* api = host_api();
    return make_factory(
        [&](IUnknown** host) {
            return api->create_factory2 != nullptr
                       ? api->create_factory2(flags, __uuidof(IDXGIFactory1), reinterpret_cast<void**>(host))
                       : E_NOTIMPL;
        },
        riid, out);
}

HRESULT WINAPI pz_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** out) {
    std::shared_ptr<BridgeState> st = active_bridge_state();
    const HostApi* api = host_api();
    if (st == nullptr || api->create_device == nullptr) {
        if (out != nullptr) *out = nullptr;
        return E_UNEXPECTED;
    }
    // An adapter proxy is replaced by its host adapter; any other object is passed as on Windows.
    IUnknown* host_adapter = nullptr;
    bool release_adapter = false;
    if (const HRESULT ur = unwrap_arg(*st, adapter, &host_adapter, &release_adapter); FAILED(ur)) {
        if (out != nullptr) *out = nullptr;
        if (out != nullptr) st->device_create_failures.fetch_add(1u, std::memory_order_relaxed);
        return ur;
    }
    apply_debug_layer(*st, *api);
    const HRESULT hr = api->create_device(host_adapter, level, riid, out);
    if (out != nullptr) {  // Otherwise a capability query (no device created, nothing recorded).
        if (SUCCEEDED(hr) && *out != nullptr) {
            st->devices_created.fetch_add(1u, std::memory_order_relaxed);
            auto* device = static_cast<IUnknown*>(*out);
            st->track_root(RootKind::Device, device);
            const bool observed = observe_device(*st, device);
            record_device(*st, *api, device, release_adapter ? host_adapter : nullptr, level, observed);
        } else if (FAILED(hr)) {
            st->device_create_failures.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    if (release_adapter && host_adapter != nullptr) {
        host_adapter->Release();
    }
    return hr;
}

#define PZ_ASSERT_PROTO(fn) static_assert(std::is_same_v<decltype(&pz_##fn), decltype(&::fn)>, #fn)
PZ_ASSERT_PROTO(CreateDXGIFactory);
PZ_ASSERT_PROTO(CreateDXGIFactory1);
PZ_ASSERT_PROTO(CreateDXGIFactory2);
PZ_ASSERT_PROTO(D3D12CreateDevice);
#undef PZ_ASSERT_PROTO

constexpr std::string_view kDxgi = "dxgi.dll";
constexpr std::string_view kD3d12 = "d3d12.dll";
constexpr std::string_view kCompiler = "D3DCOMPILER_47.dll";

struct Interposed {
    std::string_view module;
    std::string_view name;
    void* fn;
};

struct Forwarded {
    std::string_view module;
    const char* name;
};

const Forwarded kForwarded[] = {
    {kDxgi, "DXGIGetDebugInterface1"},
    {kDxgi, "DXGIDeclareAdapterRemovalSupport"},
    {kD3d12, "D3D12GetDebugInterface"},
    {kD3d12, "D3D12SerializeRootSignature"},
    {kD3d12, "D3D12SerializeVersionedRootSignature"},
    {kD3d12, "D3D12CreateRootSignatureDeserializer"},
    {kD3d12, "D3D12CreateVersionedRootSignatureDeserializer"},
    {kD3d12, "D3D12EnableExperimentalFeatures"},
    {kCompiler, "D3DReflect"},
    {kCompiler, "D3DCreateBlob"},
    {kCompiler, "D3DGetBlobPart"},
    {kCompiler, "D3DStripShader"},
    {kCompiler, "D3DDisassemble"},
};

// Deliberately unsupported (recorded as Rejected, never bound).
const Forwarded kRejected[] = {
    {kD3d12, "D3D12GetInterface"},        // ID3D12DeviceFactory would bypass device observation.
    {kCompiler, "D3DWriteBlobToFile"},    // Writes host files.
};

void ledger_record(ImportLedgerSink* ledger, std::string_view module, std::string_view name, std::uint16_t ordinal,
                   bool by_ordinal, ImportDisposition disp) noexcept {
    if (ledger == nullptr) {
        return;
    }
    ImportRecord rec{};
    rec.provider = DxgiBridge::kProviderName;
    rec.module_name = module;
    rec.symbol_name = by_ordinal ? std::string_view{} : name;
    rec.ordinal = ordinal;
    rec.by_ordinal = by_ordinal;
    rec.disposition = disp;
    ledger->record(rec);
}

}  // namespace

namespace dxgi_detail {
// d3dcompiler_bridge.cpp
void* compiler_entry(std::string_view name) noexcept;
}  // namespace dxgi_detail

// --- DxgiBridge -----------------------------------------------------------------------------------

DxgiBridge::DxgiBridge(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}

DxgiBridge::~DxgiBridge() {
    on_guest_process_exit();
    // Detached shells the guest never released would otherwise keep this bridge's state (and the
    // WindowOwnershipQuery pointer in it) alive: they are re-homed to the process-wide inert state.
    // The shells themselves stay allocated until released: a stranded guest thread may still call
    // them, and the bridge cannot know whether one exists.
    State& st = *state_;
    std::vector<ProxyBase*> retained;
    bool failed = false;
    {
        std::lock_guard lk(st.mu);
        if (!st.detached_proxies.empty()) {
            std::shared_ptr<State> inert = inert_bridge_state();
            try {
                retained.reserve(st.detached_proxies.size());
            } catch (...) {
                inert.reset();
            }
            if (inert == nullptr) {
                failed = true;
            } else {
                for (auto* p : st.detached_proxies) {
                    // A shell whose final Release is in progress pins this state for that call and
                    // unregisters itself; it is not re-homed.
                    if (p->try_retain()) {
                        p->rehome(inert);
                        retained.push_back(p);
                        State::g_orphaned_shells.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                std::erase_if(st.detached_proxies, [&](ProxyBase* p) {
                    return std::find(retained.begin(), retained.end(), p) != retained.end();
                });
                st.detached_shells.store(static_cast<std::uint32_t>(st.detached_proxies.size()),
                                         std::memory_order_relaxed);
            }
        }
    }
    if (failed) {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::OutOfMemory,
             kSubsystemDxgi, "DxgiBridge destroyed: detached proxy shells keep its state alive (out of memory)");
    }
    for (auto* p : retained) {
        p->drop();  // May be the final release (guest released concurrently): uses the inert state.
    }
}

core::Result<std::unique_ptr<DxgiBridge>> DxgiBridge::create(const DxgiBridgeConfig& config,
                                                             const WindowOwnershipQuery* windows) noexcept {
    if (windows == nullptr || config.max_error_texts > DxgiBridgeConfig::kHardMaxErrorTexts ||
        config.max_devices == 0u || config.max_devices > DxgiBridgeConfig::kHardMaxDevices ||
        config.max_swapchains == 0u || config.max_swapchains > DxgiBridgeConfig::kHardMaxSwapchains ||
        config.max_adapter_proxies == 0u || config.max_adapter_proxies > DxgiBridgeConfig::kHardMaxAdapterProxies ||
        config.max_output_proxies == 0u || config.max_output_proxies > DxgiBridgeConfig::kHardMaxOutputProxies ||
        config.capture.present_indices.size() > FrameCaptureConfig::kMaxPresentIndices ||
        config.max_include_depth == 0u || config.max_shader_source_bytes == 0u ||
        config.exit_drain_timeout_ms > DxgiBridgeConfig::kHardMaxExitDrainTimeoutMs || config.fps_limit > 1000u ||
        (config.enable_gpu_based_validation && !config.enable_debug_layer)) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "DxgiBridgeConfig out of range (or GBV without debug layer)"));
    }
    if (inert_bridge_state() == nullptr) {  // Needed when shells outlive the bridge.
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating DxgiBridge"));
    }
    try {
        auto st = std::make_shared<State>();
        st->cfg = config;
        st->limiter.configure(config.fps_limit);
        st->windows = windows;
        st->capture_indices = config.capture.present_indices;
        std::sort(st->capture_indices.begin(), st->capture_indices.end());
        st->capture_indices.erase(std::unique(st->capture_indices.begin(), st->capture_indices.end()),
                                  st->capture_indices.end());
        st->devices.reserve(config.max_devices);
        st->device_records.reserve(config.max_devices);
        st->capture_skip_records.reserve(FrameCaptureConfig::kMaxPresentIndices);
        return std::unique_ptr<DxgiBridge>(new DxgiBridge(std::move(st)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating DxgiBridge"));
    }
}

core::Status DxgiBridge::attach(const AbiProviderContext& ctx) noexcept {
    if (ctx.registry == nullptr || ctx.process == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "DxgiBridge::attach requires registry and process"));
    }
    const HostApi* api = host_api();
    if (api->dxgi == nullptr || api->d3d12 == nullptr || api->d3dcompiler == nullptr || api->create_device == nullptr ||
        api->create_factory1 == nullptr || api->compile2 == nullptr || api->create_blob == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "dxgi.dll/d3d12.dll/D3DCOMPILER_47.dll not loadable from System32"));
    }
    State& st = *state_;
    {
        std::lock_guard lk(st.mu);
        if (st.attached) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "DxgiBridge already attached"));
        }
    }
    if (!set_active(state_)) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "another DxgiBridge is attached in this host process"));
    }
    {
        std::lock_guard lk(st.mu);
        st.attached = true;
        st.process = ctx.process;
        st.exit_event.store(ctx.process->exit_requested_event(), std::memory_order_release);
        st.limiter.configure(st.cfg.fps_limit);  // the first present of this guest is not held back
        st.ledger = ctx.ledger;
        st.mode = ctx.process->window_mode();
        st.next_swapchain_id = 1u;
        // A new generation makes queue tags of an earlier attachment count as unseen.
        st.queue_generation = g_queue_generation.fetch_add(1u, std::memory_order_relaxed) + 1u;
        st.next_queue_ordinal = 1u;
        st.wrappers.clear();
        st.swapchain_records.clear();
        st.device_records.clear();
        st.capture_skip_records.clear();
        for (const auto& r : st.roots) {
            release_liveness(r.record);
        }
        st.roots.clear();
        st.retention = HostObjectRetention{};
    }
    for (auto& c : st.d3d12_created) c.store(0u, std::memory_order_relaxed);
    for (auto& c : st.d3d12_destroyed) c.store(0u, std::memory_order_relaxed);
    st.roots_untracked.store(0u, std::memory_order_relaxed);
    {
        std::lock_guard lk(st.errors_mu);
        st.first_errors.clear();
        st.refused_iids.clear();
        st.observation_loss_reasons.clear();
    }
    for (auto& c : st.severity_counts) c.store(0u);
    for (auto* c : {&st.pso_creations, &st.library_creations, &st.discarded, &st.present_counter,
                    &st.factories_created, &st.devices_created, &st.device_create_failures, &st.command_queues_seen,
                    &st.swapchains_created, &st.swapchains_rejected, &st.compiles_ok, &st.compiles_failed,
                    &st.presents, &st.present_failures, &st.captures_delivered, &st.captures_skipped,
                    &st.present_hook_calls, &st.present_hook_skips, &st.fullscreen_refusals, &st.sandbox_rejections, &st.adapter_proxies_created,
                    &st.output_proxies_created, &st.proxy_limit_rejections, &st.unknown_iid_refusals,
                    &st.distinct_refused_iids, &st.output_calls_refused, &st.observation_records_dropped,
                    &st.abandoned_holds, &st.exit_drain_passes, &st.exit_drained_queues,
                    &st.exit_drain_timeouts, &st.exit_drain_failures, &st.observation_lost, &st.limiter_waits,
                    &st.limiter_waited_us, &st.limiter_interrupted}) {
        c->store(0u, std::memory_order_relaxed);
    }
    st.callback_mode.store(false);
    st.info_available.store(false);

    auto fail = [&](const core::Error& e) -> core::Status {
        on_guest_process_exit();
        return std::unexpected(e);
    };
    try {
        const Interposed interposed[] = {
            {kDxgi, "CreateDXGIFactory", reinterpret_cast<void*>(&pz_CreateDXGIFactory)},
            {kDxgi, "CreateDXGIFactory1", reinterpret_cast<void*>(&pz_CreateDXGIFactory1)},
            {kDxgi, "CreateDXGIFactory2", reinterpret_cast<void*>(&pz_CreateDXGIFactory2)},
            {kD3d12, "D3D12CreateDevice", reinterpret_cast<void*>(&pz_D3D12CreateDevice)},
            {kCompiler, "D3DCompile", compiler_entry("D3DCompile")},
            {kCompiler, "D3DCompile2", compiler_entry("D3DCompile2")},
            {kCompiler, "D3DCompileFromFile", compiler_entry("D3DCompileFromFile")},
            {kCompiler, "D3DPreprocess", compiler_entry("D3DPreprocess")},
            {kCompiler, "D3DReadFileToBlob", compiler_entry("D3DReadFileToBlob")},
        };
        for (const auto& e : interposed) {
            if (e.fn == nullptr) {
                return fail(core::Error::make(core::ErrorCategory::InvalidState, "missing interposed entry point"));
            }
            if (auto s = ctx.registry->register_symbol(
                    e.module, e.name, core::HostVirtAddr{reinterpret_cast<std::uintptr_t>(e.fn)});
                !s.has_value()) {
                return fail(s.error());
            }
            ledger_record(ctx.ledger, e.module, e.name, 0u, false, ImportDisposition::Interposed);
        }
        // Windows SDK d3d12.lib imports D3D12CreateDevice by ordinal 101.
        if (auto s = ctx.registry->register_typed_ordinal(kD3d12, 101u, &pz_D3D12CreateDevice); !s.has_value()) {
            return fail(s.error());
        }
        ledger_record(ctx.ledger, kD3d12, "D3D12CreateDevice", 101u, true, ImportDisposition::Interposed);

        for (const auto& e : kForwarded) {
            const HMODULE mod = (e.module == kDxgi) ? api->dxgi : (e.module == kD3d12) ? api->d3d12 : api->d3dcompiler;
            const FARPROC fn = GetProcAddress(mod, e.name);
            if (fn == nullptr) {
                ledger_record(ctx.ledger, e.module, e.name, 0u, false, ImportDisposition::Rejected);
                diag(core::DiagnosticCategory::UnresolvedImportSymbol, core::ErrorCategory::UnsupportedFeature,
                     kSubsystemDxgi, e.name);
                continue;
            }
            if (auto s = ctx.registry->register_symbol(
                    e.module, e.name, core::HostVirtAddr{reinterpret_cast<std::uintptr_t>(fn)});
                !s.has_value()) {
                return fail(s.error());
            }
            ledger_record(ctx.ledger, e.module, e.name, 0u, false, ImportDisposition::HostForwarded);
        }
        for (const auto& e : kRejected) {
            ledger_record(ctx.ledger, e.module, e.name, 0u, false, ImportDisposition::Rejected);
        }
    } catch (const std::bad_alloc&) {
        return fail(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM registering DXGI/D3D12 symbols"));
    }
    return core::Status{};
}

namespace {

// Waits (bounded by cfg.exit_drain_timeout_ms for all queues together) until every command queue
// of a live swapchain proxy has completed the work submitted before this call. No bridge lock is
// held while waiting. A queue whose wait times out keeps its fence and event (deliberately leaked:
// the pending signal still references them) and is diagnosed.
void drain_known_queues(DxgiBridge::State& st) noexcept {
    std::vector<ID3D12CommandQueue*> queues;
    {
        std::lock_guard lk(st.mu);
        if (!st.attached) {
            return;
        }
        try {
            queues.reserve(st.live_proxies.size());
        } catch (...) {
            st.exit_drain_failures.fetch_add(1u, std::memory_order_relaxed);
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::OutOfMemory,
                 kSubsystemDxgi, "guest exit GPU drain skipped: out of memory");
            return;
        }
        for (auto* p : st.live_proxies) {
            ID3D12CommandQueue* q = p->host_queue();  // Distinct swapchains may share one queue.
            if (q == nullptr) {
                continue;
            }
            if (std::find(queues.begin(), queues.end(), q) != queues.end()) {
                q->Release();  // Not the last reference: the proxy holds one.
            } else {
                queues.push_back(q);
            }
        }
    }
    st.exit_drain_passes.fetch_add(1u, std::memory_order_relaxed);
    const ULONGLONG deadline = GetTickCount64() + st.cfg.exit_drain_timeout_ms;
    for (ID3D12CommandQueue* q : queues) {
        ID3D12Device* device = nullptr;
        ID3D12Fence* fence = nullptr;
        HANDLE event = nullptr;
        bool keep = false;  // Leak fence + event: a signal is still pending on them.
        if (FAILED(q->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || device == nullptr ||
            FAILED(device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                       reinterpret_cast<void**>(&fence))) ||
            fence == nullptr || (event = CreateEventW(nullptr, TRUE, FALSE, nullptr)) == nullptr ||
            FAILED(q->Signal(fence, 1u))) {
            st.exit_drain_failures.fetch_add(1u, std::memory_order_relaxed);
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::InvalidState,
                 kSubsystemDxgi, "guest exit GPU drain: queue could not be signalled");
        } else if (fence->GetCompletedValue() >= 1u) {
            st.exit_drained_queues.fetch_add(1u, std::memory_order_relaxed);
        } else if (FAILED(fence->SetEventOnCompletion(1u, event))) {
            st.exit_drain_failures.fetch_add(1u, std::memory_order_relaxed);
            keep = true;
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::InvalidState,
                 kSubsystemDxgi, "guest exit GPU drain: SetEventOnCompletion failed");
        } else {
            const ULONGLONG now = GetTickCount64();
            const DWORD wait_ms = now >= deadline ? 0u : static_cast<DWORD>(deadline - now);
            if (WaitForSingleObject(event, wait_ms) == WAIT_OBJECT_0) {
                st.exit_drained_queues.fetch_add(1u, std::memory_order_relaxed);
            } else {
                st.exit_drain_timeouts.fetch_add(1u, std::memory_order_relaxed);
                keep = true;
                diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::InvalidState,
                     kSubsystemDxgi,
                     "guest exit GPU drain: submitted work did not complete within exit_drain_timeout_ms; "
                     "D3D12 objects the guest releases next may still be in use by the GPU");
            }
        }
        if (!keep) {
            if (event != nullptr) CloseHandle(event);
            if (fence != nullptr) fence->Release();
        }
        if (device != nullptr) device->Release();
        q->Release();
    }
}

// V3B-17: after the bridge released every reference of its own, determines what the guest still keeps
// alive (see HostObjectRetention) and records it in st.retention plus one diagnostic line.
// `children`: D3D12 device children created and not destroyed during the attachment (debug layer).
void record_retention(DxgiBridge::State& st, const std::uint64_t (&children)[kD3d12ChildKindCount]) noexcept {
    std::uint32_t roots_alive[kRootKindCount]{};
    std::uint32_t shells = 0;
    bool complete = false;
    {
        std::lock_guard lk(st.mu);
        for (const auto& r : st.roots) {
            if (!r.record->alive.load(std::memory_order_acquire)) {
                continue;
            }
            // The per-adapter device singleton is attributed to this guest only when this attachment
            // first saw it; a device that already existed is not this guest's to report.
            if (r.kind == RootKind::Device && r.record->generation != st.queue_generation) {
                continue;
            }
            ++roots_alive[static_cast<std::size_t>(r.kind)];
        }
        shells = static_cast<std::uint32_t>(st.detached_proxies.size());
        const std::uint64_t created = st.devices_created.load(std::memory_order_relaxed);
        complete = created == 0u ||
                   (st.device_records.size() == created && st.observation_lost.load(std::memory_order_relaxed) == 0u &&
                    std::all_of(st.device_records.begin(), st.device_records.end(),
                                [](const ObservedDevice& d) { return d.info_queue_available; }));
    }
    HostObjectRetention r{};
    r.evaluated = true;
    r.d3d12_children_complete = complete;
    std::string text = "guest exit: host objects the guest still referenced stay alive in the host process:";
    try {
        const auto add = [&](std::string_view kind, std::uint64_t n) {
            if (n == 0u) {
                return;
            }
            const auto c = static_cast<std::uint32_t>(std::min<std::uint64_t>(n, 0xFFFFFFFFu));
            auto it = std::find_if(r.by_kind.begin(), r.by_kind.end(), [&](const UnreleasedHostObjects& u) { return u.kind == kind; });
            if (it == r.by_kind.end()) {
                r.by_kind.push_back(UnreleasedHostObjects{std::string(kind), c});
            } else {
                it->count += c;
            }
            r.total += c;
        };
        add(root_kind_name(RootKind::Device), roots_alive[static_cast<std::size_t>(RootKind::Device)]);
        add(root_kind_name(RootKind::Factory), roots_alive[static_cast<std::size_t>(RootKind::Factory)]);
        add(root_kind_name(RootKind::Swapchain), roots_alive[static_cast<std::size_t>(RootKind::Swapchain)]);
        if (complete) {
            const D3d12ChildKind* kinds = d3d12_child_kinds();
            for (std::size_t i = 0; i < kD3d12ChildKindCount; ++i) {
                add(kinds[i].name, children[i]);
            }
        } else {
            add(root_kind_name(RootKind::CommandQueue), roots_alive[static_cast<std::size_t>(RootKind::CommandQueue)]);
            add(root_kind_name(RootKind::SwapchainBuffer), roots_alive[static_cast<std::size_t>(RootKind::SwapchainBuffer)]);
        }
        add("DXGI proxy shell", shells);
        for (const auto& u : r.by_kind) {
            text += " " + u.kind + "=" + std::to_string(u.count);
        }
        // Measurement aid: the roots the bridge saw itself, whatever the accounting above used.
        text += " (roots alive: queue=" + std::to_string(roots_alive[static_cast<std::size_t>(RootKind::CommandQueue)]) +
                " swapchain_buffer=" + std::to_string(roots_alive[static_cast<std::size_t>(RootKind::SwapchainBuffer)]) +
                "; d3d12 children " + (complete ? "counted by the debug layer" : "NOT counted (no debug-layer observation)") +
                "). Natively the OS releases them when the process ends; in-process the runtime cannot release references "
                "the guest held to D3D12 objects it does not proxy.";
    } catch (...) {
        r.by_kind.clear();
        r.total = 0;
        r.evaluated = false;  // Out of memory: not evaluated rather than wrong.
    }
    {
        std::lock_guard lk(st.mu);
        try {
            st.retention = r;
        } catch (...) {
            st.retention = HostObjectRetention{};
        }
    }
    if (r.total != 0u) {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
             kSubsystemDxgi, text, r.total);
        core::DiagnosticsSystem::log(core::LogLevel::Warn, kSubsystemDxgi, text);
    }
}

}  // namespace

void DxgiBridge::on_guest_exit_begin() noexcept {
    drain_known_queues(*state_);
}

void DxgiBridge::on_guest_process_exit() noexcept {
    State& st = *state_;
    {
        std::lock_guard lk(st.mu);
        if (!st.attached) {
            return;
        }
    }
    // Fault / timeout paths do not call on_guest_exit_begin(); the detach below releases host
    // swapchains and queues, which must not happen while the GPU still executes their work.
    drain_known_queues(st);
    // The present hook releases what it created on the guest's device now, so that it is neither
    // counted as the guest's by record_retention below nor left behind for the next guest.
    if (PresentHook* const hook = st.cfg.present_hook; hook != nullptr) {
        hook->on_guest_exit();
    }
    st.verify_observation();     // Last canary while the observation is still installed (W2B-10).
    st.harvest_storage_mode();  // Final storage-mode harvest before the info queues go away.
    std::vector<State::DeviceObservation> devices;
    std::vector<ProxyBase*> proxies;
    {
        std::lock_guard lk(st.mu);
        if (!st.attached) {
            return;
        }
        st.attached = false;
        st.exit_event.store(nullptr, std::memory_order_release);  // the handle is the process's, not ours
        st.wrappers.clear();  // No new adapter/output proxy may join a detached parent.
        bool reserved = false;
        try {
            proxies.reserve(st.live_proxies.size());
            st.detached_proxies.reserve(st.detached_proxies.size() + st.live_proxies.size());
            reserved = true;
        } catch (...) {
        }
        if (reserved) {
            for (auto* p : st.live_proxies) {
                // A proxy whose final Release is already in progress stays listed as live and
                // unregisters itself; every other proxy is retained and detached below.
                if (p->try_retain()) {
                    proxies.push_back(p);
                    st.detached_proxies.push_back(p);
                    st.live_by_kind[static_cast<std::size_t>(p->kind())].fetch_sub(1u, std::memory_order_relaxed);
                    st.detached_shells.fetch_add(1u, std::memory_order_relaxed);
                }
            }
            std::erase_if(st.live_proxies, [&](ProxyBase* p) {
                return std::find(proxies.begin(), proxies.end(), p) != proxies.end();
            });
        }
        // else: out of memory; the proxies stay live (and attached to host objects) until the
        // guest releases them.
    }
    // The bridge's own references go first, while the device observation is still installed, so
    // that the destruction of what they kept alive (host swapchains and their buffers, capture
    // objects) is seen by the D3D12 object accounting below (V3B-17).
    if (!proxies.empty()) {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::InvalidState,
             kSubsystemDxgi, "guest exit: DXGI proxies still referenced by the guest were detached from host objects",
             proxies.size());
    }
    for (auto* p : proxies) {
        p->detach_host();
    }
    for (auto* p : proxies) {
        p->drop();
    }
    st.release_all_held();  // References left by frames the exit path abandoned.
    st.harvest_storage_mode();
    std::uint64_t children[kD3d12ChildKindCount]{};
    for (std::size_t i = 0; i < kD3d12ChildKindCount; ++i) {
        const std::uint64_t c = st.d3d12_created[i].load(std::memory_order_relaxed);
        const std::uint64_t d = st.d3d12_destroyed[i].load(std::memory_order_relaxed);
        children[i] = c > d ? c - d : 0u;
    }
    {
        std::lock_guard lk(st.mu);
        devices.swap(st.devices);
    }
    for (auto& d : devices) {
        const char* lost = nullptr;
        if (d.queue1 != nullptr) {
            if (FAILED(d.queue1->UnregisterMessageCallback(d.cookie))) {
                lost = "callback mode: the bridge's message callback had already been unregistered at guest exit";
            }
            d.queue1->Release();
        }
        if (d.queue != nullptr) {
            // Restore the stack below the bridge's filter (the device outlives this guest: D3D12
            // returns the same device to the next one): pop the bridge's filter and anything pushed
            // above it; nothing if the bridge's filter was already popped.
            const UINT depth = d.queue->GetStorageFilterStackSize();
            if (depth != d.filter_depth) {
                lost = "storage mode: the storage filter stack was changed at guest exit";
            }
            for (UINT n = depth; d.filter_depth != 0u && n >= d.filter_depth; --n) {
                d.queue->PopStorageFilter();
            }
            d.queue->Release();
        }
        if (lost != nullptr) {
            bool newly = false;
            {
                std::lock_guard lk(st.mu);
                newly = st.mark_lost_locked(d, lost);
            }
            if (newly) {
                diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::InvalidState,
                     kSubsystemDxgi, lost);
            }
        }
    }
    record_retention(st, children);
    {
        std::lock_guard lk(st.mu);
        st.process = nullptr;
        st.ledger = nullptr;
    }
    clear_active(&st);
}

HostObjectRetention DxgiBridge::unreleased_host_objects() const {
    std::lock_guard lk(state_->mu);
    return state_->retention;
}

InfoQueueSnapshot DxgiBridge::info_queue_snapshot() const {
    state_->verify_observation();
    state_->harvest_storage_mode();
    const State& st = *state_;
    InfoQueueSnapshot s{};
    s.available = st.info_available.load(std::memory_order_relaxed);
    s.callback_mode = st.callback_mode.load(std::memory_order_relaxed);
    s.corruption = st.severity_counts[D3D12_MESSAGE_SEVERITY_CORRUPTION].load(std::memory_order_relaxed);
    s.error = st.severity_counts[D3D12_MESSAGE_SEVERITY_ERROR].load(std::memory_order_relaxed);
    s.warning = st.severity_counts[D3D12_MESSAGE_SEVERITY_WARNING].load(std::memory_order_relaxed);
    s.info = st.severity_counts[D3D12_MESSAGE_SEVERITY_INFO].load(std::memory_order_relaxed);
    s.message = st.severity_counts[D3D12_MESSAGE_SEVERITY_MESSAGE].load(std::memory_order_relaxed);
    s.pipeline_state_creations = st.pso_creations.load(std::memory_order_relaxed);
    s.pipeline_library_creations = st.library_creations.load(std::memory_order_relaxed);
    s.discarded = st.discarded.load(std::memory_order_relaxed);
    s.observation_lost = st.observation_lost.load(std::memory_order_relaxed);
    std::lock_guard lk(st.errors_mu);
    s.first_errors = st.first_errors;
    s.observation_loss_reasons = st.observation_loss_reasons;
    return s;
}

std::uint32_t DxgiBridge::live_state_objects() noexcept {
    return State::g_live_states.load(std::memory_order_relaxed);
}

std::uint32_t DxgiBridge::orphaned_proxy_shells() noexcept {
    return State::g_orphaned_shells.load(std::memory_order_relaxed);
}

DxgiBridgeCounters DxgiBridge::counters() const noexcept {
    const State& st = *state_;
    DxgiBridgeCounters c{};
    c.factories_created = st.factories_created.load(std::memory_order_relaxed);
    c.devices_created = st.devices_created.load(std::memory_order_relaxed);
    c.device_create_failures = st.device_create_failures.load(std::memory_order_relaxed);
    c.command_queues_seen = st.command_queues_seen.load(std::memory_order_relaxed);
    c.swapchains_created = st.swapchains_created.load(std::memory_order_relaxed);
    c.swapchains_rejected = st.swapchains_rejected.load(std::memory_order_relaxed);
    c.shader_compiles_succeeded = st.compiles_ok.load(std::memory_order_relaxed);
    c.shader_compiles_failed = st.compiles_failed.load(std::memory_order_relaxed);
    c.presents = st.presents.load(std::memory_order_relaxed);
    c.present_failures = st.present_failures.load(std::memory_order_relaxed);
    c.limiter_waits = st.limiter_waits.load(std::memory_order_relaxed);
    c.limiter_waited_us = st.limiter_waited_us.load(std::memory_order_relaxed);
    c.limiter_interrupted = st.limiter_interrupted.load(std::memory_order_relaxed);
    c.captures_delivered = st.captures_delivered.load(std::memory_order_relaxed);
    c.captures_skipped = st.captures_skipped.load(std::memory_order_relaxed);
    c.present_hook_calls = st.present_hook_calls.load(std::memory_order_relaxed);
    c.present_hook_skips = st.present_hook_skips.load(std::memory_order_relaxed);
    c.fullscreen_refusals = st.fullscreen_refusals.load(std::memory_order_relaxed);
    c.sandbox_rejections = st.sandbox_rejections.load(std::memory_order_relaxed);
    c.live_factory_proxies = st.live(ProxyKind::Factory);
    c.live_swapchain_proxies = st.live(ProxyKind::Swapchain);
    c.detached_proxy_shells = st.detached_shells.load(std::memory_order_relaxed);
    c.adapter_proxies_created = st.adapter_proxies_created.load(std::memory_order_relaxed);
    c.output_proxies_created = st.output_proxies_created.load(std::memory_order_relaxed);
    c.live_adapter_proxies = st.live(ProxyKind::Adapter);
    c.live_output_proxies = st.live(ProxyKind::Output);
    c.proxy_limit_rejections = st.proxy_limit_rejections.load(std::memory_order_relaxed);
    c.unknown_iid_refusals = st.unknown_iid_refusals.load(std::memory_order_relaxed);
    c.distinct_refused_iids = st.distinct_refused_iids.load(std::memory_order_relaxed);
    c.output_calls_refused = st.output_calls_refused.load(std::memory_order_relaxed);
    c.observation_records_dropped = st.observation_records_dropped.load(std::memory_order_relaxed);
    c.abandoned_holds_released = st.abandoned_holds.load(std::memory_order_relaxed);
    c.exit_drain_passes = st.exit_drain_passes.load(std::memory_order_relaxed);
    c.exit_drained_queues = st.exit_drained_queues.load(std::memory_order_relaxed);
    c.exit_drain_timeouts = st.exit_drain_timeouts.load(std::memory_order_relaxed);
    c.exit_drain_failures = st.exit_drain_failures.load(std::memory_order_relaxed);
    c.untracked_roots = st.roots_untracked.load(std::memory_order_relaxed);
    {
        std::lock_guard lk(st.mu);
        c.held_references = static_cast<std::uint32_t>(st.held_refs.size());
    }
    return c;
}

std::vector<ObservedDevice> DxgiBridge::observed_devices() const {
    const State& st = *state_;
    std::lock_guard lk(st.mu);
    return st.device_records;
}

std::vector<ObservedSwapchain> DxgiBridge::observed_swapchains() const {
    const State& st = *state_;
    std::lock_guard lk(st.mu);
    std::vector<ObservedSwapchain> out;
    out.reserve(st.swapchain_records.size());
    for (const auto& r : st.swapchain_records) {
        ObservedSwapchain o = r.fixed;
        o.presents = r.presents.load(std::memory_order_relaxed);
        o.present_failures = r.present_failures.load(std::memory_order_relaxed);
        o.last_sync_interval = r.last_sync_interval.load(std::memory_order_relaxed);
        o.last_present_flags = r.last_present_flags.load(std::memory_order_relaxed);
        o.presents_vsync_overridden = r.presents_vsync_overridden.load(std::memory_order_relaxed);
        o.presents_tearing = r.presents_tearing.load(std::memory_order_relaxed);
        out.push_back(o);
    }
    return out;
}

std::vector<CaptureSkipRecord> DxgiBridge::capture_skips() const {
    const State& st = *state_;
    std::lock_guard lk(st.mu);
    return st.capture_skip_records;
}

}  // namespace pz::abi
