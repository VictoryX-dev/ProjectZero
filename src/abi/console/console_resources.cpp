// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: console resources, descriptor heaps, views, descriptor copies and copyable
// footprints over host D3D12 objects of the console device's host device.
//
// Layouts, slot order and the console model follow ReVIctory (https://github.com/ReTerryDavis/ReVIctory,
// GPL-3.0-or-later, commit 22c60db): crates/victory-gpu/src/resource.rs (`Resource`, `ResourceDesc`,
// `HeapProperties`, `HeapDesc`, `Heap`, `create_heap`, `heap_desc`, HEAP_FUNCTIONS, `Backing::Placed`,
// `create_placed`, `create_committed`, `map`, `unmap`, `resource_desc`, `gpu_address`,
// `heap_properties`, RESOURCE_FUNCTIONS, `copyable_footprints`, `create_at_address`),
// crates/victory-gpu/src/descriptor.rs (`Heap`, `HeapDesc`, `increment`, `create_heap`, `desc`, `start`,
// FUNCTIONS, `RtvRecord`, `create_rtv` / `create_dsv` / `create_cbv` / `create_srv` / `create_uav` /
// `create_sampler`, `create_placed_srv` / `create_placed_uav`, `shape_of`, `copy`, `copy_simple`) and crates/victory-gpu/src/device.rs (`configure_virtual_memory`, the device slots).
// Adapted to C++ for this runtime; no file of that project is copied.
//
// Where this differs from ReVIctory, and why:
//   - ReVIctory backs every resource with host memory (a GPU address is that memory's CPU address)
//     and gives textures a host copy on first use. Here every resource is a host committed resource
//     and commands forward to the host at once. A buffer in a CPU-visible heap keeps its address
//     model: its console address is its persistent host mapping, which Map also returns. A resource in
//     a default heap has no CPU memory on the host; it gets a reserved, inaccessible range of address
//     space as its console address, so that addresses never collide, and Map refuses it (recorded).
//   - Descriptor memory is the title's to read and copy as on the console (zeroed memory, handles are
//     addresses, the console's descriptor sizes). View and sampler descriptors are made in host heaps
//     at the same index when the title creates or copies them through the device; ReVIctory also finds
//     records the title copies as bytes (write watching), which is not done here.
//   - Heaps and placed resources (resource.rs `Heap`, `create_heap`, `create_placed`) are host heaps and
//     host placed resources; a heap has a console address range as a committed resource has (see
//     HeapObject), placed resources lie in it at their offsets. Placed textures take the host's size and
//     alignment, which are not the console's texture layouts: a placement that does not fit on the host
//     and an overlap that involves a texture are refused and recorded (device_create_placed).
//   - Left out: GetResourceAllocationInfo (0xc8: sizes and alignments of the console's texture layouts,
//     which the host does not share), reserved resources (0xf0: tiled resources need the queue's tile
//     mappings, which do not exist here), unordered access views of placed textures without unordered
//     access (textures in the title's memory are kept coherent with it by the coherency component:
//     make_title_texture, upload_title_subresources, after resource.rs `fills` / `texture_at` and texture.rs;
//     one the host writes that cannot be detiled here keeps its contents on the host alone, a recorded
//     limit), the descriptor heap's memory placed by the title (ReVIctory infers
//     it from one title's call sites), console formats and texture layouts, and textures in CPU-visible
//     heaps. Each is a recorded gap.

#include "console_internal.hpp"

#include <cstdio>
#include <cstring>
#include <new>

#include "pz/graphics/console_texture_layout.hpp"

namespace pz::abi::console_gpu {

namespace detail {

namespace {

// ---- interface identifiers (public d3d12.h values, as resource.rs and descriptor.rs list them) ------

// ID3D12Resource, then the device child's (resource.rs RESOURCE_IIDS).
constexpr std::array<GUID, 4> kResourceIids = {{
    {0x696442beu, 0xa72eu, 0x4059u, {0xbcu, 0x79u, 0x5bu, 0x5cu, 0x98u, 0x04u, 0x0fu, 0xadu}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};
// ID3D12DescriptorHeap, then the device child's (descriptor.rs HEAP_IIDS).
constexpr std::array<GUID, 4> kDescriptorHeapIids = {{
    {0x8efb471du, 0x616cu, 0x4f49u, {0x90u, 0xf7u, 0x12u, 0x7bu, 0xb7u, 0x63u, 0xfau, 0x51u}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};

// ID3D12Heap, then the device child's (resource.rs HEAP_IIDS).
constexpr std::array<GUID, 4> kHeapIids = {{
    {0x6b3b2502u, 0x6e51u, 0x45b3u, {0x90u, 0xeeu, 0x98u, 0x84u, 0x26u, 0x5eu, 0x8du, 0xf3u}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};

constexpr std::size_t kResourceSlots = 32u;        // resource.rs RESOURCE_FUNCTIONS: Table<32>
constexpr std::size_t kHeapSlots = 24u;            // resource.rs HEAP_FUNCTIONS: Table<24>
constexpr std::size_t kDescriptorHeapSlots = 24u;  // descriptor.rs FUNCTIONS: Table<24>

constexpr std::uint64_t kReservationGranule = 64u << 10u;

// Desktop D3D12_HEAP_FLAGS and D3D12_RESOURCE_FLAGS; console bits beyond them are not served.
constexpr std::uint32_t kDesktopHeapFlags = 0x1ffdu;
constexpr std::uint32_t kDesktopResourceFlags = 0x1ffu;

// The record a view or sampler descriptor holds in descriptor memory: a tag, the kind of view, and
// what it views (the resource object or the constant buffer's address). The descriptor itself is the
// host's, at the same index of the heap's host heaps.
struct ViewRecord {
    std::uint32_t tag;
    std::uint32_t kind;
    std::uint64_t what;
};
static_assert(sizeof(ViewRecord) <= 16);
constexpr std::uint32_t kViewTag = 0x57567a70u;  // "pzVW"
enum ViewKind : std::uint32_t { kCbv = 1, kSrv = 2, kUav = 3, kSampler = 4 };

ResourceObject* resource(void* self) noexcept {
    return static_cast<ResourceObject*>(self);
}

DescriptorHeapObject* heap(void* self) noexcept {
    return static_cast<DescriptorHeapObject*>(self);
}

void note_hex(const char* what, std::uint32_t value, const char* tail) noexcept {
    try {
        note(std::string{what} + hex32(value) + tail);
    } catch (...) {
    }
}

// ---- the resource (resource.rs) ---------------------------------------------------------------------

HRESULT WINAPI resource_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kResource, iid, is_one_of(iid, kResourceIids) ? self : nullptr, out);
}

// Frees the resource's own parts; a placed resource's heap reference is the caller's to drop.
void free_resource(ResourceObject* r) noexcept {
    if (r->host != nullptr) {
        r->host->Release();
    }
    if (r->reserved != nullptr) {
        (void)VirtualFree(r->reserved, 0, MEM_RELEASE);
    }
    delete r;
}

ULONG WINAPI memory_heap_release(void* self) noexcept;

// object.rs `release_boxed`. Commands recorded and not yet run keep the host resource
// (AllocatorObject::held); the console address goes at once. A placed resource lets go of its heap
// (resource.rs `Backing::Placed` drop) after it is freed.
ULONG WINAPI resource_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    ResourceObject* const r = resource(self);
    HeapObject* const in = r->placed_in;
    {
        std::lock_guard lk{im->mu};
        if (im->resources.erase(r) == 0u) {
            return 0u;
        }
        if (in != nullptr) {
            in->placed.erase(r);
        } else if (const auto it = im->by_address.find(r->address); it != im->by_address.end() && it->second == r) {
            im->by_address.erase(it);
        }
        if (r->title != nullptr) {
            const auto [lo, hi] = im->title_textures.equal_range(r->address);
            for (auto it = lo; it != hi; ++it) {
                if (it->second == r) {
                    im->title_textures.erase(it);
                    break;
                }
            }
        }
        erase_private_data_locked(im, self);
    }
    // The coherency component keeps the host texture while GPU-owned data of it is not in the title's memory.
    if (r->title != nullptr && r->title->coherency != 0u && im->coherency != nullptr) {
        im->coherency->release_texture(r->title->coherency);
    }
    free_resource(r);
    if (in != nullptr) {
        (void)memory_heap_release(in);
    }
    return 0u;
}

// resource.rs `map`: the memory stays mapped. Here only a buffer in a CPU-visible heap has CPU
// memory: its persistent host mapping, which is also its console address. A null `out` only asks for
// residency.
HRESULT WINAPI resource_map(void* self, UINT subresource, const D3D12_RANGE* /*read*/, void** out) noexcept {
    ResourceObject* const r = resource(self);
    if (r->mapped == nullptr) {
        note("d3d12_xs resource Map: a resource the host CPU cannot reach (not in a CPU-visible heap) is not "
             "implemented");
        if (out != nullptr) {
            *out = nullptr;
        }
        return E_NOTIMPL;
    }
    if (subresource != 0u) {
        return E_INVALIDARG;  // a buffer has one subresource
    }
    if (out != nullptr) {
        *out = r->mapped;
    }
    return S_OK;
}

// resource.rs `unmap`: nothing to do, which is exactly right here as well - the host mapping stays,
// what the title wrote reaches the GPU with the next submission (host upload memory) and what the GPU
// wrote is there once its fence is reached (host readback memory).
void WINAPI resource_unmap(void* /*self*/, UINT /*subresource*/, const D3D12_RANGE* /*written*/) noexcept {}

// resource.rs `resource_desc`: the description written through the second argument (also returned).
D3D12_RESOURCE_DESC* WINAPI resource_desc(void* self, D3D12_RESOURCE_DESC* out) noexcept {
    if (out != nullptr) {
        *out = resource(self)->desc;
    }
    return out;
}

// resource.rs `gpu_address`: the console address (a CPU address), for textures as well.
UINT64 WINAPI resource_gpu_address(void* self) noexcept {
    return resource(self)->address;
}

// resource.rs `heap_properties`: either pointer may be null.
HRESULT WINAPI resource_heap_properties(void* self, D3D12_HEAP_PROPERTIES* properties, UINT* flags) noexcept {
    const ResourceObject* const r = resource(self);
    if (properties != nullptr) {
        *properties = r->heap;
    }
    if (flags != nullptr) {
        *flags = r->heap_flags;
    }
    return S_OK;
}

// resource.rs RESOURCE_FUNCTIONS: IUnknown 3, object 4, device child 1, resource 10 (7 as on PC, then
// 3 console ones). Left out: WriteToSubresource / ReadFromSubresource (0x60 / 0x68) and the console's.
const std::array<Slot, kResourceSlots> kResourceTable = [] {
    auto f = d3d12_object_table<kResource>(std::make_index_sequence<kResourceSlots>{});
    f[0] = slot(&resource_query_interface);
    f[2] = slot(&resource_release);
    f[7] = slot(&child_get_device);           // 0x38 GetDevice
    f[8] = slot(&resource_map);               // 0x40 Map
    f[9] = slot(&resource_unmap);             // 0x48 Unmap
    f[10] = slot(&resource_desc);             // 0x50 GetDesc
    f[11] = slot(&resource_gpu_address);      // 0x58 GetGPUVirtualAddress
    f[14] = slot(&resource_heap_properties);  // 0x70 GetHeapProperties
    return f;
}();

// ---- the heap (resource.rs `Heap`, `create_heap`, `heap_desc`, HEAP_FUNCTIONS) ------------------------------

HRESULT WINAPI memory_heap_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kHeap, iid, is_one_of(iid, kHeapIids) ? self : nullptr, out);
}

void free_memory_heap(HeapObject* h) noexcept {
    if (h->whole != nullptr) {
        h->whole->Release();
    }
    if (h->host != nullptr) {
        h->host->Release();
    }
    if (h->reserved != nullptr) {
        (void)VirtualFree(h->reserved, 0, MEM_RELEASE);
    }
    delete h;
}

// object.rs `release_boxed`. Every placed resource holds a reference, so none is left at the last one;
// host placed resources that recorded commands still hold keep the host heap themselves.
ULONG WINAPI memory_heap_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    auto* const h = static_cast<HeapObject*>(self);
    {
        std::lock_guard lk{im->mu};
        if (im->heaps.erase(h) == 0u) {
            return 0u;
        }
        if (const auto it = im->heaps_by_address.find(h->address); it != im->heaps_by_address.end() && it->second == h) {
            im->heaps_by_address.erase(it);
        }
        erase_private_data_locked(im, self);
    }
    free_memory_heap(h);
    return 0u;
}

// resource.rs `heap_desc`: the description written through the second argument (also returned).
D3D12_HEAP_DESC* WINAPI memory_heap_desc(void* self, D3D12_HEAP_DESC* out) noexcept {
    if (out != nullptr) {
        *out = static_cast<HeapObject*>(self)->desc;
    }
    return out;
}

// resource.rs HEAP_FUNCTIONS: IUnknown 3, object 4, device child 1, heap 1. Left out: the protected
// session getter of newer heap interfaces (ID3D12Heap1), which the console layout does not show.
const std::array<Slot, kHeapSlots> kHeapTable = [] {
    auto f = d3d12_object_table<kHeap>(std::make_index_sequence<kHeapSlots>{});
    f[0] = slot(&memory_heap_query_interface);
    f[2] = slot(&memory_heap_release);
    f[7] = slot(&child_get_device);  // 0x38 GetDevice
    f[8] = slot(&memory_heap_desc);  // 0x40 GetDesc
    return f;
}();

// Whether two byte ranges [a, a + an) and [b, b + bn) of one heap overlap.
bool overlaps(std::uint64_t a, std::uint64_t an, std::uint64_t b, std::uint64_t bn) noexcept {
    return a < b + bn && b < a + an;
}

// ---- the descriptor heap (descriptor.rs) -------------------------------------------------------------

HRESULT WINAPI heap_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kDescriptorHeap, iid, is_one_of(iid, kDescriptorHeapIids) ? self : nullptr, out);
}

void free_heap(DescriptorHeapObject* h) noexcept {
    if (h->host_gpu != nullptr) {
        h->host_gpu->Release();
    }
    if (h->host_cpu != nullptr) {
        h->host_cpu->Release();
    }
    if (h->memory != nullptr) {
        (void)VirtualFree(h->memory, 0, MEM_RELEASE);
    }
    delete h;
}

ULONG WINAPI heap_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    DescriptorHeapObject* const h = heap(self);
    {
        std::lock_guard lk{im->mu};
        if (im->descriptor_heaps.erase(h) == 0u) {
            return 0u;
        }
        im->heaps_by_start.erase(h->start);
        erase_private_data_locked(im, self);
    }
    free_heap(h);
    return 0u;
}

