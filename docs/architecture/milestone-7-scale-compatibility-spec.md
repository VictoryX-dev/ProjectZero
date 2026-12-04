# Project Zero — Milestone 7 Binding Architectural Specification
## Runtime Compatibility Expansion, Console Memory/Residency Pressure, High-Scale Execution & Extended System Services

> **Baseline Anchor:** Locked Milestone 6 (`v0.6.0-graphics-execution`, commit `de7d8a4e6f2a6bde8c9b090f4dabf3c4f19e3af4`)  
> **Prior Verified Baselines:** `v0.1.0-foundation-zero` (`be44ce1`), `v0.2.0-memory-core` (`07e44e7`), `v0.3.0-native-execution` (`172fdde`), `v0.4.0-kernel-compatibility` (`58091da`), `v0.5.0-graphics-foundation` (`3092c82`)  
> **Governing ADRs:** `ADR-001`–`ADR-031` (preserved) + **`ADR-032`–`ADR-036`** (established in this specification)  
> **Scope & Honesty Notice (`ADR-007`):** Project Zero is an independently authored, clean-room Windows x86-64 compatibility runtime. Milestone 7 expands compatibility, scale, residency management, and system services using **100% original synthetic C/C++/HLSL workloads and procedural assets**. **Production DXR remains deferred to Milestone 10 (`ADR-027`). `ADR-012`/`ADR-024` Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains deterministically rejected (`ErrorCategory::UnsupportedFeature`). Synthetic workload FPS and P99/P99.9 figures must NEVER be interpreted as retail Xbox game performance.**

---

## 1. Architectural Objectives & Roadmap Integration

Per [development-roadmap.md](development-roadmap.md) (*Milestones 7–9: Audio/Input, Shader/ABI Translation Foundations & Extended System Services*), Milestone 7 advances Project Zero beyond tightly controlled small-scale synthetic scenes along five binding engineering axes:

