# Project Zero — Milestone 5: Direct3D 12 Graphics Foundation Specification

> **Authority:** Lead Architect & Coordinator (Architecture Lead)
> **Locked Baselines:**
> - `v0.1.0-foundation-zero` (`be44ce12e3f58f56bc10e4ea315afa8e4650ce94`)
> - `v0.2.0-memory-core` (`07e44e7f1dd66cbd638a484870195f780a84a84c`)
> - `v0.3.0-native-execution` (`172fddee56cd562e3d73b06d2f69b37eae23a078`)
> - `v0.4.0-kernel-compatibility` (`58091da14bfa35575c3df5e46136371480483073`)
> **Status:** Binding contract for Milestone 5 (`pz_graphics`).

---

## 1. Host D3D12 Toolchain Facts (`[VERIFIED]`) & Repository Isolation Rules

1. **Windows SDK (`10.0.22621.0`):**
   - `dxc.exe` (SM 6.0+ DXIL compiler with retail signing `dxil.dll` beside it): `<Windows-SDK-bin>/x64/dxc.exe`
   - `fxc.exe`: `<Windows-SDK-bin>/x64/fxc.exe`
   - `d3d12SDKLayers.dll` (D3D12 Debug Layer + GPU-Based Validation): `<System32>/d3d12SDKLayers.dll` (`Present`)
   - **Critical SDK `10.0.22621.0` Header Fact:** `<d3d12.h>` in `10.0.22621.0` defines `ID3D12DeviceRemovedExtendedDataSettings1` / `ID3D12DeviceRemovedExtendedData2` (DRED 1.2) and `D3D12_FEATURE_D3D12_OPTIONS12`/`13`/`19`, **but predates `D3D12_HEAP_TYPE_GPU_UPLOAD` (`= 5`) and `D3D12_FEATURE_D3D12_OPTIONS16` (`= 45`)**. Guard with `#ifndef` and define the documented Microsoft ABI constants (`kD3d12FeatureOptions16 = static_cast<D3D12_FEATURE>(45)`, `struct D3d12Options16Compat { BOOL DynamicDepthBiasSupported; BOOL GPUUploadHeapSupported; }`, `kD3d12HeapTypeGpuUpload = static_cast<D3D12_HEAP_TYPE>(5)`). Probe `CheckFeatureSupport` dynamically at runtime and handle `E_INVALIDARG` / `FALSE` cleanly!
   - **Hardware GPU Execution Note:** Executing D3D12 hardware tests and benchmarks requires direct access to the local GPU adapter.
   - **NEVER** read/write/stage/revert `.github/**`, `README.md`, `CHANGELOG.md`, `CONTRIBUTING.md`, `SECURITY.md`, `CODE_OF_CONDUCT.md`, or `SUPPORT.md`. Keep `project governance documentation` and all M1–M4 runtime headers/sources untouched (`0` diffs in `include/pz/{core,platform,memory,exec,kernel}/` and `src/{core,platform,memory,exec,kernel}/`).

### 1.3 Disjoint File & Build Directory Ownership Matrix

| Worker | Model | Owned Paths (Write Access) | Isolated Build Directories |
| :--- | :--- | :--- | :--- |

---

## 2. Core Architectural Decisions (`ADR-023`–`ADR-026` & Partial Closure of `ADR-012`)