// descriptor.rs `desc`: written through the second argument (also returned).
D3D12_DESCRIPTOR_HEAP_DESC* WINAPI heap_desc(void* self, D3D12_DESCRIPTOR_HEAP_DESC* out) noexcept {
    if (out != nullptr) {
        *out = heap(self)->desc;
    }
    return out;
}

// descriptor.rs `start`: the same address for the CPU and the GPU start, returned as a value.
UINT64 WINAPI heap_start(void* self) noexcept {
    return heap(self)->start;
}

// descriptor.rs FUNCTIONS: IUnknown 3, object 4, device child 1, heap 3.
const std::array<Slot, kDescriptorHeapSlots> kDescriptorHeapTable = [] {
    auto f = d3d12_object_table<kDescriptorHeap>(std::make_index_sequence<kDescriptorHeapSlots>{});
    f[0] = slot(&heap_query_interface);
    f[2] = slot(&heap_release);
    f[7] = slot(&child_get_device);  // 0x38 GetDevice
    f[8] = slot(&heap_desc);         // 0x40 GetDesc
    f[9] = slot(&heap_start);        // 0x48 GetCPUDescriptorHandleForHeapStart
    f[10] = slot(&heap_start);       // 0x50 GetGPUDescriptorHandleForHeapStart
    return f;
}();

D3D12_CPU_DESCRIPTOR_HANDLE at(D3D12_CPU_DESCRIPTOR_HANDLE base, std::uint32_t index, std::uint32_t step) noexcept {
    return D3D12_CPU_DESCRIPTOR_HANDLE{base.ptr + static_cast<SIZE_T>(index) * step};
}

// ---- views (descriptor.rs) ---------------------------------------------------------------------------

std::string device_text(const char* method, const char* what) {
    return std::string{"d3d12_xs device "} + method + ": " + what;
}

std::string format_text(const char* method, std::uint32_t format) {
    return std::string{"d3d12_xs device "} + method + ": console format " + hex32(format) + " not implemented (not made)";
}

// The heap of `kind` that `handle` is a descriptor of, for a view method. Caller holds mu.
DescriptorHeapObject* view_heap_locked(Impl* im, std::uint64_t handle, std::uint32_t kind, const char* method,
                                       std::uint32_t* index, std::string& why) {
    DescriptorHeapObject* const h = heap_of_locked(im, handle, 1u, index);
    if (h == nullptr) {
        why = device_text(method, "a handle in no descriptor heap of the device (not made)");
        return nullptr;
    }
    if (static_cast<std::uint32_t>(h->desc.Type) != kind) {
        why = device_text(method, "a handle in a descriptor heap of another type (not made)");
        return nullptr;
    }
    return h;
}

void write_view_record(std::uint64_t handle, std::uint32_t kind, std::uint64_t what) noexcept {
    const ViewRecord record{kViewTag, kind, what};
    std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(handle)), &record, sizeof(record));
}

// After host descriptors were made in the heap's host heap that is not shader-visible: the
// shader-visible host heap gets them too.
void mirror_locked(Impl* im, const DescriptorHeapObject* h, std::uint32_t index, std::uint32_t count) noexcept {
    if (h->host_gpu != nullptr && count != 0u) {
        im->host->CopyDescriptorsSimple(count, at(h->gpu_base, index, h->host_increment),
                                        at(h->cpu_base, index, h->host_increment),
                                        static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(h->desc.Type));
    }
}

// The host resource of `r` for a view: null for null, false if `r` is not a live resource. Caller
// holds mu.
bool view_resource_locked(Impl* im, void* r, const char* method, ID3D12Resource** out, std::string& why) {
    *out = nullptr;
    if (r == nullptr) {
        return true;
    }
    ResourceObject* const live = live_resource_locked(im, r);
    if (live == nullptr) {
        why = device_text(method, "an object that is not a live resource (not made)");
        return false;
    }
    *out = live->host;
    return true;
}

// Target and depth views: the record is the view (descriptor.rs `create_rtv`, `create_dsv`).
void create_target_record(void* r, const void* desc, std::size_t desc_size, std::uint64_t handle, std::uint32_t kind,
                          std::uint32_t tag, const char* method) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        return;
    }
    try {
        Later later;
        std::lock_guard lk{im->mu};
        std::uint32_t index = 0;
        if (view_heap_locked(im, handle, kind, method, &index, later.line) == nullptr) {
            return;
        }
        ResourceObject* live = nullptr;
        if (r != nullptr && (live = live_resource_locked(im, r)) == nullptr) {
            later.line = device_text(method, "an object that is not a live resource (not made)");
            return;
        }
        if (r == nullptr && desc == nullptr) {
            later.line = device_text(method, "neither a resource nor a description (not made)");
            return;
        }
        if (desc != nullptr) {
            std::uint32_t format = 0;
            std::memcpy(&format, desc, sizeof(format));
            if (!desktop_format(format)) {
                later.line = format_text(method, format);
                return;
            }
        }
        TargetRecord record{};
        record.tag = tag;
        record.described = desc != nullptr ? 1u : 0u;
        record.resource = live;
        if (desc != nullptr) {
            std::memcpy(record.desc, desc, desc_size);
        }
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(handle)), &record, sizeof(record));
    } catch (...) {
    }
}

// A view or sampler: `make` makes the host descriptor at the handle's index of the heap's host heap
// that is not shader-visible (false: not made, `why` says why); the shader-visible one gets it too, and
// the descriptor memory gets the record.
template <typename Make>
void create_host_view(std::uint64_t handle, std::uint32_t heap_kind, const char* method, std::uint32_t view_kind,
                      std::uint64_t what, Make&& make) noexcept {
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return;
    }
    try {
        Later later;
        std::lock_guard lk{im->mu};
        std::uint32_t index = 0;
        DescriptorHeapObject* const h = view_heap_locked(im, handle, heap_kind, method, &index, later.line);
        if (h == nullptr) {
            return;
        }
        if (!make(im, at(h->cpu_base, index, h->host_increment), later.line)) {
            return;
        }
        mirror_locked(im, h, index, 1u);
        write_view_record(handle, view_kind, what);
    } catch (...) {
    }
}

// ---- descriptor copies (descriptor.rs `copy_simple`, `copy`) -----------------------------------------

void copy_simple(UINT count, std::uint64_t dst, std::uint64_t src, UINT kind, const char* method) noexcept {
    if (count == 0u) {
        return;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return;
    }
    if (kind == kUnboundedSamplers) {
        kind = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    }
    try {
        Later later;
        if (kind >= kUnboundedSamplers) {
            later.line = std::string{"d3d12_xs device "} + method + ": descriptor heap type " + hex32(kind) +
                         " unknown (not copied)";
            return;
        }
        std::lock_guard lk{im->mu};
        std::uint32_t to = 0;
        std::uint32_t from = 0;
        DescriptorHeapObject* const d = heap_of_locked(im, dst, count, &to);
        DescriptorHeapObject* const s = heap_of_locked(im, src, count, &from);
        if (d == nullptr || s == nullptr) {
            later.line = device_text(method, "a range in no descriptor heap of the device (not copied)");
            return;
        }
        if (static_cast<UINT>(d->desc.Type) != kind || static_cast<UINT>(s->desc.Type) != kind) {
            later.line = device_text(method, "a range in a descriptor heap of another type (not copied)");
            return;
        }
        std::memmove(reinterpret_cast<void*>(static_cast<std::uintptr_t>(dst)),
                     reinterpret_cast<const void*>(static_cast<std::uintptr_t>(src)),
                     static_cast<std::size_t>(count) * kDescriptorSizes[kind]);
        if (d->host_cpu != nullptr && s->host_cpu != nullptr) {
            im->host->CopyDescriptorsSimple(count, at(d->cpu_base, to, d->host_increment),
                                            at(s->cpu_base, from, s->host_increment),
                                            static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(kind));
            mirror_locked(im, d, to, count);
        }
    } catch (...) {
    }
}

}  // namespace

// ---- what recorded commands need (console_internal.hpp) ----------------------------------------------

bool desktop_format(std::uint32_t format) noexcept {
    return format <= 115u || (format >= 130u && format <= 132u);
}

ResourceObject* live_resource_locked(Impl* im, const void* r) noexcept {
    auto* const p = static_cast<ResourceObject*>(const_cast<void*>(r));
    return r != nullptr && im->resources.contains(p) ? p : nullptr;
}

std::uint64_t host_address_locked(Impl* im, std::uint64_t address, std::uint64_t len, ResourceObject** in) noexcept {
    if (in != nullptr) {
        *in = nullptr;
    }
    // A committed resource: console address ranges of their own, which never overlap.
    if (auto it = im->by_address.upper_bound(address); it != im->by_address.begin()) {
        --it;
        ResourceObject* const r = it->second;
        const std::uint64_t offset = address - r->address;
        if (offset < r->span) {
            if (len > r->span - offset) {
                return 0u;
            }
            if (in != nullptr) {
                *in = r;
            }
            if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                return 0u;  // a texture has no host GPU address
            }
            return r->host->GetGPUVirtualAddress() + r->lead + offset;
        }
    }
    // A placed buffer: the heap whose range the address lies in, then a buffer placed in it that holds all
    // `len` bytes. Buffers placed over the same bytes alias them on the host as on the console, so any of
    // them reaches the same memory; a texture there has no host GPU address.
    auto hit = im->heaps_by_address.upper_bound(address);
    if (hit == im->heaps_by_address.begin()) {
        return 0u;
    }
    --hit;
    const HeapObject* const h = hit->second;
    if (address - h->address >= h->span) {
        return 0u;
    }
    ResourceObject* texture = nullptr;
    for (ResourceObject* r : h->placed) {
        if (address < r->address || address - r->address >= r->span) {
            continue;
        }
        const std::uint64_t offset = address - r->address;
        if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            texture = r;
            continue;
        }
        if (len > r->span - offset) {
            continue;
        }
        if (in != nullptr) {
            *in = r;
        }
        return r->host->GetGPUVirtualAddress() + r->lead + offset;
    }
    if (in != nullptr) {
        *in = texture;
    }
    return 0u;
}

DescriptorHeapObject* heap_of_locked(Impl* im, std::uint64_t handle, std::uint32_t count, std::uint32_t* index) noexcept {
    auto it = im->heaps_by_start.upper_bound(handle);
    if (it == im->heaps_by_start.begin()) {
        return nullptr;
    }
    --it;
    DescriptorHeapObject* const h = it->second;
    const std::uint64_t offset = handle - h->start;
    if (offset % h->increment != 0u) {
        return nullptr;
    }
    const std::uint64_t i = offset / h->increment;
    if (i >= h->desc.NumDescriptors || count > h->desc.NumDescriptors - i) {
        return nullptr;
    }
    *index = static_cast<std::uint32_t>(i);
    return h;
}

void free_resource_objects(Impl* im) noexcept {
    // Resources first (placed ones name their heap), then the heaps.
    for (ResourceObject* r : im->resources) {
        free_resource(r);
    }
    im->resources.clear();
    im->by_address.clear();
    im->title_textures.clear();
    im->page_pools.clear();
    im->view_textures.clear();
    for (HeapObject* h : im->heaps) {
        free_memory_heap(h);
    }
    im->heaps.clear();
    im->heaps_by_address.clear();
    for (DescriptorHeapObject* h : im->descriptor_heaps) {
        free_heap(h);
    }
    im->descriptor_heaps.clear();
    im->heaps_by_start.clear();
    im->scratch_rtv.Reset();
    im->scratch_dsv.Reset();
}

// ---- device slots (device.rs FUNCTIONS) ----------------------------------------------------------------

