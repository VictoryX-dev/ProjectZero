// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: console query heaps (device slot 0x138) and the command list's query methods
// (BeginQuery 0xe0, EndQuery 0xe8, ResolveQueryData 0xf0), over host query heaps.
//
// Layouts and slots after ReVIctory (GPL-3.0-or-later, commit 22c60db): crates/victory-gpu/src/query.rs (the
// heap object, its description - type, count, node mask - HEAP_IIDS and its 24-slot table), device.rs
// FUNCTIONS (0x138) and list.rs MORE_METHODS (0xe0 / 0xe8 `query_mark`, 0xf0 `resolve_queries`; the
// query types it names: occlusion 0, binary occlusion 1, timestamp 2, pipeline statistics 3, as on PC).
// Adapted to C++ for this runtime; no file of that project is copied.
//
// Where this differs from ReVIctory, and why: ReVIctory runs no query - its resolves write plausible values
// (a million samples passed, visible, the GPU clock then). Here every query runs on the host GPU in a host
// query heap of the same type and count, and a resolve writes the host's results into the title's buffer: the
// occlusion counts of what the host drew, the host queue's timestamps (the queue's GetTimestampFrequency is
// the host queue's, so they are in its units). Served: occlusion heaps (occlusion and binary occlusion
// queries) and timestamp heaps (timestamp queries). Refused and recorded: other heap types (pipeline and
// stream output statistics, the copy queue's timestamps, video), whose console results are not known to
// match the host's; a node mask; queries of another type than their heap's; resolves into no live buffer.

#include "console_internal.hpp"

#include <new>
#include <string>

namespace pz::abi::console_gpu {

namespace detail {

namespace {

// ID3D12QueryHeap, then the device child's (query.rs HEAP_IIDS).
constexpr std::array<GUID, 4> kQueryHeapIids = {{
    {0x0d9658aeu, 0xed45u, 0x469eu, {0xa6u, 0x1du, 0x97u, 0x0eu, 0xc5u, 0x83u, 0xcau, 0xb4u}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};
constexpr std::size_t kQueryHeapSlots = 24u;  // query.rs FUNCTIONS: Table<24>

QueryHeapObject* query_heap(void* self) noexcept {
    return static_cast<QueryHeapObject*>(self);
}

HRESULT WINAPI query_heap_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kQueryHeap, iid, is_one_of(iid, kQueryHeapIids) ? self : nullptr, out);
}

// object.rs `release_boxed`. Recorded commands hold the host heap themselves (hold_host_locked).
ULONG WINAPI query_heap_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    QueryHeapObject* const h = query_heap(self);
    {
        std::lock_guard lk{im->mu};
        if (im->query_heaps.erase(h) == 0u) {
            return 0u;
        }
        erase_private_data_locked(im, self);
    }
    h->host->Release();
    delete h;
    return 0u;
}

// query.rs FUNCTIONS: IUnknown 3, object 4, device child 1.
const std::array<Slot, kQueryHeapSlots> kQueryHeapTable = [] {
    auto f = d3d12_object_table<kQueryHeap>(std::make_index_sequence<kQueryHeapSlots>{});
    f[0] = slot(&query_heap_query_interface);
    f[2] = slot(&query_heap_release);
    f[7] = slot(&child_get_device);  // 0x38 GetDevice
    return f;
}();

ListObject* list(void* self) noexcept {
    return static_cast<ListObject*>(self);
}

std::string query_text(const char* method, const std::string& what) {
    return std::string{"d3d12_xs command list "} + method + ": " + what;
}

// The heap type a query type runs in (occlusion and binary occlusion in occlusion heaps, timestamps in
// timestamp heaps), or none for the types not served.
std::optional<D3D12_QUERY_HEAP_TYPE> heap_of(UINT type) noexcept {
    switch (type) {
    case D3D12_QUERY_TYPE_OCCLUSION:
    case D3D12_QUERY_TYPE_BINARY_OCCLUSION:
        return D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    case D3D12_QUERY_TYPE_TIMESTAMP:
        return D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    default:
        return std::nullopt;
    }
}

// The live query heap `heap` for a query of `type` at [first, first + count) recorded into `l` (its host heap
// held by the list's allocator), or null with `why` set. Caller holds mu.
ID3D12QueryHeap* use_query_heap_locked(Impl* im, ListObject* l, void* heap, UINT type, UINT first, UINT count,
                                       const char* method, std::string& why) {
    auto* const h = query_heap(heap);
    if (heap == nullptr || !im->query_heaps.contains(h)) {
        why = query_text(method, "an object that is not a live query heap (not recorded)");
        return nullptr;
    }
    const auto wanted = heap_of(type);
    if (!wanted.has_value()) {
        why = query_text(method, "query type " + std::to_string(type) + " is not implemented (not recorded)");
        return nullptr;
    }
    if (*wanted != h->desc.Type) {
        why = query_text(method, "query type " + std::to_string(type) + " in a query heap of type " +
                                     std::to_string(static_cast<unsigned>(h->desc.Type)) + " (not recorded)");
        return nullptr;
    }
    if (first >= h->desc.Count || count > h->desc.Count - first) {
        why = query_text(method, "queries past the end of their heap (not recorded)");
        return nullptr;
    }
    hold_host_locked(l, h->host);
    return h->host;
}

void mark(void* self, void* heap, UINT type, UINT index, bool begin) noexcept {
    const char* const method = begin ? "BeginQuery" : "EndQuery";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, method)) {
        return;
    }
    ID3D12QueryHeap* host = nullptr;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        host = use_query_heap_locked(im, l, heap, type, index, 1u, method, later.line);
        if (host != nullptr && begin && type == D3D12_QUERY_TYPE_TIMESTAMP) {
            later.line = query_text(method, "a timestamp query is ended, not begun (not recorded)");
            host = nullptr;
        }
    } catch (...) {
        return;
    }
    if (host == nullptr) {
        return;
    }
    if (begin) {
        l->host->BeginQuery(host, static_cast<D3D12_QUERY_TYPE>(type), index);
    } else {
        l->host->EndQuery(host, static_cast<D3D12_QUERY_TYPE>(type), index);
    }
}

}  // namespace