1. **ADR-023 — Extended Graphics Lock Hierarchy (`Levels 0.3–6.0`) & Device-Loss Fence Invariant:**
   - **Level 0.3:** `GraphicsRuntime` / `D3d12Device` lifecycle & device-loss diagnostic mutex (`ContentionMutex`).
   - **Level 0.4:** `GpuCoherencyManager` resource shard mutex (`32` shards, ascending `GpuResourceId` order).
   - **Level 0.6:** `GpuQueueContext` submission mutex per queue, ordered strictly **`Direct (0) < Compute (1) < Copy (2)`**. Pairs `ExecuteCommandLists` + `Signal(fence, next_epoch)` atomically per queue so fence epochs are strictly monotonic in submission order.
   - **Level 0.65:** `DescriptorSystem` (`CpuDescriptorHeapPool` & `ShaderVisibleDescriptorHeap` locks).
   - **Level 0.68:** `CommandContextPool` mutex per queue type.
   - **Level 0.72:** `GpuMemoryManager` heap/suballocator shard mutexes (`ContentionMutex`).
   - **Levels 0.8–6.0:** Existing M1–M4 hierarchy (`RetirementManager` at Level 5).
   - **Mandatory Device-Loss Fence Guard:** In D3D12, `ID3D12Fence::GetCompletedValue()` returns **`UINT64_MAX`** when the device is removed! `GpuQueueContext::poll_completed_epoch()` **must** check `val == UINT64_MAX`, verify `ID3D12Device::GetDeviceRemovedReason()`, capture DRED diagnostics (`DeviceLossReport`), transition the device to `DeviceLost`, and **never** advance `MultiDomainTimelineHost` / `RetirementManager` to `UINT64_MAX`!
2. **ADR-024 — Resource-Class-Specific Production Closure & Remaining Boundary of `ADR-012`:**
   - Independently track per resource: (a) CPU content version & backing, (b) GPU content version & `ID3D12Resource`, (c) `pending_transfers` (immutable upload/readback ring slices + queue fence epochs), (d) per-queue visibility (`Direct`, `Compute`, `Copy`, `Cpu`), (e) coalesced `dirty_ranges`, and (f) CPU/GPU access permissions.
   - **Six Verified Production Coherency Classes (`ADR-012` CLOSED for these 6 classes once M5 tests pass):**
     1. `ImmutableGpu`: One-time staged upload -> read-only GPU state; CPU mutations rejected (`PermissionDenied`).
     2. `ExplicitStagedUploadReadback`: Explicit `stage_cpu_write(offset, data)` copies immediately into an **immutable submission-scoped `UPLOAD` ring slice** (so subsequent CPU writes *during* pending GPU transfers never corrupt the in-flight snapshot!), and `schedule_gpu_readback` gates `read_cpu_data` on actual completed queue fence epoch.
     3. `PrivateWriteWatchCoherent`: Non-aliased private `VirtualAlloc(..., MEM_WRITE_WATCH)` CPU backing. At explicit submission sync under the resource's Level 0.4 coherency lock, harvests dirty `4 KiB` pages via `GetWriteWatch(WRITE_WATCH_FLAG_RESET)`, snapshots dirty pages into immutable `UPLOAD` ring slices, and records `CopyBufferRegion`.
     4. `SmallBufferShadowDiff` (`<= 64 KiB` cap): Supports **both** private memory and **`MapViewOfFile3` aliased section views**. Under the resource's Level 0.4 coherency lock at submission sync (never used as a lockless substitute for synchronization; concurrent unsynchronized writes during dirty scan are serialized by the coherency lock or rejected via write-epoch guard), compares 256-bit AVX2 / 64-bit scalar blocks against a private shadow buffer, updates the shadow, and copies coalesced dirty spans into immutable `UPLOAD` ring slices.
     5. `ScopedEpochPageTrap`: Supports **`MapViewOfFile3` aliased section views** (`> 64 KiB` or general GPU-cached aliased buffers). Protects all registered CPU views of the `PhysicalAllocationId` as `ReadOnly` while GPU-clean; first write per `4 KiB` page / `64 KiB` tile in an epoch faults once in an ASan-safe scoped `VEH` handler, marks the tile dirty, and flips that tile to `ReadWrite` for the rest of the epoch (`<= 1` trap per touched tile per submission epoch; exact `VirtualProtect` count tracked). At submission sync, snapshots dirty tiles into `UPLOAD` ring slices and re-arms `ReadOnly` only when returning to GPU-clean.
     6. `DirectGpuUploadHeap` (`D3D12_HEAP_TYPE_GPU_UPLOAD` / CPU-visible L1 custom write-combined heap, capability-gated): When supported by hardware/OS runtime (`gpu_upload_heap_supported`), CPU writes go directly to GPU-visible memory with `std::atomic_thread_fence(release)` / `_mm_sfence()` prior to queue submission; non-aliased, write-mostly only (CPU readback rejected/discouraged due to WC PCIe penalty).
   - **Explicitly Unsupported Resource Class (`ADR-012` REMAINS OPEN / HARDWARE-BOUNDED):**
     7. `UnsynchronizedConcurrentCpuGpuAliased`: Fine-grained simultaneous CPU+GPU mutation without submission boundaries, or expecting GPU UAV writes to appear directly inside Win32 `MapViewOfFile3` CPU section aliases without an explicit GPU->CPU readback copy. Deterministically rejected with `ErrorCategory::UnsupportedFeature` because discrete PCIe VRAM (`ID3D12Heap`) cannot back Win32 `CreateFileMapping2` CPU section views (`[VERIFIED]`).