namespace {

// What committed and placed creation share (resource.rs `hand_out_resource`): the checks of the heap
// type, the description and the state, each refusal recorded with `method`; console resource flags are
// recorded and left off the host description. Then the host description, the host's initial state and
// the clear value the host takes. S_OK, or the refusal's code.
HRESULT host_resource_desc(const char* method, const D3D12_HEAP_PROPERTIES& hp, const D3D12_RESOURCE_DESC& in,
                           UINT state, const D3D12_CLEAR_VALUE* clear, D3D12_RESOURCE_DESC& desc,
                           D3D12_RESOURCE_STATES& initial, const D3D12_CLEAR_VALUE*& host_clear) noexcept {
    const std::string head = std::string{"d3d12_xs device "} + method + ": ";
    desc = in;
    const bool buffer = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    if (hp.Type < D3D12_HEAP_TYPE_DEFAULT || hp.Type > D3D12_HEAP_TYPE_CUSTOM) {
        note_hex((head + "heap type ").c_str(), static_cast<std::uint32_t>(hp.Type), " not implemented");
        return E_NOTIMPL;
    }
    if (!buffer && !desktop_format(static_cast<std::uint32_t>(desc.Format))) {
        note_hex((head + "console format ").c_str(), static_cast<std::uint32_t>(desc.Format), " not implemented");
        return E_NOTIMPL;
    }
    if (static_cast<std::uint32_t>(desc.Layout) > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
        note_hex((head + "console texture layout ").c_str(), static_cast<std::uint32_t>(desc.Layout), " not implemented");
        return E_NOTIMPL;
    }
    if (!buffer && cpu_visible(hp)) {
        note(head + "a texture in a CPU-visible heap is not implemented (its host layout is not the console's)");
        return E_NOTIMPL;
    }
    if ((state & ~kDesktopStates) != 0u) {
        note_hex((head + "console resource state bits ").c_str(), state & ~kDesktopStates, " not implemented");
        return E_NOTIMPL;
    }
    if ((static_cast<std::uint32_t>(desc.Flags) & ~kDesktopResourceFlags) != 0u) {
        note_hex((head + "resource flags ").c_str(), static_cast<std::uint32_t>(desc.Flags) & ~kDesktopResourceFlags,
                 " are not implemented (the resource is created without them)");
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<std::uint32_t>(desc.Flags) & kDesktopResourceFlags);
    }
    // The host's fixed states of CPU-visible heaps (the console has none); a texture without the
    // buffer-only states (host.rs `texture_state`).
    initial = static_cast<D3D12_RESOURCE_STATES>(buffer ? state : state & ~kBufferOnlyStates);
    if (hp.Type == D3D12_HEAP_TYPE_UPLOAD) {
        initial = D3D12_RESOURCE_STATE_GENERIC_READ;
    } else if (hp.Type == D3D12_HEAP_TYPE_READBACK) {
        initial = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    // A clear value only means something to a target or depth texture; the host refuses it elsewhere.
    const bool takes_clear =
        !buffer && (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    host_clear =
        takes_clear && clear != nullptr && desktop_format(static_cast<std::uint32_t>(clear->Format)) ? clear : nullptr;
    return S_OK;
}

}  // namespace

// 0xd8 CreateCommittedResource(heap, heap flags, desc, state, clear value, iid, out) - resource.rs
// `create_committed`: a host committed resource of the same description.
HRESULT WINAPI device_create_committed(void* /*self*/, const D3D12_HEAP_PROPERTIES* heap_properties, UINT heap_flags,
                                       const D3D12_RESOURCE_DESC* desc_in, UINT state, const D3D12_CLEAR_VALUE* clear,
                                       const GUID* iid, void** out) noexcept {
    if (heap_properties == nullptr || desc_in == nullptr) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kResourceIids)) {
        return answer(kResource, iid, nullptr, out);
    }
    if (out != nullptr) {
        *out = nullptr;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    const D3D12_HEAP_PROPERTIES hp = *heap_properties;
    D3D12_RESOURCE_DESC desc{};
    D3D12_RESOURCE_STATES initial{};
    const D3D12_CLEAR_VALUE* host_clear = nullptr;
    const bool buffer = desc_in->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    if (const HRESULT hr =
            host_resource_desc("CreateCommittedResource", hp, *desc_in, state, clear, desc, initial, host_clear);
        FAILED(hr)) {
        return hr;
    }
    if ((heap_flags & ~kDesktopHeapFlags) != 0u) {
        note_hex("d3d12_xs device CreateCommittedResource: heap flags ", heap_flags & ~kDesktopHeapFlags,
                 " are not implemented (the resource is created without them)");
    }
    D3D12_HEAP_PROPERTIES host_heap = hp;
    host_heap.CreationNodeMask = 0u;
    host_heap.VisibleNodeMask = 0u;
    ComPtr<ID3D12Resource> host;
    if (const HRESULT hr = im->host->CreateCommittedResource(&host_heap,
                                                             static_cast<D3D12_HEAP_FLAGS>(heap_flags & kDesktopHeapFlags),
                                                             &desc, initial, host_clear, IID_PPV_ARGS(&host));
        FAILED(hr)) {
        return hr;
    }
    if (out == nullptr) {
        return S_FALSE;  // asked only whether creation would succeed
    }
    auto* r = new (std::nothrow) ResourceObject{};
    if (r == nullptr) {
        return E_OUTOFMEMORY;
    }
    r->object.functions = kResourceTable.data();
    r->desc = *desc_in;
    r->heap = hp;
    r->heap_flags = heap_flags;
    if (buffer && cpu_visible(hp)) {
        // The persistent mapping is the buffer's console address (GPU addresses are CPU addresses).
        const D3D12_RANGE nothing_read{0u, 0u};
        void* p = nullptr;
        if (const HRESULT hr = host->Map(0u, hp.Type == D3D12_HEAP_TYPE_READBACK ? nullptr : &nothing_read, &p);
            FAILED(hr) || p == nullptr) {
            delete r;
            return FAILED(hr) ? hr : E_UNEXPECTED;
        }
        r->mapped = static_cast<std::uint8_t*>(p);
        r->address = reinterpret_cast<std::uint64_t>(p);
        r->span = desc.Width;
    } else {
        const D3D12_RESOURCE_DESC host_desc = host->GetDesc();
        const D3D12_RESOURCE_ALLOCATION_INFO info = im->host->GetResourceAllocationInfo(0u, 1u, &host_desc);
        const std::uint64_t bytes = buffer ? desc.Width : info.SizeInBytes;
        if (bytes == 0u || bytes == UINT64_MAX) {
            delete r;
            return E_INVALIDARG;
        }
        r->span = bytes;
        const std::uint64_t reserve = (bytes + kReservationGranule - 1u) / kReservationGranule * kReservationGranule;
        r->reserved = VirtualAlloc(nullptr, static_cast<SIZE_T>(reserve), MEM_RESERVE, PAGE_NOACCESS);
        if (r->reserved == nullptr) {
            delete r;
            return E_OUTOFMEMORY;
        }
        r->address = reinterpret_cast<std::uint64_t>(r->reserved);
    }
    r->host = host.Detach();
    try {
        std::lock_guard lk{im->mu};
        im->resources.insert(r);
        im->by_address[r->address] = r;
        ++im->stats.resources_created;
    } catch (...) {
        free_resource(r);
        return E_OUTOFMEMORY;
    }
    return answer(kResource, iid, r, out);
}

// 0xe0 CreateHeap(desc, iid, out) - resource.rs `create_heap`: a host heap of the same description and
// the heap's console range (HeapObject). The console has no heap tiers; the host's are its own, and a
// description the host refuses (heap tier 1 and a heap for every kind of resource, say) fails with the
// host's code.
HRESULT WINAPI device_create_heap(void* /*self*/, const D3D12_HEAP_DESC* desc_in, const GUID* iid, void** out) noexcept {
    if (desc_in == nullptr) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kHeapIids)) {
        return answer(kHeap, iid, nullptr, out);
    }
    if (out != nullptr) {
        *out = nullptr;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    const D3D12_HEAP_DESC desc = *desc_in;
    const D3D12_HEAP_PROPERTIES& hp = desc.Properties;
    if (hp.Type < D3D12_HEAP_TYPE_DEFAULT || hp.Type > D3D12_HEAP_TYPE_CUSTOM) {
        note_hex("d3d12_xs device CreateHeap: heap type ", static_cast<std::uint32_t>(hp.Type), " not implemented");
        return E_NOTIMPL;
    }
    if (desc.SizeInBytes == 0u || (desc.Alignment != 0u && (desc.Alignment & (desc.Alignment - 1u)) != 0u)) {
        return E_INVALIDARG;  // resource.rs: an alignment that is not a power of two is invalid
    }
    const auto flags = static_cast<std::uint32_t>(desc.Flags);
    if ((flags & ~kDesktopHeapFlags) != 0u) {
        note_hex("d3d12_xs device CreateHeap: heap flags ", flags & ~kDesktopHeapFlags,
                 " are not implemented (the heap is created without them)");
    }
    D3D12_HEAP_DESC hd = desc;
    hd.Properties.CreationNodeMask = 0u;
    hd.Properties.VisibleNodeMask = 0u;
    hd.Flags = static_cast<D3D12_HEAP_FLAGS>(flags & kDesktopHeapFlags);
    ComPtr<ID3D12Heap> host;
    if (const HRESULT hr = im->host->CreateHeap(&hd, IID_PPV_ARGS(&host)); FAILED(hr)) {
        return hr;
    }
    // A heap the CPU reaches and that may hold buffers: a host buffer over all of it, mapped once.
    ComPtr<ID3D12Resource> whole;
    std::uint8_t* mapped = nullptr;
    if (cpu_visible(hp) && (hd.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS) == 0) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = desc.SizeInBytes;
        bd.Height = 1u;
        bd.DepthOrArraySize = 1u;
        bd.MipLevels = 1u;
        bd.SampleDesc.Count = 1u;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_RESOURCE_STATES state = hp.Type == D3D12_HEAP_TYPE_UPLOAD     ? D3D12_RESOURCE_STATE_GENERIC_READ
                                            : hp.Type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST
                                                                                  : D3D12_RESOURCE_STATE_COMMON;
        if (const HRESULT hr = im->host->CreatePlacedResource(host.Get(), 0u, &bd, state, nullptr, IID_PPV_ARGS(&whole));
            FAILED(hr)) {
            return hr;
        }
        const D3D12_RANGE nothing_read{0u, 0u};
        void* p = nullptr;
        if (const HRESULT hr = whole->Map(0u, hp.Type == D3D12_HEAP_TYPE_READBACK ? nullptr : &nothing_read, &p);
            FAILED(hr) || p == nullptr) {
            return FAILED(hr) ? hr : E_UNEXPECTED;
        }
        mapped = static_cast<std::uint8_t*>(p);
    }
    if (out == nullptr) {
        return S_FALSE;  // asked only whether creation would succeed
    }
    auto* h = new (std::nothrow) HeapObject{};
    if (h == nullptr) {
        return E_OUTOFMEMORY;
    }
    h->object.functions = kHeapTable.data();
    h->desc = desc;
    h->span = desc.SizeInBytes;
    if (mapped != nullptr) {
        h->mapped = mapped;
        h->address = reinterpret_cast<std::uint64_t>(mapped);
    } else {
        const std::uint64_t reserve =
            (desc.SizeInBytes + kReservationGranule - 1u) / kReservationGranule * kReservationGranule;
        h->reserved = VirtualAlloc(nullptr, static_cast<SIZE_T>(reserve), MEM_RESERVE, PAGE_NOACCESS);
        if (h->reserved == nullptr) {
            delete h;
            return E_OUTOFMEMORY;
        }
        h->address = reinterpret_cast<std::uint64_t>(h->reserved);
    }
    h->host = host.Detach();
    h->whole = whole.Detach();
    try {
        std::lock_guard lk{im->mu};
        im->heaps.insert(h);
        im->heaps_by_address[h->address] = h;
        ++im->stats.heaps_created;
    } catch (...) {
        free_memory_heap(h);
        return E_OUTOFMEMORY;
    }
    return answer(kHeap, iid, h, out);
}

// 0xe8 CreatePlacedResource(heap, offset, desc, state, clear value, iid, out) - resource.rs
// `create_placed`: a host placed resource at the same offset of the heap's host heap, with the heap's
// properties and flags, at the heap's console address plus the offset; it holds a reference to the heap.
//
// Where this differs from ReVIctory, and why: ReVIctory sizes a placed resource by the console's texture
// layouts (resource.rs `footprint`). Here the host resource takes the host's size and alignment, which for
// a buffer is the console's (its width, 64 KiB aligned) and for a texture is not. So a placement that does
// not fit the host's alignment or the heap is refused - a buffer's as invalid (E_INVALIDARG, the
// console's answer), a texture's as not implemented and recorded (its console placement may be valid) -
// and a texture whose host bytes would overlap another placed resource, or a resource whose host bytes
// would overlap a placed texture, is refused and recorded too: such an overlap may come from the host
// layout alone, and host memory shared by accident would be a silent corruption, not the title's
// aliasing. Buffers may alias each other (their sizes are exact).
HRESULT WINAPI device_create_placed(void* /*self*/, void* heap_in, UINT64 offset, const D3D12_RESOURCE_DESC* desc_in,
                                    UINT state, const D3D12_CLEAR_VALUE* clear, const GUID* iid, void** out) noexcept {
    constexpr const char* kMethod = "CreatePlacedResource";
    if (heap_in == nullptr || desc_in == nullptr) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kResourceIids)) {
        return answer(kResource, iid, nullptr, out);
    }
    if (out != nullptr) {
        *out = nullptr;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    auto* const h = static_cast<HeapObject*>(heap_in);
    // The heap, with the reference the placed resource will hold (dropped again on every refusal).
    try {
        Later later;
        std::lock_guard lk{im->mu};
        if (!im->heaps.contains(h)) {
            later.line = device_text(kMethod, "an object that is not a live heap (not made)");
            return E_INVALIDARG;
        }
        (void)add_ref(h);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    const auto refuse = [h](HRESULT hr) noexcept {
        (void)memory_heap_release(h);
        return hr;
    };
    const D3D12_HEAP_PROPERTIES hp = h->desc.Properties;
    D3D12_RESOURCE_DESC desc{};
    D3D12_RESOURCE_STATES initial{};
    const D3D12_CLEAR_VALUE* host_clear = nullptr;
    if (const HRESULT hr = host_resource_desc(kMethod, hp, *desc_in, state, clear, desc, initial, host_clear);
        FAILED(hr)) {
        return refuse(hr);
    }
    const bool buffer = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    const D3D12_RESOURCE_ALLOCATION_INFO info = im->host->GetResourceAllocationInfo(0u, 1u, &desc);
    if (info.SizeInBytes == 0u || info.SizeInBytes == UINT64_MAX || info.Alignment == 0u) {
        return refuse(E_INVALIDARG);
    }
    const std::uint64_t heap_bytes = h->desc.SizeInBytes;
    if (offset % info.Alignment != 0u || offset > heap_bytes || info.SizeInBytes > heap_bytes - offset) {
        if (buffer) {
            return refuse(E_INVALIDARG);
        }
        try {
            note(device_text(kMethod, "a texture whose host size and alignment do not fit its place in the heap is "
                                      "not implemented (host texture layouts are not the console's; not made)"));
        } catch (...) {
        }
        return refuse(E_NOTIMPL);
    }
    ComPtr<ID3D12Resource> host;
    if (const HRESULT hr = im->host->CreatePlacedResource(h->host, offset, &desc, initial, host_clear, IID_PPV_ARGS(&host));
        FAILED(hr)) {
        return refuse(hr);
    }
    if (out == nullptr) {
        return refuse(S_FALSE);  // asked only whether creation would succeed
    }
    auto* r = new (std::nothrow) ResourceObject{};
    if (r == nullptr) {
        return refuse(E_OUTOFMEMORY);
    }
    r->object.functions = kResourceTable.data();
    r->desc = *desc_in;
    r->heap = hp;
    r->heap_flags = static_cast<std::uint32_t>(h->desc.Flags);
    r->address = h->address + offset;
    r->span = buffer ? desc.Width : info.SizeInBytes;
    r->mapped = buffer && h->mapped != nullptr ? h->mapped + offset : nullptr;
    r->placed_in = h;
    r->heap_offset = offset;
    r->host_bytes = info.SizeInBytes;
    r->host = host.Detach();
    bool clash = false;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        for (const ResourceObject* other : h->placed) {
            const bool texture = other->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER;
            if ((!buffer || texture) && overlaps(offset, r->host_bytes, other->heap_offset, other->host_bytes)) {
                clash = true;
                later.line = device_text(kMethod, "a placed texture whose host bytes overlap another placed resource "
                                                  "(or a resource over a placed texture's host bytes) is not "
                                                  "implemented (host texture layouts are not the console's, so the "
                                                  "overlap may not be the title's; not made)");
                break;
            }
        }
        if (!clash) {
            im->resources.insert(r);
            h->placed.insert(r);
            ++im->stats.placed_resources_created;
        }
    } catch (...) {
        {
            std::lock_guard lk{im->mu};
            im->resources.erase(r);
            h->placed.erase(r);
        }
        free_resource(r);
        return refuse(E_OUTOFMEMORY);
    }
    if (clash) {
        free_resource(r);
        return refuse(E_NOTIMPL);
    }
    return answer(kResource, iid, r, out);
}

