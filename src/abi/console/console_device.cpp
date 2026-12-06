// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: console graphics objects - the device and the fence - over a host D3D12 device.
// Layouts and slot order: see console_device.hpp; sources are named at each part below. The command
// queue, allocator and list are in console_commands.cpp.

#include "console_internal.hpp"

#include <dxgi1_4.h>

#include <cstdio>
#include <new>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/exec/host_imports.hpp"

namespace pz::abi::console_gpu {

namespace detail {

namespace {

constexpr std::string_view kSubsystem = "pz.abi.console";

// What D3D answers for a missing item, a too-small buffer, and "none of the requested feature levels"
// (crates/victory-gpu/src/object.rs, device.rs).
constexpr HRESULT kNotFound = static_cast<HRESULT>(0x887A0002u);
constexpr HRESULT kMoreData = static_cast<HRESULT>(0x887A0003u);
constexpr HRESULT kUnsupported = static_cast<HRESULT>(0x887A0004u);

// The interface version the layouts were checked against (device.rs, CHECKED_VERSION).
constexpr std::uint32_t kCheckedVersion = 0x00020004u;
// Feature level 12_2, what the console hardware supports (device.rs, HIGHEST_FEATURE_LEVEL).
constexpr std::uint32_t kHighestFeatureLevel = 0xc200u;

// ---- interface identifiers (public d3d12.h / dxgi.h values, as device.rs, fence.rs, resource.rs and
// dxgi.rs list them) ----------------------------------------------------------------------------------

constexpr GUID kIidDevice = {0x189819f1u, 0x1db6u, 0x4b57u, {0xbeu, 0x54u, 0x18u, 0x21u, 0x33u, 0x9bu, 0x85u, 0xf7u}};
// ID3D12Device1 .. ID3D12Device8, then ID3D12Device11 (device.rs, LEVEL_IIDS).
constexpr std::array<GUID, 9> kDeviceLevels = {{
    {0x77acce80u, 0x638eu, 0x4e65u, {0x88u, 0x95u, 0xc1u, 0xf2u, 0x33u, 0x86u, 0x86u, 0x3eu}},
    {0x30baa41eu, 0xb15bu, 0x475cu, {0xa0u, 0xbbu, 0x1au, 0xf5u, 0xc5u, 0xb6u, 0x43u, 0x28u}},
    {0x81dadc15u, 0x2badu, 0x4392u, {0x93u, 0xc5u, 0x10u, 0x13u, 0x45u, 0xc4u, 0xaau, 0x98u}},
    {0xe865df17u, 0xa9eeu, 0x46f9u, {0xa4u, 0x63u, 0x30u, 0x98u, 0x31u, 0x5au, 0xa2u, 0xe5u}},
    {0x8b4f173bu, 0x2feau, 0x4b80u, {0x8fu, 0x58u, 0x43u, 0x07u, 0x19u, 0x1au, 0xb9u, 0x5du}},
    {0xc70b221bu, 0x40e4u, 0x4a17u, {0x89u, 0xafu, 0x02u, 0x5au, 0x07u, 0x27u, 0xa6u, 0xdcu}},
    {0x5c014b53u, 0x68a1u, 0x4b9bu, {0x8bu, 0xd1u, 0xddu, 0x60u, 0x46u, 0xb9u, 0x35u, 0x8bu}},
    {0x728f1fa2u, 0xea11u, 0x4a9fu, {0x9bu, 0x52u, 0x9bu, 0x42u, 0xa4u, 0x84u, 0xd5u, 0xc9u}},
    {0x5405c344u, 0xd457u, 0x444eu, {0xb4u, 0xddu, 0x23u, 0x66u, 0xe4u, 0x5au, 0xeeu, 0x39u}},
}};
// IDXGIDevice and its later levels: ReVIctory answers them with a separate DXGI-device object
// (dxgi.rs, DEVICE_IIDS), which is not implemented here.
constexpr std::array<GUID, 3> kDxgiDeviceIids = {{
    {0x54ec77fau, 0x1377u, 0x44e6u, {0x8cu, 0x32u, 0x88u, 0xfdu, 0x5fu, 0x44u, 0xc8u, 0x4cu}},
    {0x77db970fu, 0x6276u, 0x48bau, {0xbau, 0x28u, 0x07u, 0x01u, 0x43u, 0xb4u, 0x39u, 0x2cu}},
    {0x05008617u, 0xfbfdu, 0x4051u, {0xa7u, 0x90u, 0x14u, 0x48u, 0x84u, 0xb4u, 0xf6u, 0xa9u}},
}};
// ID3D12Fence, ID3D12Fence1, then what every device child answers for (fence.rs FENCE_IIDS).
constexpr std::array<GUID, 5> kFenceIids = {{
    {0x0a753dcfu, 0xc4d8u, 0x4b91u, {0xadu, 0xf6u, 0xbeu, 0x5au, 0x60u, 0xd9u, 0x5au, 0x76u}},
    {0x433685feu, 0xe22bu, 0x4ca0u, {0xa8u, 0xdbu, 0xb5u, 0xb4u, 0xf4u, 0xddu, 0x0eu, 0x4au}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};

constexpr std::size_t kDeviceSlots = 160u;  // device.rs: Table<160>
constexpr std::size_t kFenceSlots = 24u;    // fence.rs: Table<24>

// The active instance. Guest-facing methods are context-free function pointers.
std::atomic<Impl*> g_impl{nullptr};

}  // namespace

Impl* active() noexcept {
    return g_impl.load(std::memory_order_acquire);
}

// device.rs `is_device`: the device's first interface or a newer level.
bool is_device(const GUID* iid) noexcept {
    return iid != nullptr && (same(*iid, kIidDevice) || is_one_of(iid, kDeviceLevels));
}

std::string guid_text(const GUID* g) {
    if (g == nullptr) {
        return "(null)";
    }
    char buf[40]{};
    (void)std::snprintf(buf, sizeof(buf), "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                        static_cast<unsigned long>(g->Data1), g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2],
                        g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    return std::string{buf};
}

std::string hex32(std::uint32_t v) {
    char buf[16]{};
    (void)std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(v));
    return std::string{buf};
}

void diagnose(const std::string& detail) noexcept {
    try {
        core::CompatibilityDiagnostics::instance().record(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
                                                          core::ErrorCategory::UnsupportedFeature, kSubsystem, detail);
    } catch (...) {
    }
}

}  // namespace detail

bool ConsoleGraphics::Impl::note_locked(std::string line) {
    if (std::find(gaps.begin(), gaps.end(), line) != gaps.end()) {
        return false;
    }
    if (gaps.size() < ConsoleGraphics::kMaxRecordedGaps) {
        gaps.push_back(std::move(line));
    }
    return true;
}

void ConsoleGraphics::Impl::note(const std::string& line) noexcept {
    bool fresh = false;
    try {
        std::lock_guard lk{mu};
        fresh = note_locked(line);
    } catch (...) {
    }
    if (fresh) {
        detail::diagnose(line);
    }
}

namespace detail {

// ---- IUnknown and the object methods (object.rs) --------------------------------------------------

ObjectHeader* header(void* self) noexcept {
    return static_cast<ObjectHeader*>(self);
}

ULONG WINAPI add_ref(void* self) noexcept {
    return header(self)->refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

// object.rs `release`: the count never goes below zero; the object itself lives as long as the guest
// process (the device).
ULONG WINAPI release_kept(void* self) noexcept {
    auto& refs = header(self)->refs;
    std::uint32_t n = refs.load(std::memory_order_relaxed);
    while (n != 0u && !refs.compare_exchange_weak(n, n - 1u, std::memory_order_relaxed)) {
    }
    return n == 0u ? 0u : n - 1u;
}

HRESULT answer(Kind kind, const GUID* iid, void* found, void** out) noexcept {
    if (out == nullptr) {
        return E_POINTER;
    }
    if (found != nullptr) {
        add_ref(found);
        *out = found;
        return S_OK;
    }
    *out = nullptr;
    if (Impl* const im = active(); im != nullptr) {
        try {
            std::string what = "interface " + guid_text(iid) + " not answered";
            if (iid != nullptr && std::any_of(kDxgiDeviceIids.begin(), kDxgiDeviceIids.end(),
                                              [&](const GUID& k) { return same(*iid, k); })) {
                what = "interface " + guid_text(iid) + " (the DXGI device side) not implemented";
            }
            im->note("d3d12_xs " + std::string{kKindNames[kind]} + " QueryInterface: " + what);
        } catch (...) {
        }
    }
    return E_NOINTERFACE;
}

// object.rs `get_private_data`.
HRESULT WINAPI get_private_data(void* self, const GUID* id, UINT* size, void* data) noexcept {
    if (id == nullptr || size == nullptr) {
        return E_INVALIDARG;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    std::lock_guard lk{im->mu};
    const auto it = im->private_data.find({reinterpret_cast<std::uintptr_t>(self), bytes_of(*id)});
    if (it == im->private_data.end()) {
        *size = 0u;
        return kNotFound;
    }
    const auto len = static_cast<UINT>(it->second.size());
    const UINT room = std::exchange(*size, len);
    if (data == nullptr) {
        return S_OK;
    }
    if (room < len) {
        return kMoreData;
    }
    if (len != 0u) {
        std::memcpy(data, it->second.data(), len);
    }
    return S_OK;
}

// object.rs `set_private_data`: null data removes the entry.
HRESULT WINAPI set_private_data(void* self, const GUID* id, UINT size, const void* data) noexcept {
    if (id == nullptr) {
        return E_INVALIDARG;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    try {
        std::lock_guard lk{im->mu};
        const std::pair key{reinterpret_cast<std::uintptr_t>(self), bytes_of(*id)};
        if (data == nullptr) {
            im->private_data.erase(key);
        } else {
            const auto* p = static_cast<const std::uint8_t*>(data);
            im->private_data[key].assign(p, p + size);
        }
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

// object.rs `set_name`: names only reach the log there; nothing to keep here.
HRESULT WINAPI set_name(void* /*self*/, const wchar_t* /*name*/) noexcept {
    return S_OK;
}

// object.rs `release_boxed`: an object's private data goes with it.
void erase_private_data_locked(Impl* im, const void* self) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(self);
    GuidBytes lo{};
    GuidBytes hi{};
    hi.fill(0xffu);
    im->private_data.erase(im->private_data.lower_bound({address, lo}), im->private_data.upper_bound({address, hi}));
}

// ---- slots that are not implemented (object.rs `missing`) -------------------------------------------

void note_missing(Kind kind, std::size_t slot_index) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        return;
    }
    bool fresh = false;
    std::string line;
    try {
        char buf[112]{};
        (void)std::snprintf(buf, sizeof(buf), "d3d12_xs %s method at table offset 0x%zx not implemented",
                            kKindNames[kind].data(), slot_index * 8u);
        line = buf;
        std::lock_guard lk{im->mu};
        ++im->stats.method_gap_calls;
        if (!im->reported[kind].test(slot_index)) {
            im->reported[kind].set(slot_index);
            fresh = im->note_locked(line);
        }
    } catch (...) {
    }
    if (fresh) {
        diagnose(line);
    }
}

namespace {

// ---- the device (device.rs) -----------------------------------------------------------------------

DeviceObject* device_of(Impl* im) noexcept {
    return im != nullptr ? im->device.get() : nullptr;
}

HRESULT WINAPI device_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kDevice, iid, is_device(iid) ? self : nullptr, out);
}

UINT WINAPI device_node_count(void* /*self*/) noexcept {
    return 1u;
}

// Feature query 2 (device.rs `FeatureLevels`).
struct FeatureLevels {
    std::uint32_t count;
    const std::uint32_t* requested;
    std::uint32_t highest;
};
static_assert(sizeof(FeatureLevels) == 24);

// Feature query 0: what an RDNA 2 GPU reports, in the console's layout (one field more than the
// desktop's, index 11) - device.rs `OPTIONS`.
constexpr std::array<std::uint32_t, 16> kOptions = {
    1u,   // double-precision shader operations
    1u,   // output-merger logic operations
    2u,   // minimum precision: 16-bit
    3u,   // tiled resources tier
    3u,   // resource binding tier
    1u,   // stencil reference from pixel shaders
    1u,   // typed UAV loads of more formats
    1u,   // rasterizer-ordered views
    3u,   // conservative rasterization tier
    40u,  // GPU address bits per resource
    0u,   // 64 KiB standard swizzle
    0u,   // console-only field
    0u,   // cross-node sharing tier
    0u,   // cross-adapter row-major textures
    1u,   // viewport and render target index from any stage
    2u,   // resource heap tier
};

// device.rs `check_feature_support`. Format support (3) and multisample quality levels (4) have the
// desktop layout; ReVIctory answers them with a fixed shortcut "until there is a host device" - here
// the host device answers them.
HRESULT WINAPI device_check_feature_support(void* /*self*/, UINT feature, void* data, UINT size) noexcept {
    constexpr UINT kOptionsQuery = 0u, kArchitecture = 1u, kFeatureLevels = 2u, kFormatSupport = 3u, kMultisample = 4u;
    std::size_t expected = 0;
    switch (feature) {
    case kOptionsQuery: expected = sizeof(kOptions); break;
    case kArchitecture: expected = 16u; break;
    case kFeatureLevels: expected = sizeof(FeatureLevels); break;
    case kFormatSupport: expected = 12u; break;
    case kMultisample: expected = 16u; break;
    default:
        if (Impl* const im = active(); im != nullptr) {
            try {
                im->note("d3d12_xs device CheckFeatureSupport: feature " + std::to_string(feature) + " (size " +
                         std::to_string(size) + ") not implemented");
            } catch (...) {
            }
        }
        return E_NOTIMPL;
    }
    if (data == nullptr || size != expected) {
        return E_INVALIDARG;
    }
    switch (feature) {
    case kOptionsQuery:
        std::memcpy(data, kOptions.data(), sizeof(kOptions));
        return S_OK;
    case kArchitecture: {
        auto* a = static_cast<std::uint32_t*>(data);
        if (a[0] != 0u) {
            return E_INVALIDARG;  // one node only
        }
        a[1] = 0u;  // not tile-based
        a[2] = 1u;  // unified memory
        a[3] = 1u;  // cache-coherent
        return S_OK;
    }
    case kFeatureLevels: {
        auto* q = static_cast<FeatureLevels*>(data);
        if (q->requested == nullptr) {
            return E_INVALIDARG;
        }
        bool any = false;
        std::uint32_t best = 0u;
        for (std::uint32_t i = 0; i < q->count; ++i) {
            const std::uint32_t l = q->requested[i];
            if (l <= kHighestFeatureLevel && (!any || l > best)) {
                best = l;
                any = true;
            }
        }
        if (!any) {
            return kUnsupported;
        }
        q->highest = best;
        return S_OK;
    }
    default: {
        Impl* const im = active();
        if (im == nullptr || im->host == nullptr) {
            return E_UNEXPECTED;
        }
        const D3D12_FEATURE host_feature =
            feature == kFormatSupport ? D3D12_FEATURE_FORMAT_SUPPORT : D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS;
        return im->host->CheckFeatureSupport(host_feature, data, size);
    }
    }
}

// Bytes per descriptor by heap type: views, samplers, render targets, depth, and the console's
// unbounded samplers (descriptor.rs `increment`). These are the sizes of the descriptor records
// title code steps through inline; the descriptor increment must keep them.
UINT WINAPI device_increment_size(void* /*self*/, UINT kind) noexcept {
    return kind < kDescriptorSizes.size() ? kDescriptorSizes[kind] : 0u;
}

// device.rs `removed_reason`: the console's device is removed when the host's is.
HRESULT WINAPI device_removed_reason(void* /*self*/) noexcept {
    Impl* const im = active();
    if (im != nullptr && im->host != nullptr) {
        return im->host->GetDeviceRemovedReason();
    }
    return S_OK;
}

}  // namespace

HRESULT WINAPI child_get_device(void* /*self*/, const GUID* iid, void** out) noexcept {
    return answer(kDevice, iid, is_device(iid) ? device_of(active()) : nullptr, out);
}

// ---- the fence (fence.rs) -------------------------------------------------------------------------
//
// ReVIctory's fence is a value in memory that queue signals set at once (its submissions are waited
// for). Here every console fence has a host ID3D12Fence: CPU signals and queue signals go to the host
// fence, and the value title code reads inline (+0x10) follows the host fence's completed value - at
// once for a CPU signal, through the completion thread (console_commands.cpp) for a queue signal, and
// whenever GetCompletedValue or a blocking wait looks at it.

// The guest's own kernel32!SetEvent: the guest's event handles may belong to the runtime's handle
// table, so they are set the way the guest would set them. Caller holds mu.
Impl::SetEventFn guest_set_event_locked(Impl* im) noexcept {
    if (!im->set_event_looked_up) {
        im->set_event_looked_up = true;
        if (im->registry != nullptr) {
            if (auto a = im->registry->resolve("kernel32.dll", "SetEvent"); a.has_value()) {
                im->set_event = reinterpret_cast<Impl::SetEventFn>(a->as_ptr());
            }
        }
    }
    return im->set_event;
}

// fence.rs `set`: moves the fence to `value` and takes the events that waited for it.
std::vector<HANDLE> fence_settle_locked(Impl* im, FenceObject* f, std::uint64_t value) {
    f->value.store(value, std::memory_order_release);
    std::vector<HANDLE> ready;
    if (const auto it = im->waiters.find(f); it != im->waiters.end()) {
        auto& list = it->second;
        for (auto w = list.begin(); w != list.end();) {
            if (w->first <= value) {
                try {
                    ready.push_back(w->second);
                } catch (...) {
                }
                w = list.erase(w);
            } else {
                ++w;
            }
        }
    }
    return ready;
}

namespace {

FenceObject* fence(void* self) noexcept {
    return static_cast<FenceObject*>(self);
}

void set_events(Impl::SetEventFn set_event, const std::vector<HANDLE>& ready) noexcept {
    if (set_event != nullptr) {
        for (HANDLE h : ready) {
            (void)set_event(h);
        }
    }
}

HRESULT WINAPI fence_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kFence, iid, is_one_of(iid, kFenceIids) ? self : nullptr, out);
}

// object.rs `release_boxed`: the last reference frees the fence and its private data. A queue signal
// still in flight keeps the host fence (PendingSignal) until it completes.
ULONG WINAPI fence_release(void* self) noexcept {
    auto& refs = header(self)->refs;
    std::uint32_t n = refs.load(std::memory_order_acquire);
    while (n != 0u && !refs.compare_exchange_weak(n, n - 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
    if (n != 1u) {
        return n == 0u ? 0u : n - 1u;
    }
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        FenceObject* const f = fence(self);
        const auto it = std::find(im->fences.begin(), im->fences.end(), f);
        if (it != im->fences.end()) {
            im->fences.erase(it);
            im->waiters.erase(f);
            for (auto& p : im->pending) {
                if (p.fence == f) {
                    p.fence = nullptr;
                }
            }
            erase_private_data_locked(im, self);
            if (f->host != nullptr) {
                f->host->Release();
            }
            delete f;
        }
    }
    return 0u;
}

// The value of the host fence, now also inline; and the guest events it reached.
UINT64 WINAPI fence_completed(void* self) noexcept {
    FenceObject* const f = fence(self);
    Impl* const im = active();
    if (im == nullptr || f->host == nullptr) {
        return f->value.load(std::memory_order_acquire);
    }
    std::vector<HANDLE> ready;
    Impl::SetEventFn set_event = nullptr;
    UINT64 now = 0;
    {
        std::lock_guard lk{im->mu};
        now = f->host->GetCompletedValue();
        try {
            ready = fence_settle_locked(im, f, now);
        } catch (...) {
        }
        set_event = im->set_event;
    }
    set_events(set_event, ready);
    return now;
}

HRESULT WINAPI fence_set_event_on_completion(void* self, UINT64 value, HANDLE event) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    FenceObject* const f = fence(self);
    if (event == nullptr) {
        // fence.rs: a null event means "block until reached". The host fence gets there through a
        // queue signal or a CPU signal of another thread.
        if (f->host == nullptr) {
            return E_UNEXPECTED;
        }
        const HRESULT hr = f->host->SetEventOnCompletion(value, nullptr);
        if (FAILED(hr)) {
            return hr;
        }
        (void)fence_completed(self);
        return S_OK;
    }
    Impl::SetEventFn set_event = nullptr;
    {
        std::lock_guard lk{im->mu};
        set_event = guest_set_event_locked(im);
        if (exec::Win32ShimContext* const ctx = exec::shim_internal::active_context(); ctx != nullptr) {
            im->shim_context = ctx;
        }
        const std::uint64_t now =
            f->host != nullptr ? f->host->GetCompletedValue() : f->value.load(std::memory_order_acquire);
        if (set_event != nullptr && now < value) {
            try {
                im->waiters[f].emplace_back(value, event);
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
            return S_OK;
        }
    }
    if (set_event == nullptr) {
        im->note("d3d12_xs fence SetEventOnCompletion: the guest's kernel32!SetEvent is not resolvable");
        return E_NOTIMPL;
    }
    (void)set_event(event);
    return S_OK;
}

// fence.rs `signal`: a CPU signal moves the host fence and the console fence at once and sets the
// events that waited for it.
HRESULT WINAPI fence_signal(void* self, UINT64 value) noexcept {
    Impl* const im = active();
    FenceObject* const f = fence(self);
    if (im == nullptr) {
        f->value.store(value, std::memory_order_release);
        return S_OK;
    }
    if (f->host != nullptr) {
        if (const HRESULT hr = f->host->Signal(value); FAILED(hr)) {
            return hr;
        }
    }
    std::vector<HANDLE> ready;
    Impl::SetEventFn set_event = nullptr;
    {
        std::lock_guard lk{im->mu};
        try {
            ready = fence_settle_locked(im, f, value);
        } catch (...) {
        }
        set_event = im->set_event;
    }
    set_events(set_event, ready);
    return S_OK;
}

UINT WINAPI fence_creation_flags(void* self) noexcept {
    return fence(self)->flags;
}

// Console slot 0x60: where the value lives (GPU addresses are CPU addresses).
UINT64 WINAPI fence_gpu_address(void* self) noexcept {
    return reinterpret_cast<UINT64>(&fence(self)->value);
}

// device.rs slot 0x120: CreateFence(initial, flags, iid, out) - object.rs `hand_out`.
HRESULT WINAPI device_create_fence(void* /*self*/, UINT64 initial, UINT flags, const GUID* iid, void** out) noexcept;

// ---- tables ---------------------------------------------------------------------------------------

// device.rs `FUNCTIONS`: IUnknown 3, object methods 4, device methods 76 (0x18-0x290), then what
// ID3D12Device1..8 add (0x298-0x3a0, the console's own among them), then ID3D12Device9..11, whose
// console layout is unknown. Every slot exists so that a call to one not written is recorded.
const std::array<Slot, kDeviceSlots> kDeviceTable = [] {
    auto f = d3d12_object_table<kDevice>(std::make_index_sequence<kDeviceSlots>{});
    f[0] = slot(&device_query_interface);           // 0x00
    f[7] = slot(&device_node_count);                // 0x38 GetNodeCount
    f[8] = slot(&device_create_queue);              // 0x40 CreateCommandQueue (console_commands.cpp)
    f[9] = slot(&device_create_allocator);          // 0x48 CreateCommandAllocator
    f[10] = slot(&device_create_graphics_pipeline); // 0x50 CreateGraphicsPipelineState (console_pipeline.cpp)
    f[11] = slot(&device_create_compute_pipeline);  // 0x58 CreateComputePipelineState
    f[12] = slot(&device_create_list);              // 0x60 CreateCommandList
    f[13] = slot(&device_check_feature_support);    // 0x68 CheckFeatureSupport
    f[14] = slot(&device_create_descriptor_heap);   // 0x70 CreateDescriptorHeap (console_resources.cpp)
    f[15] = slot(&device_increment_size);           // 0x78 GetDescriptorHandleIncrementSize
    f[16] = slot(&device_create_root_signature);    // 0x80 CreateRootSignature (console_pipeline.cpp)
    f[17] = slot(&device_create_cbv);               // 0x88 CreateConstantBufferView
    f[18] = slot(&device_create_srv);               // 0x90 CreateShaderResourceView
    f[19] = slot(&device_create_uav);               // 0x98 CreateUnorderedAccessView
    f[20] = slot(&device_create_rtv);               // 0xa0 CreateRenderTargetView
    f[21] = slot(&device_create_dsv);               // 0xa8 CreateDepthStencilView
    f[22] = slot(&device_create_sampler);           // 0xb0 CreateSampler
    f[23] = slot(&device_copy_descriptors);         // 0xb8 CopyDescriptors
    f[24] = slot(&device_copy_descriptors_simple);  // 0xc0 CopyDescriptorsSimple
    f[25] = slot(&device_allocation_info);          // 0xc8 GetResourceAllocationInfo (console_layout.cpp)
    f[26] = slot(&device_custom_heap_properties);   // 0xd0 GetCustomHeapProperties
    f[27] = slot(&device_create_committed);         // 0xd8 CreateCommittedResource
    f[28] = slot(&device_create_heap);              // 0xe0 CreateHeap
    f[29] = slot(&device_create_placed);            // 0xe8 CreatePlacedResource
    f[36] = slot(&device_create_fence);             // 0x120 CreateFence
    f[37] = slot(&device_removed_reason);           // 0x128 GetDeviceRemovedReason
    f[38] = slot(&device_copyable_footprints);      // 0x130 GetCopyableFootprints
    f[39] = slot(&device_create_query_heap);        // 0x138 CreateQueryHeap (console_query.cpp)
    f[41] = slot(&device_create_command_signature); // 0x148 CreateCommandSignature (console_indirect.cpp)
    f[48] = slot(&device_create_queue_x);           // 0x180 CreateCommandQueueX
    f[70] = slot(&device_create_placed_srv);        // 0x230 placed shader resource view (console_resources.cpp)
    f[71] = slot(&device_create_placed_uav);        // 0x238 placed unordered access view
    f[61] = slot(&device_create_sampler_x);         // 0x1e8 CreateSamplerX (console_resources.cpp)
    f[62] = slot(&device_create_compute_pipeline_x); // 0x1f0 CreateComputePipelineStateX (console_pipeline.cpp)
    f[73] = slot(&device_create_list_x);            // 0x248 CreateCommandListX
    f[74] = slot(&device_register_page_pool);       // 0x250 page pool (console_resources.cpp)
    f[75] = slot(&device_unregister_page_pool);     // 0x258
    f[76] = slot(&device_create_committed);         // 0x260 CreateCommittedResource (device.rs: resource::create_committed)
    f[78] = slot(&device_set_frame_interval);       // 0x270 SetFrameIntervalX (console_frame.cpp)
    f[79] = slot(&device_schedule_frame_event);     // 0x278 ScheduleFrameEventX
    f[80] = slot(&device_wait_frame_event);         // 0x280 WaitFrameEventX
    f[81] = slot(&device_frame_statistics);         // 0x288 GetFrameStatisticsX
    f[86] = slot(&device_create_pipeline_stream);   // 0x2b0 CreatePipelineState (console_pipeline.cpp)
    f[108] = slot(&device_allocation_info2);        // 0x360 GetResourceAllocationInfo2 (console_layout.cpp)
    f[127] = slot(&device_create_committed3);       // 0x3f8 CreateCommittedResource3 (console_resources.cpp)
    f[133] = slot(&device_create_at_address);       // 0x428 resource at a title-mapped address (console_resources.cpp)
    return f;
}();

// fence.rs `FUNCTIONS`: IUnknown 3, object 4, device child 1, fence 3, fence1 1 (2, a console one
// among them).
const std::array<Slot, kFenceSlots> kFenceTable = [] {
    auto f = d3d12_object_table<kFence>(std::make_index_sequence<kFenceSlots>{});
    f[0] = slot(&fence_query_interface);
    f[2] = slot(&fence_release);
    f[7] = slot(&child_get_device);                 // 0x38 GetDevice
    f[8] = slot(&fence_completed);                  // 0x40 GetCompletedValue
    f[9] = slot(&fence_set_event_on_completion);    // 0x48 SetEventOnCompletion
    f[10] = slot(&fence_signal);                    // 0x50 Signal
    f[11] = slot(&fence_creation_flags);            // 0x58 GetCreationFlags
    f[12] = slot(&fence_gpu_address);               // 0x60 (console)
    return f;
}();

HRESULT WINAPI device_create_fence(void* /*self*/, UINT64 initial, UINT flags, const GUID* iid, void** out) noexcept {
    if (!is_one_of(iid, kFenceIids)) {
        return answer(kFence, iid, nullptr, out);
    }
    if (out == nullptr) {
        return S_FALSE;  // asked only whether creation would succeed
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        *out = nullptr;
        return E_UNEXPECTED;
    }
    ComPtr<ID3D12Fence> host_fence;
    if (const HRESULT hr = im->host->CreateFence(initial, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&host_fence)); FAILED(hr)) {
        *out = nullptr;
        return hr;
    }
    auto* f = new (std::nothrow) FenceObject{};
    if (f == nullptr) {
        *out = nullptr;
        return E_OUTOFMEMORY;
    }
    f->object.functions = kFenceTable.data();
    f->object.bits = 0u;
    f->object.refs.store(0u, std::memory_order_relaxed);
    f->value.store(initial, std::memory_order_relaxed);
    f->flags = flags;
    f->host = host_fence.Detach();
    try {
        std::lock_guard lk{im->mu};
        im->fences.push_back(f);
        ++im->stats.fences_created;
    } catch (...) {
        f->host->Release();
        delete f;
        *out = nullptr;
        return E_OUTOFMEMORY;
    }
    return answer(kFence, iid, f, out);
}

// The host device: the first hardware adapter on which D3D12 creates a device. With `debug`, the D3D12
// debug layer is enabled first (process-wide); `debug_on` says whether that worked. `adapter_out`: the
// adapter the device was made on.
HRESULT create_host_device(ComPtr<ID3D12Device>& out, std::string& reason, bool debug, bool& debug_on,
                           ComPtr<IDXGIAdapter1>& adapter_out) noexcept {
    debug_on = false;
    try {
        if (debug) {
            ComPtr<ID3D12Debug> layer;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)))) {
                layer->EnableDebugLayer();
                debug_on = true;
            }
        }
        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            reason = "CreateDXGIFactory1 failed (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
            return hr;
        }
        HRESULT last = DXGI_ERROR_NOT_FOUND;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
                continue;
            }
            hr = D3D12CreateDevice(adapter.Get(), kHostFeatureLevel, IID_PPV_ARGS(&out));
            if (SUCCEEDED(hr)) {
                adapter_out = adapter;
                return S_OK;
            }
            last = hr;
        }
        reason = last == DXGI_ERROR_NOT_FOUND ? std::string{"no hardware adapter"}
                                              : "no hardware adapter creates a D3D12 device (last " +
                                                    hex32(static_cast<std::uint32_t>(last)) + ")";
        return DXGI_ERROR_UNSUPPORTED;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

}  // namespace

}  // namespace detail

