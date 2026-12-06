// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-063 / ADR-064: what the console graphics objects share inside pz_abi_console (not installed).
// console_device.cpp has the object header, the device and the fence; console_commands.cpp the command
// queue, the command allocator and the command list; console_resources.cpp / console_recording.cpp
// resources, descriptor heaps and the list methods that name them; console_pipeline.cpp root
// signatures, serialized blobs and pipeline states; console_draw.cpp the list methods that bind them
// and draw; console_frame.cpp frame pacing and presentation. Layouts and sources: console_device.hpp and
// the comments at each object.

#include "console_coherency.hpp"
#include "console_device.hpp"
#include "pz/exec/win32_shim_internal.hpp"
#include "pz/graphics/console_texture_layout.hpp"

#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace pz::exec {
class HostImportRegistry;
}

namespace pz::graphics {
class BitcodePassthroughBackend;
}

namespace pz::abi::console_gpu {

namespace detail {

using Microsoft::WRL::ComPtr;

inline constexpr GUID kIidUnknown = {0x00000000u, 0x0000u, 0x0000u, {0xc0u, 0, 0, 0, 0, 0, 0, 0x46u}};
// What every device child answers for: ID3D12Pageable, ID3D12DeviceChild, ID3D12Object
// (crates/victory-gpu/src/resource.rs, PAGEABLE_IIDS).
inline constexpr std::array<GUID, 3> kPageableIids = {{
    {0x63ee58fbu, 0x1268u, 0x4835u, {0x86u, 0xdau, 0xf0u, 0x08u, 0xceu, 0x62u, 0xf0u, 0xd6u}},
    {0x905db94bu, 0xa00cu, 0x4140u, {0x9du, 0xf5u, 0x2bu, 0x64u, 0xcau, 0x9eu, 0xa3u, 0x57u}},
    {0xc4fec28fu, 0x7966u, 0x4e95u, {0x9fu, 0x94u, 0xf4u, 0x31u, 0xcbu, 0x56u, 0xc3u, 0xb8u}},
}};

// object.rs `Object`.
struct ObjectHeader {
    const void* const* functions;
    std::uint32_t bits;  // device index (bits 0-2) and bookkeeping bits; all zero
    std::atomic<std::uint32_t> refs;
};
static_assert(sizeof(ObjectHeader) == 0x10);
static_assert(offsetof(ObjectHeader, bits) == 0x08);
static_assert(offsetof(ObjectHeader, refs) == 0x0c);

// device.rs `Device`.
struct DeviceObject {
    ObjectHeader object;
    std::uint64_t null_constant_buffer;  // GPU address of a null constant buffer; none yet
    std::uint32_t out_of_line[16];       // byte 0 non-zero: calls the title would inline come to the table
};
static_assert(sizeof(DeviceObject) == 0x58);
static_assert(offsetof(DeviceObject, out_of_line) == 0x18);

// fence.rs `Fence`: header, value, flags. Its waiters are kept host-side (Impl); after the console
// part, the host fence that queues signal and wait on (this runtime's, not ReVIctory's).
struct FenceObject {
    ObjectHeader object;
    std::atomic<std::uint64_t> value;  // titles also read it at the fence's GPU address
    std::uint32_t flags;
    ID3D12Fence* host;  // owned reference
};
static_assert(offsetof(FenceObject, value) == 0x10);
static_assert(offsetof(FenceObject, flags) == 0x18);

// queue.rs `QueueDesc` (the desktop D3D12_COMMAND_QUEUE_DESC).
struct QueueDesc {
    std::uint32_t kind;
    std::int32_t priority;
    std::uint32_t flags;
    std::uint32_t nodes;
};
static_assert(sizeof(QueueDesc) == 16);

// queue.rs `Queue`: the title reads the list type right after the header. After the console part, the
// host queue (this runtime's). console_commands.cpp; PresentX presents on its host queue
// (console_frame.cpp).
struct QueueObject {
    ObjectHeader object;
    std::uint32_t kind;
    QueueDesc desc;
    ID3D12CommandQueue* host;  // owned reference
    // The queue as a completion domain of the title-texture coherency (0: none): a host fence it signals after
    // every submission, its last value (written under submit_mu and Impl::title_state_mu, read under either).
    std::uint32_t coherency_domain;
    ID3D12Fence* coherency_fence;  // held by Impl::coherency_fences
    std::uint64_t coherency_value;
    // A value the component was given whose Signal failed: the next submission signals it (under submit_mu).
    bool coherency_owed;
    // One submission of the queue at a time from telling the coherency component its writes to the Signal of the
    // value they complete at (submit; console_coherency.cpp LOCK ORDER, S). Taken by submissions only.
    std::mutex submit_mu;
};
static_assert(offsetof(QueueObject, kind) == 0x10);
static_assert(offsetof(QueueObject, desc) == 0x14);

// The frame pacing clock, the output (window, swap chain) and the presentation's observations
// (console_frame.cpp). Destroyed through FrameStateDeleter, defined there.
struct FrameState;
struct FrameStateDeleter {
    void operator()(FrameState* p) const noexcept;
};

// list.rs `Allocator`. After the console part, the host allocator and the host objects that commands
// recorded into it name (this runtime's): a console title may release a resource, root signature or
// pipeline whose commands are recorded but not yet run, as console memory outlives the object; a host
// object must outlive the commands that use it (resource.rs `HostTexture`: "Lists that use the texture
// hold it"). They are let go when the allocator is reset or released.
struct AllocatorObject {
    ObjectHeader object;
    std::uint32_t kind;
    ID3D12CommandAllocator* host;          // owned reference
    std::vector<ID3D12DeviceChild*> held;  // owned references
};
static_assert(offsetof(AllocatorObject, kind) == 0x10);

struct TitleTexture;

// What a list's commands do to the textures in the title's own memory the GPU writes (TitleTexture::gpu_writable,
// kept coherent): the subresources they write, the render target and depth subresources bound now, the states the
// guest's forwarded barriers leave subresources in (recording order), whether a draw or dispatch was recorded (an
// unordered access view of such a texture may write it). Kept by the thread recording the list (a list is recorded
// by one thread at a time), read at submission once it is closed; cleared when the list is reset.
struct TitleListRecord {
    // What a command does to a title texture's host state (D3D12 implicit promotion and decay, "Using resource
    // barriers": a non-simultaneous-access texture in COMMON is promoted to COPY_DEST by a copy into it and stays
    // so on a direct or compute queue; every resource a copy queue's lists touch decays to COMMON when they ran).
    enum class Use : std::uint8_t {
        Barrier,   // a forwarded transition to `after`
        CopyDest,  // a copy into it (promoted from COMMON)
        Touch,     // a copy out of it (only a copy queue's decay changes its state)
    };
    struct State {
        std::shared_ptr<TitleTexture> texture;
        std::uint32_t subresource;  // D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES: every one
        D3D12_RESOURCE_STATES after;
        Use use{Use::Barrier};
    };
    std::vector<SubresourceAccess> writes;
    std::vector<SubresourceAccess> targets;
    std::vector<State> states;
    bool draws{false};
    bool targets_written{false};  // `targets` are in `writes` already (a draw since they were bound)
    void clear() noexcept {
        writes.clear();
        targets.clear();
        states.clear();
        draws = false;
        targets_written = false;
    }
};

// list.rs `List`, the layout the title's inlined code reads: the put pointer and the plain, draw, API
// and unbiased API limits, all zero so every inline check fails and every command comes to the table;
// state the inline code keeps for building packets; room newer titles write into (up to 0x960). After
// the console part, the host list and the allocator it records into (this runtime's).
struct ListObject {
    ObjectHeader object;
    std::uint32_t kind;
    std::uint64_t put[5];
    std::uint32_t reserved[64];
    std::uint32_t graphics_root_headers[128];
    std::uint32_t compute_root_headers[128];
    std::uint32_t pipeline_shadow[8];
    std::uint32_t newer[256];
    ID3D12GraphicsCommandList* host;    // owned reference
    ID3D12GraphicsCommandList1* host1;  // owned reference, null if the host has none (depth bounds)
    bool closed;
    AllocatorObject* allocator;  // the one it records into; null once the guest released it
    TitleListRecord title;       // its commands' writes to textures in the title's memory
};
static_assert(offsetof(ListObject, kind) == 0x10);
static_assert(offsetof(ListObject, put) == 0x18);
static_assert(offsetof(ListObject, pipeline_shadow) + 32 == 0x560);
static_assert(offsetof(ListObject, host) == 0x960);

struct HeapObject;

// A texture in the title's own memory in the console layout (device 0x428, and the textures 0x230 views name;
// console_resources.cpp), after resource.rs `fills` and texture.rs, kept coherent between the title's CPU and
// the host texture by the coherency component (console_coherency.hpp, Impl::coherency, which holds it as the
// texture's `host` while it needs it): a subresource the CPU changed is detiled into a staging buffer and
// copied into the host texture before a submission that depends on it (upload_title_subresources); one the
// GPU wrote is read back and tiled into the memory when the CPU touches it.
//
// A texture the title fills only stays in the read states (kTitleTextureRead) between uploads; the guest's
// barriers on it are not forwarded. One the host writes too (render target, depth, unordered access:
// gpu_writable) has the guest's barriers forwarded; transfers transition it from and back to the state the
// work submitted so far leaves it in (`states`, per subresource, guarded by Impl::title_state_mu).
//
// A texture this runtime cannot detile (several planes or samples, a pipe / bank XOR mode) is made only when
// the host writes it: `host_only`, its contents on the host alone, as in ReVIctory (a recorded limit).
struct TitleTexture {
    graphics::console_texture::Texture layout;  // one plane, unless host_only
    std::uint64_t address{0};
    D3D12_RESOURCE_DESC host_desc{};
    ComPtr<ID3D12Resource> host;
    bool host_only{false};
    bool gpu_writable{false};
    std::uint32_t mips{1};
    std::uint32_t slices{1};                    // host subresource index = mip + slice * mips
    // Per subresource, after the work submitted so far (guarded by title_state_mu): the guest's barriers (with
    // copy source added to a read state of a texture the GPU writes: with_copy_source), a copy's promotion from
    // COMMON to COPY_DEST on a direct or compute queue, COMMON after a copy queue's lists touched it.
    std::vector<D3D12_RESOURCE_STATES> states;
    std::uint64_t coherency{0};                 // the component's handle (CoherencyTexture); 0 if host_only
    bool unordered_views{false};                // an unordered access view of it was made (guarded by mu)
    // The queues with work on it in flight (guarded by title_state_mu, like `states`): per subresource (or every
    // one) and coherency domain, the fence value of the latest submission that wrote it or changed its host state.
    // A subresource's readback copies only once those of it completed (waiting for exactly these, never every
    // queue), so that the readback neither reads before nor transitions during them; completed entries go.
    struct GpuUser {
        std::uint32_t subresource;  // D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES: every one
        std::uint64_t domain;
        std::uint64_t value;
    };
    std::vector<GpuUser> gpu_users;
    // The readback fence value of its latest readback copy (title_state_mu): a submission that writes it or changes
    // its host state makes its queue wait for that copy on the GPU first.
    std::uint64_t readback_value{0};
};
inline constexpr D3D12_RESOURCE_STATES kTitleTextureRead =
    D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;
// The states in which the GPU may write a resource (D3D12_RESOURCE_STATES): one of them excludes every other.
inline constexpr std::uint32_t kWriteStates =
    D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE |
    D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST |
    D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE | D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE |
    D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE;
// A read state of a title texture the GPU writes, as the host holds it: with COPY_SOURCE as well, so that its
// readback copies it without a transition while lists on other queues may still read it (D3D12, "Executing and
// synchronizing command lists": a resource in a read state may be read by several queues at once; read states
// combine). COMMON and the write states stay as they are.
constexpr D3D12_RESOURCE_STATES with_copy_source(D3D12_RESOURCE_STATES state) noexcept {
    const auto s = static_cast<std::uint32_t>(state);
    return s != 0u && (s & kWriteStates) == 0u ? static_cast<D3D12_RESOURCE_STATES>(s | D3D12_RESOURCE_STATE_COPY_SOURCE)
                                               : state;
}

// resource.rs `Resource`: header, then the description, the heap properties and the heap flags, in
// the desktop D3D12_RESOURCE_DESC / D3D12_HEAP_PROPERTIES layouts (resource.rs `ResourceDesc`,
// `HeapProperties`). After the console part (this runtime's): the host resource and the resource's
// console address. On the console a GPU address is a CPU address (resource.rs): a buffer in a
// CPU-visible heap has the address of its persistent host mapping; a resource in a default heap, which
// the host CPU cannot reach, has a reserved, inaccessible range of address space of its size, so that
// console addresses never collide. Commands turn console addresses into host GPU addresses. A placed
// resource (resource.rs `Backing::Placed`) lies in its heap's console range at its offset and holds a
// reference to the heap; it is not in Impl::by_address (placed resources may alias), its heap lists it.
struct ResourceObject {
    ObjectHeader object;
    D3D12_RESOURCE_DESC desc;
    D3D12_HEAP_PROPERTIES heap;
    std::uint32_t heap_flags;
    ID3D12Resource* host;   // owned reference
    std::uint64_t address;  // console GPU address (= CPU address)
    std::uint64_t span;     // bytes of console address space it covers
    std::uint8_t* mapped;   // the persistent host mapping (buffers in CPU-visible heaps), else null
    void* reserved;         // the reserved range (default heaps), else null
    HeapObject* placed_in;  // the heap of a placed resource (a reference held), else null
    std::uint64_t heap_offset;  // placed: the offset in the heap
    std::uint64_t host_bytes;   // placed: the bytes of the heap the host resource takes from its offset
    std::shared_ptr<TitleTexture> title;  // a texture in the title's own memory, else null
    // A buffer over the title's memory that does not start 64 KiB from its allocation's start (0x428): the
    // host buffer starts at the 64 KiB boundary before it, `lead` bytes before the console address; every
    // host offset into it (copies, views, GPU addresses) adds them.
    std::uint64_t lead{0};
};
static_assert(offsetof(ResourceObject, desc) == 0x10);
static_assert(offsetof(ResourceObject, heap) == 0x48);
static_assert(offsetof(ResourceObject, heap_flags) == 0x5c);

// resource.rs `Heap`: header, then the description in the desktop D3D12_HEAP_DESC layout (resource.rs
// `HeapDesc`, 48 bytes). After the console part (this runtime's): the host heap the placed resources are
// placed in, and the heap's console address range (resource.rs: the heap is memory, a placed resource's
// address is the heap's plus its offset). A heap the host CPU reaches (upload, readback, custom with CPU
// pages) that may hold buffers is reached through a host buffer placed over all of it and mapped once:
// its mapping is the heap's console address, so placed buffers in it are mapped at their offsets and
// aliasing ones share their bytes as on the console. Any other heap gets a reserved, inaccessible range
// of its size. Placed resources are listed for address translation (console_resources.cpp).
struct HeapObject {
    ObjectHeader object;
    D3D12_HEAP_DESC desc;
    ID3D12Heap* host;        // owned reference
    ID3D12Resource* whole;   // owned reference: the host buffer over the whole heap (CPU-visible), else null
    std::uint8_t* mapped;    // whole's persistent mapping, else null
    void* reserved;          // the reserved range (heaps the CPU does not reach), else null
    std::uint64_t address;   // console address of the heap's first byte
    std::uint64_t span;      // bytes of console address space it covers
    std::set<ResourceObject*> placed;  // live resources placed in it (guarded by Impl::mu)
    // A heap over the title's own memory (device slot 0x428, console_resources.cpp): the host heap opened
    // from the guest allocation at `address`, never handed to the guest; its resources hold its references.
    bool title_memory{false};
};
static_assert(offsetof(HeapObject, desc) == 0x10);
static_assert(sizeof(D3D12_HEAP_DESC) == 48);

// descriptor.rs `Heap`: header, the description (desktop D3D12_DESCRIPTOR_HEAP_DESC layout), the
// first descriptor's address. Descriptor heaps are zeroed memory and handles are plain addresses, CPU
// and GPU alike (descriptor.rs). After the console part (this runtime's): view and sampler heaps keep
// every descriptor in a host heap that is not shader-visible at the same index, and shader-visible
// ones also in a shader-visible host heap; render target and depth heaps hold self-contained records
// (descriptor.rs `RtvRecord`) and have no host heap.
struct DescriptorHeapObject {
    ObjectHeader object;
    D3D12_DESCRIPTOR_HEAP_DESC desc;
    std::uint64_t start;
    std::uint32_t increment;  // console bytes per descriptor
    std::uint32_t host_increment;
    ID3D12DescriptorHeap* host_cpu;  // owned reference, null for render target and depth heaps
    ID3D12DescriptorHeap* host_gpu;  // owned reference, null unless shader-visible
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_base;  // host_cpu's first descriptor
    D3D12_CPU_DESCRIPTOR_HANDLE gpu_base;  // host_gpu's first descriptor (its CPU handle)
    void* memory;  // the descriptor memory (VirtualAlloc)
};
static_assert(offsetof(DescriptorHeapObject, desc) == 0x10);
static_assert(offsetof(DescriptorHeapObject, start) == 0x20);

// root.rs `RootSignature`: header, then (this runtime's) the host root signature. ReVIctory keeps the
// serialized form for its own shader translation; here the host root signature is made at creation.
struct RootSignatureObject {
    ObjectHeader object;
    ID3D12RootSignature* host;  // owned reference
};

// pipeline.rs `Pipeline`: header, then a 32-byte packet that stays zero (titles only copy it inline,
// which the null command-list limits keep from running). After the console part (this runtime's): the
// host pipeline state, made at creation, and the pipeline's number in the shader path records.
struct PipelineObject {
    ObjectHeader object;
    std::uint32_t packet[8];
    ID3D12PipelineState* host;  // owned reference
    std::uint32_t serial;
    bool compute;
};
static_assert(offsetof(PipelineObject, packet) == 0x10);

// A serialized root signature (or the serializer's error text) handed to the guest: IUnknown, then
// GetBufferPointer / GetBufferSize, the slots the console's blob has (root.rs: "the blob it returns
// works as the console's, whose two methods sit in the same slots"). This runtime's own object holding
// a copy of the bytes; no host blob is handed out.
struct BlobObject {
    ObjectHeader object;
    std::vector<std::uint8_t> bytes;
};

// query.rs `Heap`: header, then the description (desktop D3D12_QUERY_HEAP_DESC: type, count, node mask).
// After the console part (this runtime's): the host query heap of the same type and count
// (console_query.cpp).
struct QueryHeapObject {
    ObjectHeader object;
    D3D12_QUERY_HEAP_DESC desc;
    ID3D12QueryHeap* host;  // owned reference
};
static_assert(offsetof(QueryHeapObject, desc) == 0x10);

// signature.rs `Signature`: header, then (this runtime's) the record stride and the host command signature of
// the same arguments (console_indirect.cpp).
struct CommandSignatureObject {
    ObjectHeader object;
    UINT stride;
    ID3D12CommandSignature* host;  // owned reference
};

enum Kind : int {
    kDevice = 0,
    kFence = 1,
    kQueue = 2,
    kAllocator = 3,
    kList = 4,
    kResource = 5,
    kDescriptorHeap = 6,
    kRootSignature = 7,
    kPipeline = 8,
    kBlob = 9,
    kHeap = 10,
    kQueryHeap = 11,
    kCommandSignature = 12,
    kKinds = 13
};
inline constexpr std::array<std::string_view, kKinds> kKindNames = {
    "device",          "fence",          "command queue",  "command allocator", "command list",
    "resource",        "descriptor heap", "root signature", "pipeline state",    "blob",
    "heap",            "query heap",     "command signature"};
inline constexpr std::size_t kMaxSlots = 160u;

// Bytes per descriptor by console heap type: views, samplers, render targets, depth, and the console's
// unbounded samplers (descriptor.rs `increment`).
inline constexpr std::array<std::uint32_t, 5> kDescriptorSizes = {32u, 16u, 128u, 128u, 16u};
inline constexpr std::uint32_t kUnboundedSamplers = 4u;  // descriptor.rs UNBOUNDED_SAMPLERS: kept as samplers

// Resource states the desktop has (D3D12_RESOURCE_STATES through RESOLVE_SOURCE, the acceleration
// structure and shading rate source states). The console has bits of its own beyond them; their
// meaning is stated only from a console SDK header (host.rs `pc_state`), so a state with such bits is
// not served. The console allows the buffer-only states on textures, which the host does not: they
// are taken off a texture's states (host.rs `texture_state`).
inline constexpr std::uint32_t kDesktopStates = 0x00003fffu | 0x00400000u | 0x01000000u;
inline constexpr std::uint32_t kBufferOnlyStates = 0x1u | 0x2u | 0x100u | 0x200u;

using GuidBytes = std::array<std::uint8_t, 16>;

inline GuidBytes bytes_of(const GUID& g) noexcept {
    GuidBytes b{};
    std::memcpy(b.data(), &g, b.size());
    return b;
}

inline bool same(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

// object.rs `is`: whether `iid` is one of `known`, or IUnknown. A null id is nobody's.
template <std::size_t N>
bool is_one_of(const GUID* iid, const std::array<GUID, N>& known) noexcept {
    if (iid == nullptr) {
        return false;
    }
    if (same(*iid, kIidUnknown)) {
        return true;
    }
    return std::any_of(known.begin(), known.end(), [&](const GUID& k) { return same(*iid, k); });
}

// A host fence completion the completion thread watches for: the console fence follows its host fence.
struct PendingSignal {
    ComPtr<ID3D12Fence> host;
    FenceObject* fence;  // null once the guest released the fence
    std::uint64_t value;
};

}  // namespace detail

struct ConsoleGraphics::Impl {
    exec::HostImportRegistry* registry{nullptr};
    mutable std::mutex mu;
    detail::ComPtr<ID3D12Device> host;
    detail::ComPtr<ID3D12Device1> host1;  // SetEventOnMultipleFenceCompletion
    std::unique_ptr<detail::DeviceObject> device;
    // Owned; freed at their last release or with this object.
    std::vector<detail::FenceObject*> fences;
    std::vector<detail::QueueObject*> queues;
    std::vector<detail::AllocatorObject*> allocators;
    std::vector<detail::ListObject*> lists;
    std::set<detail::ResourceObject*> resources;
    std::set<detail::DescriptorHeapObject*> descriptor_heaps;
    std::set<detail::RootSignatureObject*> root_signatures;  // console_pipeline.cpp
    std::set<detail::PipelineObject*> pipelines;
    std::set<detail::BlobObject*> blobs;
    std::set<detail::HeapObject*> heaps;  // console_resources.cpp
    std::set<detail::QueryHeapObject*> query_heaps;  // console_query.cpp
    std::set<detail::CommandSignatureObject*> command_signatures;  // console_indirect.cpp
    // Live committed resources by console address, heaps by the first byte of their console range and
    // descriptor heaps by first descriptor (console_resources.cpp).
    std::map<std::uint64_t, detail::ResourceObject*> by_address;
    std::map<std::uint64_t, detail::HeapObject*> heaps_by_address;
    std::map<std::uint64_t, detail::DescriptorHeapObject*> heaps_by_start;
    // Live textures in the title's own memory by address (console_resources.cpp); those made for 0x230
    // views are also held here (one reference each) until shut_down.
    std::multimap<std::uint64_t, detail::ResourceObject*> title_textures;
    std::vector<detail::ResourceObject*> view_textures;
    // Their coherency between the title's CPU and the host GPU (console_coherency.hpp): made with the host
    // device, destroyed in shut_down before the host device goes. Its completion domains are the upload queue
    // and every console queue (QueueObject::coherency_queue); coherency_fences[domain] is the host fence each
    // signals, readable without a lock (the component's completed_fence), released in shut_down.
    std::unique_ptr<ConsoleCoherency> coherency;
    CoherencyEnvironment coherency_environment;  // set_coherency_environment, consumed at device creation
    CoherencyQueue upload_domain{0};
    // At most kCoherencyDomains - 1 domains live at once (0 is none; the upload queue has one): a released queue
    // whose work finished gives its domain back (free_domains, guarded by mu) for the next queue, which continues
    // its fence's values. A queue made while every domain is in use has none: its submissions that write or
    // re-state a texture in the title's memory are not run (recorded), the others run.
    static constexpr std::size_t kCoherencyDomains = 64u;
    std::array<std::atomic<ID3D12Fence*>, kCoherencyDomains> coherency_fences{};
    struct FreeDomain {
        std::uint32_t domain;
        ID3D12Fence* fence;  // held by coherency_fences
        std::uint64_t value;
        bool owed;
    };
    std::vector<FreeDomain> free_domains;
    ConsoleCoherencyCounters coherency_final{};  // the component's counters when it went (shut_down)
    // The host states of title textures the host writes (TitleTexture::states): a leaf lock, taken by
    // submissions around ExecuteCommandLists and by the transfers around recording and running their lists.
    std::mutex title_state_mu;
    // The guest's queue waits on fences, for telling a GPU write stalled behind a wait for a CPU signal (domain_wait
    // in console_resources.cpp): per wait, the queue's coherency value when it was queued (writes signalled after it
    // run after it), the host fence and value; per host fence, the highest value a queue was asked to signal.
    // Guarded by wait_mu, a leaf lock (taken on faulting threads: never wait under it).
    struct QueueWaitRecord {
        std::uint32_t domain;
        std::uint64_t position;
        detail::ComPtr<ID3D12Fence> fence;
        std::uint64_t value;
    };
    std::mutex wait_mu;
    std::vector<QueueWaitRecord> queue_waits;
    std::vector<std::pair<ID3D12Fence*, std::uint64_t>> gpu_signalled;
    std::atomic<bool> stall_seen{false};    // a fault found a write stalled so (recorded once, at the next submission)
    std::atomic<bool> stall_noted{false};
    // Their uploads: a direct host queue, its list and fence; what the last upload used stays held until
    // the fence passes it. Guarded by upload_mu, never taken under mu or title_state_mu.
    std::mutex upload_mu;
    detail::ComPtr<ID3D12CommandQueue> upload_queue;
    detail::ComPtr<ID3D12CommandAllocator> upload_allocator;
    detail::ComPtr<ID3D12GraphicsCommandList> upload_list;
    detail::ComPtr<ID3D12Fence> upload_fence;
    std::uint64_t upload_value{0};
    std::vector<std::shared_ptr<detail::TitleTexture>> upload_held;
    // Registered page pools (device 0x250 / 0x258): first address and page count; a handle is an index plus
    // one, an unregistered pool leaves nullopt (console_resources.cpp).
    std::vector<std::optional<std::pair<std::uint64_t, std::uint32_t>>> page_pools;
    std::vector<detail::ComPtr<ID3D12Resource>> upload_staging;
    bool upload_failed{false};
    // Readbacks of what the GPU wrote into them (the coherency component's, on the thread that touched the memory):
    // a direct host queue, its list and fence, a readback buffer kept for the next. Guarded by readback_mu, a lock
    // of their own (never upload_mu or mu: a thread may fault while holding those); title_state_mu taken under it.
    std::mutex readback_mu;
    detail::ComPtr<ID3D12CommandQueue> readback_queue;
    detail::ComPtr<ID3D12CommandAllocator> readback_allocator;
    detail::ComPtr<ID3D12GraphicsCommandList> readback_list;
    detail::ComPtr<ID3D12Fence> readback_fence;
    detail::ComPtr<ID3D12Resource> readback_buffer;
    std::uint64_t readback_capacity{0};
    std::uint64_t readback_value{0};
    bool readback_failed{false};
    // Host render target and depth views made from records when a command uses them; the host reads
    // such views when the command is recorded (console_recording.cpp). Guarded by scratch_mu.
    std::mutex scratch_mu;
    detail::ComPtr<ID3D12DescriptorHeap> scratch_rtv;  // kScratchTargets views
    detail::ComPtr<ID3D12DescriptorHeap> scratch_dsv;  // one view
    UINT rtv_increment{0};
    std::map<detail::FenceObject*, std::vector<std::pair<std::uint64_t, HANDLE>>> waiters;
    std::map<std::pair<std::uintptr_t, detail::GuidBytes>, std::vector<std::uint8_t>> private_data;
    std::array<std::bitset<detail::kMaxSlots>, detail::kKinds> reported{};
    std::vector<std::string> gaps;
    // Console shaders (console_pipeline.cpp): path A, made on the first pipeline, and which path each
    // shader of each pipeline took (bounded). shader_mu is taken before mu, never under it.
    std::mutex shader_mu;
    std::unique_ptr<graphics::BitcodePassthroughBackend, void (*)(graphics::BitcodePassthroughBackend*)> backend{
        nullptr, nullptr};
    bool backend_tried{false};
    std::string backend_failure;
    std::vector<std::string> shader_paths;
    std::uint32_t pipeline_serial{0};
    GraphicsStats stats{};
    std::string refusal;
    bool newer_layouts{false};  // created as ID3D12Device11 (device.rs NEWER): newer list / queue layouts
    bool version_reported{false};
    using SetEventFn = BOOL(WINAPI*)(HANDLE);
    SetEventFn set_event{nullptr};
    bool set_event_looked_up{false};
    // The guest thread's shim context (its handle table) when it last asked for an event: the guest's
    // SetEvent finds the handle through the calling thread's binding, so the completion thread takes it.
    exec::Win32ShimContext* shim_context{nullptr};