namespace {

// The heap over the title's allocation at `base` (a reference added for the caller), opened from the host
// the first time; S_OK, or a refusal (recorded by the caller).
HRESULT title_memory_heap(Impl* im, std::uint64_t base, HeapObject** out, std::string& why) noexcept {
    *out = nullptr;
    // A live one: taken only while it still has a reference (its last resource may be releasing it).
    const auto take = [im, base]() -> HeapObject* {
        const auto it = im->heaps_by_address.find(base);
        if (it == im->heaps_by_address.end() || !it->second->title_memory) {
            return nullptr;
        }
        std::uint32_t refs = it->second->object.refs.load(std::memory_order_acquire);
        while (refs != 0u) {
            if (it->second->object.refs.compare_exchange_weak(refs, refs + 1u, std::memory_order_acq_rel)) {
                return it->second;
            }
        }
        return nullptr;
    };
    {
        std::lock_guard lk{im->mu};
        if ((*out = take()) != nullptr) {
            return S_OK;
        }
    }
    ComPtr<ID3D12Device3> device3;
    if (FAILED(im->host.As(&device3))) {
        why = "the host device has no ID3D12Device3 (OpenExistingHeapFromAddress)";
        return E_NOTIMPL;
    }
    ComPtr<ID3D12Heap> host;
    if (const HRESULT hr = device3->OpenExistingHeapFromAddress(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(base)),
                                                                IID_PPV_ARGS(&host));
        FAILED(hr)) {
        why = "the host could not open the title's allocation as a heap (OpenExistingHeapFromAddress " +
              hex32(static_cast<std::uint32_t>(hr)) + ")";
        return hr;
    }
    auto* h = new (std::nothrow) HeapObject{};
    if (h == nullptr) {
        return E_OUTOFMEMORY;
    }
    h->object.functions = kHeapTable.data();
    h->object.refs.store(1u, std::memory_order_relaxed);
    h->desc = host->GetDesc();
    h->address = base;
    h->span = h->desc.SizeInBytes;
    h->mapped = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(base));
    h->title_memory = true;
    h->host = host.Detach();
    try {
        std::lock_guard lk{im->mu};
        if (HeapObject* const other = take(); other != nullptr) {
            free_memory_heap(h);  // opened meanwhile by another thread
            *out = other;
            return S_OK;
        }
        im->heaps.insert(h);
        im->heaps_by_address[base] = h;
    } catch (...) {
        free_memory_heap(h);
        return E_OUTOFMEMORY;
    }
    *out = h;
    return S_OK;
}

}  // namespace

namespace {

// Whether [address, address + bytes) is committed memory of this process.
bool committed_range(std::uint64_t address, std::uint64_t bytes) noexcept {
    std::uint64_t at = address;
    const std::uint64_t end = address + bytes;
    if (bytes == 0u || end < address) {
        return false;
    }
    while (at < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(at)), &mbi, sizeof(mbi)) == 0u ||
            mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
            return false;
        }
        at = reinterpret_cast<std::uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
}

// Where subresource (`mip`, `slice`) of a single-sampled, addressable layout lies in the texture's memory: a
// standard mip from its first block for its padded rows; a mip in the tail, the slice's tail block (at the
// slice's start, shared by every mip in it); a 3D texture, whose mips are spread over its depth slabs, the whole
// memory. The coherency component tracks CPU writes and GPU ownership by these bytes.
CoherencySubresource subresource_bytes(const graphics::console_texture::Layout& l, std::uint32_t mip,
                                       std::uint32_t slice) noexcept {
    if (l.desc.dimension == graphics::console_texture::Dimension::Tex3d || l.thick || mip >= l.mips.size()) {
        return CoherencySubresource{0u, l.size};
    }
    const auto& m = l.mips[mip];
    const std::uint64_t base = std::uint64_t{slice} * l.slice_size;
    std::uint64_t at = base + m.offset;
    std::uint64_t bytes = std::uint64_t{m.pitch} * m.rows * l.desc.element_bytes;
    if (m.tail.has_value()) {
        at = base;
        bytes = l.alignment;
    }
    if (at >= l.size) {
        return CoherencySubresource{0u, l.size};
    }
    return CoherencySubresource{at, std::min(bytes, l.size - at)};
}

// resource.rs `hand_out_resource` with `Backing::Address`: the console layout of `in` over the title's memory at
// `address`, a host texture of the same description, kept coherent with the memory by the coherency component
// (registered here, its subresources' bytes from subresource_bytes; TitleTexture). A texture the host writes
// (render target, depth, unordered access; resource.rs `fills` false) starts in the common state with the
// title's clear value (resource.rs `create_at_address`); one the title fills only, in the copy destination state
// until its first upload. A texture the host writes that this runtime cannot detile (several planes or samples,
// a pipe / bank XOR mode) is made host_only, as in ReVIctory: its contents on the host alone, a limit recorded
// once. What cannot be served is recorded with `method` and refused: a texture the title fills only that this
// runtime cannot detile. S_OK with `*out` (one reference) when `keep`, else S_FALSE once creation was shown to
// succeed.
HRESULT make_title_texture(Impl* im, const char* method, std::uint64_t address, const D3D12_RESOURCE_DESC& in,
                           const D3D12_CLEAR_VALUE* clear, bool keep, ResourceObject** out) {
    constexpr auto kHostWrites = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    *out = nullptr;
    const bool host_writes = (in.Flags & kHostWrites) != 0;
    std::string why;
    auto t = console_texture(in, why);
    if (!t.has_value()) {
        if (why.empty()) {
            return E_INVALIDARG;
        }
        note(device_text(method, (why + " in the title's own memory is not implemented (not made)").c_str()));
        return E_NOTIMPL;
    }
    const bool detilable = t->planes.size() == 1u && in.SampleDesc.Count <= 1u && t->planes[0].layout.addressable() &&
                           im->coherency != nullptr;
    const bool host_only = !detilable;
    if (host_only && !host_writes) {
        note(device_text(method, ("a texture of swizzle mode " + hex32(t->planes[0].layout.desc.swizzle) +
                                  ", several planes or samples in the title's own memory is not implemented (it "
                                  "cannot be detiled here; not made)")
                                     .c_str()));
        return E_NOTIMPL;
    }
    if (!committed_range(address, t->size)) {
        return E_INVALIDARG;  // the title's texture is not in its memory
    }
    constexpr D3D12_HEAP_PROPERTIES kDefault{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                             D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC host_in = in;
    host_in.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;  // the host's own layout; uploads detile into it
    host_in.Alignment = 0u;
    D3D12_RESOURCE_DESC desc{};
    D3D12_RESOURCE_STATES initial{};
    const D3D12_CLEAR_VALUE* host_clear = nullptr;
    const auto start = host_writes ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST;
    if (const HRESULT hr = host_resource_desc(method, kDefault, host_in, start, host_writes ? clear : nullptr, desc,
                                              initial, host_clear);
        FAILED(hr)) {
        return hr;
    }
    auto title = std::make_shared<TitleTexture>();
    if (const HRESULT hr = im->host->CreateCommittedResource(&kDefault, D3D12_HEAP_FLAG_NONE, &desc, start, host_clear,
                                                             IID_PPV_ARGS(&title->host));
        FAILED(hr)) {
        note(device_text(method, ("the host refused the texture (CreateCommittedResource " +
                                  hex32(static_cast<std::uint32_t>(hr)) + "; not made)")
                                     .c_str()));
        return hr;
    }
    if (!keep) {
        return S_FALSE;
    }
    if (host_only) {
        note(device_text(method, "a render target, depth or unordered access texture in the title's own memory that "
                                 "cannot be detiled here (several planes or samples, or a pipe / bank XOR swizzle mode) "
                                 "keeps its contents on the host alone: contents written by the GPU are not copied back "
                                 "to the title's memory, and what the title wrote there is not uploaded"));
    }
    title->layout = std::move(*t);
    title->address = address;
    title->host_desc = desc;
    title->host_only = host_only;
    title->gpu_writable = host_writes;
    title->mips = static_cast<std::uint32_t>(title->layout.planes[0].layout.mips.size());
    title->slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
    title->states.assign(static_cast<std::size_t>(title->mips) * title->slices, start);
    if (!host_only) {
        // The coherency component holds the texture while it needs it (uploads in flight, GPU-owned data).
        const auto& layout = title->layout.planes[0].layout;
        CoherencyTextureDesc cd;
        cd.address = static_cast<std::uintptr_t>(address);
        cd.span = title->layout.size;
        cd.gpu_writable = host_writes;
        for (std::uint32_t slice = 0; slice < title->slices; ++slice) {
            for (std::uint32_t mip = 0; mip < title->mips; ++mip) {
                cd.subresources.push_back(subresource_bytes(layout, mip, slice));
            }
        }
        const auto h = im->coherency->register_texture(cd, title);
        if (!h.has_value()) {
            note(device_text(method, ("the coherency of a texture in the title's own memory refused it (" +
                                      std::string{h.error().message} + "; not made)")
                                         .c_str()));
            return E_OUTOFMEMORY;
        }
        title->coherency = *h;
    }
    auto* r = new (std::nothrow) ResourceObject{};
    if (r == nullptr) {
        if (title->coherency != 0u) {
            im->coherency->release_texture(title->coherency);
        }
        return E_OUTOFMEMORY;
    }
    r->object.functions = kResourceTable.data();
    r->desc = in;
    r->heap = kDefault;
    r->address = address;
    r->span = title->layout.size;
    r->host = title->host.Get();
    r->host->AddRef();
    r->title = std::move(title);
    try {
        std::lock_guard lk{im->mu};
        im->resources.insert(r);
        im->title_textures.emplace(address, r);
        ++im->stats.resources_at_address;
        im->stats.title_textures_coherent += r->title->coherency != 0u ? 1u : 0u;
    } catch (...) {
        {
            std::lock_guard lk{im->mu};
            im->resources.erase(r);
        }
        if (r->title->coherency != 0u) {
            im->coherency->release_texture(r->title->coherency);
        }
        free_resource(r);
        return E_OUTOFMEMORY;
    }
    *out = r;
    return S_OK;
}

bool same_texture(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) noexcept {
    return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout && a.Flags == b.Flags;
}

// descriptor.rs `create_placed_srv` for a texture, resource.rs `texture_at`: the title texture at `address`
// with description `d` (one the title made with 0x428, else one made now and kept for the run), or null with
// the refusal recorded by make_title_texture.
ResourceObject* texture_at(Impl* im, const char* method, std::uint64_t address, const D3D12_RESOURCE_DESC& d) {
    {
        std::lock_guard lk{im->mu};
        const auto [lo, hi] = im->title_textures.equal_range(address);
        for (auto it = lo; it != hi; ++it) {
            if (same_texture(it->second->desc, d)) {
                return it->second;
            }
        }
    }
    ResourceObject* r = nullptr;
    if (make_title_texture(im, method, address, d, nullptr, true, &r) != S_OK) {
        return nullptr;
    }
    r->object.refs.store(1u, std::memory_order_relaxed);  // held by the runtime until shut_down
    try {
        std::lock_guard lk{im->mu};
        im->view_textures.push_back(r);
    } catch (...) {
    }
    return r;
}

}  // namespace

// 0x3f8 - resource.rs `create_committed3`: the committed creation of the enhanced-barrier interfaces, its
// description a D3D12_RESOURCE_DESC1 (the plain one first). As ReVIctory does, the host resource starts in
// the common state (layouts are not tracked). A protected session or castable formats are not implemented:
// refused and recorded, not dropped.
HRESULT WINAPI device_create_committed3(void* self, const D3D12_HEAP_PROPERTIES* heap, UINT heap_flags,
                                        const void* desc1, UINT /*layout*/, const D3D12_CLEAR_VALUE* clear,
                                        void* protected_session, UINT castable_count, const UINT* /*castable*/,
                                        const GUID* iid, void** out) noexcept {
    if (desc1 == nullptr) {
        return E_INVALIDARG;
    }
    if (protected_session != nullptr || castable_count != 0u) {
        note("d3d12_xs device CreateCommittedResource3 (0x3f8): a protected session or castable formats are not "
             "implemented (not made)");
        if (out != nullptr) {
            *out = nullptr;
        }
        return E_NOTIMPL;
    }
    D3D12_RESOURCE_DESC desc{};
    std::memcpy(&desc, desc1, sizeof(desc));  // D3D12_RESOURCE_DESC1 starts as the plain description
    return device_create_committed(self, heap, heap_flags, &desc, 0u /* common */, clear, iid, out);
}