1. **Compatibility & Correctness (`ADR-032`, `ADR-036`):**
   - Resolve **well-formed PE32+ Static TLS (`__declspec(thread)` / `.tls` / `_tls_index` / `PIMAGE_TLS_CALLBACK`)** natively at full hardware speed **without reading or writing undocumented `TEB` `gs:[58h]` fields or patching `.text` machine instructions**, while retaining deterministic `UnsupportedFeature` rejection for malformed/merged `.tls` layouts (including M4's `payload_tls_static_rejected.dll`), oversized static-TLS templates, or unsupported PE constructs.
   - Codify a programmatic **Runtime Compatibility Gap Matrix** (`pz::core::CompatibilityMatrix`) auditing every Execution, Kernel/Storage, Graphics, and System Service feature with explicit `Supported`, `ConditionallySupported`, or `DeterministicallyRejected` status — zero silent no-op approximations.
   - Establish foundational **Extended System Services (`pz_services`)** per the M7 roadmap: lock-ordered **Controller/HID Input (`InputService`)** and non-blocking **Multi-Voice Audio Mixing (`AudioService`)** integrated with guest host-imports.
2. **Realistic Console Workload Complexity (`ADR-033`, `ADR-034`, `ADR-035`):**
   - Introduce explicit **Xbox Series S-style (`7.6 GB` decimal = `7,600,000,000 B` / `7.078 GiB`)** and **Xbox Series X-style (`13.5 GB` decimal = `13,500,000,000 B` / `12.573 GiB`)** guest memory pressure profiles (`ADR-011` `GB` vs. `GiB` discipline preserved).
   - Introduce multi-heap placed GPU memory growth and **`GpuResidencyManager`** performing fence-safe, priority-aware LRU `ID3D12Device::Evict` and `MakeResident` paging under tight VRAM residency caps.
   - Scale guest and host execution to **`2,048–4,096+` active GPU resources, `4,096–16,384+` descriptors, and `2,048–4,096+` draw/indirect calls per frame**, multi-threaded parallel command-list recording, concurrent **Direct + Async Compute + Copy streaming**, and controlled **`PipelineCache` cold-miss bursts** (`64+` permutations) under async background compilation.
3. **Performance Discipline:**
   - Preserve M1–M6 hot-path performance and correctness.
   - Measure **CPU submission overhead, GPU execution (`Direct` + `Compute`), synchronization/wait stalls, residency paging cost, memory/VRAM consumption, and frame-time distributions (`P50`, `P95`, `P99`, `P99.9`, `1%` & `0.1%` lows)** separately.
   - Prioritize **P99 / P99.9 tail-latency stability** over headline uncapped synthetic FPS.
4. **Hard Architectural & Repository Isolation Constraints:**
   - Strict C++23 (`/W4 /WX`, zero warnings across `Debug`, `Release`, `RelWithDebInfo`, `ASan`).
   - **Production DXR stays deferred to Milestone 10 (`ADR-027`).**
   - **Class 7 coherency (`UnsynchronizedConcurrentCpuGpuAliased`) is NOT relaxed (`ADR-024`).**
5. **Two-Wave Independent Verification:**
   - **Wave 1:** Build all 4 presets (`msvc-debug`, `msvc-release`, `msvc-relwithdebinfo`, `msvc-asan`), pass 100% of M1–M7 CTest suites + 5× stress repeats under D3D12 Debug Layer + GBV (`0` errors, `0` leaks), and audit every M7 line to `0` substantive defects.
   - **Wave 2:** Execute a sustained **`>= 15-minute` (`>= 900 s`) materially heavier hardware endurance run** (`pz_m7_heavy_workload_app.exe` with `4,096` resources/draws, active async streaming + `Evict`/`MakeResident` residency churn, periodic async PSO compilation waves, concurrent Async Compute simulation, static-TLS guest worker threads, and live audio/input processing) verifying flat RAM/VRAM envelopes, `0` validation errors, and bounded P99/P99.9 pacing.

---

## 2. Extended Global Lock Hierarchy (`ADR-010` / `ADR-018` / `ADR-023` Update)

All new Milestone 7 locks integrate strictly into Project Zero's outer-to-inner lock hierarchy. **No lock may ever be held across OS blocking waits (`WaitOnAddress`, `WaitForSingleObject`, `Present`, `MakeResident`), `ID3D12Device::Create*PipelineState`, `KernelObjectRef` drops, or guest callbacks (`PIMAGE_TLS_CALLBACK`, I/O callbacks):**

| Level | Subsystem / Component | Lock Type & Ordering Rule |
| :---: | :--- | :--- |
| `0.30` | `GraphicsRuntime` / `D3d12DeviceContext` | Lifecycle `ContentionMutex` |
| `0.40` | `GpuCoherencyManager` (32 shards) | Ascending `GpuResourceId` |
| `0.45` | `PipelineCache` | `ContentionSharedMutex` (never held during D3D12 PSO compilation) |
| `0.50` | `KernelRuntime` | Lifecycle `ContentionMutex` |
| `0.60` | `GpuQueueContext` (`Direct < Compute < Copy`) | Strictly ordered `0 < 1 < 2` |
| `0.65` | `DescriptorSystem` | Shard / ring `ContentionMutex` |
| `0.68` | `CommandContextPool` | Per-queue shard `ContentionMutex` (thread-affine fast lease) |
| `0.70` | `GuestThreadManager` | `ContentionMutex` (never held across `join` or TLS callbacks) |
| **`0.71`** | **`GpuResidencyManager` *(New M7)*** | `ContentionMutex` (may query `GpuMemoryManager` `0.72` & `RetirementManager` `5.0`; releases lock before slow synchronous `MakeResident` if configured, or serializes residency transitions cleanly below `0.70`) |
| `0.72` | `GpuMemoryManager` | Multi-heap `ContentionMutex` |
| `0.80`–`0.95` | `AsyncIoEngine` -> `GuestHandleTable` -> `WaitableObject` | Existing M4 lock levels |
| `1.50` | `ModuleLoader` | `ContentionMutex` (acquires `1.60 StaticTlsSlotBank` and `2.0 GuestVaManager`; **never** held while executing `PIMAGE_TLS_CALLBACK`!) |
| **`1.60`** | **`StaticTlsSlotBank` *(New M7)*** | `ContentionMutex` managing host donor slot leases & generations |
| `2.00`–`5.50` | `GuestVaManager` -> `PhysicalMemoryManager` -> `MemoryBudgetTracker` -> `RetirementManager` -> `UnwindRegistry` | Existing M2/M3 leaf levels |
| **`5.60`** | **`InputService` / `AudioService` *(New M7)*** | Independent leaf `ContentionMutex` / lock-ordered SPSC ring (never calls back into `pz_exec`, `pz_kernel`, or `pz_graphics`) |

---

## 3. Priority 1A: PE32+ Static TLS Resolution Without TEB Tampering (`ADR-032`)

### 3.1 Empirical x86-64 Codegen Findings (`[VERIFIED]` on Host `cl.exe 19.42.34436.0`)
Disassembly of MSVC x64 `__declspec(thread)` binaries confirms:
1. Compiler codegen emits `mov rBase, qword ptr gs:[58h]`, `mov rIdx, dword ptr [rip + _tls_index]`, and `mov rBlock, qword ptr [rBase + rIdx*8]`, followed by `[rBlock + secrel32_offset]`.
2. Under `/O2`, the compiler freely schedules unrelated instructions between these loads, hoists `gs:[58h]` / `[rBase + rIdx*8]` out of loops into arbitrary GPRs, and emits **zero `.reloc` entries in `.text`** for RIP-relative `_tls_index` accesses. Heuristic binary rewriting of `.text` is therefore **architecturally unsound** and prohibited.
3. Simultaneously, directly reading or writing `gs:[58h]` (`TEB->ThreadLocalStoragePointer`) from runtime code is **strictly prohibited** (`ADR-016`, `ADR-020`) because `ntdll.dll` privately owns that array.
4. Furthermore, `SECREL` offsets emitted by `link.exe` are measured from the start VA of the `.tls` PE section, whereas `ntdll` copies `[StartAddressOfRawData, EndAddressOfRawData)` to offset `0` of the per-thread TLS block. In a malformed image where `.tls$` is merged mid-section into `.rdata` (such as M4's `payload_tls_static_rejected.dll`, where `.rdata` starts at `0x2000`, `StartAddressOfRawData` is `0x20F0`, `EndAddressOfRawData` is `0x20F8`, and `g_static_tls_var` has `SECREL = 0x100`), executing the module would read/write out-of-bounds memory at offset `0x100`.

### 3.2 OS-Sanctioned Host Static-TLS Donor Bank (`StaticTlsSlotBank`)
Project Zero resolves well-formed PE32+ static TLS cleanly using **100% documented C/Win32 mechanisms**:
1. **Build-Time Host Donor Targets (`pz_tls_donor_0` .. `pz_tls_donor_7`):**
   - CMake builds `8` tiny (`~4 KiB`) host support DLLs from a single clean C source (`src/exec/tls_donor/pz_tls_donor.c`) linked with standard MSVC CRT/linker `.tls` support (or explicit well-formed `.tls` section starting at offset `0`):
     - Contains `__declspec(thread) __declspec(align(64)) unsigned char g_pz_tls_slot_storage[65536];` (`64 KiB` capacity, `64 B` cache-line/AVX-512 alignment).
     - Exports `uint32_t pz_donor_get_tls_index(void)` (returning the compiler/linker `_tls_index` assigned by `ntdll.dll`) and `void* pz_donor_get_thread_block(void)` (returning `(void*)g_pz_tls_slot_storage` on the calling OS thread).
   - **Zero undocumented TEB/GS intrinsics (`__readgsqword`, `NtCurrentTeb`) exist anywhere in Project Zero.** The compiler and `ntdll.dll` own 100% of `gs:[58h]` indexing.
2. **Process-Lifetime Pinned Donor Handles (Zero `FreeLibrary` Races):**
   - `StaticTlsSlotBank` loads `pz_tls_donor_0.dll .. pz_tls_donor_7.dll` via `LoadLibraryExW` once on initialization and **pins their `HMODULE`s until process exit** (never calling `FreeLibrary` while threads may execute).
   - Each slot `s in [0, 8)` tracks `{ bool leased, uint64_t generation, uint32_t os_tls_index, FnGetBlock get_block }`. When a guest module unloads, its slot is returned to the bank with `++generation`, guaranteeing stale per-thread contents are deterministically re-initialized before any future module reusing slot `s` executes.
3. **Strict Well-Formed `.tls` Validation in `PeParser` & `ModuleLoader`:**
   - `PeTlsMetadata` (`include/pz/exec/pe_parser.hpp`) is extended with:
     - `std::uint32_t characteristics{0};`
     - `std::uint32_t alignment_bytes{16};` (decoded from `IMAGE_SCN_ALIGN_*` bits `[23:20]` of `Characteristics`, defaulting to `16` when `0`)
     - `std::uint64_t raw_template_bytes{0};`
     - `std::uint64_t total_tls_bytes{0};`
     - `bool well_formed_for_static_tls{false};`
     - `std::string_view tls_rejection_reason{};`
   - A PE32+ `IMAGE_DIRECTORY_ENTRY_TLS` is `well_formed_for_static_tls = true` **iff ALL of the following hold**:
     1. `StartAddressOfRawData <= EndAddressOfRawData`, and if `raw_template_bytes > 0` (or `total_tls_bytes > 0`), `StartAddressOfRawData - PreferredImageBase` **equals the exact `virtual_address` of a dedicated `.tls` section** (`std::strncmp(sec.name, ".tls", 4) == 0`, non-executable) and `total_tls_bytes <= max(sec.virtual_size, sec.raw_data_size)` and `total_tls_bytes <= 65536` (`64 KiB`). *(Note: if `StartAddressOfRawData == 0 && EndAddressOfRawData == 0 && SizeOfZeroFill == 0`, callback-only TLS directories with valid `AddressOfIndex` and `AddressOfCallBacks` are also permitted.)*
     2. `alignment_bytes <= 64` and power-of-two.
     3. `AddressOfIndex` maps inside a **writable, non-executable** section (`.data`/`.bss`, 4-byte in-bounds).
     4. If `AddressOfCallBacks != 0`: the null-terminated `uint64_t` VA array lies inside a readable section, contains `<= 64` entries, and every non-zero callback VA (adjusted relative to `PreferredImageBase`) targets an **executable** (`ExecuteRead`) section.
   - **Backward-Compatible Deterministic Rejection:** If `has_static_tls` is true and `well_formed_for_static_tls` is `false` (which includes `payload_tls_static_rejected.dll` where `.tls$` was merged at `+0xF0` inside `.rdata` and `pe_parser_and_fuzzer_tests` mutated `.text` directories!), `PeFeatureSupport::supported_for_execution` **remains `false`** and `ModuleLoader::load_module` **continues returning `ErrorCategory::UnsupportedFeature`**!
   - Furthermore, `ModuleLoadOptions` adds `bool allow_static_tls{true};`. If `allow_static_tls == false`, static-TLS modules are rejected with `UnsupportedFeature`; if all `8` donor slots are leased, `load_module` returns `ErrorCategory::OutOfMemory`.
4. **Per-Thread Initialization & `PIMAGE_TLS_CALLBACK` Lifecycle:**
   - During `ModuleLoader::load_module` Phase 1 staging (while `.data` is `ReadWrite`):
     - Lease donor slot `s` (`os_tls_index = K`, `gen = G`), snapshot the relocated `.tls` raw template bytes (`[StartAddressOfRawData, EndAddressOfRawData)`) into an immutable `std::vector<std::byte> tls_template` inside `LoadedModuleRecord`, snapshot relocated `PIMAGE_TLS_CALLBACK` VAs, and write `K` (`uint32_t`) to `base_ptr + index_rva`!
   - Immediately after `load_module` publishes the module (strictly **outside** `ModuleLoader::mutex_` while holding a `ModuleExecutionLease`):
     - Initialize the calling thread's donor block (`memcpy` template + `memset` zero-fill), mark FLS `thread_slot_gen[s] = G`, and invoke each `PIMAGE_TLS_CALLBACK(actual_host_base, DLL_PROCESS_ATTACH, nullptr)` in forward order via SEH-guarded invocation. If any callback faults, unload and return `ErrorCategory::InvalidState`.
   - On **every** `ExecutionEngine` entry (`invoke`, `invoke_abi_verified`, `invoke_seh_guarded`):
     - After `acquire_execution_lease(module)`, call `loader_.ensure_current_thread_tls(module)` (inline fast-path check: if `!module_has_static_tls` or `tls_fast_table[s] == G`, `0` locks, `< 2 ns`!).
     - On first touch by a secondary thread, copy template + zero-fill into `donor[s].get_thread_block()`, record `(module, s, G)` in the thread's `FlsAlloc` state, and invoke `PIMAGE_TLS_CALLBACK(actual_host_base, DLL_THREAD_ATTACH, nullptr)` in forward order outside all locks.
   - On `GuestThread` normal exit (`GuestThreadManager` wrapper, **before** releasing `ModuleExecutionLease`):
     - Call `loader_.notify_current_thread_exit()`, invoking `PIMAGE_TLS_CALLBACK(actual_host_base, DLL_THREAD_DETACH, nullptr)` in reverse attachment order under SEH guard.
   - On `ModuleLoader::unload_module(handle)`:
     - Before unmapping, if `active_execution_count == 0`, execute `PIMAGE_TLS_CALLBACK(actual_host_base, DLL_PROCESS_DETACH, nullptr)` in reverse order under SEH guard while VA remains pinned, then unregister `.pdata`, unmap VA, release physical backings, and release donor slot `s` (`++generation`).

---

## 4. Priority 1B: Compatibility Gap Audit & Extended System Services (`ADR-036`)

### 4.1 Programmatic Compatibility Gap Matrix (`include/pz/core/compatibility_matrix.hpp`)
Define `pz::core::CompatibilityDomain` (`CpuExecutionAndAbi`, `PeModuleLoader`, `MemoryAndCoherency`, `KernelAndThreading`, `StorageAndIo`, `GraphicsD3d12`, `SystemServices`), `CompatibilitySupportLevel` (`Supported`, `SupportedWithConstraints`, `DeterministicallyRejected`, `DeferredToFutureMilestone`), and `query_compatibility_matrix()` returning the complete table documented in `docs/architecture/compatibility-gaps.md`. Every `DeterministicallyRejected` and `DeferredToFutureMilestone` entry (`Class 7 Coherency`, `DXR M10`, `Mesh Shaders`, `CLR`, `W+X`, `Delay Imports`, `Ordinal Imports`, `Forwarded Exports`, `Malformed Static TLS`, `M:N Fibers`, `Read-Write Guest FS Escape`) must name the exact `ErrorCategory` returned and the unit test verifying rejection.

### 4.2 Extended System Services Library (`pz_services`)
Create static library target `pz_services` (`src/services/input_service.cpp`, `src/services/audio_service.cpp`) linked above `pz_core`:
1. **`InputService` (`include/pz/services/input_service.hpp`):**
   - Models up to `4` controller ports (`0..3`) with `GamepadSnapshot` (`uint64_t sequence`, `uint64_t timestamp_ns`, `bool connected`, `uint32_t buttons_mask`, `float left_trigger`, `float right_trigger`, `float thumb_lx`, `float thumb_ly`, `float thumb_rx`, `float thumb_ry` after configurable radial deadzone normalization) + `VibrationState` (`float low_freq_motor`, `float high_freq_motor`).
   - Supports two deterministic backends:
     - `InputBackendMode::SyntheticScripted` (default for deterministic CI/endurance workloads: accepts injected states or deterministic procedural camera/action curves).
     - `InputBackendMode::HostXInputDynamic` (dynamically probes `XInput1_4.dll` via `LoadLibraryExW` + `GetProcAddress`; falls back cleanly without failing if unavailable or zero controllers are plugged in).
2. **`AudioService` (`include/pz/services/audio_service.hpp`):**
   - Fixed `48,000 Hz`, `2`-channel interleaved `float32` frame pipeline (`kSampleRateHz = 48000`, `kChannels = 2`, configurable quantum `256` or `480` frames = `10 ms`).
   - Supports up to `32` concurrent virtual voices (`submit_voice_f32`), per-voice gain/pan, deterministic soft-clipping/clamping (`[-1.0f, +1.0f]`), bounded lock-ordered ring buffer (`O(1)` pre-allocated memory, zero hot-path heap allocations!), `mix_next_quantum(std::span<float> out_interleaved_stereo)` callable deterministically in tests/headless mode, and optional background host **WASAPI Shared-Mode** pull thread (`AudioBackendMode::NullDeterministic` vs. `AudioBackendMode::WasapiSharedOptional`, falling back cleanly to `NullDeterministic` when headless or when no audio endpoint is active).
   - Tracks `AudioServiceMetrics`: `quanta_mixed`, `frames_mixed`, `voice_submissions`, `buffer_underruns`, `buffer_overruns`, `peak_abs_sample`, `active_backend`.
3. **Guest Host-Import Integration (`pz_guest_imports`):**
   - Export clean C guest imports (`pz_guest_poll_gamepad`, `pz_guest_submit_audio_frames`) so `payload_m7_heavy_workload.dll` drives input and audio directly from guest x86-64 code.

---

## 5. Priority 2: Console Memory Pressure Profiles, `GpuResidencyManager`, Scale & Async PSOs (`ADR-033`–`ADR-035`)

### 5.1 Series S (`7.6 GB`) & Series X (`13.5 GB`) Profiles (`ADR-033`)
Extend `pz::memory::MemoryBudgetConfig` (`include/pz/memory/memory_budget.hpp`) while keeping existing `series_x_configurable()` / `series_s_configurable()` intact:
- `enum class ConsoleMemoryProfile : std::uint8_t { Custom = 0, SeriesS_7_6GB = 1, SeriesX_13_5GB = 2 };`
- `MemoryBudgetConfig::series_s_pressure_profile()` (`ConsoleMemoryProfile::SeriesS_7_6GB`):
  - `guest_physical_capacity = binary_gib(10)` (`10,737,418,240 B`),
  - `title_accessible_budget = decimal_gb_tenths(76)` (`7,600,000,000 B` = exact `7.6 GB` decimal = `7.078 GiB`),
  - Explicit documentation of `GB` (`10^9`) vs. `GiB` (`2^30`) per `ADR-011`.
- `MemoryBudgetConfig::series_x_pressure_profile()` (`ConsoleMemoryProfile::SeriesX_13_5GB`):
  - `guest_physical_capacity = binary_gib(16)` (`17,179,869,184 B`),
  - `title_accessible_budget = decimal_gb_tenths(135)` (`13,500,000,000 B` = exact `13.5 GB` decimal = `12.573 GiB`).

### 5.2 Multi-Heap `GpuMemoryManager` & `GpuResidencyManager` (`include/pz/graphics/gpu_residency.hpp`)
1. **Multi-Heap Placed Slab Growth (`GpuMemoryManager`):**
   - Upgrade `GpuMemoryManager` (`src/graphics/gpu_memory.cpp`) so placed allocations are backed by a pool of persistent `ID3D12Heap` slabs (`default_placed_heap_size_bytes`, e.g., `16 MiB`–`64 MiB`, up to `max_placed_heaps = 128` in `GpuMemoryConfig`), allocating additional slabs on demand within `MemoryBudgetTracker` limits rather than failing once slab `0` fills.
   - Expose heap-level residency primitives on `GpuMemoryManager`:
     - `core::Status make_heap_resident(GpuHeapId heap_id) noexcept;`
     - `core::Status evict_heap(GpuHeapId heap_id) noexcept;`
     - `bool is_heap_resident(GpuHeapId heap_id) const noexcept;`
     - `std::vector<GpuHeapId> active_placed_heaps() const;`
2. **`GpuResidencyManager` (`ADR-033`, Lock Level `0.71`):**
   - Manages active VRAM residency budget (`soft_residency_budget_bytes`, defaulting to `min(title_gpu_share, 0.85 * dxgi_local_budget)` or an explicit tight test/workload cap such as `128 MiB`–`512 MiB` to force continuous real `Evict`/`MakeResident` cycling safely on the host).
   - Priorities: `enum class ResidencyPriority : std::uint8_t { Low = 0, Normal = 1, High = 2, CriticalPinned = 3 };`
   - Per-heap tracking: `ResidencyState` (`Resident`, `Evicted`), `ResidencyPriority`, `last_touched_frame`, `std::array<std::uint64_t, 3> last_queue_epoch`, `active_resource_count`, `size_bytes`.
   - **API:**
     - `register_heap(GpuHeapId heap, std::uint64_t size_bytes, ResidencyPriority priority)` / `unregister_heap(GpuHeapId heap)`
     - `touch_heap(GpuHeapId heap, std::uint64_t frame_index)`
     - `record_queue_submission(std::span<const GpuHeapId> referenced_heaps, GpuQueueType queue, std::uint64_t signaled_epoch)`
     - `ensure_resident(std::span<const GpuHeapId> required_heaps, std::uint64_t frame_index)` -> makes any `Evicted` required heap resident via `ID3D12Device::MakeResident`, and if `resident_bytes > soft_residency_budget_bytes`, runs `trim_to_budget(frame_index)`!
     - `trim_to_budget(std::uint64_t frame_index)` -> selects lowest-priority, oldest-LRU `Resident` heaps where **ALL three GPU queues satisfy `completed_epoch(q) >= last_queue_epoch[q]`** and `priority != CriticalPinned` and `referenced_in_current_frame == false`, invoking `evict_heap()` and recording `eviction_count`, `bytes_evicted`, `evict_time_ns`, `make_resident_count`, `bytes_made_resident`, `make_resident_time_ns`!
   - **Zero In-Flight Eviction Invariant:** Attempting or testing eviction of a heap with `completed_epoch(q) < last_queue_epoch[q]` **must** skip that heap until its GPU fence completes — never causing a GPU page fault or TDR!

### 5.3 High-Scale Multi-Thread Recording & Mixed Graphics + Async Compute (`ADR-034`)
1. **Thread-Affine / Sharded `CommandContextPool` (`include/pz/graphics/command_submission.hpp`):**
   - Add `core::Status prewarm_contexts(GpuQueueType queue_type, std::uint32_t count) noexcept;` so worker threads never suffer cold `700 µs` `CreateCommandAllocator` spikes on frame 1 (applying M6 Section 5's measured root-cause proof).
   - Add `core::Result<CommandSubmissionTicket> submit_batch_and_recycle(std::span<CommandContextLease> leases, GpuQueueContext& queue, std::span<const memory::FenceDependency> extra_deps = {}) noexcept;` closing `N` parallel-recorded command lists and submitting them in deterministic array order in a **single** `ID3D12CommandQueue::ExecuteCommandLists(N, ...)` + single fence `Signal`!
2. **Parallel Guest Command Chunk Recording (`guest_command_stream.{hpp,cpp}`):**
   - Support validating and lowering `ValidatedCommandStream` slices across `1..8` worker threads (`lower_stream_parallel` or chunked lowering into `N` `CommandContextLease`s) for `2,048–4,096+` draw workloads.
3. **Concurrent Async Compute + Graphics Synchronization:**
   - Exercise concurrent `ComputeQueue` simulation (`m7_async_particle_sim_cs.hlsl`: updating thousands of procedural instance transforms/velocities in UAV buffers) synchronized to `DirectQueue` culling/rendering via GPU-side `direct_queue.wait_for_queue(compute_queue, compute_epoch)` (**zero CPU blocking wait** between queues!).

### 5.4 Controlled PSO Cache Misses & Async Compilation Telemetry (`ADR-035`)
Extend `PipelineCache` (`include/pz/graphics/pipeline_cache.hpp`):
- Add `core::Result<std::uint64_t> compile_compute_async(const ComputePipelineDesc& desc) noexcept;` alongside `compile_graphics_async`.
- Extend `PipelineCacheMetrics` with:
  - `std::uint64_t async_jobs_pending{0};`
  - `std::uint64_t fallback_substitutions{0};` (incremented via `record_fallback_substitution()` whenever a caller renders with a fallback PSO while `poll_async_compile` returns `Pending`)
  - `std::uint64_t compile_p50_ns{0};`, `std::uint64_t compile_p95_ns{0};`, `std::uint64_t compile_p99_ns{0};`, `std::uint64_t compile_max_ns{0};` (computed from a bounded compile-duration sample ring).

### 5.5 Extended Frame Telemetry (`include/pz/graphics/frame_telemetry.hpp`)
Extend `FrameTelemetrySample` backward-compatibly (all M6 fields preserved with defaults) with M7 counters:
- `std::uint64_t sync_stall_ns{0};` (CPU wait stalls excluding intentional frame-rate cap sleep)
- `std::uint64_t residency_make_resident_ns{0};`, `std::uint64_t residency_evict_ns{0};`
- `std::uint32_t residency_make_resident_ops{0};`, `std::uint32_t residency_evict_ops{0};`
- `std::uint64_t resident_heap_bytes{0};`, `std::uint64_t evicted_heap_bytes{0};`
- `std::uint32_t async_pso_pending{0};`, `std::uint32_t fallback_pso_draws{0};`
- `std::uint32_t parallel_command_lists{1};`
- `std::uint32_t audio_quanta_mixed{0};`, `std::uint32_t audio_underruns{0};`

---

## 6. Worker File Ownership & Verification Gates

To guarantee **zero merge conflicts** and **strict isolation from the GitHub presentation agent**, file ownership is partitioned strictly as follows:

| Worker | Model | Exclusive File Ownership |
| :--- | :--- | :--- |

### Exit Criteria
1. Zero warnings (`/W4 /WX`) and `100%` passing CTest + 5× stress repeats across `msvc-debug`, `msvc-release`, `msvc-relwithdebinfo`, and `msvc-asan` for **all M1–M7 test suites** (`0` M1–M6 test regressions).
2. `0` D3D12 Debug Layer / GBV errors and `0` live D3D12/DXGI/OS handle or memory leaks.
3. Verified well-formed PE32+ static TLS execution (`__declspec(thread)` + `alignas(64)` SIMD + `PIMAGE_TLS_CALLBACK` + multi-thread `GuestThread` isolation + relocation) with zero `gs:[58h]` TEB writes in Project Zero, alongside deterministic rejection of malformed static TLS (`payload_tls_static_rejected.dll`).
4. Measured Release benchmarks (`pz_m7_benchmarks`) documenting Series S (`7.6 GB`) & Series X (`13.5 GB`) pressure profiles, `4,096`-resource/descriptor/draw scaling (`1T` vs `4T`), active `Evict`/`MakeResident` residency paging, `64-PSO` async miss storm protection, and mixed Async Compute + Graphics + Audio/Input P50/P95/P99/P99.9 distributions.
5. Wave 2 sustained **`>= 15-minute` (`>= 900 s`)** heavy hardware endurance run (`pz_m7_heavy_workload_app.exe`) verified by independent verification with flat memory/VRAM residency envelope and `0` substantive defects.
