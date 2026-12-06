// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-058: DXGI factory, adapter, output and swapchain proxies with presentation-boundary frame
// capture.
//
// COM rules implemented (public COM/DXGI documentation):
//  * One object, one IUnknown: every interface level of a proxy (IDXGIFactory..7,
//    IDXGIAdapter..4, IDXGIOutput..6, IDXGISwapChain..4) that the host object supports resolves to
//    the same proxy pointer, so QueryInterface(IID_IUnknown) is stable and reflexive, symmetric and
//    transitive. A level the host object does not support yields E_NOINTERFACE; IUnknown always
//    succeeds (also on a detached shell).
//  * Any other IID is refused with E_NOINTERFACE (never forwarded to the host object, which would
//    hand out an interface with a different identity); the first refusal of each distinct IID is
//    recorded in CompatibilityDiagnostics.
//  * Containment: every adapter and output the guest reaches through a proxy is itself a proxy, one
//    per (parent proxy, host object identity), and GetParent returns the producing proxy (adapter
//    -> factory proxy, output -> adapter proxy, swapchain -> factory proxy). Guest-supplied
//    proxies are unwrapped to their host objects before host calls; foreign objects are passed
//    through unchanged, as on Windows.
//  * Reference counts of proxies are independent of the host object's; a proxy holds one
//    reference per host interface level it uses (and one on its parent proxy) and releases them
//    when it is destroyed or when the guest process exits.
//
// Lock discipline: no bridge lock is held across Present, ExecuteCommandLists, fence waits or
// the frame-capture sink. Concurrent capture on one swapchain is excluded by an atomic flag.

#include "dxgi_internal.hpp"

#include <intrin.h>

#include <algorithm>
#include <new>
#include <utility>

#include "pz/core/checked_math.hpp"

namespace pz::abi {

std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::uint8_t b : bytes) {
        h ^= static_cast<std::uint64_t>(b);
        h *= 1099511628211ULL;
    }
    return h;
}

namespace dxgi_detail {

namespace {

// Bridge-private ID3D12Object private-data GUID tagging command queues seen by swapchain creation
// (value: attachment generation << 32 | ordinal). {6A3C1F52-9D4B-4E07-8B2A-51C0E7D94F18}
constexpr GUID kQueueTagGuid = {0x6a3c1f52, 0x9d4b, 0x4e07, {0x8b, 0x2a, 0x51, 0xc0, 0xe7, 0xd9, 0x4f, 0x18}};

template <typename T>
void safe_release(T*& p) noexcept {
    if (p != nullptr) {
        p->Release();
        p = nullptr;
    }
}

[[nodiscard]] bool capture_format_supported(DXGI_FORMAT f) noexcept {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] std::uint8_t unorm10_to_8(std::uint32_t v) noexcept {
    return static_cast<std::uint8_t>((v * 255u + 511u) / 1023u);
}

// Converts one mapped subresource (row pitch `pitch`) to tightly packed RGBA8.
void convert_rows(DXGI_FORMAT f, const std::uint8_t* src, std::uint64_t pitch, std::uint32_t width,
                  std::uint32_t height, std::uint8_t* dst) noexcept {
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint8_t* row = src + static_cast<std::uint64_t>(y) * pitch;
        std::uint8_t* out = dst + static_cast<std::uint64_t>(y) * width * 4u;
        switch (f) {
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                for (std::uint32_t x = 0; x < width * 4u; ++x) {
                    out[x] = row[x];
                }
                break;
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                for (std::uint32_t x = 0; x < width; ++x) {
                    out[x * 4u + 0u] = row[x * 4u + 2u];
                    out[x * 4u + 1u] = row[x * 4u + 1u];
                    out[x * 4u + 2u] = row[x * 4u + 0u];
                    out[x * 4u + 3u] = row[x * 4u + 3u];
                }
                break;
            case DXGI_FORMAT_R10G10B10A2_UNORM:
                for (std::uint32_t x = 0; x < width; ++x) {
                    const std::uint32_t v = static_cast<std::uint32_t>(row[x * 4u + 0u]) |
                                            (static_cast<std::uint32_t>(row[x * 4u + 1u]) << 8u) |
                                            (static_cast<std::uint32_t>(row[x * 4u + 2u]) << 16u) |
                                            (static_cast<std::uint32_t>(row[x * 4u + 3u]) << 24u);
                    out[x * 4u + 0u] = unorm10_to_8(v & 0x3FFu);
                    out[x * 4u + 1u] = unorm10_to_8((v >> 10u) & 0x3FFu);
                    out[x * 4u + 2u] = unorm10_to_8((v >> 20u) & 0x3FFu);
                    out[x * 4u + 3u] = static_cast<std::uint8_t>((v >> 30u) * 85u);
                }
                break;
            default:
                break;
        }
    }
}

// ------------------------------------------------------------------------------------------------
// Shared proxy base: reference count, registration and identity.
// ------------------------------------------------------------------------------------------------

// A proxy's reference to its bridge state. Every access loads it atomically and pins it for the
// full expression, so ProxyBase::rehome() (bridge destruction re-homes detached shells to the inert
// state) never frees a state under a call in flight on another thread (e.g. a stranded guest
// thread): that call finishes with the state it loaded, a later call sees the inert state.
class StateRef {
public:
    explicit StateRef(std::shared_ptr<BridgeState> st) noexcept : p_(std::move(st)) {}
    StateRef(const StateRef&) = delete;
    StateRef& operator=(const StateRef&) = delete;

    struct Pin {
        std::shared_ptr<BridgeState> p;
        BridgeState* operator->() const noexcept { return p.get(); }
        operator BridgeState&() const noexcept { return *p; }  // NOLINT(google-explicit-constructor)
    };
    [[nodiscard]] Pin operator->() const noexcept { return Pin{p_.load(std::memory_order_acquire)}; }
    [[nodiscard]] Pin operator*() const noexcept { return Pin{p_.load(std::memory_order_acquire)}; }
    // For passing on to newly created proxies (adapters/outputs/swapchains).
    operator std::shared_ptr<BridgeState>() const noexcept {  // NOLINT(google-explicit-constructor)
        return p_.load(std::memory_order_acquire);
    }
    void store(std::shared_ptr<BridgeState> st) noexcept { p_.store(std::move(st), std::memory_order_release); }

private:
    std::atomic<std::shared_ptr<BridgeState>> p_;
};

template <typename Iface, ProxyKind K>
class ProxyImpl : public Iface, public ProxyBase {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) {
            st_->on_proxy_final_release(this);
            detach_host();
            delete this;
        }
        return r;
    }

    void retain() noexcept override { AddRef(); }
    void drop() noexcept override { Release(); }
    [[nodiscard]] bool try_retain() noexcept override {
        ULONG c = refs_.load(std::memory_order_relaxed);
        while (c != 0u) {
            if (refs_.compare_exchange_weak(c, c + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }
    [[nodiscard]] ProxyKind kind() const noexcept override { return K; }
    [[nodiscard]] IUnknown* com_identity() noexcept override { return static_cast<Iface*>(this); }
    void rehome(std::shared_ptr<BridgeState> st) noexcept override { st_.store(std::move(st)); }

protected:
    explicit ProxyImpl(std::shared_ptr<BridgeState> st) noexcept : st_(std::move(st)) {}
    ~ProxyImpl() override = default;

    // QueryInterface helper: `level` is the interface level matching riid (-1 = not a level of this
    // proxy). Levels the host object supports are recorded in levels_ at construction, so identity
    // survives detachment.
    HRESULT query_level(int level, REFIID riid, void** ppv, std::string_view kind_name) noexcept {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (level < 0) {
            return st_->refuse_iid(riid, kind_name);
        }
        if ((levels_ & (1u << static_cast<unsigned>(level))) == 0u) {
            return E_NOINTERFACE;  // Interface level the host object does not implement.
        }
        *ppv = static_cast<Iface*>(this);
        AddRef();
        return S_OK;
    }

    StateRef st_;
    std::uint32_t levels_{0};  // Bit n: interface level n is implemented by the host object.

private:
    std::atomic<ULONG> refs_{1u};
};

template <typename T>
[[nodiscard]] std::uint32_t level_bit(IUnknown* host, T** slot, unsigned bit) noexcept {
    if (SUCCEEDED(host->QueryInterface(__uuidof(T), reinterpret_cast<void**>(slot))) && *slot != nullptr) {
        return 1u << bit;
    }
    *slot = nullptr;
    return 0u;
}

// Wraps a host adapter/output (`host`: any interface of it; not consumed) in the identity-unique
// proxy for (parent, host identity) and returns its `riid` interface in *out.
template <typename Proxy>
HRESULT wrap_host(const std::shared_ptr<BridgeState>& st, IUnknown* parent, IUnknown* host, REFIID riid,
                  void** out) noexcept {
    *out = nullptr;
    IUnknown* ident = nullptr;
    if (FAILED(host->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&ident))) || ident == nullptr) {
        return E_NOINTERFACE;
    }
    ProxyBase* proxy = st->find_wrapper(parent, ident);
    if (proxy == nullptr) {
        auto* fresh = new (std::nothrow) Proxy(st, parent, host);
        if (fresh == nullptr) {
            ident->Release();
            return E_OUTOFMEMORY;
        }
        if (!fresh->valid()) {
            fresh->Release();  // Never registered: plain destruction.
            ident->Release();
            return E_NOINTERFACE;
        }
        ProxyBase* existing = nullptr;
        switch (st->register_proxy(fresh, parent, ident, &existing)) {
            case BridgeState::RegisterResult::Registered:
                proxy = fresh;
                Proxy::count_created(*st);
                break;
            case BridgeState::RegisterResult::Existing:
                fresh->Release();  // Lost a creation race: use the proxy registered first.
                proxy = existing;
                break;
            case BridgeState::RegisterResult::Limit:
                fresh->Release();
                ident->Release();
                st->proxy_limit_rejections.fetch_add(1u, std::memory_order_relaxed);
                diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::OutOfBounds,
                     kSubsystemDxgi, Proxy::kLimitText);
                return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
            case BridgeState::RegisterResult::OutOfMemory:
            default:
                fresh->Release();
                ident->Release();
                return E_OUTOFMEMORY;
        }
    }
    ident->Release();  // The proxy keeps the host object (and so the key) alive.
    const HRESULT hr = proxy->com_identity()->QueryInterface(riid, out);
    proxy->drop();
    return hr;
}