using namespace detail;

ConsoleGraphics::ConsoleGraphics(exec::HostImportRegistry* registry, const abi::ConsoleRuntimeConfig& config,
                                 void* exit_requested, abi::GuestProcessServices* process)
    : impl_{std::make_unique<Impl>()} {
    impl_->registry = registry;
    impl_->config = config;
    impl_->exit_requested = exit_requested;
    impl_->process = process;
    detail::make_frame_state(impl_.get());
}

ConsoleGraphics::~ConsoleGraphics() {
    Impl* expected = impl_.get();
    (void)detail::g_impl.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    // Impl's destructor (shut_down) drains the queues, then frees every object the guest still held, the
    // device and the host device.
}

void ConsoleGraphics::shut_down() noexcept {
    impl_->shut_down();
}

abi::ConsolePresentation ConsoleGraphics::presentation() const {
    return detail::frame_observations(impl_.get());
}

void ConsoleGraphics::set_coherency_environment(CoherencyEnvironment environment) {
    std::lock_guard lk{impl_->mu};
    impl_->coherency_environment = std::move(environment);
}

bool ConsoleGraphics::activate() noexcept {
    Impl* expected = nullptr;
    return detail::g_impl.compare_exchange_strong(expected, impl_.get(), std::memory_order_acq_rel) ||
           expected == impl_.get();
}