3. **ADR-025 — Generation-Checked CPU Descriptors & Fence-Retired Shader-Visible Publication:**
   - Separate CPU staging heaps (`CBV_SRV_UAV`, `RTV`, `DSV`, `SAMPLER`) with 40-bit generation-validated `DescriptorHandle`s from shader-visible GPU heaps (`CBV_SRV_UAV` + `SAMPLER`).
   - Shader-visible `CBV_SRV_UAV` (`65,536` descriptors default, configurable for wraparound/exhaustion tests) partitions into a **Persistent Bindless Region** (slots retired via `RetirementManager` across all referencing queue epochs before reuse) and a **Submission Ring Region** (contiguous tables published via `CopyDescriptorsSimple`, advancing head and reclaiming tail strictly via completed queue fence watermarks; returns `OutOfMemory` on exhaustion rather than overwriting live GPU descriptors!).
4. **ADR-026 — Direct D3D12 Command Lowering With Replaceable Command IR Seam:**
   - Default production path records directly onto pooled `ID3D12GraphicsCommandList`s via `ICommandRecorder` (`DirectD3d12CommandRecorder`), paired with explicit subresource barrier tracking (`Transition`, `UAV`, `Aliasing` — zero speculative barrier elision!) and allocator recycling strictly gated on `completed_epoch >= submission_epoch`.
   - Includes an independently configurable (`enable_experimental_command_ir`) lightweight linear `LinearCommandIrRecorder` implementing the same `ICommandRecorder` interface and replaying into D3D12 at close/submit time so both paths remain verified without forcing mandatory IR overhead onto every draw/dispatch!

---

## 3. CMake, Shader Compilation & Target Contract (build & test)

1. **Build-Time HLSL Compilation (`dxc.exe`):**
   - Locate `dxc.exe` (`find_program(PZ_DXC_EXECUTABLE dxc HINTS "C:/Program Files (x86)/Windows Kits/10/bin/10.0.22621.0/x64")`).
   - Compile original HLSL shaders in `shaders/` with `add_custom_command` (`-WX -Ges -O3 -Qstrip_reflect -Fh "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders/<name>.hpp" -Vn <array_name>`):
     - `shaders/buffer_hash_cs.hlsl` (`-T cs_6_0 -E main`) -> deterministic integer FNV-1a/splitmix32 compute transform.
     - `shaders/offscreen_tri_vs_ps.hlsl` (`-T vs_6_0 -E vs_main` and `-T ps_6_0 -E ps_main`) -> deterministic `R8G8B8A8_UNORM` triangle + depth test.
     - `shaders/textured_quad_vs_ps.hlsl` (`-T vs_6_0 -E vs_main` and `-T ps_6_0 -E ps_main`) -> point-sampled `Texture2D` + `SamplerState` + CBV tint.
