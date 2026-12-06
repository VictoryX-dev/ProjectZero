// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-063 / ADR-064: the console graphics objects a title gets from d3d12_xs.dll.
//
// A console title calls its graphics device through the device's own function table and reads some
// of the device's fields inline, so the guest-visible part of every object here is laid out exactly
// as ReVIctory (https://github.com/ReTerryDavis/ReVIctory, GPL-3.0-or-later, commit 22c60db) reads
// the console's objects:
//   - every object begins with a function-table pointer, a 32-bit bookkeeping field and a 32-bit
//     reference count (crates/victory-gpu/src/object.rs, `Object`);
//   - every table begins with IUnknown's three slots, then (D3D12 objects) the object methods
//     (crates/victory-gpu/src/object.rs, `d3d12_object`);
//   - the device: header, a 64-bit null-constant-buffer address, sixteen 32-bit words of which byte
//     0 tells the title to call through the table instead of inlining (0x58 bytes); its table is the
//     desktop ID3D12Device order through ID3D12Device8, console additions among / after them, 160
//     slots (crates/victory-gpu/src/device.rs, `Device`, `FUNCTIONS`);
//   - the fence: header, the 64-bit value (titles read it at the fence's GPU address), the creation
//     flags; 24 slots (crates/victory-gpu/src/fence.rs, `Fence`, `FUNCTIONS`);
//   - the command queue (header, list type, description; 44 slots, queue.rs), the command allocator
//     (header, list type; 24 slots) and the command list (header, type, put pointer and limits,
//     inline-packet state, 0x960 bytes; 160 slots, list.rs) - console_commands.cpp;
//   - the resource (header, desktop resource description, heap properties and flags; 32 slots,
//     resource.rs) and the descriptor heap (header, description, first descriptor's address; 24 slots,
//     descriptor.rs), with views, descriptor copies and footprints - console_resources.cpp; the list
//     methods that name them - console_recording.cpp;
//   - the root signature (header; 24 slots, root.rs), the pipeline state (header, a 32-byte packet;
//     24 slots, pipeline.rs) and the serialized blob - console_pipeline.cpp; the list methods that bind
//     them, set root arguments and draw - console_draw.cpp;
//   - the frame: the device's frame interval / frame event slots (frame.rs) and the queue's SuspendX /
//     ResumeX / PresentX (queue.rs), presented through a window and swap chain of this runtime -
//     console_frame.cpp.
// Adapted to C++ for this runtime; no file of that project is copied.
//
// Every slot that is not implemented fails with E_NOTIMPL and is recorded once per slot ("d3d12_xs
// device method at table offset 0x.. not implemented"), so a run lists what to write next. Nothing
// answers success for work it did not do, and no desktop interface pointer is handed to the guest.
//
// Ownership: every object belongs to the guest process. ConsoleGraphics is created per guest
// process by the console runtime provider and shut down and destroyed in its on_guest_process_exit();
// shut_down() frees every object the guest still holds and releases the host device. One
// ConsoleGraphics may be active in a host process at a time (guest-facing methods are context-free).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "console_coherency.hpp"
#include "pz/abi/console_runtime.hpp"

namespace pz::exec {
class HostImportRegistry;
}