long ConsoleGraphics::create_device(const void* parameters, const void* iid_ptr, void** out) noexcept {
    Impl* const im = impl_.get();
    const auto* iid = static_cast<const GUID*>(iid_ptr);
    const auto refuse = [&](HRESULT hr, std::string why) -> long {
        try {
            std::lock_guard lk{im->mu};
            ++im->stats.device_create_refused;
            im->refusal = std::move(why);
        } catch (...) {
        }
        if (out != nullptr) {
            *out = nullptr;
        }
        return hr;
    };
    if (parameters == nullptr || iid == nullptr) {
        return refuse(E_INVALIDARG, "null parameters or interface id");
    }
    std::uint32_t version = 0;
    std::memcpy(&version, parameters, sizeof(version));
    if (version != kCheckedVersion) {
        bool first = false;
        {
            std::lock_guard lk{im->mu};
            first = !im->version_reported;
            im->version_reported = true;
        }
        if (first) {
            try {
                diagnose("d3d12_xs.dll!D3D12XboxCreateDevice: interface version " + hex32(version) +
                         "; the device layouts follow version " + hex32(kCheckedVersion));
            } catch (...) {
            }
        }
    }
    if (!is_device(iid)) {
        std::string why;
        try {
            why = "created as an unknown interface " + guid_text(iid);
        } catch (...) {
        }
        return refuse(E_NOINTERFACE, std::move(why));
    }
    if (out == nullptr) {
        return S_FALSE;
    }
    {
        std::lock_guard lk{im->mu};
        if (im->device == nullptr) {
            std::string why;
            bool debug_on = false;
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT hr = create_host_device(im->host, why, im->config.enable_debug_layer, debug_on, adapter);
            if (SUCCEEDED(hr)) {
                frame_host_device_created(im, adapter.Get(), debug_on);
            }
            if (FAILED(hr)) {
                ++im->stats.device_create_refused;
                try {
                    im->refusal = "host D3D12 device: " + why;
                } catch (...) {
                }
                *out = nullptr;
                return hr;
            }
            (void)im->host.As(&im->host1);
            // The adapter's memory, once (GraphicsStats::adapter_memory): no behaviour depends on it.
            D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
            arch.NodeIndex = 0u;
            if (SUCCEEDED(im->host->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)))) {
                im->stats.adapter_memory = arch.CacheCoherentUMA ? kAdapterMemoryCacheCoherentUma
                                           : arch.UMA            ? kAdapterMemoryUma
                                                                 : kAdapterMemoryDiscrete;
            }
            auto dev =std::unique_ptr<DeviceObject>(new (std::nothrow) DeviceObject{});
            if (dev == nullptr) {
                im->host1.Reset();
                im->host.Reset();
                ++im->stats.device_create_refused;
                im->refusal = "out of memory";
                *out = nullptr;
                return E_OUTOFMEMORY;
            }
            dev->object.functions = kDeviceTable.data();
            dev->object.bits = 0u;
            dev->object.refs.store(0u, std::memory_order_relaxed);
            dev->null_constant_buffer = 0u;
            dev->out_of_line[0] = 1u;
            im->device = std::move(dev);
            // The coherency of textures in the title's own memory, with the host device (console_resources.cpp).
            make_title_coherency_locked(im);
        }
        if (same(*iid, kDeviceLevels[8])) {
            im->newer_layouts = true;
        }
        ++im->stats.devices_created;
    }
    return answer(kDevice, iid, im->device.get(), out);
}

GraphicsStats ConsoleGraphics::stats() const {
    std::lock_guard lk{impl_->mu};
    GraphicsStats s = impl_->stats;
    s.coherency = impl_->coherency != nullptr ? impl_->coherency->counters() : impl_->coherency_final;
    return s;
}

std::vector<std::string> ConsoleGraphics::gaps() const {
    std::lock_guard lk{impl_->mu};
    return impl_->gaps;
}

std::string ConsoleGraphics::refusal_reason() const {
    std::lock_guard lk{impl_->mu};
    return impl_->refusal;
}

std::vector<std::string> ConsoleGraphics::shader_paths() const {
    std::lock_guard lk{impl_->mu};
    return impl_->shader_paths;
}

}  // namespace pz::abi::console_gpu
