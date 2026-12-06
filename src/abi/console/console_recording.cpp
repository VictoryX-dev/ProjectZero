// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: the console command list methods that name resources, descriptor heaps and views:
// barriers, copies, descriptor heaps, vertex and index buffers, render targets and clears.
//
// Slots and argument shapes follow ReVIctory (https://github.com/ReTerryDavis/ReVIctory,
// GPL-3.0-or-later, commit 22c60db): crates/victory-gpu/src/list.rs (`METHODS`: 0x78, 0x80, 0x88,
// 0xd0, 0x100, 0x178, 0x180, 0x190, 0x198, 0x1a0; `Barrier`, `host_barrier`, `CopyLocation`,
// `copy_buffer_region`, `copy_texture_region`, `copy_resource`, `state::heaps`, `state::index_buffer`,
// `state::vertex_buffers`, `state::targets`, `clear_rtv`, `clear_dsv`), crates/victory-gpu/src/host.rs
// (`texture_state`, the ring of host render target views) and crates/victory-gpu/src/descriptor.rs
// (`RtvRecord`). Adapted to C++ for this runtime; no file of that project is copied.
//
// Every method records into the host list at once, with the guest's objects turned into their host
// ones: resources, descriptor heaps, console addresses (into host GPU addresses) and render target /
// depth records (into host views, made in a small host heap when the command is recorded, as the host
// reads such views then). What a command names that is not a live object of the device is recorded and
// the command (or that barrier) is not recorded on the host.
//
// Differences from ReVIctory: ReVIctory keeps title memory on the CPU and copies buffers itself at
// submission; here buffers are host resources and copies run on the host GPU. ReVIctory tracks the
// host state of each texture and transitions from it, as titles' "before" states are looser than the
// host's; here the title's states are forwarded (less the buffer-only states on textures), which the
// host takes as given.

#include "console_internal.hpp"

#include <cstdio>