// Host argument for a guest-supplied typed DXGI object (see unwrap_arg); a proxy of another type
// than T is refused with DXGI_ERROR_INVALID_CALL instead of handing the host a mistyped pointer.
// *release tells whether *host holds a reference the caller must release (true for unwrapped
// proxies; foreign objects are passed through without being called).
template <typename T>
HRESULT unwrap_typed(BridgeState& st, T* guest, T** host, bool* release) noexcept {
    *host = nullptr;
    *release = false;
    if (guest == nullptr) {
        return S_OK;
    }
    bool was_proxy = false;
    IUnknown* h = st.host_of(guest, &was_proxy);
    if (!was_proxy) {
        *host = guest;
        return S_OK;
    }
    if (h == nullptr) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    const HRESULT hr = h->QueryInterface(__uuidof(T), reinterpret_cast<void**>(host));
    h->Release();
    if (FAILED(hr) || *host == nullptr) {
        *host = nullptr;
        return DXGI_ERROR_INVALID_CALL;
    }
    *release = true;
    return S_OK;
}

template <typename T>
void release_unwrapped(T*& host, bool release) noexcept {
    if (release && host != nullptr) {
        host->Release();
    }
    host = nullptr;
}

// ------------------------------------------------------------------------------------------------
// Output proxy
// ------------------------------------------------------------------------------------------------

class OutputProxy final : public ProxyImpl<IDXGIOutput6, ProxyKind::Output> {
public:
    static constexpr std::string_view kLimitText = "DXGI output proxy refused: max_output_proxies reached";
    static void count_created(BridgeState& s) noexcept {
        s.output_proxies_created.fetch_add(1u, std::memory_order_relaxed);
    }

    OutputProxy(std::shared_ptr<BridgeState> st, IUnknown* parent_adapter, IUnknown* host) noexcept
        : ProxyImpl(std::move(st)), parent_(parent_adapter) {
        parent_->AddRef();
        levels_ = level_bit(host, &o0_, 0u) | level_bit(host, &o1_, 1u) | level_bit(host, &o2_, 2u) |
                  level_bit(host, &o3_, 3u) | level_bit(host, &o4_, 4u) | level_bit(host, &o5_, 5u) |
                  level_bit(host, &o6_, 6u);
    }
    OutputProxy(const OutputProxy&) = delete;
    OutputProxy& operator=(const OutputProxy&) = delete;