// 0x250 (address, page count, handle out) - resource.rs `register_page_pool`: a pool of 64 KiB pages the title
// maps into tiled resources by page index, kept as its first address and page count; the handle is its index
// plus one. As in ReVIctory nothing else reads a pool here: tiled resources (0xf0) are refused, so no mapping
// names one. The address must be 64 KiB aligned and the count nonzero.
HRESULT WINAPI device_register_page_pool(void* /*self*/, UINT64 address, UINT pages, UINT_PTR* out) noexcept {
    if (out == nullptr || pages == 0u || address % kReservationGranule != 0u) {
        return E_INVALIDARG;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    try {
        std::lock_guard lk{im->mu};
        im->page_pools.emplace_back(std::pair{address, pages});
        *out = im->page_pools.size();
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x258 (handle) - resource.rs `unregister_page_pool`: E_INVALIDARG for a handle that names no registered pool.
HRESULT WINAPI device_unregister_page_pool(void* /*self*/, UINT_PTR handle) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    std::lock_guard lk{im->mu};
    if (handle == 0u || handle > im->page_pools.size() || !im->page_pools[handle - 1u].has_value()) {
        return E_INVALIDARG;
    }
    im->page_pools[handle - 1u].reset();
    return S_OK;
}

// 0x428 (address, D3D12_RESOURCE_DESC1, initial barrier layout, clear value, iid, out) - resource.rs
// `create_at_address`: a resource over memory the title mapped itself, as CreatePlacedResourceX with enhanced
// barriers. GPU addresses are CPU addresses, so the resource is that memory: GetGPUVirtualAddress and Map
// answer the title's address, views and commands that name the address reach it.
//
// Here a buffer is a host placed buffer in a host heap opened over the title's allocation
// (ID3D12Device3::OpenExistingHeapFromAddress; one heap per allocation, shared by the resources in it), so
// the host GPU reads and writes the title's own bytes without staging copies. What that costs depends on the
// adapter (GraphicsStats::adapter_memory, title_buffer_bytes_*): on a UMA adapter it is zero copy, the GPU
// reaching the memory in place; on a discrete adapter every GPU read and write of it crosses PCIe to system
// memory and residency may cost - no copies are made, but it is not free. A host buffer is placed at a 64 KiB boundary of its
// heap: an address that is not 64 KiB from its allocation's start is refused and recorded. A texture is a
// host texture whose contents uploads bring over from the title's memory before each submission that
// follows a change (make_title_texture, upload_title_subresources). Heap properties answer a default heap, as
// ReVIctory's do.
HRESULT WINAPI device_create_at_address(void* /*self*/, UINT64 address, const void* desc1, UINT /*layout*/,
                                        const D3D12_CLEAR_VALUE* clear, const GUID* iid, void** out) noexcept {
    constexpr const char* kMethod = "resource at an address (0x428)";
    if (desc1 == nullptr || address == 0u) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kResourceIids)) {
        return answer(kResource, iid, nullptr, out);
    }
    if (out != nullptr) {
        *out = nullptr;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    D3D12_RESOURCE_DESC in{};
    std::memcpy(&in, desc1, sizeof(in));  // D3D12_RESOURCE_DESC1 starts as the plain description
    try {
        if (in.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            ResourceObject* r = nullptr;
            if (const HRESULT hr = make_title_texture(im, kMethod, address, in, clear, out != nullptr, &r); hr != S_OK) {
                return hr;
            }
            return answer(kResource, iid, r, out);
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), &mbi, sizeof(mbi)) == 0u ||
            mbi.State != MEM_COMMIT || in.Width == 0u) {
            return E_INVALIDARG;  // no memory of the title's there
        }
        const auto base = reinterpret_cast<std::uint64_t>(mbi.AllocationBase);
        const std::uint64_t at = address - base;
        // A host buffer starts at a 64 KiB boundary of its heap: one that does not is placed at the boundary
        // before it and reached `lead` bytes in (ResourceObject::lead).
        const std::uint64_t lead = at % kReservationGranule;
        const std::uint64_t offset = at - lead;
        if (in.Width > UINT64_MAX - lead) {
            return E_INVALIDARG;
        }
        constexpr D3D12_HEAP_PROPERTIES kDefault{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                 D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC desc{};
        D3D12_RESOURCE_STATES initial{};
        const D3D12_CLEAR_VALUE* host_clear = nullptr;
        if (const HRESULT hr = host_resource_desc(kMethod, kDefault, in, 0u, clear, desc, initial, host_clear); FAILED(hr)) {
            return hr;
        }
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;  // what a heap opened from an address holds
        desc.Width = lead + in.Width;
        HeapObject* h = nullptr;
        std::string why;
        if (const HRESULT hr = title_memory_heap(im, base, &h, why); FAILED(hr)) {
            if (!why.empty()) {
                note(device_text(kMethod, (why + "; not made").c_str()));
            }
            return hr;
        }
        const auto refuse = [h](HRESULT hr) noexcept {
            (void)memory_heap_release(h);
            return hr;
        };
        if (offset > h->span || desc.Width > h->span - offset) {
            return refuse(E_INVALIDARG);  // beyond the title's allocation
        }
        ComPtr<ID3D12Resource> host;
        if (const HRESULT hr = im->host->CreatePlacedResource(h->host, offset, &desc, initial, nullptr, IID_PPV_ARGS(&host));
            FAILED(hr)) {
            note(device_text(kMethod, ("the host refused the buffer over the title's memory (CreatePlacedResource " +
                                       hex32(static_cast<std::uint32_t>(hr)) + "; not made)")
                                          .c_str()));
            return refuse(hr);
        }
        if (out == nullptr) {
            return refuse(S_FALSE);  // asked only whether creation would succeed
        }
        auto* r = new (std::nothrow) ResourceObject{};
        if (r == nullptr) {
            return refuse(E_OUTOFMEMORY);
        }
        r->object.functions = kResourceTable.data();
        r->desc = in;
        r->heap = kDefault;
        r->heap_flags = 0u;
        r->address = address;
        r->span = in.Width;
        r->mapped = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(address));
        r->placed_in = h;
        r->heap_offset = offset;
        r->host_bytes = desc.Width;
        r->lead = lead;
        r->host = host.Detach();
        try {
            std::lock_guard lk{im->mu};
            im->resources.insert(r);
            h->placed.insert(r);
            ++im->stats.resources_at_address;
            if (im->stats.adapter_memory == kAdapterMemoryUma || im->stats.adapter_memory == kAdapterMemoryCacheCoherentUma) {
                im->stats.title_buffer_bytes_in_place += in.Width;
            } else if (im->stats.adapter_memory == kAdapterMemoryDiscrete) {
                im->stats.title_buffer_bytes_over_bus += in.Width;
            }
        } catch (...) {
            {
                std::lock_guard lk{im->mu};
                im->resources.erase(r);
                h->placed.erase(r);
            }
            free_resource(r);
            return refuse(E_OUTOFMEMORY);
        }
        return answer(kResource, iid, r, out);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

namespace {

// The console's view description of placed memory: the desktop description (40 bytes), then the address,
// then console words nothing here reads (descriptor.rs `shape_of`).
struct PlacedViewDesc {
    std::uint8_t view[40];
    std::uint64_t address;
    std::uint32_t console[4];
};
static_assert(sizeof(PlacedViewDesc) == 64);
static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) == 40 && sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) == 40);

// The bytes per element of a buffer view: the structure's, 4 for a raw view, else the format's.
std::uint32_t view_stride(std::uint32_t format, std::uint32_t structure, bool raw) noexcept {
    if (structure != 0u) {
        return structure;
    }
    if (raw) {
        return 4u;
    }
    const auto f = pz::graphics::console_texture::format(format);
    return f.has_value() && f->block == 1u && desktop_format(format) ? f->element_bytes : 0u;
}

// A buffer view of a buffer `lead` bytes into its host buffer (ResourceObject::lead): its first element
// counted from the host buffer's start. False (with `why`) when the lead is not a whole number of elements.
bool lead_view(std::uint64_t lead, std::uint32_t stride, UINT64& first, const char* method, std::string& why) {
    if (stride == 0u || lead % stride != 0u) {
        why = device_text(method, "a buffer view of a buffer that does not start 64 KiB from its allocation's start, "
                                  "whose elements do not line up with that boundary, is not implemented (not made)");
        return false;
    }
    first += lead / stride;
    return true;
}

// descriptor.rs `create_placed_srv` / `create_placed_uav`: a view of placed memory, by address. Here a buffer
// view is made on the live buffer that holds the viewed bytes (committed, placed or at an address), with
// its first element counted from that buffer's start, so the view reads exactly the bytes at the title's
// address. A shader resource view of a texture is made on the title texture at that address with that
// description (resource.rs `texture_at`: made on first use and kept for the run); an unordered access view of a
// texture likewise when its description allows unordered access (the texture is then gpu_writable). One of a
// texture without it, an acceleration structure, a counter or bytes in no live buffer is refused and recorded.
void create_placed_view(bool unordered, const D3D12_RESOURCE_DESC* resource, const void* view_in,
                        std::uint64_t handle) noexcept {
    const char* const method = unordered ? "placed unordered access view (0x238)" : "placed shader resource view (0x230)";
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return;
    }
    try {
        Later later;
        if (resource == nullptr || view_in == nullptr) {
            later.line = device_text(method, "no description (not made)");
            return;
        }
        PlacedViewDesc pv{};
        std::memcpy(&pv, view_in, sizeof(pv));
        if (resource->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (unordered && (resource->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
                later.line = device_text(method, "an unordered access view of a texture in the title's own memory "
                                                 "without unordered access is not implemented (its contents come from "
                                                 "the title's memory; not made)");
                return;
            }
            ResourceObject* const r = texture_at(im, method, pv.address, *resource);
            if (r == nullptr) {
                return;
            }
            if (unordered) {
                // A texture with unordered access is gpu_writable (make_title_texture): the view writes its host copy.
                D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                std::memcpy(&uv, pv.view, sizeof(uv));
                device_create_uav(nullptr, r, nullptr, &uv, handle);
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC tv{};
                std::memcpy(&tv, pv.view, sizeof(tv));
                device_create_srv(nullptr, r, &tv, handle);
            }
            std::lock_guard lk{im->mu};
            ++im->stats.placed_views_created;
            return;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        std::uint64_t first = 0;
        std::uint32_t count = 0;
        std::uint32_t stride = 0;
        std::uint32_t format = 0;
        if (unordered) {
            std::memcpy(&uav, pv.view, sizeof(uav));
            if (uav.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
                later.line = device_text(method, "a buffer view of another view dimension (not made)");
                return;
            }
            if (uav.Buffer.CounterOffsetInBytes != 0u) {
                later.line = device_text(method, "a view with a counter is not implemented (not made)");
                return;
            }
            first = uav.Buffer.FirstElement;
            count = uav.Buffer.NumElements;
            format = static_cast<std::uint32_t>(uav.Format);
            stride = view_stride(format, uav.Buffer.StructureByteStride, (uav.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0);
        } else {
            std::memcpy(&srv, pv.view, sizeof(srv));
            if (srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
                later.line = device_text(method, "a view of another dimension than a buffer is not implemented (not made)");
                return;
            }
            first = srv.Buffer.FirstElement;
            count = srv.Buffer.NumElements;
            format = static_cast<std::uint32_t>(srv.Format);
            stride = view_stride(format, srv.Buffer.StructureByteStride, (srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0);
        }
        if (stride == 0u) {
            later.line = format_text(method, format);
            return;
        }
        if (count == 0u || first > (UINT64_MAX - pv.address) / stride ||
            static_cast<std::uint64_t>(count) > (UINT64_MAX - pv.address - first * stride) / stride) {
            later.line = device_text(method, "an empty or overflowing range (not made)");
            return;
        }
        const std::uint64_t start = pv.address + first * stride;
        const std::uint64_t bytes = static_cast<std::uint64_t>(count) * stride;
        std::lock_guard lk{im->mu};
        std::uint32_t index = 0;
        DescriptorHeapObject* const h =
            view_heap_locked(im, handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, method, &index, later.line);
        if (h == nullptr) {
            return;
        }
        ResourceObject* in = nullptr;
        if (host_address_locked(im, start, bytes, &in) == 0u || in == nullptr) {
            later.line = device_text(method, "bytes in no live buffer (not made)");
            return;
        }
        if ((start - in->address + in->lead) % stride != 0u) {
            later.line = device_text(method, "bytes that do not start at an element of their buffer (not made)");
            return;
        }
        const std::uint64_t host_first = (start - in->address + in->lead) / stride;
        const D3D12_CPU_DESCRIPTOR_HANDLE to = at(h->cpu_base, index, h->host_increment);
        if (unordered) {
            uav.Buffer.FirstElement = host_first;
            im->host->CreateUnorderedAccessView(in->host, nullptr, &uav, to);
        } else {
            srv.Buffer.FirstElement = host_first;
            im->host->CreateShaderResourceView(in->host, &srv, to);
        }
        mirror_locked(im, h, index, 1u);
        write_view_record(handle, unordered ? kUav : kSrv, reinterpret_cast<std::uint64_t>(in));
        ++im->stats.placed_views_created;
    } catch (...) {
    }
}

}  // namespace

void WINAPI device_create_placed_srv(void* /*self*/, const D3D12_RESOURCE_DESC* resource, const void* view,
                                     UINT64 handle) noexcept {
    create_placed_view(false, resource, view, handle);
}

void WINAPI device_create_placed_uav(void* /*self*/, const D3D12_RESOURCE_DESC* resource, const void* view,
                                     UINT64 handle) noexcept {
    create_placed_view(true, resource, view, handle);
}

// ---- coherency of title textures (console_coherency.hpp) ------------------------------------------------

namespace {

// How long a transfer of title-texture data may take on the host GPU.
constexpr DWORD kTransferTimeoutMs = 10000u;

std::uint64_t domain_completed(Impl* im, CoherencyQueue domain) noexcept {
    if (domain == 0u || domain >= Impl::kCoherencyDomains) {
        return 0u;
    }
    ID3D12Fence* const f = im->coherency_fences[domain].load(std::memory_order_acquire);
    return f != nullptr ? f->GetCompletedValue() : 0u;
}

// Whether `domain`'s queue reaches `value` only after a wait (queue_wait) queued before it for a fence value no
// queue was asked to signal and the fence has not reached: one a CPU thread must signal (possibly the one waiting
// here). Takes wait_mu only.
bool stalled_behind_cpu_signal(Impl* im, CoherencyQueue domain, std::uint64_t value) noexcept {
    std::lock_guard wl{im->wait_mu};
    for (const Impl::QueueWaitRecord& w : im->queue_waits) {
        if (w.domain != domain || w.position >= value || w.fence->GetCompletedValue() >= w.value) {
            continue;
        }
        const auto signalled = std::find_if(im->gpu_signalled.begin(), im->gpu_signalled.end(),
                                            [&](const auto& s) { return s.first == w.fence.Get(); });
        if (signalled == im->gpu_signalled.end() || signalled->second < w.value) {
            return true;
        }
    }
    return false;
}

// A CPU wait for `value` of `domain`'s fence. Runs on a faulting thread: takes no provider lock.
FenceWait domain_wait(Impl* im, CoherencyQueue domain, std::uint64_t value) noexcept {
    if (domain == 0u || domain >= Impl::kCoherencyDomains) {
        return FenceWait::Failed;
    }
    ID3D12Fence* const f = im->coherency_fences[domain].load(std::memory_order_acquire);
    if (f == nullptr) {
        return FenceWait::Failed;
    }
    if (f->GetCompletedValue() >= value) {
        return FenceWait::Reached;
    }
    HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (e == nullptr) {
        return FenceWait::Failed;
    }
    if (FAILED(f->SetEventOnCompletion(value, e))) {
        CloseHandle(e);
        return FenceWait::Failed;
    }
    // In short slices: between them, whether the queue is held behind a wait for a fence only a CPU signal moves.
    constexpr DWORD kSliceMs = 2u;
    for (DWORD waited = 0; waited < kTransferTimeoutMs; waited += kSliceMs) {
        if (WaitForSingleObject(e, kSliceMs) == WAIT_OBJECT_0) {
            CloseHandle(e);
            return FenceWait::Reached;
        }
        if (stalled_behind_cpu_signal(im, domain, value)) {
            // The host sets the event once the queue runs on: the handle stays open.
            im->stall_seen.store(true, std::memory_order_relaxed);
            return FenceWait::Stalled;
        }
    }
    // The host may still set the event: the handle stays open.
    return f->GetCompletedValue() >= value ? FenceWait::Reached : FenceWait::Failed;
}

// The upload objects (a direct host queue, its allocator, list and fence: the upload domain). Caller holds
// upload_mu.
bool ensure_upload_objects_locked(Impl* im) noexcept {
    if (im->upload_queue != nullptr) {
        return true;
    }
    if (im->upload_failed) {
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(im->host->CreateCommandQueue(&qd, IID_PPV_ARGS(&im->upload_queue))) ||
        FAILED(im->host->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&im->upload_allocator))) ||
        FAILED(im->host->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, im->upload_allocator.Get(), nullptr,
                                           IID_PPV_ARGS(&im->upload_list))) ||
        FAILED(im->upload_list->Close()) ||
        FAILED(im->host->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&im->upload_fence)))) {
        im->upload_queue.Reset();
        im->upload_failed = true;
        return false;
    }
    im->upload_fence->AddRef();
    im->coherency_fences[im->upload_domain].store(im->upload_fence.Get(), std::memory_order_release);
    return true;
}