namespace pz::abi::console_gpu {

namespace detail {

namespace {

constexpr UINT kScratchTargets = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;

ListObject* list(void* self) noexcept {
    return static_cast<ListObject*>(self);
}

std::string list_text(const char* method, const char* what) {
    return std::string{"d3d12_xs command list "} + method + ": " + what;
}

}  // namespace

void hold_host_locked(ListObject* l, ID3D12DeviceChild* host) {
    if (l->allocator != nullptr && host != nullptr) {
        l->allocator->held.push_back(host);
        host->AddRef();
    }
}

namespace {

// The commands of `l` hold `r`'s host resource until its allocator is reset or released. Caller holds mu.
void hold_locked(ListObject* l, const ResourceObject* r) {
    if (r != nullptr) {
        hold_host_locked(l, r->host);
    }
}

// The host resource of the live resource `r` for a command of `l` (held), or null with `why` set.
// Caller holds mu.
ID3D12Resource* use_locked(Impl* im, ListObject* l, void* r, const char* method, std::string& why) {
    ResourceObject* const live = live_resource_locked(im, r);
    if (live == nullptr) {
        why = list_text(method, "an object that is not a live resource (not recorded)");
        return nullptr;
    }
    hold_locked(l, live);
    return live->host;
}

}  // namespace

// The host GPU address of console address `address` for a command of `l` (its buffer held), or 0 with
// `why` set. Address 0 stays 0 (an empty view).
bool translate_locked(Impl* im, ListObject* l, std::uint64_t address, std::uint64_t len, const char* method,
                      std::uint64_t* out, std::string& why) {
    *out = 0u;
    if (address == 0u) {
        return true;
    }
    ResourceObject* in = nullptr;
    *out = host_address_locked(im, address, len, &in);
    if (*out == 0u) {
        why = list_text(method, in != nullptr ? "an address of a texture, not a buffer (not recorded)"
                                              : "an address in no live buffer (not recorded)");
        return false;
    }
    hold_locked(l, in);
    return true;
}

namespace {

// The host's render target and depth view heaps for records made into views. Caller holds scratch_mu.
bool ensure_scratch_locked(Impl* im) noexcept {
    if (im->scratch_rtv != nullptr && im->scratch_dsv != nullptr) {
        return true;
    }
    D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kScratchTargets, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    D3D12_DESCRIPTOR_HEAP_DESC dd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    if (FAILED(im->host->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&im->scratch_rtv))) ||
        FAILED(im->host->CreateDescriptorHeap(&dd, IID_PPV_ARGS(&im->scratch_dsv)))) {
        im->scratch_rtv.Reset();
        im->scratch_dsv.Reset();
        return false;
    }
    im->rtv_increment = im->host->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return true;
}

// Makes the record at `handle` (a render target or, with `depth`, a depth view record in a live heap of
// that type) a host view at `to`; its resource is held for `l`. Caller holds scratch_mu and mu.
// The texture in the title's own memory behind `r` that the GPU writes and the coherency keeps, else null.
TitleTexture* written_title(const ResourceObject* r) noexcept {
    return r != nullptr && r->title != nullptr && r->title->gpu_writable && r->title->coherency != 0u ? r->title.get()
                                                                                                      : nullptr;
}

// A copy into (CopyDest) or out of (Touch) subresource `sub` of `r`, if it is a texture in the title's own memory:
// what it does to the host state is applied at submission (TitleListRecord::Use). Caller holds mu.
void note_copy_locked(Impl* /*im*/, ListObject* l, const ResourceObject* r, std::uint32_t sub, TitleListRecord::Use use) {
    if (r != nullptr && r->title != nullptr && !r->title->states.empty()) {
        l->title.states.push_back(TitleListRecord::State{r->title, sub, D3D12_RESOURCE_STATE_COMMON, use});
    }
}

// The subresources of title texture `t` that a render target or depth view record names (mip and array slices of
// its description; without one, mip 0 of every slice), into `out`. A view of some depth slices of a 3D texture
// does not replace its subresource whole.
void target_subresources(const TitleTexture& t, const TargetRecord& record, bool depth, bool overwrites,
                         std::vector<SubresourceAccess>& out) {
    std::uint32_t mip = 0;
    std::uint32_t first = 0;
    std::uint32_t count = UINT32_MAX;
    if (record.described != 0u && depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC v{};
        std::memcpy(&v, record.desc, sizeof(v));
        switch (v.ViewDimension) {
        case D3D12_DSV_DIMENSION_TEXTURE1D: mip = v.Texture1D.MipSlice; count = 1u; break;
        case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
            mip = v.Texture1DArray.MipSlice;
            first = v.Texture1DArray.FirstArraySlice;
            count = v.Texture1DArray.ArraySize;
            break;
        case D3D12_DSV_DIMENSION_TEXTURE2D: mip = v.Texture2D.MipSlice; count = 1u; break;
        case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
            mip = v.Texture2DArray.MipSlice;
            first = v.Texture2DArray.FirstArraySlice;
            count = v.Texture2DArray.ArraySize;
            break;
        case D3D12_DSV_DIMENSION_TEXTURE2DMS: count = 1u; break;
        case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
            first = v.Texture2DMSArray.FirstArraySlice;
            count = v.Texture2DMSArray.ArraySize;
            break;
        default: break;
        }
    } else if (record.described != 0u) {
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        std::memcpy(&v, record.desc, sizeof(v));
        switch (v.ViewDimension) {
        case D3D12_RTV_DIMENSION_TEXTURE1D: mip = v.Texture1D.MipSlice; count = 1u; break;
        case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
            mip = v.Texture1DArray.MipSlice;
            first = v.Texture1DArray.FirstArraySlice;
            count = v.Texture1DArray.ArraySize;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2D: mip = v.Texture2D.MipSlice; count = 1u; break;
        case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
            mip = v.Texture2DArray.MipSlice;
            first = v.Texture2DArray.FirstArraySlice;
            count = v.Texture2DArray.ArraySize;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2DMS: count = 1u; break;
        case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
            first = v.Texture2DMSArray.FirstArraySlice;
            count = v.Texture2DMSArray.ArraySize;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE3D:
            mip = v.Texture3D.MipSlice;
            count = 1u;
            overwrites = overwrites && v.Texture3D.FirstWSlice == 0u &&
                         (v.Texture3D.WSize == UINT32_MAX ||
                          v.Texture3D.WSize >= std::max(1u, static_cast<std::uint32_t>(t.host_desc.DepthOrArraySize) >> mip));
            break;
        default: break;
        }
    }
    if (mip >= t.mips) {
        return;
    }
    for (std::uint32_t slice = first; slice < t.slices && slice - first < count; ++slice) {
        out.push_back(SubresourceAccess{t.coherency, mip + slice * t.mips, overwrites});
    }
}

// The host view of the render target or depth view record at `handle`, written to `to`; the subresources of a
// texture in the title's memory it names go to `title` (if not null; `overwrites` passed on).
bool target_view_locked(Impl* im, ListObject* l, std::uint64_t handle, bool depth, D3D12_CPU_DESCRIPTOR_HANDLE to,
                        const char* method, std::string& why, std::vector<SubresourceAccess>* title = nullptr,
                        bool overwrites = false) {
    std::uint32_t index = 0;
    const DescriptorHeapObject* const h = heap_of_locked(im, handle, 1u, &index);
    const auto type = depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    if (h == nullptr || h->desc.Type != type) {
        why = list_text(method, depth ? "a handle in no depth view heap of the device (not recorded)"
                                      : "a handle in no render target view heap of the device (not recorded)");
        return false;
    }
    TargetRecord record{};
    std::memcpy(&record, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(handle)), sizeof(record));
    if (record.tag != (depth ? kDsvTag : kRtvTag)) {
        why = list_text(method, "a descriptor that holds no view made by the device (not recorded)");
        return false;
    }
    ID3D12Resource* host = nullptr;
    if (record.resource != nullptr) {
        const ResourceObject* const live = live_resource_locked(im, record.resource);
        if (live == nullptr) {
            why = list_text(method, "a view of a resource that was released (not recorded)");
            return false;
        }
        hold_locked(l, live);
        host = live->host;
        if (const TitleTexture* const t = written_title(live); t != nullptr && title != nullptr) {
            target_subresources(*t, record, depth, overwrites, *title);
        }
    }
    const void* const desc = record.described != 0u ? static_cast<const void*>(record.desc) : nullptr;
    if (depth) {
        im->host->CreateDepthStencilView(host, static_cast<const D3D12_DEPTH_STENCIL_VIEW_DESC*>(desc), to);
    } else {
        im->host->CreateRenderTargetView(host, static_cast<const D3D12_RENDER_TARGET_VIEW_DESC*>(desc), to);
    }
    return true;
}

}  // namespace