2. **Targets:**
   - **`pz_graphics`** (`STATIC`, links `PUBLIC pz_core pz_platform_vm pz_memory pz_exec pz_kernel` and `PRIVATE d3d12 dxgi dxguid`, includes `${CMAKE_CURRENT_BINARY_DIR}/generated_shaders`):
     - `src/graphics/d3d12_device.cpp`
     - `src/graphics/gpu_memory.cpp`
     - `src/graphics/gpu_coherency.cpp`
     - `src/graphics/gpu_queues.cpp`
     - `src/graphics/descriptors.cpp`
     - `src/graphics/command_submission.cpp`
     - `src/graphics/graphics_runtime.cpp`
   - **Synthetic Guest Payload (`tests/exec/payloads/`):**
     - `payload_m5_graphics` (freestanding C payload — NO ASan on freestanding DLL! — importing synthetic host graphics thunks from `pz_guest_imports` for **Workload I**).
   - **`pz_graphics_tests`** (`gtest_discover_tests`, links `pz_graphics GTest::gtest_main`, includes `${CMAKE_CURRENT_BINARY_DIR}/generated_shaders`):
     - `tests/graphics/device_memory_descriptor_tests.cpp`
     - `tests/graphics/compute_render_pipeline_tests.cpp`
     - `tests/graphics/coherency_and_integrated_tests.cpp`
   - **`pz_graphics_benchmarks`** (links `pz_graphics`, includes `${CMAKE_CURRENT_BINARY_DIR}/generated_shaders`):
     - `benchmarks/d3d12_graphics_bench.cpp`

---

## 4. Shared Public Header Contracts (`namespace pz::graphics`)

### 4.1 `include/pz/graphics/graphics_types.hpp` (memory subsystem)
- Strong IDs: `GpuHeapId`, `GpuResourceId`, `CpuDescriptorHandle` (`[heap_type:4 | shard:4 | slot:16 | generation:40]`), `GpuDescriptorTableHandle` (`base_index`, `count`, `generation`, `gpu_handle_ptr`, `cpu_shadow_ptr`), `CommandSubmissionTicket` (`QueueType`, `uint64_t epoch`).
- `enum class GpuQueueType : std::uint8_t { Direct = 0, Compute = 1, Copy = 2, Count = 3 };`
- `enum class GpuHeapDomain : std::uint8_t { DefaultDeviceLocal = 0, Upload = 1, Readback = 2, GpuUploadDirect = 3 };`
- `enum class GpuResourceCoherencyClass : std::uint8_t { ImmutableGpu = 0, ExplicitStagedUploadReadback = 1, PrivateWriteWatchCoherent = 2, SmallBufferShadowDiff = 3, ScopedEpochPageTrap = 4, DirectGpuUploadHeap = 5, UnsynchronizedConcurrentCpuGpuAliased = 6 };`
- `struct AdapterCapabilities`: adapter name (UTF-8), `vendor_id`, `device_id`, `dedicated_vram_bytes`, `shared_system_bytes`, `is_software_adapter`, `max_feature_level`, `max_shader_model`, `max_gpu_va_bits_per_resource`, `max_gpu_va_bits_per_process`, `is_uma`, `is_cache_coherent_uma`, `gpu_upload_heap_supported`, `rebar_custom_l1_cpu_visible`, `resource_binding_tier`, `resource_heap_tier`, `enhanced_barriers_supported`.
- `struct DxgiMemoryBudgetInfo`: `local_budget_bytes`, `local_current_usage_bytes`, `non_local_budget_bytes`, `non_local_current_usage_bytes`.
- `struct DeviceLossReport`: `bool device_lost{false}`, `std::uint32_t removed_reason_hresult{0}`, `std::uint64_t page_fault_gpu_va{0}`, `std::vector<std::string> dred_breadcrumbs{}`.

### 4.2 `include/pz/graphics/d3d12_device.hpp` (memory subsystem)
- `struct D3d12DeviceConfig { bool enable_debug_layer{false}; bool enable_gpu_based_validation{false}; bool enable_dred{false}; bool allow_software_warp_fallback{false}; std::uint32_t preferred_adapter_index{UINT32_MAX}; };`
- `class D3d12DeviceContext`:
  - `static enumerate_adapters() -> core::Result<std::vector<AdapterCapabilities>>`
  - `static create(const D3d12DeviceConfig& cfg = {}) -> core::Result<std::unique_ptr<D3d12DeviceContext>>`
  - `capabilities() const noexcept -> const AdapterCapabilities&`
  - `query_dxgi_memory_budget() const noexcept -> core::Result<DxgiMemoryBudgetInfo>`
  - `check_device_health() noexcept -> DeviceLossReport`
  - `debug_layer_active() const noexcept -> bool`, `gbv_active() const noexcept -> bool`
  - `info_queue_error_count() const noexcept -> std::uint64_t`, `drain_info_queue_messages() -> std::vector<std::string>`
  - `report_live_device_objects_summary() const noexcept -> std::uint64_t`
  - Native COM accessors (`ID3D12Device* native_device() const noexcept`, `IDXGIAdapter3* native_adapter() const noexcept`) for internal `pz_graphics` modules.