// texture.rs `upload`: the coherency component's upload. Every requested subresource is detiled from the
// title's memory into one staging buffer at the host's copyable footprints and copied into its host texture on
// the upload queue, which then signals the upload domain's next value (returned; 0 when nothing could be
// recorded: nothing runs, the component tries again at the next submission). The previous upload's staging
// buffer goes once its value was reached. Runs from before_submission with no provider lock held; takes
// upload_mu, then title_state_mu around the barriers that read and set the host states.
std::uint64_t upload_title_subresources(Impl* im, std::span<const UploadRequest> requests) noexcept {
    try {
        std::lock_guard ul{im->upload_mu};
        if (!ensure_upload_objects_locked(im)) {
            return 0u;
        }
        if (im->upload_fence->GetCompletedValue() < im->upload_value &&
            FAILED(im->upload_fence->SetEventOnCompletion(im->upload_value, nullptr))) {
            return 0u;
        }
        im->upload_held.clear();
        im->upload_staging.clear();
        if (FAILED(im->upload_allocator->Reset()) || FAILED(im->upload_list->Reset(im->upload_allocator.Get(), nullptr))) {
            return 0u;
        }
        struct Piece {
            TitleTexture* t;
            UINT sub;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
            UINT rows;
            std::span<const std::uint8_t> tiled;
        };
        std::vector<Piece> pieces;
        pieces.reserve(requests.size());
        UINT64 total = 0;
        for (const UploadRequest& r : requests) {
            auto* t = static_cast<TitleTexture*>(r.host);
            Piece p{t, r.subresource, {}, 0u, r.texture_memory};
            UINT64 row_bytes = 0;
            UINT64 bytes = 0;
            const UINT64 at = (total + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1u) &
                              ~static_cast<UINT64>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1u);
            im->host->GetCopyableFootprints(&t->host_desc, r.subresource, 1u, at, &p.fp, &p.rows, &row_bytes, &bytes);
            if (bytes == UINT64_MAX || bytes == 0u) {
                return 0u;
            }
            total = p.fp.Offset + bytes;
            pieces.push_back(p);
        }
        constexpr D3D12_HEAP_PROPERTIES kUpload{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC sd{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, total, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
                                     {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> staging;
        std::uint8_t* mapped = nullptr;
        bool made = total != 0u &&
                    SUCCEEDED(im->host->CreateCommittedResource(&kUpload, D3D12_HEAP_FLAG_NONE, &sd,
                                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                IID_PPV_ARGS(&staging))) &&
                    SUCCEEDED(staging->Map(0u, nullptr, reinterpret_cast<void**>(&mapped)));
        for (std::size_t i = 0; i < pieces.size() && made; ++i) {
            const Piece& p = pieces[i];
            const auto& layout = p.t->layout.planes[0].layout;
            const std::size_t row = p.fp.Footprint.RowPitch;
            made = layout
                       .detile(p.tiled, p.sub % p.t->mips, p.sub / p.t->mips,
                               std::span<std::uint8_t>{mapped + p.fp.Offset, static_cast<std::size_t>(total - p.fp.Offset)},
                               row, row * p.rows)
                       .has_value();
        }
        if (mapped != nullptr) {
            staging->Unmap(0u, nullptr);
        }
        if (!made) {
            (void)im->upload_list->Close();
            note("d3d12_xs: a texture in the title's own memory could not be uploaded (its staging buffer or its "
                 "detiling failed)");
            return 0u;
        }
        std::lock_guard sl{im->title_state_mu};
        std::vector<D3D12_RESOURCE_BARRIER> before;
        std::vector<D3D12_RESOURCE_BARRIER> after;
        for (const Piece& p : pieces) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = p.t->host.Get();
            b.Transition.Subresource = p.sub;
            const D3D12_RESOURCE_STATES state = p.t->states[p.sub];
            // A texture the title fills only is read from then on; one the host writes goes back to its state.
            const D3D12_RESOURCE_STATES then = p.t->gpu_writable ? state : kTitleTextureRead;
            if (state != D3D12_RESOURCE_STATE_COPY_DEST) {
                b.Transition.StateBefore = state;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                before.push_back(b);
            }
            if (then != D3D12_RESOURCE_STATE_COPY_DEST) {
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                b.Transition.StateAfter = then;
                after.push_back(b);
            }
        }
        if (!before.empty()) {
            im->upload_list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
        }
        for (const Piece& p : pieces) {
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = p.t->host.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = p.sub;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = staging.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = p.fp;
            im->upload_list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        if (!after.empty()) {
            im->upload_list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
        }
        if (FAILED(im->upload_list->Close())) {
            im->upload_failed = true;
            return 0u;
        }
        ID3D12CommandList* const lists[] = {im->upload_list.Get()};
        im->upload_queue->ExecuteCommandLists(1u, lists);
        for (const Piece& p : pieces) {
            if (!p.t->gpu_writable) {
                p.t->states[p.sub] = kTitleTextureRead;
            }
        }
        im->upload_staging.push_back(std::move(staging));
        if (FAILED(im->upload_queue->Signal(im->upload_fence.Get(), im->upload_value + 1u))) {
            return 0u;
        }
        return ++im->upload_value;
    } catch (...) {
        return 0u;
    }
}

// The readback objects (a direct host queue, its allocator, list and fence). Caller holds readback_mu.
bool ensure_readback_objects_locked(Impl* im) noexcept {
    if (im->readback_queue != nullptr) {
        return true;
    }
    if (im->readback_failed || im->host == nullptr) {
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(im->host->CreateCommandQueue(&qd, IID_PPV_ARGS(&im->readback_queue))) ||
        FAILED(im->host->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&im->readback_allocator))) ||
        FAILED(im->host->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, im->readback_allocator.Get(), nullptr,
                                           IID_PPV_ARGS(&im->readback_list))) ||
        FAILED(im->readback_list->Close()) ||
        FAILED(im->host->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&im->readback_fence)))) {
        im->readback_queue.Reset();
        im->readback_failed = true;
        return false;
    }
    return true;
}

std::optional<bool> read_back_title_copy(Impl* im, TitleTexture* t, std::uint32_t sub, std::uint64_t offset,
                                         std::span<std::uint8_t> range, TitleTexture::GpuUser& pending);

// texture.rs `readback`: the coherency component's readback of subresource `sub` of title texture `host`, whose GPU
// writes completed (the component waited for them). The subresource is copied into a readback buffer at its
// copyable footprint on the readback queue, only that copy is waited for, and it is tiled into `range` (bytes
// [offset, offset + size) of the texture's memory; the component hands the host's view of the pages when there is
// one). Runs on the thread that touched the memory, under readback_mu alone (title_state_mu around recording).
//
// Other queues (D3D12, "Executing and synchronizing command lists" and "Using resource barriers"): a subresource in
// a read state is copied in that state - the title's read states of its GPU-written textures are held with
// COPY_SOURCE added (with_copy_source), and read states combine, so lists on other queues may read it meanwhile -
// and one in COMMON by implicit promotion to COPY_SOURCE (which decays when the copy ran); only from a write state
// is it transitioned to COPY_SOURCE and back. Either way the copy waits for the queues with work on the subresource
// still in flight (TitleTexture::gpu_users - exactly those, never every queue), and a later submission that writes
// it or changes its state waits on the GPU for the copy (readback_value): the copy never overlaps a write or a
// transition of it.
bool read_back_title_subresource(Impl* im, void* host, std::uint32_t sub, std::uint64_t offset,
                                 std::span<std::uint8_t> range) noexcept {
    try {
        auto* const t = static_cast<TitleTexture*>(host);
        const auto& layout = t->layout.planes[0].layout;
        if (sub >= t->states.size() || offset > layout.size || range.size() > layout.size - offset) {
            return false;
        }
        for (;;) {
            TitleTexture::GpuUser pending{};
            const auto copied = read_back_title_copy(im, t, sub, offset, range, pending);
            if (copied.has_value()) {
                return *copied;
            }
            // A queue with work on the subresource in flight that the component did not wait for (it was submitted
            // after the component looked: the component does not take this result, and asks again): its fence first.
            if (domain_wait(im, static_cast<CoherencyQueue>(pending.domain), pending.value) != FenceWait::Reached) {
                return false;
            }
        }
    } catch (...) {
        return false;
    }
}