// ---- barriers (list.rs `barrier`, `host_barrier`) -------------------------------------------------------

// 0xd0 ResourceBarrier(count, barriers): the desktop layout. Transitions name console states: the
// desktop's are forwarded (without the buffer-only ones on a texture); a resource in a CPU-visible heap
// stays in the one state the host gives it, so nothing is recorded for it, which is exactly right on
// the host. A texture in the title's own memory stays in the read states its uploads leave it in
// (console_resources.cpp): transitions to read states are not recorded, to others refused and recorded. One
// the host writes too (TitleTexture::gpu_writable) has its transitions forwarded.
// Returns the console's barrier "actions" (none), as list.rs does.
UINT WINAPI list_barrier(void* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers) noexcept {
    constexpr const char* kMethod = "ResourceBarrier";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || barriers == nullptr || count == 0u || !recording(l, kMethod)) {
        return 0u;
    }
    std::vector<D3D12_RESOURCE_BARRIER> host;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        host.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            D3D12_RESOURCE_BARRIER b = barriers[i];
            switch (b.Type) {
            case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION: {
                const ResourceObject* const r = live_resource_locked(im, b.Transition.pResource);
                if (r == nullptr) {
                    later.line = list_text(kMethod, "a transition of an object that is not a live resource (not "
                                                    "recorded)");
                    continue;
                }
                auto before = static_cast<std::uint32_t>(b.Transition.StateBefore);
                auto after = static_cast<std::uint32_t>(b.Transition.StateAfter);
                if (((before | after) & ~kDesktopStates) != 0u) {
                    later.line = "d3d12_xs command list ResourceBarrier: console resource state bits " +
                                 hex32((before | after) & ~kDesktopStates) + " not implemented (transition not recorded)";
                    continue;
                }
                if (cpu_visible(r->heap)) {
                    continue;
                }
                if (r->title != nullptr && !r->title->gpu_writable) {
                    // A texture in the title's own memory stays in the read states between uploads.
                    if ((after & ~static_cast<std::uint32_t>(kTitleTextureRead)) != 0u) {
                        later.line = "d3d12_xs command list ResourceBarrier: a transition of a texture in the title's "
                                     "own memory to state " + hex32(after) + " is not implemented (its contents come "
                                     "from the title's memory; not recorded)";
                    }
                    continue;
                }
                if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                    before &= ~kBufferOnlyStates;
                    after &= ~kBufferOnlyStates;
                }
                if (written_title(r) != nullptr) {
                    // Its read states hold copy source as well (with_copy_source), before and after alike: the host
                    // states stay one function of the title's.
                    before = static_cast<std::uint32_t>(with_copy_source(static_cast<D3D12_RESOURCE_STATES>(before)));
                    after = static_cast<std::uint32_t>(with_copy_source(static_cast<D3D12_RESOURCE_STATES>(after)));
                }
                if (before == after) {
                    continue;  // no change of state: the host takes none
                }
                b.Transition.pResource = r->host;
                b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(before);
                b.Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(after);
                hold_locked(l, r);
                if (written_title(r) != nullptr) {
                    // The state its submission leaves it in (TitleTexture::states, set at submission).
                    l->title.states.push_back(TitleListRecord::State{r->title, b.Transition.Subresource,
                                                                     b.Transition.StateAfter});
                }
                break;
            }
            case D3D12_RESOURCE_BARRIER_TYPE_ALIASING: {
                const ResourceObject* const first = live_resource_locked(im, b.Aliasing.pResourceBefore);
                const ResourceObject* const second = live_resource_locked(im, b.Aliasing.pResourceAfter);
                if ((b.Aliasing.pResourceBefore != nullptr && first == nullptr) ||
                    (b.Aliasing.pResourceAfter != nullptr && second == nullptr)) {
                    later.line = list_text(kMethod, "an aliasing barrier of an object that is not a live resource "
                                                    "(not recorded)");
                    continue;
                }
                b.Aliasing.pResourceBefore = first != nullptr ? first->host : nullptr;
                b.Aliasing.pResourceAfter = second != nullptr ? second->host : nullptr;
                hold_locked(l, first);
                hold_locked(l, second);
                break;
            }
            case D3D12_RESOURCE_BARRIER_TYPE_UAV: {
                const ResourceObject* const r = live_resource_locked(im, b.UAV.pResource);
                if (b.UAV.pResource != nullptr && r == nullptr) {
                    later.line = list_text(kMethod, "an unordered access barrier of an object that is not a live "
                                                    "resource (not recorded)");
                    continue;
                }
                b.UAV.pResource = r != nullptr ? r->host : nullptr;
                hold_locked(l, r);
                break;
            }
            default:
                later.line = "d3d12_xs command list ResourceBarrier: barrier type " +
                             hex32(static_cast<std::uint32_t>(b.Type)) + " not implemented (not recorded)";
                continue;
            }
            host.push_back(b);
        }
    } catch (...) {
        return 0u;
    }
    if (!host.empty()) {
        l->host->ResourceBarrier(static_cast<UINT>(host.size()), host.data());
    }
    return 0u;
}