### 4.3 `include/pz/graphics/gpu_memory.hpp` (memory subsystem)
- `struct GpuBufferDesc { core::ByteSize size; GpuHeapDomain domain{GpuHeapDomain::DefaultDeviceLocal}; bool allow_uav{false}; bool use_placed_suballocation{true}; std::string_view debug_name{}; };`
- `struct GpuTexture2DDesc { std::uint32_t width{1}; std::uint32_t height{1}; std::uint32_t dxgi_format{28}; /* DXGI_FORMAT_R8G8B8A8_UNORM = 28, D32_FLOAT = 40 */ bool allow_render_target{false}; bool allow_depth_stencil{false}; bool allow_uav{false}; bool use_placed_suballocation{false}; std::string_view debug_name{}; };`
- `struct UploadSlice { ID3D12Resource* upload_resource{nullptr}; std::uint64_t offset{0}; std::uint64_t size{0}; std::uint64_t gpu_va{0}; std::byte* mapped_cpu_ptr{nullptr}; };`
- `struct GpuMemoryMetrics`: `persistent_heap_reserved_bytes`, `placed_in_use_bytes`, `peak_placed_in_use_bytes`, `committed_resource_bytes`, `peak_committed_resource_bytes`, `upload_ring_capacity_bytes`, `upload_ring_in_flight_bytes`, `readback_bytes`, `fragmentation_ratio`, `dxgi_budget`, `contention`.
- `class GpuMemoryManager`:
  - Persistent `DEFAULT` placed-resource heap(s) (`64 KiB`-aligned suballocator), persistent submission-fenced `UPLOAD` ring buffer (`allocate_upload_slice(size, align, fence_deps)` — never reclaims tail until fence completes!), `READBACK` buffer allocator, optional `GPU_UPLOAD` allocator, and explicit **placed resource aliasing** (`create_aliased_buffer_in_heap` sharing identical `[heap, offset]` physical VRAM pages for aliasing barrier verification!).
  - `retire_resource(GpuResourceId id, std::span<const memory::FenceDependency> deps)` (defers `ComPtr<ID3D12Resource>` release & suballocator block return via `pz::memory::RetirementManager`!).

### 4.4 `include/pz/graphics/gpu_queues.hpp` (performance & architecture)
- `class GpuQueueContext` (one each for `Direct`, `Compute`, `Copy`):
  - `submit_command_lists(std::span<ID3D12CommandList* const> lists) noexcept -> core::Result<std::uint64_t>` (atomic `ExecuteCommandLists` + `Signal` under queue submission lock; returns signaled `uint64_t` epoch!).
  - `insert_gpu_wait(const GpuQueueContext& producer_queue, std::uint64_t producer_epoch) noexcept -> core::Status` (inserts GPU-side `ID3D12CommandQueue::Wait` without stalling CPU!).
  - `poll_completed_epoch() noexcept -> core::Result<std::uint64_t>` (guards `UINT64_MAX` -> `check_device_health()` -> `ErrorCategory::InvalidState` on device loss; updates `MultiDomainTimelineHost`!).
  - `wait_for_epoch_cpu(std::uint64_t target_epoch, std::optional<core::Duration> timeout = std::nullopt) noexcept -> core::Status` (uses pooled/per-wait Win32 event `SetEventOnCompletion` + `WaitForSingleObject` — zero spin loops!).
  - `domain_id() const noexcept -> memory::CompletionDomainId`
  - `native_queue() const noexcept -> ID3D12CommandQueue*`