    [[nodiscard]] bool valid() const noexcept { return o0_ != nullptr; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        int level = -1;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIOutput)) {
            level = 0;
        } else if (riid == __uuidof(IDXGIOutput1)) {
            level = 1;
        } else if (riid == __uuidof(IDXGIOutput2)) {
            level = 2;
        } else if (riid == __uuidof(IDXGIOutput3)) {
            level = 3;
        } else if (riid == __uuidof(IDXGIOutput4)) {
            level = 4;
        } else if (riid == __uuidof(IDXGIOutput5)) {
            level = 5;
        } else if (riid == __uuidof(IDXGIOutput6)) {
            level = 6;
        }
        return query_level(level, riid, ppv, "output");
    }

    // --- IDXGIObject -----------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override {
        return o0_ ? o0_->SetPrivateData(n, s, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override {
        return o0_ ? o0_->SetPrivateDataInterface(n, u) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override {
        return o0_ ? o0_->GetPrivateData(n, s, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** pp) override {
        if (pp == nullptr) return E_POINTER;
        *pp = nullptr;
        return parent_ ? parent_->QueryInterface(riid, pp) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGIOutput -----------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC* d) override {
        return o0_ ? o0_->GetDesc(d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetDisplayModeList(DXGI_FORMAT f, UINT flags, UINT* n, DXGI_MODE_DESC* d) override {
        return o0_ ? o0_->GetDisplayModeList(f, flags, n, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE FindClosestMatchingMode(const DXGI_MODE_DESC* m, DXGI_MODE_DESC* c,
                                                      IUnknown* dev) override {
        return o0_ ? o0_->FindClosestMatchingMode(m, c, dev) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE WaitForVBlank() override { return o0_ ? o0_->WaitForVBlank() : DXGI_ERROR_DEVICE_REMOVED; }
    HRESULT STDMETHODCALLTYPE TakeOwnership(IUnknown* dev, BOOL exclusive) override {
        if (o0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (st_->headless()) {
            return refuse("IDXGIOutput::TakeOwnership refused: display ownership is unavailable in headless mode",
                          DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
        }
        return o0_->TakeOwnership(dev, exclusive);
    }
    void STDMETHODCALLTYPE ReleaseOwnership() override {
        if (o0_ != nullptr) o0_->ReleaseOwnership();
    }
    HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES* c) override {
        return o0_ ? o0_->GetGammaControlCapabilities(c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetGammaControl(const DXGI_GAMMA_CONTROL* g) override {
        if (o0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (st_->headless()) {
            return refuse("IDXGIOutput::SetGammaControl refused: display gamma is unavailable in headless mode",
                          DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
        }
        return o0_->SetGammaControl(g);
    }
    HRESULT STDMETHODCALLTYPE GetGammaControl(DXGI_GAMMA_CONTROL* g) override {
        return o0_ ? o0_->GetGammaControl(g) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetDisplaySurface(IDXGISurface* s) override {
        if (o0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (st_->headless()) {
            return refuse("IDXGIOutput::SetDisplaySurface refused: scan-out is unavailable in headless mode",
                          DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
        }
        return o0_->SetDisplaySurface(s);
    }
    HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData(IDXGISurface*) override {
        if (o0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        return refuse("IDXGIOutput::GetDisplaySurfaceData refused: reading host display contents is not permitted",
                      DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override {
        return o0_ ? o0_->GetFrameStatistics(s) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGIOutput1 ----------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE GetDisplayModeList1(DXGI_FORMAT f, UINT flags, UINT* n, DXGI_MODE_DESC1* d) override {
        return o1_ ? o1_->GetDisplayModeList1(f, flags, n, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE FindClosestMatchingMode1(const DXGI_MODE_DESC1* m, DXGI_MODE_DESC1* c,
                                                       IUnknown* dev) override {
        return o1_ ? o1_->FindClosestMatchingMode1(m, c, dev) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData1(IDXGIResource*) override {
        if (o1_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        return refuse("IDXGIOutput1::GetDisplaySurfaceData1 refused: reading host display contents is not permitted",
                      DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
    }
    HRESULT STDMETHODCALLTYPE DuplicateOutput(IUnknown*, IDXGIOutputDuplication** dup) override {
        if (dup != nullptr) *dup = nullptr;
        if (o1_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        return refuse("IDXGIOutput1::DuplicateOutput refused: host desktop duplication is not permitted",
                      E_ACCESSDENIED);
    }
    // --- IDXGIOutput2..6 -------------------------------------------------------------------------
    BOOL STDMETHODCALLTYPE SupportsOverlays() override { return o2_ ? o2_->SupportsOverlays() : FALSE; }
    HRESULT STDMETHODCALLTYPE CheckOverlaySupport(DXGI_FORMAT f, IUnknown* dev, UINT* flags) override {
        return o3_ ? o3_->CheckOverlaySupport(f, dev, flags) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE CheckOverlayColorSpaceSupport(DXGI_FORMAT f, DXGI_COLOR_SPACE_TYPE c, IUnknown* dev,
                                                            UINT* flags) override {
        return o4_ ? o4_->CheckOverlayColorSpaceSupport(f, c, dev, flags) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE DuplicateOutput1(IUnknown*, UINT, UINT, const DXGI_FORMAT*,
                                               IDXGIOutputDuplication** dup) override {
        if (dup != nullptr) *dup = nullptr;
        if (o5_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        return refuse("IDXGIOutput5::DuplicateOutput1 refused: host desktop duplication is not permitted",
                      E_ACCESSDENIED);
    }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_OUTPUT_DESC1* d) override {
        return o6_ ? o6_->GetDesc1(d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE CheckHardwareCompositionSupport(UINT* flags) override {
        return o6_ ? o6_->CheckHardwareCompositionSupport(flags) : DXGI_ERROR_DEVICE_REMOVED;
    }

    // --- ProxyBase -------------------------------------------------------------------------------
    [[nodiscard]] IUnknown* host_object() noexcept override {
        if (o0_ == nullptr) return nullptr;
        o0_->AddRef();
        return o0_;
    }
    void detach_host() noexcept override {
        safe_release(o6_);
        safe_release(o5_);
        safe_release(o4_);
        safe_release(o3_);
        safe_release(o2_);
        safe_release(o1_);
        safe_release(o0_);
        safe_release(parent_);
    }

private:
    ~OutputProxy() override = default;

    HRESULT refuse(std::string_view why, HRESULT hr) noexcept {
        st_->output_calls_refused.fetch_add(1u, std::memory_order_relaxed);
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::PermissionDenied,
             kSubsystemDxgi, why);
        return hr;
    }

    IUnknown* parent_{nullptr};  // Adapter proxy.
    IDXGIOutput* o0_{nullptr};
    IDXGIOutput1* o1_{nullptr};
    IDXGIOutput2* o2_{nullptr};
    IDXGIOutput3* o3_{nullptr};
    IDXGIOutput4* o4_{nullptr};
    IDXGIOutput5* o5_{nullptr};
    IDXGIOutput6* o6_{nullptr};
};

// ------------------------------------------------------------------------------------------------
// Adapter proxy
// ------------------------------------------------------------------------------------------------

class AdapterProxy final : public ProxyImpl<IDXGIAdapter4, ProxyKind::Adapter> {
public:
    static constexpr std::string_view kLimitText = "DXGI adapter proxy refused: max_adapter_proxies reached";
    static void count_created(BridgeState& s) noexcept {
        s.adapter_proxies_created.fetch_add(1u, std::memory_order_relaxed);
    }

    AdapterProxy(std::shared_ptr<BridgeState> st, IUnknown* parent_factory, IUnknown* host) noexcept
        : ProxyImpl(std::move(st)), parent_(parent_factory) {
        parent_->AddRef();
        levels_ = level_bit(host, &a0_, 0u) | level_bit(host, &a1_, 1u) | level_bit(host, &a2_, 2u) |
                  level_bit(host, &a3_, 3u) | level_bit(host, &a4_, 4u);
    }
    AdapterProxy(const AdapterProxy&) = delete;
    AdapterProxy& operator=(const AdapterProxy&) = delete;

    [[nodiscard]] bool valid() const noexcept { return a0_ != nullptr; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        int level = -1;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIAdapter)) {
            level = 0;
        } else if (riid == __uuidof(IDXGIAdapter1)) {
            level = 1;
        } else if (riid == __uuidof(IDXGIAdapter2)) {
            level = 2;
        } else if (riid == __uuidof(IDXGIAdapter3)) {
            level = 3;
        } else if (riid == __uuidof(IDXGIAdapter4)) {
            level = 4;
        }
        return query_level(level, riid, ppv, "adapter");
    }

    // --- IDXGIObject -----------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override {
        return a0_ ? a0_->SetPrivateData(n, s, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override {
        return a0_ ? a0_->SetPrivateDataInterface(n, u) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override {
        return a0_ ? a0_->GetPrivateData(n, s, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** pp) override {
        if (pp == nullptr) return E_POINTER;
        *pp = nullptr;
        return parent_ ? parent_->QueryInterface(riid, pp) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGIAdapter ----------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE EnumOutputs(UINT index, IDXGIOutput** pp) override {
        if (a0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (pp == nullptr) return a0_->EnumOutputs(index, nullptr);
        *pp = nullptr;
        IDXGIOutput* host = nullptr;
        const HRESULT hr = a0_->EnumOutputs(index, &host);
        if (FAILED(hr) || host == nullptr) {
            safe_release(host);
            return hr;
        }
        const HRESULT wr = wrap_host<OutputProxy>(st_, com_identity(), host, __uuidof(IDXGIOutput),
                                                  reinterpret_cast<void**>(pp));
        host->Release();
        return SUCCEEDED(wr) ? hr : wr;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_ADAPTER_DESC* d) override {
        return a0_ ? a0_->GetDesc(d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE CheckInterfaceSupport(REFGUID name, LARGE_INTEGER* umd) override {
        return a0_ ? a0_->CheckInterfaceSupport(name, umd) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGIAdapter1..4 ------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_ADAPTER_DESC1* d) override {
        return a1_ ? a1_->GetDesc1(d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetDesc2(DXGI_ADAPTER_DESC2* d) override {
        return a2_ ? a2_->GetDesc2(d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE RegisterHardwareContentProtectionTeardownStatusEvent(HANDLE e, DWORD* c) override {
        return a3_ ? a3_->RegisterHardwareContentProtectionTeardownStatusEvent(e, c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    void STDMETHODCALLTYPE UnregisterHardwareContentProtectionTeardownStatus(DWORD c) override {
        if (a3_ != nullptr) a3_->UnregisterHardwareContentProtectionTeardownStatus(c);
    }
    HRESULT STDMETHODCALLTYPE QueryVideoMemoryInfo(UINT node, DXGI_MEMORY_SEGMENT_GROUP g,
                                                   DXGI_QUERY_VIDEO_MEMORY_INFO* info) override {
        return a3_ ? a3_->QueryVideoMemoryInfo(node, g, info) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetVideoMemoryReservation(UINT node, DXGI_MEMORY_SEGMENT_GROUP g, UINT64 r) override {
        return a3_ ? a3_->SetVideoMemoryReservation(node, g, r) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE RegisterVideoMemoryBudgetChangeNotificationEvent(HANDLE e, DWORD* c) override {
        return a3_ ? a3_->RegisterVideoMemoryBudgetChangeNotificationEvent(e, c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    void STDMETHODCALLTYPE UnregisterVideoMemoryBudgetChangeNotification(DWORD c) override {
        if (a3_ != nullptr) a3_->UnregisterVideoMemoryBudgetChangeNotification(c);
    }
    HRESULT STDMETHODCALLTYPE GetDesc3(DXGI_ADAPTER_DESC3* d) override {
        return a4_ ? a4_->GetDesc3(d) : DXGI_ERROR_DEVICE_REMOVED;
    }

    // --- ProxyBase -------------------------------------------------------------------------------
    [[nodiscard]] IUnknown* host_object() noexcept override {
        if (a0_ == nullptr) return nullptr;
        a0_->AddRef();
        return a0_;
    }
    void detach_host() noexcept override {
        safe_release(a4_);
        safe_release(a3_);
        safe_release(a2_);
        safe_release(a1_);
        safe_release(a0_);
        safe_release(parent_);
    }

private:
    ~AdapterProxy() override = default;

    IUnknown* parent_{nullptr};  // Factory proxy.
    IDXGIAdapter* a0_{nullptr};
    IDXGIAdapter1* a1_{nullptr};
    IDXGIAdapter2* a2_{nullptr};
    IDXGIAdapter3* a3_{nullptr};
    IDXGIAdapter4* a4_{nullptr};
};

// ------------------------------------------------------------------------------------------------
// Swapchain proxy
// ------------------------------------------------------------------------------------------------

class SwapchainProxy final : public ProxyImpl<IDXGISwapChain4, ProxyKind::Swapchain> {
public:
    SwapchainProxy(std::shared_ptr<BridgeState> st, IUnknown* parent_factory, IDXGISwapChain* host,
                   ID3D12CommandQueue* queue, std::uint32_t id, BridgeState::SwapchainRecord* record) noexcept
        : ProxyImpl(std::move(st)), parent_(parent_factory), id_(id), record_(record) {
        parent_->AddRef();
        queue_ = queue;
        queue_->AddRef();
        levels_ = level_bit(host, &sc0_, 0u) | level_bit(host, &sc1_, 1u) | level_bit(host, &sc2_, 2u) |
                  level_bit(host, &sc3_, 3u) | level_bit(host, &sc4_, 4u);
        DXGI_SWAP_CHAIN_DESC d{};
        if (sc0_ != nullptr && SUCCEEDED(sc0_->GetDesc(&d))) {
            swap_flags_ = d.Flags;  // the guest's creation flags (ALLOW_TEARING decides the tearing present)
        }
    }

    SwapchainProxy(const SwapchainProxy&) = delete;
    SwapchainProxy& operator=(const SwapchainProxy&) = delete;

    // --- IUnknown --------------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        int level = -1;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
            riid == __uuidof(IDXGISwapChain)) {
            level = 0;
        } else if (riid == __uuidof(IDXGISwapChain1)) {
            level = 1;
        } else if (riid == __uuidof(IDXGISwapChain2)) {
            level = 2;
        } else if (riid == __uuidof(IDXGISwapChain3)) {
            level = 3;
        } else if (riid == __uuidof(IDXGISwapChain4)) {
            level = 4;
        }
        return query_level(level, riid, ppv, "swapchain");
    }

    // --- IDXGIObject -----------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override {
        return sc0_ ? sc0_->SetPrivateData(n, s, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override {
        return sc0_ ? sc0_->SetPrivateDataInterface(n, u) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override {
        return sc0_ ? sc0_->GetPrivateData(n, s, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** pp) override {
        if (pp == nullptr) return E_POINTER;
        *pp = nullptr;
        return parent_ ? parent_->QueryInterface(riid, pp) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGIDeviceSubObject --------------------------------------------------------------------
    // Returns the host D3D12 command queue (D3D12 objects have no route back to a DXGI factory).
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** pp) override {
        return sc0_ ? sc0_->GetDevice(riid, pp) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGISwapChain --------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override {
        if (sc0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if ((flags & DXGI_PRESENT_TEST) != 0u) {
            return sc0_->Present(sync, flags);
        }
        return observed_present(sync, flags, [&](UINT s, UINT f) { return sc0_->Present(s, f); });
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT b, REFIID riid, void** pp) override {
        if (sc0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        const HRESULT hr = sc0_->GetBuffer(b, riid, pp);
        if (SUCCEEDED(hr) && pp != nullptr && *pp != nullptr) {
            st_->track_root(RootKind::SwapchainBuffer, static_cast<IUnknown*>(*pp));  // V3B-17
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override {
        if (sc0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (fullscreen != FALSE && st_->headless()) {
            st_->fullscreen_refusals.fetch_add(1u, std::memory_order_relaxed);
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
                 kSubsystemDxgi, "SetFullscreenState(TRUE) refused: exclusive fullscreen is unavailable in headless mode");
            return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        }
        IDXGIOutput* host_target = nullptr;
        bool release = false;
        if (const HRESULT ur = unwrap_typed(*st_, target, &host_target, &release); FAILED(ur)) {
            return ur;
        }
        // A fullscreen transition can call the guest's window procedure synchronously: the
        // unwrapped reference is held in the bridge, not only in this frame (ADR-055).
        const std::uintptr_t marker = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
        if (release && !st_->hold_ref(host_target, marker)) {
            return E_OUTOFMEMORY;
        }
        const HRESULT hr = sc0_->SetFullscreenState(fullscreen, host_target);
        if (release) {
            (void)st_->drop_ref(host_target, marker);
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* f, IDXGIOutput** t) override {
        if (sc0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (t == nullptr) return sc0_->GetFullscreenState(f, nullptr);
        *t = nullptr;
        IDXGIOutput* host = nullptr;
        const HRESULT hr = sc0_->GetFullscreenState(f, &host);
        return adopt_output(hr, host, t);
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override {
        return sc0_ ? sc0_->GetDesc(d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags) override {
        // Capture holds no back-buffer reference between presents, and a capture in flight on
        // another thread is waited for, so the host sees exactly the app's references.
        if (sc0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        begin_resize();
        release_present_hook();
        const HRESULT hr = sc0_->ResizeBuffers(n, w, h, f, flags);
        resizing_.store(false, std::memory_order_seq_cst);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* p) override {
        return sc0_ ? sc0_->ResizeTarget(p) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** o) override {
        if (sc0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (o == nullptr) return sc0_->GetContainingOutput(nullptr);
        *o = nullptr;
        IDXGIOutput* host = nullptr;
        const HRESULT hr = sc0_->GetContainingOutput(&host);
        return adopt_output(hr, host, o);
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override {
        return sc0_ ? sc0_->GetFrameStatistics(s) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* c) override {
        return sc0_ ? sc0_->GetLastPresentCount(c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGISwapChain1 -------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* d) override {
        return sc1_ ? sc1_->GetDesc1(d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* d) override {
        return sc1_ ? sc1_->GetFullscreenDesc(d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* h) override { return sc1_ ? sc1_->GetHwnd(h) : DXGI_ERROR_DEVICE_REMOVED; }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void** pp) override {
        return sc1_ ? sc1_->GetCoreWindow(riid, pp) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params) override {
        if (sc1_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if ((flags & DXGI_PRESENT_TEST) != 0u) {
            return sc1_->Present1(sync, flags, params);
        }
        return observed_present(sync, flags, [&](UINT s, UINT f) { return sc1_->Present1(s, f, params); });
    }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return sc1_ ? sc1_->IsTemporaryMonoSupported() : FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** o) override {
        if (sc1_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (o == nullptr) return sc1_->GetRestrictToOutput(nullptr);
        *o = nullptr;
        IDXGIOutput* host = nullptr;
        const HRESULT hr = sc1_->GetRestrictToOutput(&host);
        return adopt_output(hr, host, o);
    }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* c) override {
        return sc1_ ? sc1_->SetBackgroundColor(c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* c) override {
        return sc1_ ? sc1_->GetBackgroundColor(c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION r) override {
        return sc1_ ? sc1_->SetRotation(r) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* r) override {
        return sc1_ ? sc1_->GetRotation(r) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGISwapChain2 -------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override {
        return sc2_ ? sc2_->SetSourceSize(w, h) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* w, UINT* h) override {
        return sc2_ ? sc2_->GetSourceSize(w, h) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT l) override {
        return sc2_ ? sc2_->SetMaximumFrameLatency(l) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* l) override {
        return sc2_ ? sc2_->GetMaximumFrameLatency(l) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
        return sc2_ ? sc2_->GetFrameLatencyWaitableObject() : nullptr;
    }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* m) override {
        return sc2_ ? sc2_->SetMatrixTransform(m) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* m) override {
        return sc2_ ? sc2_->GetMatrixTransform(m) : DXGI_ERROR_DEVICE_REMOVED;
    }
    // --- IDXGISwapChain3 -------------------------------------------------------------------------
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return sc3_ ? sc3_->GetCurrentBackBufferIndex() : 0u; }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE c, UINT* s) override {
        return sc3_ ? sc3_->CheckColorSpaceSupport(c, s) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE c) override {
        return sc3_ ? sc3_->SetColorSpace1(c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT* masks,
                                             IUnknown* const* queues) override {
        if (sc3_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        begin_resize();
        release_present_hook();
        const HRESULT hr = sc3_->ResizeBuffers1(n, w, h, f, flags, masks, queues);
        resizing_.store(false, std::memory_order_seq_cst);
        return hr;
    }
    // --- IDXGISwapChain4 -------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE t, UINT s, void* m) override {
        return sc4_ ? sc4_->SetHDRMetaData(t, s, m) : DXGI_ERROR_DEVICE_REMOVED;
    }

    // --- ProxyBase -------------------------------------------------------------------------------
    [[nodiscard]] IUnknown* host_object() noexcept override {
        if (sc0_ == nullptr) return nullptr;
        sc0_->AddRef();
        return sc0_;
    }
    [[nodiscard]] ID3D12CommandQueue* host_queue() noexcept override {
        if (queue_ == nullptr) return nullptr;
        queue_->AddRef();
        return queue_;
    }
    void detach_host() noexcept override {
        release_present_hook();
        release_capture_resources();
        safe_release(sc4_);
        safe_release(sc3_);
        safe_release(sc2_);
        safe_release(sc1_);
        safe_release(sc0_);
        safe_release(queue_);
        safe_release(parent_);
        record_ = nullptr;
    }

private:
    ~SwapchainProxy() override = default;

    // Wraps a host output returned by the swapchain (consumes `host`): its adapter becomes the
    // adapter proxy under this swapchain's factory proxy, and the output an output proxy under it.
    HRESULT adopt_output(HRESULT hr, IDXGIOutput* host, IDXGIOutput** out) noexcept {
        if (FAILED(hr) || host == nullptr) {
            safe_release(host);
            return hr;
        }
        IDXGIAdapter* host_adapter = nullptr;
        if (FAILED(host->GetParent(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(&host_adapter))) ||
            host_adapter == nullptr) {
            safe_release(host_adapter);
            host->Release();
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
                 kSubsystemDxgi, "swapchain output withheld: its adapter could not be determined");
            return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        }
        IUnknown* adapter_proxy = nullptr;
        HRESULT wr = wrap_host<AdapterProxy>(st_, parent_, host_adapter, __uuidof(IUnknown),
                                             reinterpret_cast<void**>(&adapter_proxy));
        host_adapter->Release();
        if (SUCCEEDED(wr)) {
            wr = wrap_host<OutputProxy>(st_, adapter_proxy, host, __uuidof(IDXGIOutput), reinterpret_cast<void**>(out));
            adapter_proxy->Release();
        }
        host->Release();
        return SUCCEEDED(wr) ? hr : wr;
    }

    // Blocks new captures and waits (no lock held) until a capture on another thread released its
    // back-buffer reference: at most the GPU copy, bounded by gpu_wait_timeout_ms. The flag is a
    // bool, not a counter: a ResizeBuffers abandoned by the exit path leaves it set only until the
    // next ResizeBuffers on this swapchain (captures meanwhile are skipped and diagnosed).
    void begin_resize() noexcept {
        resizing_.store(true, std::memory_order_seq_cst);
        const ULONGLONG deadline = GetTickCount64() + st_->cfg.capture.gpu_wait_timeout_ms + 100u;
        while (bb_held_.load(std::memory_order_seq_cst) && GetTickCount64() < deadline) {
            Sleep(1);
        }
    }

    // graphics.vsync (DxgiBridgeConfig::vsync) applied to the guest's own sync interval and flags;
    // false (and nothing touched) when it is not configured. The rules of DXGI are kept:
    // DXGI_PRESENT_ALLOW_TEARING is valid only with sync interval 0 and a swap chain made with
    // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING. Returns whether the interval or flags changed.
    bool apply_vsync(UINT& sync, UINT& flags) const noexcept {
        const PresentationControl* const control = st_->cfg.presentation_control;
        const std::optional<bool> vsync = control != nullptr ? control->vsync(st_->cfg.vsync) : st_->cfg.vsync;
        if (!vsync.has_value()) {
            return false;
        }
        const UINT sync0 = sync;
        const UINT flags0 = flags;
        if (*vsync) {
            if (sync == 0u) {
                sync = 1u;
            }
            flags &= ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
        } else {
            sync = 0u;
            if ((swap_flags_ & static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) != 0u) {
                flags |= static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
            } else {
                flags &= ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
            }
        }
        return sync != sync0 || flags != flags0;
    }

    // `call(sync, flags)` makes the host present with the interval and flags the setting leaves.
    template <typename Call>
    HRESULT observed_present(UINT guest_sync, UINT guest_flags, Call&& call) noexcept {
        const std::uint64_t index = st_->present_counter.fetch_add(1u, std::memory_order_relaxed);
        const bool selected = st_->should_capture(index);
        if (selected) {
            capture(index);
        }
        if (st_->cfg.present_hook != nullptr) {
            run_present_hook(index);  // After the capture: the gates judge the guest's own frame.
        }
        UINT sync = guest_sync;
        UINT flags = guest_flags;
        const bool overridden = apply_vsync(sync, flags);
        // graphics.fpsLimit: immediately before the host Present, after capture and the hook.
        // The limit in force: the configuration, or what the in-game quick settings set since (the
        // hook above is where the menu changes it). A changed limit starts from this present.
        const PresentationControl* const control = st_->cfg.presentation_control;
        const std::uint32_t fps_limit = control != nullptr ? control->fps_limit(st_->cfg.fps_limit) : st_->cfg.fps_limit;
        if (st_->limiter.fps_limit() != fps_limit) {
            st_->limiter.configure(fps_limit);
        }
        const bool limited = fps_limit != 0u;
        if (limited) {
            const FrameLimiter::Outcome w = st_->limiter.wait(st_->exit_event.load(std::memory_order_acquire));
            if (w.waited) {
                st_->limiter_waits.fetch_add(1u, std::memory_order_relaxed);
                st_->limiter_waited_us.fetch_add(
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(w.waited_for).count()),
                    std::memory_order_relaxed);
                if (w.interrupted) st_->limiter_interrupted.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        const HRESULT hr = call(sync, flags);
        if (limited) {
            st_->limiter.released();
        }
        if (record_ != nullptr) {
            record_->last_sync_interval.store(sync, std::memory_order_relaxed);
            record_->last_present_flags.store(flags, std::memory_order_relaxed);
            if (overridden) record_->presents_vsync_overridden.fetch_add(1u, std::memory_order_relaxed);
            if ((flags & static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING)) != 0u) {
                record_->presents_tearing.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        if (SUCCEEDED(hr)) {
            st_->presents.fetch_add(1u, std::memory_order_relaxed);
            if (record_ != nullptr) record_->presents.fetch_add(1u, std::memory_order_relaxed);
        } else {
            st_->present_failures.fetch_add(1u, std::memory_order_relaxed);
            if (record_ != nullptr) record_->present_failures.fetch_add(1u, std::memory_order_relaxed);
        }
        st_->harvest_storage_mode();
        if (selected) {
            notify_present_completed(index, hr);
        }
        return hr;
    }

    // DxgiBridgeConfig::present_hook, on the presenting thread, no lock held. Uses the capture
    // protocol: one present at a time per swapchain (capture_busy_), a back-buffer hold that a
    // ResizeBuffers on another thread waits for (bb_held_ / resizing_), IDXGISwapChain3 required.
    // When it cannot be called safely the hook is skipped for this present and counted.
    void run_present_hook(std::uint64_t present_index) noexcept {
        PresentHook* const hook = st_->cfg.present_hook;
        bool expected = false;
        if (!capture_busy_.compare_exchange_strong(expected, true, std::memory_order_acquire)) {
            st_->present_hook_skips.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        struct Busy {
            std::atomic<bool>& flag;
            ~Busy() { flag.store(false, std::memory_order_release); }
        } busy{capture_busy_};
        if (sc3_ == nullptr || queue_ == nullptr) {
            st_->present_hook_skips.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        struct Held {
            std::atomic<bool>& flag;
            ~Held() { flag.store(false, std::memory_order_seq_cst); }
        } held{bb_held_};
        bb_held_.store(true, std::memory_order_seq_cst);
        if (resizing_.load(std::memory_order_seq_cst)) {
            st_->present_hook_skips.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        hook_used_.store(true, std::memory_order_relaxed);
        st_->present_hook_calls.fetch_add(1u, std::memory_order_relaxed);
        hook->before_present(PresentHookFrame{queue_, sc3_, id_, present_index});
    }

    // Before ResizeBuffers reaches the host and when the proxy goes away: only for a swapchain the
    // hook was actually called for.
    void release_present_hook() noexcept {
        PresentHook* const hook = st_->cfg.present_hook;
        if (hook != nullptr && hook_used_.exchange(false, std::memory_order_relaxed)) {
            hook->on_swapchain_released(id_);
        }
    }

    void notify_present_completed(std::uint64_t index, HRESULT hr) noexcept {
        FrameCaptureSink* sink = st_->cfg.capture_sink;
        if (sink == nullptr) {
            return;
        }
        HRESULT reason = E_UNEXPECTED;  // Reported if the swapchain's device cannot be queried.
        ID3D12Device* device = nullptr;
        if (queue_ != nullptr &&
            SUCCEEDED(queue_->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) &&
            device != nullptr) {
            reason = device->GetDeviceRemovedReason();
            device->Release();
        }
        sink->on_present_completed(index, id_, static_cast<std::int32_t>(hr), static_cast<std::int32_t>(reason));
    }

    void skip(std::uint64_t present_index, std::string_view why, std::uint64_t code = 0) noexcept {
        st_->captures_skipped.fetch_add(1u, std::memory_order_relaxed);
        st_->record_capture_skip(present_index, id_, why);
        diag(core::DiagnosticCategory::UnsupportedResourceFormatOrLayout, core::ErrorCategory::UnsupportedFeature,
             kSubsystemDxgi, why, code);
    }

    [[nodiscard]] bool ensure_capture_objects() noexcept {
        if (list_ != nullptr) {
            return true;
        }
        if (FAILED(queue_->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device_)))) {
            return false;
        }
        const D3D12_COMMAND_QUEUE_DESC qd = queue_->GetDesc();
        list_type_ = qd.Type;
        if (FAILED(device_->CreateCommandAllocator(list_type_, __uuidof(ID3D12CommandAllocator),
                                                   reinterpret_cast<void**>(&alloc_))) ||
            FAILED(device_->CreateFence(0u, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                        reinterpret_cast<void**>(&fence_)))) {
            release_capture_resources();
            return false;
        }
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ID3D12GraphicsCommandList* list = nullptr;
        if (event_ == nullptr ||
            FAILED(device_->CreateCommandList(0u, list_type_, alloc_, nullptr, __uuidof(ID3D12GraphicsCommandList),
                                              reinterpret_cast<void**>(&list)))) {
            release_capture_resources();
            return false;
        }
        list->Close();
        list_ = list;
        alloc_->SetName(L"pz.abi.capture.allocator");
        list_->SetName(L"pz.abi.capture.list");
        fence_->SetName(L"pz.abi.capture.fence");
        return true;
    }

    [[nodiscard]] bool ensure_readback(UINT64 bytes) noexcept {
        if (readback_ != nullptr && readback_size_ >= bytes) {
            return true;
        }
        safe_release(readback_);
        readback_size_ = 0;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.Format = DXGI_FORMAT_UNKNOWN;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, __uuidof(ID3D12Resource),
                                                    reinterpret_cast<void**>(&readback_)))) {
            readback_ = nullptr;
            return false;
        }
        readback_->SetName(L"pz.abi.capture.readback");
        readback_size_ = bytes;
        return true;
    }

    void capture(std::uint64_t present_index) noexcept {
        bool expected = false;
        if (!capture_busy_.compare_exchange_strong(expected, true, std::memory_order_acquire)) {
            skip(present_index, "frame capture skipped: concurrent Present on the same swapchain");
            return;
        }
        struct Busy {
            std::atomic<bool>& flag;
            ~Busy() { flag.store(false, std::memory_order_release); }
        } busy{capture_busy_};

        if (capture_broken_) {
            skip(present_index, "frame capture skipped: an earlier capture copy did not complete");
            return;
        }
        if (sc3_ == nullptr) {
            skip(present_index, "frame capture skipped: host swapchain lacks IDXGISwapChain3 (no back-buffer index)");
            return;
        }
        // The back-buffer reference makes a concurrent host ResizeBuffers fail; it is held only
        // until the copy completed, and ResizeBuffers on another thread waits for it (bb_held_ /
        // resizing_ handshake, sequentially consistent: at least one side sees the other).
        struct BackBufferRef {
            ID3D12Resource* p;
            std::atomic<bool>& held;
            void release() noexcept {
                safe_release(p);
                held.store(false, std::memory_order_seq_cst);
            }
            ~BackBufferRef() { release(); }
        } bb_ref{nullptr, bb_held_};
        bb_held_.store(true, std::memory_order_seq_cst);
        if (resizing_.load(std::memory_order_seq_cst)) {
            skip(present_index, "frame capture skipped: ResizeBuffers in progress on another thread");
            return;
        }
        const UINT index = sc3_->GetCurrentBackBufferIndex();
        if (FAILED(sc0_->GetBuffer(index, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&bb_ref.p))) ||
            bb_ref.p == nullptr) {
            skip(present_index, "frame capture skipped: back buffer is not an ID3D12Resource");
            return;
        }
        ID3D12Resource* const bb = bb_ref.p;

        const D3D12_RESOURCE_DESC desc = bb->GetDesc();
        if (!capture_format_supported(desc.Format) || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            desc.SampleDesc.Count != 1u) {
            skip(present_index, "frame capture skipped: unsupported back-buffer format/layout",
                 static_cast<std::uint64_t>(desc.Format));
            return;
        }
        const auto width = static_cast<std::uint32_t>(desc.Width);
        const std::uint32_t height = desc.Height;
        const auto px = core::checked_mul<std::uint64_t>(static_cast<std::uint64_t>(width), height);
        const auto bytes = px.has_value() ? core::checked_mul<std::uint64_t>(*px, 4u) : px;
        if (!bytes.has_value() || *bytes == 0u || *bytes > st_->cfg.capture.max_capture_bytes ||
            desc.Width > 0xFFFFFFFFULL) {
            skip(present_index, "frame capture skipped: back buffer exceeds max_capture_bytes");
            return;
        }
        if (!ensure_capture_objects()) {
            skip(present_index, "frame capture skipped: could not create capture command objects");
            return;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows = 0;
        UINT64 row_bytes = 0;
        UINT64 total = 0;
        device_->GetCopyableFootprints(&desc, 0u, 1u, 0u, &fp, &rows, &row_bytes, &total);
        if (total == 0u || total == ~0ULL || rows < height || !ensure_readback(total)) {
            skip(present_index, "frame capture skipped: readback allocation failed");
            return;
        }

        if (FAILED(alloc_->Reset()) || FAILED(list_->Reset(alloc_, nullptr))) {
            skip(present_index, "frame capture skipped: capture command list reset failed");
            return;
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = bb;
        barrier.Transition.Subresource = 0u;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list_->ResourceBarrier(1u, &barrier);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback_;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = bb;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0u;
        list_->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        list_->ResourceBarrier(1u, &barrier);
        if (FAILED(list_->Close())) {
            skip(present_index, "frame capture skipped: capture command list close failed");
            return;
        }
        ID3D12CommandList* lists[1] = {list_};
        queue_->ExecuteCommandLists(1u, lists);
        const UINT64 value = ++fence_value_;
        if (FAILED(queue_->Signal(fence_, value))) {
            capture_broken_ = true;
            skip(present_index, "frame capture skipped: queue Signal failed");
            return;
        }
        if (fence_->GetCompletedValue() < value) {
            if (FAILED(fence_->SetEventOnCompletion(value, event_)) ||
                WaitForSingleObject(event_, st_->cfg.capture.gpu_wait_timeout_ms) != WAIT_OBJECT_0) {
                capture_broken_ = true;
                skip(present_index, "frame capture skipped: capture copy did not complete in time");
                return;
            }
        }
        bb_ref.release();  // The copy is complete: the host may resize from here on.

        FrameCapture cap{};
        cap.present_index = present_index;
        cap.swapchain_id = id_;
        cap.width = width;
        cap.height = height;
        cap.dxgi_format = static_cast<std::uint32_t>(desc.Format);
        try {
            cap.rgba8.resize(static_cast<std::size_t>(*bytes));
        } catch (...) {
            skip(present_index, "frame capture skipped: out of memory for RGBA8 conversion");
            return;
        }
        void* mapped = nullptr;
        const D3D12_RANGE read_range{0u, static_cast<SIZE_T>(total)};
        if (FAILED(readback_->Map(0u, &read_range, &mapped)) || mapped == nullptr) {
            skip(present_index, "frame capture skipped: readback Map failed");
            return;
        }
        convert_rows(desc.Format, static_cast<const std::uint8_t*>(mapped) + fp.Offset, fp.Footprint.RowPitch, width,
                     height, cap.rgba8.data());
        const D3D12_RANGE written{0u, 0u};
        readback_->Unmap(0u, &written);
        cap.fnv1a64 = fnv1a64(cap.rgba8);

        st_->captures_delivered.fetch_add(1u, std::memory_order_relaxed);
        if (FrameCaptureSink* sink = st_->cfg.capture_sink; sink != nullptr) {
            sink->on_frame_captured(cap);
        }
    }

    void release_capture_resources() noexcept {
        if (capture_broken_ && fence_ != nullptr && fence_->GetCompletedValue() < fence_value_) {
            // The GPU may still reference the capture objects: leak them deliberately rather than
            // destroy objects in use (diagnosed when the copy timed out).
            alloc_ = nullptr;
            list_ = nullptr;
            readback_ = nullptr;
            fence_ = nullptr;
            device_ = nullptr;
        }
        safe_release(readback_);
        safe_release(list_);
        safe_release(alloc_);
        safe_release(fence_);
        safe_release(device_);
        if (event_ != nullptr) {
            CloseHandle(event_);
            event_ = nullptr;
        }
    }

    IUnknown* parent_{nullptr};  // Factory proxy.
    std::uint32_t id_{0};
    BridgeState::SwapchainRecord* record_{nullptr};  // Observation record (nullptr beyond the bound).
    UINT swap_flags_{0};                             // DXGI_SWAP_CHAIN_FLAG bits the swapchain was made with
    IDXGISwapChain* sc0_{nullptr};
    IDXGISwapChain1* sc1_{nullptr};
    IDXGISwapChain2* sc2_{nullptr};
    IDXGISwapChain3* sc3_{nullptr};
    IDXGISwapChain4* sc4_{nullptr};
    ID3D12CommandQueue* queue_{nullptr};

    // Capture resources (created lazily on the first captured present).
    std::atomic<bool> capture_busy_{false};
    std::atomic<bool> bb_held_{false};   // A capture holds a back-buffer reference.
    std::atomic<bool> resizing_{false};  // ResizeBuffers(1) is waiting for / calling the host.
    std::atomic<bool> hook_used_{false};  // The present hook was called for this swapchain.
    bool capture_broken_{false};
    ID3D12Device* device_{nullptr};
    D3D12_COMMAND_LIST_TYPE list_type_{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ID3D12CommandAllocator* alloc_{nullptr};
    ID3D12GraphicsCommandList* list_{nullptr};
    ID3D12Fence* fence_{nullptr};
    UINT64 fence_value_{0};
    HANDLE event_{nullptr};
    ID3D12Resource* readback_{nullptr};
    UINT64 readback_size_{0};
};

// ------------------------------------------------------------------------------------------------
// Factory proxy
// ------------------------------------------------------------------------------------------------

class FactoryProxy final : public ProxyImpl<IDXGIFactory7, ProxyKind::Factory> {
public:
    FactoryProxy(std::shared_ptr<BridgeState> st, IUnknown* host) noexcept : ProxyImpl(std::move(st)) {
        levels_ = level_bit(host, &f0_, 0u) | level_bit(host, &f1_, 1u) | level_bit(host, &f2_, 2u) |
                  level_bit(host, &f3_, 3u) | level_bit(host, &f4_, 4u) | level_bit(host, &f5_, 5u) |
                  level_bit(host, &f6_, 6u) | level_bit(host, &f7_, 7u);
    }

    FactoryProxy(const FactoryProxy&) = delete;
    FactoryProxy& operator=(const FactoryProxy&) = delete;

    [[nodiscard]] bool valid() const noexcept { return f0_ != nullptr; }

    // --- IUnknown --------------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        int level = -1;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIFactory)) {
            level = 0;
        } else if (riid == __uuidof(IDXGIFactory1)) {
            level = 1;
        } else if (riid == __uuidof(IDXGIFactory2)) {
            level = 2;
        } else if (riid == __uuidof(IDXGIFactory3)) {
            level = 3;
        } else if (riid == __uuidof(IDXGIFactory4)) {
            level = 4;
        } else if (riid == __uuidof(IDXGIFactory5)) {
            level = 5;
        } else if (riid == __uuidof(IDXGIFactory6)) {
            level = 6;
        } else if (riid == __uuidof(IDXGIFactory7)) {
            level = 7;
        }
        // Everything else (IDXGIFactoryMedia: composition-surface swapchains, IDXGIDisplayControl,
        // ...) is refused.
        return query_level(level, riid, ppv, "factory");
    }

    // --- IDXGIObject -----------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override {
        return f0_ ? f0_->SetPrivateData(n, s, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override {
        return f0_ ? f0_->SetPrivateDataInterface(n, u) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override {
        return f0_ ? f0_->GetPrivateData(n, s, d) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** pp) override {
        // A DXGI factory has no parent. Argument validation stays the host's; an unexpected host
        // parent object is never handed to the guest.
        if (f0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (pp == nullptr) return f0_->GetParent(riid, nullptr);
        *pp = nullptr;
        const HRESULT hr = f0_->GetParent(riid, pp);
        if (SUCCEEDED(hr) && *pp != nullptr) {
            static_cast<IUnknown*>(*pp)->Release();
            *pp = nullptr;
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
                 kSubsystemDxgi, "IDXGIFactory::GetParent: host parent object withheld");
            return E_NOINTERFACE;
        }
        return hr;
    }
    // --- IDXGIFactory ----------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE EnumAdapters(UINT a, IDXGIAdapter** pp) override {
        if (f0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (pp == nullptr) return f0_->EnumAdapters(a, nullptr);
        *pp = nullptr;
        IDXGIAdapter* host = nullptr;
        const HRESULT hr = f0_->EnumAdapters(a, &host);
        return adopt_adapter(hr, host, __uuidof(IDXGIAdapter), reinterpret_cast<void**>(pp));
    }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND hwnd, UINT flags) override {
        if (f0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (hwnd != nullptr && !owned(hwnd)) {
            return reject_window("MakeWindowAssociation refused: window is not owned by the guest");
        }
        return f0_->MakeWindowAssociation(hwnd, flags);
    }
    HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND* h) override {
        return f0_ ? f0_->GetWindowAssociation(h) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                              IDXGISwapChain** out) override {
        if (f0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (out == nullptr || desc == nullptr || device == nullptr) return DXGI_ERROR_INVALID_CALL;
        *out = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        if (const HRESULT hr = admit(device, desc->OutputWindow, desc->Windowed == FALSE, &queue); FAILED(hr)) {
            return hr;
        }
        const std::uintptr_t marker = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
        if (!st_->hold_ref(queue, marker)) {  // See CreateSwapChainForHwnd.
            return E_OUTOFMEMORY;
        }
        IDXGISwapChain* host_sc = nullptr;
        HRESULT hr = f0_->CreateSwapChain(device, desc, &host_sc);
        if (!st_->drop_ref(queue, marker, false)) {
            queue = nullptr;
            hr = FAILED(hr) ? hr : DXGI_ERROR_DEVICE_REMOVED;
        }
        return finish(hr, queue, desc->OutputWindow, host_sc, __uuidof(IDXGISwapChain), reinterpret_cast<void**>(out));
    }
    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE m, IDXGIAdapter** pp) override {
        if (f0_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (pp == nullptr) return f0_->CreateSoftwareAdapter(m, nullptr);
        *pp = nullptr;
        IDXGIAdapter* host = nullptr;
        const HRESULT hr = f0_->CreateSoftwareAdapter(m, &host);
        return adopt_adapter(hr, host, __uuidof(IDXGIAdapter), reinterpret_cast<void**>(pp));
    }
    // --- IDXGIFactory1 ---------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT a, IDXGIAdapter1** pp) override {
        if (f1_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (pp == nullptr) return f1_->EnumAdapters1(a, nullptr);
        *pp = nullptr;
        IDXGIAdapter1* host = nullptr;
        const HRESULT hr = f1_->EnumAdapters1(a, &host);
        return adopt_adapter(hr, host, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(pp));
    }
    BOOL STDMETHODCALLTYPE IsCurrent() override { return f1_ ? f1_->IsCurrent() : FALSE; }
    // --- IDXGIFactory2 ---------------------------------------------------------------------------
    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return f2_ ? f2_->IsWindowedStereoEnabled() : FALSE; }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
                                                     const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                                     IDXGIOutput* restrict_to, IDXGISwapChain1** out) override {
        if (f2_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (out == nullptr || desc == nullptr || device == nullptr) return DXGI_ERROR_INVALID_CALL;
        *out = nullptr;
        IDXGIOutput* host_restrict = nullptr;
        bool release = false;
        if (const HRESULT ur = unwrap_typed(*st_, restrict_to, &host_restrict, &release); FAILED(ur)) {
            st_->swapchains_rejected.fetch_add(1u, std::memory_order_relaxed);
            return ur;
        }
        ID3D12CommandQueue* queue = nullptr;
        if (const HRESULT hr = admit(device, hwnd, fs != nullptr && fs->Windowed == FALSE, &queue); FAILED(hr)) {
            release_unwrapped(host_restrict, release);
            return hr;
        }
        // Host swapchain creation may call the guest's window procedure synchronously: references
        // this frame owns are held in the bridge across the call (ADR-055).
        const std::uintptr_t marker = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
        if (!st_->hold_ref(release ? host_restrict : nullptr, marker)) {
            safe_release(queue);
            return E_OUTOFMEMORY;
        }
        if (!st_->hold_ref(queue, marker)) {
            if (release) (void)st_->drop_ref(host_restrict, marker);
            return E_OUTOFMEMORY;
        }
        IDXGISwapChain1* host_sc = nullptr;
        HRESULT hr = f2_->CreateSwapChainForHwnd(device, hwnd, desc, fs, host_restrict, &host_sc);
        if (release) {
            (void)st_->drop_ref(host_restrict, marker);
        }
        if (!st_->drop_ref(queue, marker, false)) {
            queue = nullptr;
            hr = FAILED(hr) ? hr : DXGI_ERROR_DEVICE_REMOVED;
        }
        return finish(hr, queue, hwnd, host_sc, __uuidof(IDXGISwapChain1), reinterpret_cast<void**>(out));
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                           IDXGIOutput*, IDXGISwapChain1** out) override {
        if (out != nullptr) *out = nullptr;
        st_->swapchains_rejected.fetch_add(1u, std::memory_order_relaxed);
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
             kSubsystemDxgi, "CreateSwapChainForCoreWindow is not supported (no CoreWindow in M11-A)");
        return DXGI_ERROR_UNSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE h, LUID* l) override {
        return f2_ ? f2_->GetSharedResourceAdapterLuid(h, l) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND hwnd, UINT msg, DWORD* cookie) override {
        if (f2_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (!owned(hwnd)) return reject_window("RegisterStereoStatusWindow refused: window is not owned by the guest");
        return f2_->RegisterStereoStatusWindow(hwnd, msg, cookie);
    }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE e, DWORD* c) override {
        return f2_ ? f2_->RegisterStereoStatusEvent(e, c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD c) override {
        if (f2_ != nullptr) f2_->UnregisterStereoStatus(c);
    }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND hwnd, UINT msg, DWORD* cookie) override {
        if (f2_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (!owned(hwnd)) return reject_window("RegisterOcclusionStatusWindow refused: window is not owned by the guest");
        return f2_->RegisterOcclusionStatusWindow(hwnd, msg, cookie);
    }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE e, DWORD* c) override {
        return f2_ ? f2_->RegisterOcclusionStatusEvent(e, c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD c) override {
        if (f2_ != nullptr) f2_->UnregisterOcclusionStatus(c);
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*,
                                                            IDXGISwapChain1** out) override {
        if (out != nullptr) *out = nullptr;
        st_->swapchains_rejected.fetch_add(1u, std::memory_order_relaxed);
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::UnsupportedFeature,
             kSubsystemDxgi, "CreateSwapChainForComposition is not supported in M11-A (ADR-058)");
        return DXGI_ERROR_UNSUPPORTED;
    }
    // --- IDXGIFactory3..7 ------------------------------------------------------------------------
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return f3_ ? f3_->GetCreationFlags() : 0u; }
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID luid, REFIID riid, void** pp) override {
        if (f4_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (pp == nullptr) return f4_->EnumAdapterByLuid(luid, riid, nullptr);
        *pp = nullptr;
        void* host = nullptr;
        const HRESULT hr = f4_->EnumAdapterByLuid(luid, riid, &host);
        return adopt_adapter(hr, static_cast<IUnknown*>(host), riid, pp);
    }
    HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID riid, void** pp) override {
        if (f4_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (pp == nullptr) return f4_->EnumWarpAdapter(riid, nullptr);
        *pp = nullptr;
        void* host = nullptr;
        const HRESULT hr = f4_->EnumWarpAdapter(riid, &host);
        return adopt_adapter(hr, static_cast<IUnknown*>(host), riid, pp);
    }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(DXGI_FEATURE f, void* d, UINT s) override {
        return f5_ ? f5_->CheckFeatureSupport(f, d, s) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(UINT a, DXGI_GPU_PREFERENCE p, REFIID riid, void** pp) override {
        if (f6_ == nullptr) return DXGI_ERROR_DEVICE_REMOVED;
        if (pp == nullptr) return f6_->EnumAdapterByGpuPreference(a, p, riid, nullptr);
        *pp = nullptr;
        void* host = nullptr;
        const HRESULT hr = f6_->EnumAdapterByGpuPreference(a, p, riid, &host);
        return adopt_adapter(hr, static_cast<IUnknown*>(host), riid, pp);
    }
    HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE e, DWORD* c) override {
        return f7_ ? f7_->RegisterAdaptersChangedEvent(e, c) : DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD c) override {
        return f7_ ? f7_->UnregisterAdaptersChangedEvent(c) : DXGI_ERROR_DEVICE_REMOVED;
    }

    // --- ProxyBase -------------------------------------------------------------------------------
    [[nodiscard]] IUnknown* host_object() noexcept override {
        if (f0_ == nullptr) return nullptr;
        f0_->AddRef();
        return f0_;
    }
    void detach_host() noexcept override {
        safe_release(f7_);
        safe_release(f6_);
        safe_release(f5_);
        safe_release(f4_);
        safe_release(f3_);
        safe_release(f2_);
        safe_release(f1_);
        safe_release(f0_);
    }

private:
    ~FactoryProxy() override = default;

    // Wraps a host adapter returned by the factory (consumes `host`).
    HRESULT adopt_adapter(HRESULT hr, IUnknown* host, REFIID riid, void** out) noexcept {
        if (FAILED(hr) || host == nullptr) {
            safe_release(host);
            return hr;
        }
        const HRESULT wr = wrap_host<AdapterProxy>(st_, com_identity(), host, riid, out);
        host->Release();
        return SUCCEEDED(wr) ? hr : wr;
    }

    [[nodiscard]] bool owned(HWND hwnd) const noexcept {
        return st_->windows != nullptr && st_->windows->owns_window(hwnd);
    }

    HRESULT reject_window(std::string_view why) noexcept {
        diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, core::ErrorCategory::PermissionDenied,
             kSubsystemDxgi, why);
        return DXGI_ERROR_INVALID_CALL;
    }

    // Validates a swapchain request. On success *queue holds a reference to the D3D12 queue.
    HRESULT admit(IUnknown* device, HWND hwnd, bool exclusive_fullscreen, ID3D12CommandQueue** queue) noexcept {
        auto reject = [&](HRESULT hr, std::string_view why, core::ErrorCategory ec) {
            st_->swapchains_rejected.fetch_add(1u, std::memory_order_relaxed);
            diag(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, ec, kSubsystemDxgi, why);
            return hr;
        };
        if (!owned(hwnd)) {
            return reject(DXGI_ERROR_INVALID_CALL, "swapchain refused: target window is not owned by the guest",
                          core::ErrorCategory::PermissionDenied);
        }
        if (exclusive_fullscreen && st_->headless()) {
            st_->fullscreen_refusals.fetch_add(1u, std::memory_order_relaxed);
            return reject(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE,
                          "swapchain refused: exclusive fullscreen is unavailable in headless mode",
                          core::ErrorCategory::UnsupportedFeature);
        }
        if (FAILED(device->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(queue))) ||
            *queue == nullptr) {
            *queue = nullptr;
            return reject(DXGI_ERROR_INVALID_CALL, "swapchain refused: pDevice is not a D3D12 command queue",
                          core::ErrorCategory::UnsupportedFeature);
        }
        if (st_->live(ProxyKind::Swapchain) >= st_->cfg.max_swapchains) {
            safe_release(*queue);
            return reject(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, "swapchain refused: per-guest swapchain limit reached",
                          core::ErrorCategory::OutOfBounds);
        }
        return S_OK;
    }

    // Fills the fixed part of an observation record from the created host swapchain.
    static void describe(IDXGISwapChain* host_sc, ObservedSwapchain& rec) noexcept {
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(host_sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) &&
            sc1 != nullptr) {
            DXGI_SWAP_CHAIN_DESC1 d{};
            if (SUCCEEDED(sc1->GetDesc1(&d))) {
                rec.width = d.Width;
                rec.height = d.Height;
                rec.dxgi_format = static_cast<std::uint32_t>(d.Format);
                rec.buffer_count = d.BufferCount;
                rec.swap_effect = static_cast<std::uint32_t>(d.SwapEffect);
                rec.flags = d.Flags;
            }
            sc1->Release();
            return;
        }
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(host_sc->GetDesc(&d))) {
            rec.width = d.BufferDesc.Width;
            rec.height = d.BufferDesc.Height;
            rec.dxgi_format = static_cast<std::uint32_t>(d.BufferDesc.Format);
            rec.buffer_count = d.BufferCount;
            rec.swap_effect = static_cast<std::uint32_t>(d.SwapEffect);
            rec.flags = d.Flags;
        }
    }

    // Wraps a created host swapchain; consumes the queue and host references.
    HRESULT finish(HRESULT hr, ID3D12CommandQueue* queue, HWND hwnd, IDXGISwapChain* host_sc, REFIID out_iid,
                   void** out) noexcept {
        if (FAILED(hr) || host_sc == nullptr) {
            safe_release(queue);
            if (host_sc != nullptr) host_sc->Release();
            return FAILED(hr) ? hr : E_FAIL;
        }
        ObservedSwapchain fixed{};
        fixed.window_provider_owned = owned(hwnd);
        describe(host_sc, fixed);

        std::uint32_t id = 0;
        bool new_queue = false;
        bool record_dropped = false;
        BridgeState::SwapchainRecord* record = nullptr;
        {
            std::lock_guard lk(st_->mu);
            id = st_->next_swapchain_id;
            if (st_->next_swapchain_id != 0xFFFFFFFFu) ++st_->next_swapchain_id;
            // Queue identity: bridge-private tag on the queue object (host call without callbacks).
            std::uint64_t tag = 0;
            UINT size = sizeof(tag);
            const bool tagged = SUCCEEDED(queue->GetPrivateData(kQueueTagGuid, &size, &tag)) && size == sizeof(tag) &&
                                static_cast<std::uint32_t>(tag >> 32u) == st_->queue_generation;
            if (tagged) {
                fixed.command_queue_recorded = true;
            } else {
                new_queue = true;
                const std::uint64_t value =
                    (static_cast<std::uint64_t>(st_->queue_generation) << 32u) | st_->next_queue_ordinal;
                if (SUCCEEDED(queue->SetPrivateData(kQueueTagGuid, sizeof(value), &value))) {
                    fixed.command_queue_recorded = true;
                    if (st_->next_queue_ordinal != 0xFFFFFFFFu) ++st_->next_queue_ordinal;
                }
            }
            fixed.id = id;
            if (st_->swapchain_records.size() < st_->cfg.max_swapchains) {
                try {
                    record = &st_->swapchain_records.emplace_back();
                    record->fixed = fixed;
                } catch (...) {
                    record = nullptr;
                    record_dropped = true;
                }
            } else {
                record_dropped = true;
            }
        }
        if (new_queue) st_->command_queues_seen.fetch_add(1u, std::memory_order_relaxed);
        if (record_dropped) st_->observation_records_dropped.fetch_add(1u, std::memory_order_relaxed);
        st_->track_root(RootKind::Swapchain, host_sc);  // V3B-17
        st_->track_root(RootKind::CommandQueue, queue);
        auto* proxy = new (std::nothrow) SwapchainProxy(st_, com_identity(), host_sc, queue, id, record);
        host_sc->Release();
        queue->Release();
        if (proxy == nullptr) {
            return E_OUTOFMEMORY;
        }
        if (st_->register_proxy(proxy) != BridgeState::RegisterResult::Registered) {
            proxy->Release();  // Never registered: plain destruction.
            return E_OUTOFMEMORY;
        }
        st_->swapchains_created.fetch_add(1u, std::memory_order_relaxed);
        const HRESULT qi = proxy->QueryInterface(out_iid, out);
        proxy->Release();
        return SUCCEEDED(qi) ? hr : qi;
    }

    IDXGIFactory* f0_{nullptr};
    IDXGIFactory1* f1_{nullptr};
    IDXGIFactory2* f2_{nullptr};
    IDXGIFactory3* f3_{nullptr};
    IDXGIFactory4* f4_{nullptr};
    IDXGIFactory5* f5_{nullptr};
    IDXGIFactory6* f6_{nullptr};
    IDXGIFactory7* f7_{nullptr};
};

}  // namespace

HRESULT create_factory_proxy(const std::shared_ptr<BridgeState>& st, IUnknown* host, REFIID riid, void** out) noexcept {
    auto* proxy = new (std::nothrow) FactoryProxy(st, host);
    if (proxy == nullptr) {
        return E_OUTOFMEMORY;
    }
    if (!proxy->valid()) {
        proxy->Release();  // Never registered: plain destruction.
        return E_NOINTERFACE;
    }
    if (st->register_proxy(proxy) != BridgeState::RegisterResult::Registered) {
        proxy->Release();
        return E_OUTOFMEMORY;
    }
    st->track_root(RootKind::Factory, host);  // V3B-17
    st->factories_created.fetch_add(1u, std::memory_order_relaxed);
    const HRESULT hr = proxy->QueryInterface(riid, out);
    proxy->Release();
    return hr;
}

HRESULT unwrap_arg(BridgeState& st, IUnknown* guest_object, IUnknown** host, bool* release) noexcept {
    return unwrap_typed(st, guest_object, host, release);
}

}  // namespace dxgi_detail

}  // namespace pz::abi