// ---- copies (list.rs `copy_buffer_region`, `copy_texture_region`, `copy_resource`) ---------------------

// 0x78 CopyBufferRegion(dst, dst offset, src, src offset, bytes): on the host GPU.
void WINAPI list_copy_buffer_region(void* self, void* dst, UINT64 dst_offset, void* src, UINT64 src_offset,
                                    UINT64 bytes) noexcept {
    constexpr const char* kMethod = "CopyBufferRegion";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, kMethod)) {
        return;
    }
    ID3D12Resource* to = nullptr;
    ID3D12Resource* from = nullptr;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        to = use_locked(im, l, dst, kMethod, later.line);
        from = to != nullptr ? use_locked(im, l, src, kMethod, later.line) : nullptr;
        if (from != nullptr) {
            dst_offset += live_resource_locked(im, dst)->lead;  // ResourceObject::lead
            src_offset += live_resource_locked(im, src)->lead;
        }
    } catch (...) {
        return;
    }
    if (to != nullptr && from != nullptr) {
        l->host->CopyBufferRegion(to, dst_offset, from, src_offset, bytes);
    }
}

// 0x88 CopyResource(dst, src).
void WINAPI list_copy_resource(void* self, void* dst, void* src) noexcept {
    constexpr const char* kMethod = "CopyResource";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, kMethod)) {
        return;
    }
    ID3D12Resource* to = nullptr;
    ID3D12Resource* from = nullptr;
    std::uint64_t to_lead = 0;
    std::uint64_t from_lead = 0;
    std::uint64_t width = 0;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        to = use_locked(im, l, dst, kMethod, later.line);
        from = to != nullptr ? use_locked(im, l, src, kMethod, later.line) : nullptr;
        if (from != nullptr) {
            const ResourceObject* const d = live_resource_locked(im, dst);
            to_lead = d->lead;
            from_lead = live_resource_locked(im, src)->lead;
            width = d->desc.Width;
            if (const TitleTexture* const t = written_title(d); t != nullptr) {
                l->title.writes.push_back(SubresourceAccess{t->coherency, kAllSubresources, true});
            }
            note_copy_locked(im, l, d, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, TitleListRecord::Use::CopyDest);
            note_copy_locked(im, l, live_resource_locked(im, src), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             TitleListRecord::Use::Touch);
        }
    } catch (...) {
        return;
    }
    if (to != nullptr && from != nullptr) {
        if (to_lead != 0u || from_lead != 0u) {
            // Buffers whose host buffers begin before them (ResourceObject::lead): their own bytes only.
            l->host->CopyBufferRegion(to, to_lead, from, from_lead, width);
        } else {
            l->host->CopyResource(to, from);
        }
    }
}