    // Queue signals in flight (console_commands.cpp): a host thread waits for any of them and then
    // moves the console fences and sets the guest's events.
    std::vector<detail::PendingSignal> pending;
    HANDLE wake{nullptr};   // new pending signal or shutdown
    HANDLE fired{nullptr};  // some pending host fence completed
    std::thread completer;
    bool stopping{false};

    // Presentation (console_frame.cpp): the provider's configuration, the guest's exit-requested event
    // and the frame state. Set at construction; the frame state keeps its own lock.
    abi::ConsoleRuntimeConfig config{};
    HANDLE exit_requested{nullptr};
    abi::GuestProcessServices* process{nullptr};  // may be null (unit use); request_exit at window close
    std::unique_ptr<detail::FrameState, detail::FrameStateDeleter> frame;
    std::atomic<bool> shut{false};  // shut_down() ran

    Impl() = default;
    ~Impl();  // shut_down()
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    // console_commands.cpp: drains the queues, stops the completion thread, shuts the presentation
    // down, frees everything, releases the host device. Idempotent; no guest thread may run.
    void shut_down() noexcept;

    // Records `line` once (bounded) and returns whether it was new. Caller holds mu.
    bool note_locked(std::string line);
    void note(const std::string& line) noexcept;
};

namespace detail {

using Impl = ConsoleGraphics::Impl;
using Slot = const void*;

Impl* active() noexcept;
bool is_device(const GUID* iid) noexcept;
std::string guid_text(const GUID* g);
std::string hex32(std::uint32_t v);
void diagnose(const std::string& detail) noexcept;

ObjectHeader* header(void* self) noexcept;
ULONG WINAPI add_ref(void* self) noexcept;
ULONG WINAPI release_kept(void* self) noexcept;
// object.rs `answer`: a new reference to `found`, or null and E_NOINTERFACE (recorded once).
HRESULT answer(Kind kind, const GUID* iid, void* found, void** out) noexcept;
HRESULT WINAPI get_private_data(void* self, const GUID* id, UINT* size, void* data) noexcept;
HRESULT WINAPI set_private_data(void* self, const GUID* id, UINT size, const void* data) noexcept;
HRESULT WINAPI set_name(void* self, const wchar_t* name) noexcept;
// Drops every private-data entry of the object at `self`. Caller holds mu.
void erase_private_data_locked(Impl* im, const void* self) noexcept;
// object.rs `parent_device`: the device that made the object, as any interface the device answers to.
HRESULT WINAPI child_get_device(void* self, const GUID* iid, void** out) noexcept;

// object.rs `missing`: records the slot once and counts every call.
void note_missing(Kind kind, std::size_t slot) noexcept;

// Wrong for a slot that returns a value instead of an HRESULT (as in object.rs).
template <int K, std::size_t SlotIndex>
HRESULT WINAPI missing(void* /*self*/) noexcept {
    note_missing(static_cast<Kind>(K), SlotIndex);
    return E_NOTIMPL;
}

template <typename Fn>
Slot slot(Fn fn) noexcept {
    return reinterpret_cast<Slot>(fn);
}

// object.rs `missing_table` + `d3d12_object`: every slot logs and fails; IUnknown's reference counting
// and the object methods are filled in.
template <int K, std::size_t... I>
std::array<Slot, sizeof...(I)> d3d12_object_table(std::index_sequence<I...>) noexcept {
    std::array<Slot, sizeof...(I)> t{{slot(&missing<K, I>)...}};
    t[1] = slot(&add_ref);
    t[2] = slot(&release_kept);
    t[3] = slot(&get_private_data);  // 0x18
    t[4] = slot(&set_private_data);  // 0x20
    t[6] = slot(&set_name);          // 0x30
    return t;
}

// The guest's own kernel32!SetEvent (null if it cannot be resolved). Caller holds mu.
Impl::SetEventFn guest_set_event_locked(Impl* im) noexcept;
// Moves the console fence to `value` and takes the guest events waiting for `value` or less. Caller
// holds mu.
std::vector<HANDLE> fence_settle_locked(Impl* im, FenceObject* f, std::uint64_t value);

template <typename T>
bool holds(const std::vector<T*>& v, const void* p) noexcept {
    return std::find(v.begin(), v.end(), static_cast<const T*>(p)) != v.end();
}

// Records `line` once (bounded) with the active instance.
void note(const std::string& line) noexcept;

// What a call that found something it does not serve records once it let go of mu (recording takes
// mu): declared before the lock, set under it.
struct Later {
    std::string line;
    Later() = default;
    Later(const Later&) = delete;
    Later& operator=(const Later&) = delete;
    ~Later() {
        if (!line.empty()) {
            note(line);
        }
    }
};

// Whether a heap is one the host CPU reaches (upload, readback, or custom with CPU pages).
inline bool cpu_visible(const D3D12_HEAP_PROPERTIES& h) noexcept {
    return h.Type == D3D12_HEAP_TYPE_UPLOAD || h.Type == D3D12_HEAP_TYPE_READBACK ||
           (h.Type == D3D12_HEAP_TYPE_CUSTOM && (h.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
                                                 h.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK));
}

// object.rs `release_boxed` for the count: the new count, and whether this was the last reference.
std::pair<ULONG, bool> drop_ref(void* self) noexcept;

// Desktop formats the console shares (DXGI 0-115 and 130-132). The console's own formats use other
// numbers or give desktop numbers another meaning (resource.rs `element`): none of them is served.
bool desktop_format(std::uint32_t format) noexcept;

// Device slots of console_commands.cpp (device.rs FUNCTIONS: 0x40, 0x48, 0x60, 0x180, 0x248).
HRESULT WINAPI device_create_queue(void* self, const void* desc, const GUID* iid, void** out) noexcept;
HRESULT WINAPI device_create_allocator(void* self, UINT kind, const GUID* iid, void** out) noexcept;
HRESULT WINAPI device_create_list(void* self, UINT nodes, UINT kind, void* allocator, void* pipeline, const GUID* iid,
                                  void** out) noexcept;
HRESULT WINAPI device_create_queue_x(void* self, const void* desc, const GUID* iid, void** out) noexcept;
HRESULT WINAPI device_create_list_x(void* self, const void* desc, void* allocator, void* pipeline, const GUID* iid,
                                    void** out) noexcept;

// Device slots of console_resources.cpp (device.rs FUNCTIONS: 0x70, 0x88-0xc0, 0xd8, 0x130).
HRESULT WINAPI device_create_descriptor_heap(void* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc, const GUID* iid,
                                             void** out) noexcept;
void WINAPI device_create_cbv(void* self, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, UINT64 handle) noexcept;
void WINAPI device_create_srv(void* self, void* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                              UINT64 handle) noexcept;
void WINAPI device_create_uav(void* self, void* resource, void* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                              UINT64 handle) noexcept;
void WINAPI device_create_rtv(void* self, void* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                              UINT64 handle) noexcept;
void WINAPI device_create_dsv(void* self, void* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                              UINT64 handle) noexcept;
void WINAPI device_create_sampler(void* self, const D3D12_SAMPLER_DESC* desc, UINT64 handle) noexcept;
void WINAPI device_create_sampler_x(void* self, const void* desc, UINT64 handle) noexcept;  // 0x1e8
void WINAPI device_copy_descriptors(void* self, UINT dst_ranges, const UINT64* dst_starts, const UINT* dst_sizes,
                                    UINT src_ranges, const UINT64* src_starts, const UINT* src_sizes, UINT kind) noexcept;
void WINAPI device_copy_descriptors_simple(void* self, UINT count, UINT64 dst, UINT64 src, UINT kind) noexcept;
// 0x3f8 (resource.rs `create_committed3`): (heap, heap flags, desc1, initial barrier layout, clear value,
// protected session, castable format count, castable formats, iid, out).
HRESULT WINAPI device_create_committed3(void* self, const D3D12_HEAP_PROPERTIES* heap, UINT heap_flags,
                                        const void* desc1, UINT layout, const D3D12_CLEAR_VALUE* clear,
                                        void* protected_session, UINT castable_count, const UINT* castable,
                                        const GUID* iid, void** out) noexcept;
HRESULT WINAPI device_create_committed(void* self, const D3D12_HEAP_PROPERTIES* heap, UINT heap_flags,
                                       const D3D12_RESOURCE_DESC* desc, UINT state, const D3D12_CLEAR_VALUE* clear,
                                       const GUID* iid, void** out) noexcept;
// Device slots 0xe0 / 0xe8 (device.rs FUNCTIONS: resource::create_heap, create_placed).
HRESULT WINAPI device_create_heap(void* self, const D3D12_HEAP_DESC* desc, const GUID* iid, void** out) noexcept;
HRESULT WINAPI device_create_placed(void* self, void* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc, UINT state,
                                    const D3D12_CLEAR_VALUE* clear, const GUID* iid, void** out) noexcept;
void WINAPI device_copyable_footprints(void* self, const D3D12_RESOURCE_DESC* desc, UINT first, UINT count, UINT64 base,
                                       D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* rows, UINT64* row_sizes,
                                       UINT64* total) noexcept;
// Device slots 0x428 / 0x230 / 0x238 (device.rs FUNCTIONS: resource::create_at_address,
// descriptor::create_placed_srv / create_placed_uav): a resource over memory the title mapped itself, and
// views of such memory without a resource object (a resource description, then a 64-byte view description
// whose desktop part is followed by the console address).
// 0x250 / 0x258 (console_resources.cpp): page pools registered and unregistered.
HRESULT WINAPI device_register_page_pool(void* self, UINT64 address, UINT pages, UINT_PTR* out) noexcept;
HRESULT WINAPI device_unregister_page_pool(void* self, UINT_PTR handle) noexcept;
HRESULT WINAPI device_create_at_address(void* self, UINT64 address, const void* desc1, UINT layout,
                                        const D3D12_CLEAR_VALUE* clear, const GUID* iid, void** out) noexcept;
void WINAPI device_create_placed_srv(void* self, const D3D12_RESOURCE_DESC* resource, const void* view,
                                     UINT64 handle) noexcept;
void WINAPI device_create_placed_uav(void* self, const D3D12_RESOURCE_DESC* resource, const void* view,
                                     UINT64 handle) noexcept;
// Device slots 0xc8 / 0xd0 / 0x360 (console_layout.cpp): GetResourceAllocationInfo, GetCustomHeapProperties,
// GetResourceAllocationInfo2 - the object first, then the result pointer (also returned).
D3D12_RESOURCE_ALLOCATION_INFO* WINAPI device_allocation_info(void* self, D3D12_RESOURCE_ALLOCATION_INFO* out, UINT visible,
                                                              UINT count, const D3D12_RESOURCE_DESC* descs) noexcept;
D3D12_RESOURCE_ALLOCATION_INFO* WINAPI device_allocation_info2(void* self, D3D12_RESOURCE_ALLOCATION_INFO* out,
                                                               UINT visible, UINT count, const void* descs,
                                                               D3D12_RESOURCE_ALLOCATION_INFO1* each) noexcept;
D3D12_HEAP_PROPERTIES* WINAPI device_custom_heap_properties(void* self, D3D12_HEAP_PROPERTIES* out, UINT nodes,
                                                            D3D12_HEAP_TYPE type) noexcept;

// What a recorded command needs of the guest's objects (console_resources.cpp). Caller holds mu.
// The live console resource `r`, or null.
ResourceObject* live_resource_locked(Impl* im, const void* r) noexcept;
// The host GPU address of `len` bytes at console address `address` of a live buffer, or 0 (with the
// buffer it lies in, if any).
std::uint64_t host_address_locked(Impl* im, std::uint64_t address, std::uint64_t len, ResourceObject** in) noexcept;
// The live descriptor heap that `handle` is descriptor `*index` of (`count` descriptors from it on
// inside it), or null.
DescriptorHeapObject* heap_of_locked(Impl* im, std::uint64_t handle, std::uint32_t count, std::uint32_t* index) noexcept;
// Frees every resource and descriptor heap the guest still holds (guest process exit).
void free_resource_objects(Impl* im) noexcept;
// The console layout of texture description `d` (console_layout.cpp), or nullopt with `why` set when it
// is a layout or format this runtime has not got (empty `why`: an invalid description).
std::optional<graphics::console_texture::Texture> console_texture(const D3D12_RESOURCE_DESC& d, std::string& why);
// The coherency component of title textures with its transfers (console_resources.cpp), made with the host
// device. Caller holds mu.
void make_title_coherency_locked(Impl* im);
// A completion domain of the component over `fence` (one reference taken; released in shut_down), or 0 when
// there is no room for another.
CoherencyQueue add_coherency_domain(Impl* im, ID3D12Fence* fence) noexcept;
// Waits for the uploads in flight, destroys the component (its counters kept) and releases the upload objects
// and the domains' fences (shut_down, after every resource was freed and before the device goes).
void release_title_coherency(Impl* im) noexcept;

// Render target and depth view records in descriptor memory (descriptor.rs `RtvRecord`): a tag, whether
// a description was given, the resource, the description in the desktop layout (24 bytes for both).
struct TargetRecord {
    std::uint32_t tag;
    std::uint32_t described;
    ResourceObject* resource;
    std::uint32_t desc[6];
};
static_assert(sizeof(TargetRecord) <= 128);
inline constexpr std::uint32_t kRtvTag = 0x54527a70u;  // "pzRT"
inline constexpr std::uint32_t kDsvTag = 0x53447a70u;  // "pzDS"

// The commands of `l` hold `host` until its allocator is reset or released. Caller holds mu.
void hold_host_locked(ListObject* l, ID3D12DeviceChild* host);
// The host GPU address of console address `address` (`len` bytes of a live buffer) for a command of `l`
// (its buffer held), or false with `why` set. Address 0 stays 0 (console_recording.cpp).
bool translate_locked(Impl* im, ListObject* l, std::uint64_t address, std::uint64_t len, const char* method,
                      std::uint64_t* out, std::string& why);

// console_query.cpp (device.rs FUNCTIONS: 0x138; list.rs MORE_METHODS: 0xe0, 0xe8, 0xf0).
HRESULT WINAPI device_create_query_heap(void* self, const D3D12_QUERY_HEAP_DESC* desc, const GUID* iid,
                                        void** out) noexcept;
void WINAPI list_begin_query(void* self, void* heap, UINT type, UINT index) noexcept;
void WINAPI list_end_query(void* self, void* heap, UINT type, UINT index) noexcept;
void WINAPI list_resolve_query(void* self, void* heap, UINT type, UINT first, UINT count, void* buffer,
                               UINT64 offset) noexcept;
void free_query_heaps(Impl* im) noexcept;  // shut_down, after the lists and allocators

// console_indirect.cpp (device.rs FUNCTIONS: 0x148; list.rs METHODS: 0x1d8).
HRESULT WINAPI device_create_command_signature(void* self, const D3D12_COMMAND_SIGNATURE_DESC* desc, void* root,
                                               const GUID* iid, void** out) noexcept;
void WINAPI list_execute_indirect(void* self, void* sig, UINT max, void* arguments, UINT64 offset, void* count,
                                  UINT64 count_offset) noexcept;
void free_command_signatures(Impl* im) noexcept;  // shut_down, after the lists and allocators

// Device slots of console_pipeline.cpp (device.rs FUNCTIONS: 0x50, 0x58, 0x80, 0x2b0).
HRESULT WINAPI device_create_graphics_pipeline(void* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                               const GUID* iid, void** out) noexcept;
HRESULT WINAPI device_create_compute_pipeline(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                              const GUID* iid, void** out) noexcept;
HRESULT WINAPI device_create_compute_pipeline_x(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, UINT count,
                                                const void* extensions, const GUID* iid, void** out) noexcept;  // 0x1f0
HRESULT WINAPI device_create_root_signature(void* self, UINT nodes, const void* blob, SIZE_T size, const GUID* iid,
                                            void** out) noexcept;
HRESULT WINAPI device_create_pipeline_stream(void* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, const GUID* iid,
                                             void** out) noexcept;
// The live root signature / pipeline `p`, or null. Caller holds mu.
RootSignatureObject* live_root_signature_locked(Impl* im, const void* p) noexcept;
PipelineObject* live_pipeline_locked(Impl* im, const void* p) noexcept;
// Frees every root signature, pipeline and blob the guest still holds (guest process exit).
void free_pipeline_objects(Impl* im) noexcept;

// Command list slots of console_recording.cpp (list.rs METHODS).
UINT WINAPI list_barrier(void* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers) noexcept;
void WINAPI list_copy_buffer_region(void* self, void* dst, UINT64 dst_offset, void* src, UINT64 src_offset,
                                    UINT64 bytes) noexcept;
void WINAPI list_copy_texture_region(void* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                     const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) noexcept;
void WINAPI list_copy_resource(void* self, void* dst, void* src) noexcept;
void WINAPI list_descriptor_heaps(void* self, UINT count, void* const* heaps) noexcept;
void WINAPI list_index_buffer(void* self, const D3D12_INDEX_BUFFER_VIEW* view) noexcept;
void WINAPI list_vertex_buffers(void* self, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) noexcept;
void WINAPI list_render_targets(void* self, UINT count, const UINT64* handles, BOOL one_range,
                                const UINT64* depth) noexcept;
void WINAPI list_clear_dsv(void* self, UINT64 handle, UINT flags, FLOAT depth, UINT8 stencil, UINT count,
                           const D3D12_RECT* rects) noexcept;
void WINAPI list_clear_rtv(void* self, UINT64 handle, const FLOAT* color, UINT count, const D3D12_RECT* rects) noexcept;
// A recording call on a closed list does nothing on the host either; recorded (console_commands.cpp).
bool recording(ListObject* l, const char* method) noexcept;
// A draw, dispatch or indirect execution recorded into `l`: the bound targets and the unordered access views of
// textures in the title's memory may be written (console_recording.cpp, TitleListRecord).
void title_draw(ListObject* l) noexcept;

// Command list slots of console_draw.cpp (list.rs METHODS: 0x60-0x70, 0xc8, 0x108-0x170).
void WINAPI list_draw(void* self, UINT vertices, UINT instances, UINT first_vertex, UINT first_instance) noexcept;
void WINAPI list_draw_indexed(void* self, UINT indices, UINT instances, UINT first_index, INT base_vertex,
                              UINT first_instance) noexcept;
void WINAPI list_dispatch(void* self, UINT x, UINT y, UINT z) noexcept;
void WINAPI list_set_pipeline(void* self, void* pipeline) noexcept;
void WINAPI list_compute_root_signature(void* self, void* root) noexcept;
void WINAPI list_graphics_root_signature(void* self, void* root) noexcept;
void WINAPI list_compute_table(void* self, UINT index, UINT64 handle) noexcept;
void WINAPI list_graphics_table(void* self, UINT index, UINT64 handle) noexcept;
void WINAPI list_compute_constant(void* self, UINT index, UINT value, UINT offset) noexcept;
void WINAPI list_graphics_constant(void* self, UINT index, UINT value, UINT offset) noexcept;
void WINAPI list_compute_constants(void* self, UINT index, UINT count, const void* values, UINT offset) noexcept;
void WINAPI list_graphics_constants(void* self, UINT index, UINT count, const void* values, UINT offset) noexcept;
void WINAPI list_compute_cbv(void* self, UINT index, UINT64 address) noexcept;
void WINAPI list_graphics_cbv(void* self, UINT index, UINT64 address) noexcept;
void WINAPI list_compute_srv(void* self, UINT index, UINT64 address) noexcept;
void WINAPI list_graphics_srv(void* self, UINT index, UINT64 address) noexcept;
void WINAPI list_compute_uav(void* self, UINT index, UINT64 address) noexcept;
void WINAPI list_graphics_uav(void* self, UINT index, UINT64 address) noexcept;

// ---- the frame (console_frame.cpp) ------------------------------------------------------------------

// Makes the frame state of `im` (at construction).
void make_frame_state(Impl* im);
// Device slots (frame.rs, device.rs FUNCTIONS 0x270-0x288).
HRESULT WINAPI device_set_frame_interval(void* self, void* output, UINT length_us, UINT period, UINT flags) noexcept;
HRESULT WINAPI device_schedule_frame_event(void* self, UINT kind, UINT offset_us, const void* list, UINT flags) noexcept;
HRESULT WINAPI device_wait_frame_event(void* self, UINT kind, UINT timeout_ms, const void* list, UINT flags,
                                       UINT64* token) noexcept;
HRESULT WINAPI device_frame_statistics(void* self, UINT64 token, UINT kinds, UINT* count, void* out) noexcept;
// Queue slots (queue.rs METHODS 0xa8, 0xb0, 0xf0).
HRESULT WINAPI queue_suspend_x(void* self, UINT flags) noexcept;
HRESULT WINAPI queue_resume_x(void* self) noexcept;
HRESULT WINAPI queue_present_x(void* self, UINT planes, const void* plane_parameters, const void* parameters) noexcept;
// The host device was made on `adapter` (debug layer on when `debug`): observations and the info queue.
// Minimum feature level the host device behind the console device is created with.
inline constexpr D3D_FEATURE_LEVEL kHostFeatureLevel = D3D_FEATURE_LEVEL_11_0;
void frame_host_device_created(Impl* im, IUnknown* adapter, bool debug) noexcept;
// Guest exit, after the guest's queues were drained and before any of its objects is released: drains
// the output's work, tells the present hook, releases the swap chain and closes the window.
void frame_shut_down_output(Impl* im) noexcept;
// Right before the host device's last reference goes: the last info-queue messages, whether the device
// was removed; releases the info queue. Then frame_host_device_released with the references left.
void frame_before_host_release(Impl* im) noexcept;
void frame_host_device_released(Impl* im, ULONG references_left) noexcept;
abi::ConsolePresentation frame_observations(const Impl* im);

}  // namespace detail

}  // namespace pz::abi::console_gpu