// One attempt of read_back_title_subresource: the copy and its result, or nothing when a queue that wrote the
// subresource or changed its host state has not completed that work (`pending`, waited for by the caller with no
// lock held).
std::optional<bool> read_back_title_copy(Impl* im, TitleTexture* t, std::uint32_t sub, std::uint64_t offset,
                                         std::span<std::uint8_t> range, TitleTexture::GpuUser& pending) {
    {
        const auto& layout = t->layout.planes[0].layout;
        std::lock_guard rl{im->readback_mu};
        if (!ensure_readback_objects_locked(im)) {
            return false;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows = 0;
        UINT64 row_bytes = 0;
        UINT64 bytes = 0;
        im->host->GetCopyableFootprints(&t->host_desc, sub, 1u, 0u, &fp, &rows, &row_bytes, &bytes);
        if (bytes == 0u || bytes == UINT64_MAX) {
            return false;
        }
        if (im->readback_capacity < bytes) {
            constexpr D3D12_HEAP_PROPERTIES kReadback{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                      D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, bytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
                                         {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            im->readback_buffer.Reset();
            im->readback_capacity = 0u;
            if (FAILED(im->host->CreateCommittedResource(&kReadback, D3D12_HEAP_FLAG_NONE, &rd,
                                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&im->readback_buffer)))) {
                return false;
            }
            im->readback_capacity = bytes;
        }
        if (FAILED(im->readback_allocator->Reset()) ||
            FAILED(im->readback_list->Reset(im->readback_allocator.Get(), nullptr))) {
            return false;
        }
        {
            std::lock_guard sl{im->title_state_mu};
            std::erase_if(t->gpu_users, [&](const TitleTexture::GpuUser& e) {
                return domain_completed(im, static_cast<CoherencyQueue>(e.domain)) >= e.value;
            });
            const auto busy = std::find_if(t->gpu_users.begin(), t->gpu_users.end(), [&](const TitleTexture::GpuUser& e) {
                return e.subresource == sub || e.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            });
            if (busy != t->gpu_users.end()) {
                pending = *busy;
                (void)im->readback_list->Close();  // nothing recorded: closed, so the allocator may be reset again
                return std::nullopt;
            }
            // From a read state (it holds COPY_SOURCE) or COMMON (promoted) the copy needs no transition.
            const D3D12_RESOURCE_STATES state = t->states[sub];
            const bool transition =
                state != D3D12_RESOURCE_STATE_COMMON && (state & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = t->host.Get();
            b.Transition.Subresource = sub;
            b.Transition.StateBefore = state;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            if (transition) {
                im->readback_list->ResourceBarrier(1u, &b);
            }
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = im->readback_buffer.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = t->host.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = sub;
            im->readback_list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
            if (transition) {
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                im->readback_list->ResourceBarrier(1u, &b);
            }
            if (FAILED(im->readback_list->Close())) {
                return false;
            }
            ID3D12CommandList* const lists[] = {im->readback_list.Get()};
            im->readback_queue->ExecuteCommandLists(1u, lists);
            if (FAILED(im->readback_queue->Signal(im->readback_fence.Get(), im->readback_value + 1u))) {
                return false;
            }
            ++im->readback_value;
            t->readback_value = im->readback_value;
        }
        if (im->readback_fence->GetCompletedValue() < im->readback_value) {
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (e == nullptr) {
                return false;
            }
            if (FAILED(im->readback_fence->SetEventOnCompletion(im->readback_value, e)) ||
                WaitForSingleObject(e, kTransferTimeoutMs) != WAIT_OBJECT_0) {
                // The host may still set the event: the handle stays open; the copy is not waited for again.
                im->readback_failed = true;
                return false;
            }
            CloseHandle(e);
        }
        std::uint8_t* mapped = nullptr;
        const D3D12_RANGE read{0u, static_cast<SIZE_T>(bytes)};
        if (FAILED(im->readback_buffer->Map(0u, &read, reinterpret_cast<void**>(&mapped)))) {
            return false;
        }
        // Tiled into a copy of the texture's memory holding `range` at its place (tile() writes the subresource's
        // bytes of a whole texture span), then that part copied out.
        std::vector<std::uint8_t> whole(static_cast<std::size_t>(layout.size));
        std::memcpy(whole.data() + offset, range.data(), range.size());
        const std::size_t row = fp.Footprint.RowPitch;
        const bool tiled =
            layout
                .tile(whole, sub % t->mips, sub / t->mips,
                      std::span<const std::uint8_t>{mapped + fp.Offset, static_cast<std::size_t>(bytes - fp.Offset)}, row,
                      row * rows)
                .has_value();
        const D3D12_RANGE written{0u, 0u};
        im->readback_buffer->Unmap(0u, &written);
        if (!tiled) {
            return false;
        }
        std::memcpy(range.data(), whole.data() + offset, range.size());
        return true;
    }
}

}  // namespace

void make_title_coherency_locked(Impl* im) {
    if (im->coherency != nullptr) {
        return;
    }
    CoherencyTransfers t;
    t.completed_fence = [im](CoherencyQueue d) { return domain_completed(im, d); };
    t.wait_fence = [im](CoherencyQueue d, std::uint64_t v) { return domain_wait(im, d, v); };
    t.upload = [im](std::span<const UploadRequest> r) { return upload_title_subresources(im, r); };
    t.readback = [im](void* host, std::uint32_t sub, std::uint64_t offset, std::span<std::uint8_t> range) {
        return read_back_title_subresource(im, host, sub, offset, range);
    };
    CoherencyEnvironment& env = im->coherency_environment;
    std::unique_ptr<CpuChangeSource> changes =
        env.changes != nullptr ? std::move(env.changes)
                               : make_change_source([](std::span<const std::uint8_t> page) {
                                     return graphics::console_texture::contents_hash(page);
                                 });
    // Copied, not moved: a component made again (another device after a teardown) gets the same resolver.
    BackingResolver resolver = env.resolver.backing_of ? env.resolver : private_memory_resolver();
    im->coherency = std::make_unique<ConsoleCoherency>(std::move(t), std::move(changes), std::move(resolver));
    im->upload_domain = im->coherency->register_queue(memory::CompletionDomainType::CopyQueue);
    im->coherency->set_upload_queue(im->upload_domain);
    if (env.attach_gate) {
        env.attach_gate(im->coherency.get());
    }
}

CoherencyQueue add_coherency_domain(Impl* im, ID3D12Fence* fence) noexcept {
    if (im->coherency == nullptr || fence == nullptr) {
        return 0u;
    }
    const CoherencyQueue d = im->coherency->register_queue(memory::CompletionDomainType::GraphicsQueue);
    if (d == 0u || d >= Impl::kCoherencyDomains) {
        return 0u;
    }
    fence->AddRef();
    im->coherency_fences[d].store(fence, std::memory_order_release);
    return d;
}

void release_title_coherency(Impl* im) noexcept {
    {
        std::lock_guard ul{im->upload_mu};
        if (im->upload_fence != nullptr && im->upload_fence->GetCompletedValue() < im->upload_value) {
            if (HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr); e != nullptr) {
                if (SUCCEEDED(im->upload_fence->SetEventOnCompletion(im->upload_value, e))) {
                    (void)WaitForSingleObject(e, 5000u);
                }
                CloseHandle(e);
            }
        }
    }
    std::unique_ptr<ConsoleCoherency> coherency;
    {
        std::lock_guard lk{im->mu};
        coherency = std::move(im->coherency);
        if (coherency != nullptr) {
            im->coherency_final = coherency->counters();
        }
    }
    if (coherency != nullptr && im->coherency_environment.attach_gate) {
        im->coherency_environment.attach_gate(nullptr);
    }
    // Closed pages open again; the host textures it kept go.
    coherency.reset();
    std::lock_guard ul{im->upload_mu};
    im->upload_held.clear();
    im->upload_staging.clear();
    im->upload_list.Reset();
    im->upload_allocator.Reset();
    im->upload_queue.Reset();
    im->upload_fence.Reset();
    std::lock_guard rl{im->readback_mu};
    im->readback_buffer.Reset();
    im->readback_list.Reset();
    im->readback_allocator.Reset();
    im->readback_queue.Reset();
    {
        std::lock_guard sl{im->title_state_mu};  // a submission reads it under title_state_mu (readback_value)
        im->readback_fence.Reset();
    }
    for (auto& f : im->coherency_fences) {
        if (ID3D12Fence* const fence = f.exchange(nullptr); fence != nullptr) {
            fence->Release();
        }
    }
    // The queue waits kept for stall detection hold the host fences they wait for: they go with the component.
    std::lock_guard wl{im->wait_mu};
    im->queue_waits.clear();
    im->gpu_signalled.clear();
}

// 0x70 CreateDescriptorHeap(desc, iid, out) - descriptor.rs `create_heap`: zeroed descriptor memory of
// the console's descriptor size; view and sampler heaps also get their host heaps.
HRESULT WINAPI device_create_descriptor_heap(void* /*self*/, const D3D12_DESCRIPTOR_HEAP_DESC* desc_in, const GUID* iid,
                                             void** out) noexcept {
    if (desc_in == nullptr) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kDescriptorHeapIids)) {
        return answer(kDescriptorHeap, iid, nullptr, out);
    }
    if (out != nullptr) {
        *out = nullptr;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    D3D12_DESCRIPTOR_HEAP_DESC desc = *desc_in;
    if (static_cast<std::uint32_t>(desc.Type) == kUnboundedSamplers) {
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;  // descriptor.rs: kept as a plain sampler heap
    }
    if (static_cast<std::uint32_t>(desc.Type) >= kUnboundedSamplers) {
        return E_INVALIDARG;
    }
    if ((desc.Flags & ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0) {
        note_hex("d3d12_xs device CreateDescriptorHeap: heap flags ",
                 static_cast<std::uint32_t>(desc.Flags & ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE),
                 " are not implemented (the heap is created without them)");
    }
    const std::uint32_t increment = kDescriptorSizes[desc.Type];
    const std::uint64_t bytes = static_cast<std::uint64_t>(increment) * std::max<std::uint32_t>(desc.NumDescriptors, 1u);
    const bool views = desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    const bool visible = views && (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    ComPtr<ID3D12DescriptorHeap> host_cpu;
    ComPtr<ID3D12DescriptorHeap> host_gpu;
    if (views) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{desc.Type, std::max<UINT>(desc.NumDescriptors, 1u),
                                      D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        if (const HRESULT hr = im->host->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&host_cpu)); FAILED(hr)) {
            return hr;
        }
        if (visible) {
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (const HRESULT hr = im->host->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&host_gpu)); FAILED(hr)) {
                return hr;
            }
        }
    }
    if (out == nullptr) {
        return S_FALSE;
    }
    void* memory = VirtualAlloc(nullptr, static_cast<SIZE_T>(bytes), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (memory == nullptr) {
        return E_OUTOFMEMORY;
    }
    auto* h = new (std::nothrow) DescriptorHeapObject{};
    if (h == nullptr) {
        (void)VirtualFree(memory, 0, MEM_RELEASE);
        return E_OUTOFMEMORY;
    }
    h->object.functions = kDescriptorHeapTable.data();
    h->desc = desc;
    h->start = reinterpret_cast<std::uint64_t>(memory);
    h->increment = increment;
    h->memory = memory;
    if (views) {
        h->host_increment = im->host->GetDescriptorHandleIncrementSize(desc.Type);
        h->cpu_base = host_cpu->GetCPUDescriptorHandleForHeapStart();
        h->host_cpu = host_cpu.Detach();
        if (host_gpu != nullptr) {
            h->gpu_base = host_gpu->GetCPUDescriptorHandleForHeapStart();
            h->host_gpu = host_gpu.Detach();
        }
    }
    try {
        std::lock_guard lk{im->mu};
        im->descriptor_heaps.insert(h);
        im->heaps_by_start[h->start] = h;
        ++im->stats.descriptor_heaps_created;
    } catch (...) {
        free_heap(h);
        return E_OUTOFMEMORY;
    }
    return answer(kDescriptorHeap, iid, h, out);
}

// 0x88 CreateConstantBufferView(desc, handle) - descriptor.rs `create_cbv`: the buffer's console
// address becomes its host GPU address.
void WINAPI device_create_cbv(void* /*self*/, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, UINT64 handle) noexcept {
    constexpr const char* kMethod = "CreateConstantBufferView";
    const std::uint64_t address = desc != nullptr ? desc->BufferLocation : 0u;
    create_host_view(handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMethod, kCbv, address,
                     [&](Impl* im, D3D12_CPU_DESCRIPTOR_HANDLE to, std::string& why) {
                         if (desc == nullptr || desc->BufferLocation == 0u) {
                             im->host->CreateConstantBufferView(desc, to);  // a null view
                             return true;
                         }
                         D3D12_CONSTANT_BUFFER_VIEW_DESC hd = *desc;
                         hd.BufferLocation = host_address_locked(im, desc->BufferLocation, desc->SizeInBytes, nullptr);
                         if (hd.BufferLocation == 0u) {
                             why = device_text(kMethod, "an address in no live buffer (not made)");
                             return false;
                         }
                         im->host->CreateConstantBufferView(&hd, to);
                         return true;
                     });
}