namespace {

// Whether a copy into subresource `dst` of title texture `t` at (x, y, z) replaces it whole: at the origin, the
// box (or the source subresource or footprint, without one) at least the subresource's extent. Caller holds mu.
bool copy_covers(Impl* im, const TitleTexture& t, const D3D12_TEXTURE_COPY_LOCATION& dst, UINT x, UINT y, UINT z,
                 const D3D12_TEXTURE_COPY_LOCATION& src, const D3D12_BOX* box) noexcept {
    if (x != 0u || y != 0u || z != 0u) {
        return false;
    }
    const std::uint32_t mip = dst.SubresourceIndex % t.mips;
    const std::uint64_t width = std::max<std::uint64_t>(1u, t.host_desc.Width >> mip);
    const std::uint32_t height = std::max(1u, t.host_desc.Height >> mip);
    const std::uint32_t depth = t.host_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                    ? std::max(1u, static_cast<std::uint32_t>(t.host_desc.DepthOrArraySize) >> mip)
                                    : 1u;
    std::uint64_t w = 0;
    std::uint32_t h = 0;
    std::uint32_t d = 0;
    if (box != nullptr) {
        w = box->right > box->left ? box->right - box->left : 0u;
        h = box->bottom > box->top ? box->bottom - box->top : 0u;
        d = box->back > box->front ? box->back - box->front : 0u;
    } else if (src.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
        w = src.PlacedFootprint.Footprint.Width;
        h = src.PlacedFootprint.Footprint.Height;
        d = src.PlacedFootprint.Footprint.Depth;
    } else if (const ResourceObject* const s = live_resource_locked(im, src.pResource); s != nullptr) {
        const UINT mips = std::max<UINT>(1u, s->desc.MipLevels);
        const UINT smip = src.SubresourceIndex % mips;
        w = std::max<std::uint64_t>(1u, s->desc.Width >> smip);
        h = std::max(1u, s->desc.Height >> smip);
        d = s->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                ? std::max(1u, static_cast<std::uint32_t>(s->desc.DepthOrArraySize) >> smip)
                : 1u;
    }
    return w >= width && h >= height && d >= depth;
}

}  // namespace