- `class GpuTimestampProfiler`: `ID3D12QueryHeap` (`TIMESTAMP`) + readback resolve converting GPU ticks via `ID3D12CommandQueue::GetTimestampFrequency` into nanoseconds!

### 4.5 `include/pz/graphics/descriptors.hpp` (performance & architecture)
- Supports `DescriptorHeapKind::{CbvSrvUav, Rtv, Dsv, Sampler}`.
- Generation-validated `CpuDescriptorHandle`: `allocate_cpu_descriptor`, `free_cpu_descriptor`, `create_cbv`, `create_buffer_srv`, `create_buffer_uav`, `create_texture2d_srv`, `create_rtv`, `create_dsv`, `create_sampler`.
- Shader-visible `DescriptorPublicationManager`:
  - Persistent bindless allocation (`allocate_persistent_gpu_range`, `retire_persistent_gpu_range(handle, fence_deps)` via `RetirementManager`).
  - Fast transient table publication (`publish_transient_table(DescriptorHeapKind, std::span<const CpuDescriptorHandle> src_handles, std::span<const memory::FenceDependency> in_flight_deps) -> core::Result<GpuDescriptorTableHandle>`): copies CPU staging descriptors into contiguous shader-visible ring slots, reclaims ring tail strictly by completed multi-queue epochs, and returns `OutOfMemory` if ring is full!

### 4.6 `include/pz/graphics/command_submission.hpp` (performance & architecture)
- `class ICommandRecorder` (replaceable interface implemented by `DirectD3d12CommandRecorder` and optional `LinearCommandIrRecorder` when `enable_experimental_command_ir == true`):
  - `transition_resource(ID3D12Resource*, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after, uint32_t subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)`
  - `uav_barrier(ID3D12Resource*)`
  - `aliasing_barrier(ID3D12Resource* before, ID3D12Resource* after)`
  - `flush_barriers()`
  - `copy_buffer_region`, `copy_texture_region`, `clear_render_target`, `clear_depth_stencil`, `set_descriptor_heaps`, `set_compute_pipeline`, `set_graphics_pipeline`, `dispatch`, `draw_instanced`, `begin_event_marker`, `end_event_marker`.
- `class CommandContextPool`: leases `(ID3D12CommandAllocator, ID3D12GraphicsCommandList)` pairs per `GpuQueueType` and recycles allocators **only** after their submission fence epoch completes across all dependent queues!

### 4.7 `include/pz/graphics/gpu_coherency.hpp` (memory subsystem)
- `class GpuCoherencyManager`:
  - Registers coherent resources across all 7 `GpuResourceCoherencyClass`es (deterministically rejecting `UnsynchronizedConcurrentCpuGpuAliased` with `UnsupportedFeature`!).
  - Tracks independent `cpu_version`, `gpu_version`, per-queue `visible_version[3]`, `dirty_ranges`, `pending_transfers`, `virtual_protect_calls`, and `upload_bytes_copied`.
  - Provides `write_cpu_range`, `register_cpu_alias_view` (for `SmallBufferShadowDiff` and `ScopedEpochPageTrap`), `prepare_gpu_access(id, ICommandRecorder&, GpuQueueType, FenceDependency)` (harvesting dirty ranges via the class's exact contract, copying into immutable `UPLOAD` ring slices so subsequent CPU writes during pending GPU transfers never corrupt the in-flight transfer!), `record_gpu_write`, `schedule_cpu_readback`, `read_cpu_range` (enforcing completed readback fence!), and `retire_coherent_resource`.

### 4.8 `include/pz/graphics/graphics_runtime.hpp` (performance & architecture)
- Top-level `GraphicsRuntime` owning `D3d12DeviceContext`, `MultiDomainTimelineHost` + `RetirementManager` (shared or standalone), `GpuQueueContext` × 3 (`Direct`, `Compute`, `Copy`), `GpuMemoryManager`, `DescriptorSystem`, `CommandContextPool`, and `GpuCoherencyManager`, with deterministic `wait_for_gpu_idle()` and zero-leak `shutdown()`.