namespace pz::abi::console_gpu {

// What the core gives the coherency of the textures a title keeps in its own memory (console_coherency.hpp),
// each part optional (ConsoleGraphics::set_coherency_environment).
struct CoherencyEnvironment {
    // address -> backing pages and every view of them (physical-page aliases). Empty: private memory, a page is
    // its own backing and its only view.
    BackingResolver resolver{};
    // The title's CPU writes. Null: write watch where the memory was reserved for it, else a hash per page.
    std::unique_ptr<CpuChangeSource> changes{};
    // The access gate: called with the component once it exists, and with null before it goes. Through it the
    // core routes host-API accesses to title memory (prepare_cpu_access), the title's frees of memory
    // (memory_released) and its protection changes and queries over pages the component closed.
    std::function<void(ConsoleCoherency*)> attach_gate{};
};

struct GraphicsStats {
    std::uint64_t devices_created{0};         // D3D12XboxCreateDevice calls that handed out the device
    std::uint64_t device_create_refused{0};   // ... that failed (reason: refusal_reason())
    std::uint64_t fences_created{0};          // device CreateFence
    std::uint64_t queues_created{0};          // device CreateCommandQueue / CreateCommandQueueX
    std::uint64_t allocators_created{0};      // device CreateCommandAllocator
    std::uint64_t lists_created{0};           // device CreateCommandList / CreateCommandListX
    std::uint64_t resources_created{0};       // device CreateCommittedResource
    std::uint64_t descriptor_heaps_created{0};  // device CreateDescriptorHeap
    std::uint64_t root_signatures_created{0};   // device CreateRootSignature
    std::uint64_t pipelines_created{0};         // device CreateGraphics/ComputePipelineState, CreatePipelineState
    std::uint64_t pipeline_create_refused{0};   // ... that failed (reason recorded in gaps())
    std::uint64_t shaders_plain{0};             // shaders path A passed on: plain DXIL containers
    std::uint64_t shaders_with_additions{0};    // ... console containers whose additions were honoured
    std::uint64_t shaders_refused{0};           // shaders path A refused (reason in shader_paths())
    std::uint64_t draws_recorded{0};            // list DrawInstanced / DrawIndexedInstanced / Dispatch
    std::uint64_t method_gap_calls{0};        // calls to a slot that is not implemented, every call
    std::uint64_t heaps_created{0};             // device CreateHeap
    std::uint64_t placed_resources_created{0};  // device CreatePlacedResource
    std::uint64_t resources_at_address{0};      // device 0x428 (a resource over the title's own memory)
    std::uint64_t placed_views_created{0};      // device 0x230 / 0x238 (views of placed memory)
    std::uint64_t texture_computers_created{0};  // xg_xs.dll XGCreateTextureComputer (console_xg.cpp)
    std::uint64_t texture_copies{0};             // texture computer copies into / out of a subresource
    std::uint64_t diagnostic_swizzle_layouts{0};  // XOR layouts addressed under ConsoleRuntimeConfig::diagnostic_swizzle
    std::uint64_t dispatches_recorded{0};       // list Dispatch (also counted in draws_recorded)
    // The host adapter's memory, classified once at device creation (D3D12_FEATURE_ARCHITECTURE1 of node 0):
    // kAdapterMemory*. It decides what a buffer over the title's memory (0x428) costs: on a UMA adapter the
    // GPU reads and writes the title's bytes in place (zero copy); on a discrete one the heap opened over them
    // spares staging copies, but every GPU access to them crosses the bus (PCIe) and residency may cost.
    std::uint32_t adapter_memory{0};
    std::uint64_t title_buffer_bytes_in_place{0};  // 0x428 buffers made on a UMA / cache-coherent UMA adapter
    std::uint64_t title_buffer_bytes_over_bus{0};  // 0x428 buffers made on a discrete adapter (system memory)
    // Textures in the title's own memory kept coherent (console_coherency.hpp), and the component's counters
    // (as they were when it went, after shut_down).
    std::uint64_t title_textures_coherent{0};
    ConsoleCoherencyCounters coherency{};
};
inline constexpr std::uint32_t kAdapterMemoryUnknown = 0u;
inline constexpr std::uint32_t kAdapterMemoryDiscrete = 1u;
inline constexpr std::uint32_t kAdapterMemoryUma = 2u;
inline constexpr std::uint32_t kAdapterMemoryCacheCoherentUma = 3u;

// d3d12_xs!D3D12ConfigureVirtualMemoryX(config), after crates/victory-gpu/src/device.rs
// `configure_virtual_memory`: called before any graphics allocation; fills in the range graphics
// addresses fall in. Console addresses here are CPU addresses (mappings or reserved ranges of this
// process), so the range is the process's user space.
[[nodiscard]] long configure_virtual_memory(void* config) noexcept;

// d3d12_xs!D3D12SerializeRootSignature(desc, version, blob, error) and
// D3D12SerializeVersionedRootSignature(desc, blob, error), after crates/victory-gpu/src/root.rs: the
// description has the desktop layout and the host serializes it; the blob is the console's blob object
// (console_pipeline.cpp). Console root signature flags (bits 24-31) are refused and recorded.
[[nodiscard]] long serialize_root_signature(const void* desc, unsigned version, void** blob, void** error) noexcept;
[[nodiscard]] long serialize_versioned_root_signature(const void* desc, void** blob, void** error) noexcept;
// d3d12_xs!D3D12CreateRootSignatureDeserializer: not implemented (E_NOTIMPL, recorded). ReVIctory
// hands out the host's deserializer, a desktop interface; this runtime hands none to the guest.
[[nodiscard]] long create_root_signature_deserializer(const void* blob, std::size_t size, const void* iid,
                                                      void** out) noexcept;

// xg_xs.dll, the console's texture layout library (console_xg.cpp): XGSuggestSwizzleMode and
// XGCreateTextureComputer, after crates/victory-hle/src/modules/xg.rs. What it does not serve is recorded
// with this object's gaps ("xg_xs.dll ...").
inline constexpr std::string_view kTextureModule = "xg_xs.dll";
struct TextureExport {
    std::string_view name;
    std::uintptr_t address;
};
[[nodiscard]] std::span<const TextureExport> texture_exports() noexcept;

class ConsoleGraphics {
public:
    static constexpr std::size_t kMaxRecordedGaps = 256u;