// 0x80 CopyTextureRegion(dst, x, y, z, src, box): copy locations in the desktop layout (list.rs
// `CopyLocation`): a resource, then a subresource index or a placed footprint.
void WINAPI list_copy_texture_region(void* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                     const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) noexcept {
    constexpr const char* kMethod = "CopyTextureRegion";
    static_assert(sizeof(D3D12_TEXTURE_COPY_LOCATION) == 48);
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || dst == nullptr || src == nullptr || !recording(l, kMethod)) {
        return;
    }
    D3D12_TEXTURE_COPY_LOCATION to = *dst;
    D3D12_TEXTURE_COPY_LOCATION from = *src;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        to.pResource = use_locked(im, l, dst->pResource, kMethod, later.line);
        from.pResource = to.pResource != nullptr ? use_locked(im, l, src->pResource, kMethod, later.line) : nullptr;
        // A footprint in a buffer whose host buffer begins before it (ResourceObject::lead) moves by that much;
        // the host places footprints at 512-byte multiples only.
        for (auto [location, object] : {std::pair{&to, dst->pResource}, std::pair{&from, src->pResource}}) {
            if (location->pResource == nullptr || location->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
                continue;
            }
            const std::uint64_t lead = live_resource_locked(im, object)->lead;
            if (lead % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT != 0u) {
                later.line = list_text(kMethod, "a footprint in a buffer that does not start 64 KiB from its "
                                                "allocation's start, not at a 512-byte multiple of that boundary, is "
                                                "not implemented (not recorded)");
                to.pResource = nullptr;
                break;
            }
            location->PlacedFootprint.Offset += lead;
        }
        if (to.pResource != nullptr && from.pResource != nullptr && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
            if (const TitleTexture* const t = written_title(live_resource_locked(im, dst->pResource)); t != nullptr) {
                l->title.writes.push_back(SubresourceAccess{t->coherency, dst->SubresourceIndex,
                                                            copy_covers(im, *t, *dst, x, y, z, *src, box)});
            }
            note_copy_locked(im, l, live_resource_locked(im, dst->pResource), dst->SubresourceIndex,
                             TitleListRecord::Use::CopyDest);
        }
        if (to.pResource != nullptr && from.pResource != nullptr && src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
            note_copy_locked(im, l, live_resource_locked(im, src->pResource), src->SubresourceIndex,
                             TitleListRecord::Use::Touch);
        }
    } catch (...) {
        return;
    }
    if (to.pResource != nullptr && from.pResource != nullptr) {
        l->host->CopyTextureRegion(&to, x, y, z, &from, box);
    }
}

// ---- state (list.rs `state::heaps`, `index_buffer`, `vertex_buffers`) -----------------------------------