void free_query_heaps(Impl* im) noexcept {
    for (QueryHeapObject* h : im->query_heaps) {
        h->host->Release();
        delete h;
    }
    im->query_heaps.clear();
}

// 0x138 CreateQueryHeap(desc, iid, out) - query.rs `create`: a host query heap of the same type and count.
HRESULT WINAPI device_create_query_heap(void* /*self*/, const D3D12_QUERY_HEAP_DESC* desc, const GUID* iid,
                                        void** out) noexcept {
    constexpr const char* kMethod = "d3d12_xs device CreateQueryHeap (0x138): ";
    if (desc == nullptr) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kQueryHeapIids)) {
        return answer(kQueryHeap, iid, nullptr, out);
    }
    if (out != nullptr) {
        *out = nullptr;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    try {
        if (desc->Type != D3D12_QUERY_HEAP_TYPE_OCCLUSION && desc->Type != D3D12_QUERY_HEAP_TYPE_TIMESTAMP) {
            note(std::string{kMethod} + "query heap type " + std::to_string(static_cast<unsigned>(desc->Type)) +
                 " is not implemented (its console results are not known to match the host's; not made)");
            return E_NOTIMPL;
        }
        if (desc->NodeMask > 1u) {
            note(std::string{kMethod} + "node mask " + hex32(desc->NodeMask) + " (the device has one node; not made)");
            return E_INVALIDARG;
        }
        D3D12_QUERY_HEAP_DESC hd = *desc;
        hd.NodeMask = 0u;
        ComPtr<ID3D12QueryHeap> host;
        if (const HRESULT hr = im->host->CreateQueryHeap(&hd, IID_PPV_ARGS(&host)); FAILED(hr)) {
            note(std::string{kMethod} + "the host refused the query heap (" + hex32(static_cast<std::uint32_t>(hr)) +
                 "; not made)");
            return hr;
        }
        if (out == nullptr) {
            return S_FALSE;  // asked only whether creation would succeed
        }
        auto* h = new (std::nothrow) QueryHeapObject{};
        if (h == nullptr) {
            return E_OUTOFMEMORY;
        }
        h->object.functions = kQueryHeapTable.data();
        h->desc = *desc;
        h->host = host.Detach();
        {
            std::lock_guard lk{im->mu};
            im->query_heaps.insert(h);
        }
        return answer(kQueryHeap, iid, h, out);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0xe0 BeginQuery(heap, type, index) / 0xe8 EndQuery - list.rs `query_mark`: recorded on the host list.
void WINAPI list_begin_query(void* self, void* heap, UINT type, UINT index) noexcept {
    mark(self, heap, type, index, true);
}

void WINAPI list_end_query(void* self, void* heap, UINT type, UINT index) noexcept {
    mark(self, heap, type, index, false);
}

// 0xf0 ResolveQueryData(heap, type, first, count, buffer, offset) - list.rs `resolve_queries`: the host's
// results written into the title's buffer at `offset` (8 bytes a query) when the list runs. The buffer is in
// the copy destination state, as on PC.
void WINAPI list_resolve_query(void* self, void* heap, UINT type, UINT first, UINT count, void* buffer,
                               UINT64 offset) noexcept {
    constexpr const char* kMethod = "ResolveQueryData";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, kMethod)) {
        return;
    }
    ID3D12QueryHeap* host = nullptr;
    ID3D12Resource* to = nullptr;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        host = use_query_heap_locked(im, l, heap, type, first, count, kMethod, later.line);
        if (host == nullptr) {
            return;
        }
        ResourceObject* const r = live_resource_locked(im, buffer);
        if (r == nullptr || r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            later.line = query_text(kMethod, "a destination that is not a live buffer (not recorded)");
            return;
        }
        if (offset % 8u != 0u || offset > r->desc.Width || static_cast<std::uint64_t>(count) * 8u > r->desc.Width - offset) {
            later.line = query_text(kMethod, "results that do not fit their buffer at an 8-byte offset (not recorded)");
            return;
        }
        hold_host_locked(l, r->host);
        to = r->host;
        offset += r->lead;  // ResourceObject::lead
    } catch (...) {
        return;
    }
    l->host->ResolveQueryData(host, static_cast<D3D12_QUERY_TYPE>(type), first, count, to, offset);
}

}  // namespace detail

}  // namespace pz::abi::console_gpu