// 0x90 CreateShaderResourceView(resource, desc, handle) - descriptor.rs `create_srv`.
void WINAPI device_create_srv(void* /*self*/, void* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                              UINT64 handle) noexcept {
    constexpr const char* kMethod = "CreateShaderResourceView";
    create_host_view(handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMethod, kSrv, reinterpret_cast<std::uint64_t>(r),
                     [&](Impl* im, D3D12_CPU_DESCRIPTOR_HANDLE to, std::string& why) {
                         ID3D12Resource* host = nullptr;
                         if (!view_resource_locked(im, r, kMethod, &host, why)) {
                             return false;
                         }
                         if (desc == nullptr) {
                             if (host == nullptr) {
                                 why = device_text(kMethod, "neither a resource nor a description (not made)");
                                 return false;
                             }
                             if (const ResourceObject* const b = live_resource_locked(im, r); b != nullptr && b->lead != 0u) {
                                 why = device_text(kMethod, "a view without a description of a buffer that does not start "
                                                            "64 KiB from its allocation's start is not implemented (not made)");
                                 return false;
                             }
                             im->host->CreateShaderResourceView(host, nullptr, to);
                             return true;
                         }
                         if (!desktop_format(static_cast<std::uint32_t>(desc->Format))) {
                             why = format_text(kMethod, static_cast<std::uint32_t>(desc->Format));
                             return false;
                         }
                         D3D12_SHADER_RESOURCE_VIEW_DESC hd = *desc;
                         if (const ResourceObject* const b = live_resource_locked(im, r);
                             b != nullptr && b->lead != 0u && hd.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                             !lead_view(b->lead, view_stride(static_cast<std::uint32_t>(hd.Format), hd.Buffer.StructureByteStride,
                                                             (hd.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0),
                                        hd.Buffer.FirstElement, kMethod, why)) {
                             return false;
                         }
                         if (hd.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
                             hd.RaytracingAccelerationStructure.Location =
                                 host_address_locked(im, desc->RaytracingAccelerationStructure.Location, 1u, nullptr);
                             if (hd.RaytracingAccelerationStructure.Location == 0u) {
                                 why = device_text(kMethod, "an acceleration structure address in no live buffer (not made)");
                                 return false;
                             }
                         }
                         im->host->CreateShaderResourceView(host, &hd, to);
                         return true;
                     });
}

// 0x98 CreateUnorderedAccessView(resource, counter, desc, handle) - descriptor.rs `create_uav`.
void WINAPI device_create_uav(void* /*self*/, void* r, void* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                              UINT64 handle) noexcept {
    constexpr const char* kMethod = "CreateUnorderedAccessView";
    create_host_view(handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMethod, kUav, reinterpret_cast<std::uint64_t>(r),
                     [&](Impl* im, D3D12_CPU_DESCRIPTOR_HANDLE to, std::string& why) {
                         ID3D12Resource* host = nullptr;
                         ID3D12Resource* host_counter = nullptr;
                         if (!view_resource_locked(im, r, kMethod, &host, why) ||
                             !view_resource_locked(im, counter, kMethod, &host_counter, why)) {
                             return false;
                         }
                         if (desc == nullptr && host == nullptr) {
                             why = device_text(kMethod, "neither a resource nor a description (not made)");
                             return false;
                         }
                         if (desc != nullptr && !desktop_format(static_cast<std::uint32_t>(desc->Format))) {
                             why = format_text(kMethod, static_cast<std::uint32_t>(desc->Format));
                             return false;
                         }
                         const ResourceObject* const b = live_resource_locked(im, r);
                         const ResourceObject* const c = live_resource_locked(im, counter);
                         if (b != nullptr && b->title != nullptr) {
                             b->title->unordered_views = true;  // draws and dispatches may write it from now on
                         }
                         if ((b == nullptr || b->lead == 0u) && (c == nullptr || c->lead == 0u)) {
                             im->host->CreateUnorderedAccessView(host, host_counter, desc, to);
                             return true;
                         }
                         if (desc == nullptr) {
                             why = device_text(kMethod, "a view without a description of a buffer that does not start "
                                                        "64 KiB from its allocation's start is not implemented (not made)");
                             return false;
                         }
                         D3D12_UNORDERED_ACCESS_VIEW_DESC hd = *desc;
                         if (b != nullptr && b->lead != 0u && hd.ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
                             !lead_view(b->lead, view_stride(static_cast<std::uint32_t>(hd.Format), hd.Buffer.StructureByteStride,
                                                             (hd.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0),
                                        hd.Buffer.FirstElement, kMethod, why)) {
                             return false;
                         }
                         if (c != nullptr && hd.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                             hd.Buffer.CounterOffsetInBytes += c->lead;
                         }
                         im->host->CreateUnorderedAccessView(host, host_counter, &hd, to);
                         return true;
                     });
}

// 0xa0 CreateRenderTargetView(resource, desc, handle) - descriptor.rs `create_rtv`: a record in the
// descriptor, made into a host view when a command uses it.
void WINAPI device_create_rtv(void* /*self*/, void* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                              UINT64 handle) noexcept {
    static_assert(sizeof(D3D12_RENDER_TARGET_VIEW_DESC) == sizeof(TargetRecord::desc));
    create_target_record(r, desc, sizeof(*desc), handle, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvTag,
                         "CreateRenderTargetView");
}

// 0xa8 CreateDepthStencilView(resource, desc, handle) - descriptor.rs `create_dsv`.
void WINAPI device_create_dsv(void* /*self*/, void* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                              UINT64 handle) noexcept {
    static_assert(sizeof(D3D12_DEPTH_STENCIL_VIEW_DESC) == sizeof(TargetRecord::desc));
    create_target_record(r, desc, sizeof(*desc), handle, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvTag,
                         "CreateDepthStencilView");
}

// 0xb0 CreateSampler(desc, handle) - descriptor.rs `create_sampler`: the desktop description.
void WINAPI device_create_sampler(void* /*self*/, const D3D12_SAMPLER_DESC* desc, UINT64 handle) noexcept {
    create_host_view(handle, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, "CreateSampler", kSampler, 0u,
                     [&](Impl* im, D3D12_CPU_DESCRIPTOR_HANDLE to, std::string& why) {
                         if (desc == nullptr) {
                             why = "d3d12_xs device CreateSampler: no description (not made)";
                             return false;
                         }
                         im->host->CreateSampler(desc, to);
                         return true;
                     });
}

namespace {

// The console's sampler description (27 words; ReVIctory sampler.rs `console`, which names the hardware's
// sampler fields): flags, magnification, minification, mip and depth filters, filter mode, three address
// modes, minimum / maximum LOD, LOD bias, secondary bias, anisotropy, its bias and threshold, comparison,
// border colour, tuning words. The host description of exactly the same sampling, or false with `why` for a
// description the host cannot express exactly. Where ReVIctory approximates, this refuses: address modes 6-8
// (half border, mirror once then border), anisotropic point filtering and mixed anisotropy, a comparison
// function other than none / never (ReVIctory makes a comparison sampler of it; whether the console's shader
// compares is decided by its instruction, which a host sampler cannot follow), sampling without mips from a
// fractional LOD, and every word it ignores when not zero (flags, depth filter, secondary bias, anisotropy
// bias and threshold, tuning).
bool console_sampler(const std::uint32_t (&w)[27], D3D12_SAMPLER_DESC& d, std::string& why) {
    const auto f = [&](int i) {
        float v = 0.0f;
        std::memcpy(&v, &w[i], sizeof(v));
        return v;
    };
    const auto finite = [](float v) { return v == v && v <= D3D12_FLOAT32_MAX && v >= -D3D12_FLOAT32_MAX; };
    constexpr int kIgnoredByReVIctory[] = {0, 4, 12, 14, 15, 21, 22, 23, 24, 25, 26};
    for (const int i : kIgnoredByReVIctory) {
        if (w[i] != 0u) {
            why = "word " + std::to_string(i) + " = " + hex32(w[i]) +
                  " (flags, depth filter, secondary bias, anisotropy bias / threshold or tuning) is not implemented";
            return false;
        }
    }
    const std::uint32_t mag = w[1];
    const std::uint32_t min = w[2];
    const std::uint32_t mip = w[3];
    std::uint32_t filter = 0;
    if (mag <= 1u && min <= 1u && mip >= 1u && mip <= 2u) {
        filter = min << 4u | mag << 2u | (mip == 2u ? 1u : 0u);
    } else if (mag <= 1u && min <= 1u && mip == 0u) {
        filter = min << 4u | mag << 2u;  // no mips: the host samples the one LOD below
    } else if (mag == 3u && min == 3u && mip == 2u) {
        filter = 0x55u;  // anisotropic (bilinear, linear mips)
        if (w[13] < 1u || w[13] > 16u) {
            why = "anisotropy " + std::to_string(w[13]) + " is not implemented";
            return false;
        }
    } else {
        why = "filters magnification " + std::to_string(mag) + ", minification " + std::to_string(min) + ", mip " +
              std::to_string(mip) + " are not implemented (no host filter samples the same)";
        return false;
    }
    switch (w[5]) {
    case 0u: break;
    case 1u: filter |= 0x100u; break;  // minimum
    case 2u: filter |= 0x180u; break;  // maximum
    default:
        why = "filter mode " + std::to_string(w[5]) + " is not implemented";
        return false;
    }
    if (w[16] > 1u) {
        why = "comparison function " + std::to_string(w[16]) +
              " is not implemented (whether the shader compares is its instruction's choice on the console)";
        return false;
    }
    for (int i = 6; i <= 8; ++i) {
        if (w[i] < 1u || w[i] > 5u) {
            why = "address mode " + std::to_string(w[i]) + " is not implemented";
            return false;
        }
    }
    const float min_lod = f(9);
    float max_lod = f(10);
    if (!finite(min_lod) || !finite(max_lod) || !finite(f(11)) || f(11) < D3D12_MIP_LOD_BIAS_MIN ||
        f(11) > D3D12_MIP_LOD_BIAS_MAX) {
        why = "a LOD bound or bias the host cannot express is not implemented";
        return false;
    }
    if (mip == 0u) {
        if (min_lod != static_cast<float>(static_cast<std::int32_t>(min_lod))) {
            why = "sampling without mips from a fractional LOD is not implemented";
            return false;
        }
        max_lod = min_lod;  // without a mip filter the console samples at the minimum LOD
    }
    d = {};
    d.Filter = static_cast<D3D12_FILTER>(filter);
    d.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(w[6]);
    d.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(w[7]);
    d.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(w[8]);
    d.MipLODBias = f(11);
    d.MaxAnisotropy = filter == 0x55u ? w[13] : 1u;
    d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    for (int i = 0; i < 4; ++i) {
        d.BorderColor[i] = f(17 + i);
    }
    d.MinLOD = min_lod;
    d.MaxLOD = max_lod;
    return true;
}

}  // namespace

// 0x1e8 CreateSamplerX(desc, handle) - descriptor.rs `create_sampler_x`, sampler.rs `console`: the console's
// own sampler description, as the host sampler that samples the same (console_sampler); a description the host
// cannot express exactly is refused and recorded, its descriptor left as it was.
void WINAPI device_create_sampler_x(void* /*self*/, const void* desc, UINT64 handle) noexcept {
    constexpr const char* kMethod = "CreateSamplerX (0x1e8)";
    create_host_view(handle, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kMethod, kSampler, 0u,
                     [&](Impl* im, D3D12_CPU_DESCRIPTOR_HANDLE to, std::string& why) {
                         if (desc == nullptr) {
                             why = device_text(kMethod, "no description (not made)");
                             return false;
                         }
                         std::uint32_t words[27];
                         std::memcpy(words, desc, sizeof(words));
                         D3D12_SAMPLER_DESC host{};
                         if (!console_sampler(words, host, why)) {
                             why = device_text(kMethod, ("a console sampler whose " + why + " (not made)").c_str());
                             return false;
                         }
                         im->host->CreateSampler(&host, to);
                         return true;
                     });
}

// 0xc0 CopyDescriptorsSimple(count, dst, src, type) - descriptor.rs `copy_simple`: the descriptor
// memory, and the host descriptors behind it.
void WINAPI device_copy_descriptors_simple(void* /*self*/, UINT count, UINT64 dst, UINT64 src, UINT kind) noexcept {
    copy_simple(count, dst, src, kind, "CopyDescriptorsSimple");
}

// 0xb8 CopyDescriptors(dst ranges, starts, sizes, src ranges, starts, sizes, type) - descriptor.rs
// `copy`: ranges gathered from the sources and scattered to the destinations in order; null sizes
// mean one descriptor per range.
void WINAPI device_copy_descriptors(void* /*self*/, UINT dst_ranges, const UINT64* dst_starts, const UINT* dst_sizes,
                                    UINT src_ranges, const UINT64* src_starts, const UINT* src_sizes, UINT kind) noexcept {
    if (dst_starts == nullptr || src_starts == nullptr) {
        return;
    }
    const UINT k = kind == kUnboundedSamplers ? static_cast<UINT>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) : kind;
    if (k >= kUnboundedSamplers) {
        note_hex("d3d12_xs device CopyDescriptors: descriptor heap type ", kind, " unknown (not copied)");
        return;
    }
    const std::uint64_t step = kDescriptorSizes[k];
    UINT d = 0;
    std::uint64_t to = 0;
    std::uint64_t room = 0;
    for (UINT s = 0; s < src_ranges; ++s) {
        std::uint64_t from = src_starts[s];
        std::uint64_t left = src_sizes != nullptr ? src_sizes[s] : 1u;
        while (left > 0u) {
            while (room == 0u) {
                if (d >= dst_ranges) {
                    return;
                }
                to = dst_starts[d];
                room = dst_sizes != nullptr ? dst_sizes[d] : 1u;
                ++d;
            }
            const std::uint64_t n = std::min(left, room);
            copy_simple(static_cast<UINT>(n), to, from, k, "CopyDescriptors");
            to += n * step;
            from += n * step;
            room -= n;
            left -= n;
        }
    }
}

// 0x130 GetCopyableFootprints(desc, first, count, base, layouts, rows, row sizes, total) -
// resource.rs `copyable_footprints`: subresources at 512-byte boundaries with rows pitched to 256
// bytes, as on the desktop; the host device answers. Console formats and layouts get the documented
// all-ones values (recorded).
void WINAPI device_copyable_footprints(void* /*self*/, const D3D12_RESOURCE_DESC* desc, UINT first, UINT count,
                                       UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* rows,
                                       UINT64* row_sizes, UINT64* total) noexcept {
    Impl* const im = active();
    const bool known = desc != nullptr && im != nullptr && im->host != nullptr &&
                       (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
                        desktop_format(static_cast<std::uint32_t>(desc->Format))) &&
                       static_cast<std::uint32_t>(desc->Layout) <= D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    if (known) {
        im->host->GetCopyableFootprints(desc, first, count, base, layouts, rows, row_sizes, total);
        return;
    }
    if (desc != nullptr) {
        note_hex("d3d12_xs device GetCopyableFootprints: console format or layout of format ",
                 static_cast<std::uint32_t>(desc->Format), " not implemented");
    }
    for (UINT i = 0; i < count; ++i) {
        if (layouts != nullptr) {
            layouts[i] = D3D12_PLACED_SUBRESOURCE_FOOTPRINT{UINT64_MAX, {}};
        }
        if (rows != nullptr) {
            rows[i] = UINT_MAX;
        }
        if (row_sizes != nullptr) {
            row_sizes[i] = UINT64_MAX;
        }
    }
    if (total != nullptr) {
        *total = UINT64_MAX;
    }
}

}  // namespace detail

// device.rs `VirtualMemory` and `configure_virtual_memory`: flags, page table size, preserved bytes in;
// the lowest and highest graphics address out.
long configure_virtual_memory(void* config) noexcept {
    struct VirtualMemory {
        std::uint32_t flags;
        std::uint32_t page_table_pages;
        std::uint32_t preserved_bytes;
        std::uint64_t lowest;
        std::uint64_t highest;
    };
    static_assert(sizeof(VirtualMemory) == 0x20);
    if (config == nullptr) {
        return E_INVALIDARG;
    }
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    auto* vm = static_cast<VirtualMemory*>(config);
    vm->lowest = reinterpret_cast<std::uint64_t>(info.lpMinimumApplicationAddress);
    vm->highest = reinterpret_cast<std::uint64_t>(info.lpMaximumApplicationAddress);
    return S_OK;
}

}  // namespace pz::abi::console_gpu