// 0x100 SetDescriptorHeaps(count, heaps): the shader-visible host heaps of shader-visible console heaps.
void WINAPI list_descriptor_heaps(void* self, UINT count, void* const* heaps) noexcept {
    constexpr const char* kMethod = "SetDescriptorHeaps";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, kMethod)) {
        return;
    }
    std::array<ID3D12DescriptorHeap*, 2> host{};
    if (count > host.size() || (heaps == nullptr && count != 0u)) {
        note(list_text(kMethod, "more than one view and one sampler heap (not recorded)"));
        return;
    }
    try {
        Later later;
        std::lock_guard lk{im->mu};
        for (UINT i = 0; i < count; ++i) {
            auto* const h = static_cast<DescriptorHeapObject*>(heaps[i]);
            if (!im->descriptor_heaps.contains(h)) {
                later.line = list_text(kMethod, "an object that is not a live descriptor heap (not recorded)");
                return;
            }
            if (h->host_gpu == nullptr) {
                later.line = list_text(kMethod, "a descriptor heap that is not shader-visible (not recorded)");
                return;
            }
            host[i] = h->host_gpu;
        }
    } catch (...) {
        return;
    }
    l->host->SetDescriptorHeaps(count, host.data());
}

// 0x178 IASetIndexBuffer(view): the buffer's console address as a host GPU address.
void WINAPI list_index_buffer(void* self, const D3D12_INDEX_BUFFER_VIEW* view) noexcept {
    constexpr const char* kMethod = "IASetIndexBuffer";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, kMethod)) {
        return;
    }
    if (view == nullptr) {
        l->host->IASetIndexBuffer(nullptr);
        return;
    }
    D3D12_INDEX_BUFFER_VIEW host = *view;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        if (!translate_locked(im, l, view->BufferLocation, view->SizeInBytes, kMethod, &host.BufferLocation,
                              later.line)) {
            return;
        }
    } catch (...) {
        return;
    }
    l->host->IASetIndexBuffer(&host);
}

// 0x180 IASetVertexBuffers(start, count, views).
void WINAPI list_vertex_buffers(void* self, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) noexcept {
    constexpr const char* kMethod = "IASetVertexBuffers";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, kMethod)) {
        return;
    }
    if (views == nullptr || count == 0u) {
        l->host->IASetVertexBuffers(start, count, nullptr);
        return;
    }
    std::vector<D3D12_VERTEX_BUFFER_VIEW> host;
    try {
        Later later;
        host.assign(views, views + count);
        std::lock_guard lk{im->mu};
        for (D3D12_VERTEX_BUFFER_VIEW& v : host) {
            if (!translate_locked(im, l, v.BufferLocation, v.SizeInBytes, kMethod, &v.BufferLocation, later.line)) {
                return;
            }
        }
    } catch (...) {
        return;
    }
    l->host->IASetVertexBuffers(start, count, host.data());
}

// ---- targets and clears (list.rs `state::targets`, `clear_rtv`, `clear_dsv`) ---------------------------

// 0x190 OMSetRenderTargets(count, handles, one range, depth): the records become host views, which the
// host reads now (host.rs keeps a ring of them for the same reason). One range: the handles follow the
// first at the console's render target descriptor size.
void WINAPI list_render_targets(void* self, UINT count, const UINT64* handles, BOOL one_range,
                                const UINT64* depth) noexcept {
    constexpr const char* kMethod = "OMSetRenderTargets";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr || !recording(l, kMethod)) {
        return;
    }
    if (count > kScratchTargets || (count != 0u && handles == nullptr)) {
        note(list_text(kMethod, "more than eight targets or no handles (not recorded)"));
        return;
    }
    try {
        Later later;
        std::lock_guard scratch{im->scratch_mu};
        if (!ensure_scratch_locked(im)) {
            later.line = list_text(kMethod, "the host has no view heap for targets (not recorded)");
            return;
        }
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, kScratchTargets> targets{};
        D3D12_CPU_DESCRIPTOR_HANDLE depth_view{};
        {
            std::lock_guard lk{im->mu};
            const D3D12_CPU_DESCRIPTOR_HANDLE base = im->scratch_rtv->GetCPUDescriptorHandleForHeapStart();
            std::vector<SubresourceAccess> bound;
            for (UINT i = 0; i < count; ++i) {
                const std::uint64_t handle =
                    one_range != FALSE ? handles[0] + static_cast<std::uint64_t>(i) * kDescriptorSizes[2] : handles[i];
                targets[i] = D3D12_CPU_DESCRIPTOR_HANDLE{base.ptr + static_cast<SIZE_T>(i) * im->rtv_increment};
                if (!target_view_locked(im, l, handle, false, targets[i], kMethod, later.line, &bound)) {
                    return;
                }
            }
            if (depth != nullptr) {
                depth_view = im->scratch_dsv->GetCPUDescriptorHandleForHeapStart();
                if (!target_view_locked(im, l, *depth, true, depth_view, kMethod, later.line, &bound)) {
                    return;
                }
            }
            // What a draw from now on writes (title_draw).
            l->title.targets = std::move(bound);
            l->title.targets_written = false;
        }
        l->host->OMSetRenderTargets(count, count != 0u ? targets.data() : nullptr, FALSE,
                                    depth != nullptr ? &depth_view : nullptr);
    } catch (...) {
    }
}