    // `registry` (may be null) resolves the guest's kernel32!SetEvent for fence completion events;
    // it must stay valid until this object is destroyed. `config`: presentation (console_frame.cpp);
    // `exit_requested` (may be null): the guest process's exit-requested event, which ends blocking
    // frame waits early. `process` (may be null): the guest process's services; closing the output
    // window asks it to end the guest (request_exit). It must stay valid until this object is destroyed.
    explicit ConsoleGraphics(exec::HostImportRegistry* registry, const abi::ConsoleRuntimeConfig& config = {},
                             void* exit_requested = nullptr, abi::GuestProcessServices* process = nullptr);
    ~ConsoleGraphics();
    ConsoleGraphics(const ConsoleGraphics&) = delete;
    ConsoleGraphics& operator=(const ConsoleGraphics&) = delete;

    // Makes this instance the one the guest-facing methods act on. False if another is active.
    [[nodiscard]] bool activate() noexcept;

    // What the core hands the coherency of title textures (CoherencyEnvironment); call before the guest
    // creates its device (the component is made with the host device). Without it: private memory, write
    // watch where the memory was reserved for it, else a hash per page, no access gate.
    void set_coherency_environment(CoherencyEnvironment environment);

    // d3d12_xs!D3D12XboxCreateDevice(adapter, parameters, iid, out), after crates/victory-gpu/src/
    // device.rs `create`: the parameters begin with the interface version; one device per guest
    // process, created over a host ID3D12Device on the first hardware adapter.
    [[nodiscard]] long create_device(const void* parameters, const void* iid, void** out) noexcept;

    [[nodiscard]] GraphicsStats stats() const;
    // What the guest asked for and is not implemented, first-asked order (first kMaxRecordedGaps).
    [[nodiscard]] std::vector<std::string> gaps() const;
    // Why the last refused device creation was refused (empty if none was).
    [[nodiscard]] std::string refusal_reason() const;
    // Which path each shader of each pipeline took, creation order (first kMaxRecordedGaps), e.g.
    // "pipeline 1 (CreateGraphicsPipelineState) vertex shader: path A, plain DXIL container passed to
    // the host unchanged (bitcode-passthrough 1)".
    [[nodiscard]] std::vector<std::string> shader_paths() const;
    // The host device, the output and the presents (console_frame.cpp).
    [[nodiscard]] abi::ConsolePresentation presentation() const;

    // Guest process exit (no guest thread runs): drains the GPU, tells the present hook, releases the
    // output, every object the guest still holds and the host device. Idempotent; the destructor
    // calls it. Everything above stays readable after it, with the final teardown values.
    void shut_down() noexcept;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace pz::abi::console_gpu