// 0x1a0 ClearRenderTargetView(handle, color, rect count, rects).
void WINAPI list_clear_rtv(void* self, UINT64 handle, const FLOAT* color, UINT count, const D3D12_RECT* rects) noexcept {
    constexpr const char* kMethod = "ClearRenderTargetView";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr || color == nullptr || !recording(l, kMethod)) {
        return;
    }
    try {
        Later later;
        std::lock_guard scratch{im->scratch_mu};
        if (!ensure_scratch_locked(im)) {
            later.line = list_text(kMethod, "the host has no view heap for targets (not recorded)");
            return;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE view = im->scratch_rtv->GetCPUDescriptorHandleForHeapStart();
        {
            std::lock_guard lk{im->mu};
            // A clear without rectangles replaces the view's subresources whole.
            if (!target_view_locked(im, l, handle, false, view, kMethod, later.line, &l->title.writes,
                                    rects == nullptr || count == 0u)) {
                return;
            }
        }
        l->host->ClearRenderTargetView(view, color, rects != nullptr ? count : 0u, rects);
    } catch (...) {
    }
}

// 0x198 ClearDepthStencilView(handle, flags, depth, stencil, rect count, rects).
void WINAPI list_clear_dsv(void* self, UINT64 handle, UINT flags, FLOAT depth, UINT8 stencil, UINT count,
                           const D3D12_RECT* rects) noexcept {
    constexpr const char* kMethod = "ClearDepthStencilView";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr || !recording(l, kMethod)) {
        return;
    }
    if ((flags & ~static_cast<UINT>(D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL)) != 0u) {
        note("d3d12_xs command list ClearDepthStencilView: clear flags " + hex32(flags) + " not implemented (not recorded)");
        return;
    }
    try {
        Later later;
        std::lock_guard scratch{im->scratch_mu};
        if (!ensure_scratch_locked(im)) {
            later.line = list_text(kMethod, "the host has no view heap for depth (not recorded)");
            return;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE view = im->scratch_dsv->GetCPUDescriptorHandleForHeapStart();
        {
            std::lock_guard lk{im->mu};
            // A depth clear may leave stencil (or a rectangle) as it was: not a whole replacement.
            if (!target_view_locked(im, l, handle, true, view, kMethod, later.line, &l->title.writes)) {
                return;
            }
        }
        l->host->ClearDepthStencilView(view, static_cast<D3D12_CLEAR_FLAGS>(flags), depth, stencil,
                                       rects != nullptr ? count : 0u, rects);
    } catch (...) {
    }
}

void title_draw(ListObject* l) noexcept {
    l->title.draws = true;
    if (!l->title.targets_written && !l->title.targets.empty()) {
        try {
            l->title.writes.insert(l->title.writes.end(), l->title.targets.begin(), l->title.targets.end());
            l->title.targets_written = true;
        } catch (...) {
        }
    }
}

}  // namespace detail

}  // namespace pz::abi::console_gpu
