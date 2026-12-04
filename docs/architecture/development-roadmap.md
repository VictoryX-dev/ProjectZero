# Project Zero — Phased Development Roadmap & Risk Prevention Matrix

> **Current Phase:** **Milestone 6 — Graphics Execution, Presentation & Frame Pacing** *(Baselines `v0.1.0-foundation-zero`, `v0.2.0-memory-core`, `v0.3.0-native-execution`, `v0.4.0-kernel-compatibility`, and `v0.5.0-graphics-foundation` locked and verified)*
> **Status Notice:** Project Zero is at Milestone 6 (*Graphics Execution, Presentation & Frame Pacing*). It extends `pz_graphics` with a 3-layer original synthetic guest command stream, `PipelineCache` (`ID3D12PipelineLibrary1` + async PSO compilation), validated `ExecuteIndirect`, per-mip `SubresourceStateTracker`, 10-state bounded `AssetStreamer`, windowed flip-model `SwapchainPresenter`, waitable `FramePacer`, 13-stage `FrameTelemetry`, and a sustained 3D synthetic scene application (`ADR-027`–`ADR-031`). **Production DXR is explicitly deferred to Milestone 10 (`ADR-027`). `ADR-012`/`ADR-024` Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains explicitly open/unsupported. Native execution is NOT a security sandbox, synthetic scene FPS is NOT retail Xbox game FPS, and Project Zero does NOT yet execute retail/commercial Xbox software.**

---

## 1. Phased Milestone Plan

### Milestone 1: Foundation Zero *(Completed — Tag `v0.1.0-foundation-zero`)*
- **Scope:**
  - Complete architectural blueprints (`docs/architecture/*.md`) and ADR log (`decisions.md`).
  - Core runtime library (`pz_core`): typed addresses/sizes/IDs, `std::expected` error handling preserving `GetLastError()`, overflow-safe math/alignment, RAII scope/resource helpers, `CPUID`+`_xgetbv(0)` feature probing, honest tri-state Windows capability probing, overflow-free QPC `MonotonicClock`, strict `ConfigStore`/`RuntimeConfig`, and lock-free-fast-path `DiagnosticsSystem`.
  - Host virtual memory primitives (`pz_platform_vm`): `VirtualReservation` (`VirtualAlloc2`/`VirtualAlloc`, `VirtualFree`, `VirtualProtect`, `VirtualQuery`) enforcing `64 KiB` vs. `4 KiB` invariants.
  - Offline-capable CMake/Ninja build, GoogleTest unit/stress suite (21/21 passing), and hardware-measured microbenchmarks.

### Milestone 2: Guest VA & Physical Aperture Manager *(Completed — Tag `v0.2.0-memory-core`)*
- **Scope:**
  - `GuestVaManager`: immutable `DirectIdentity` vs. `ApertureRebased` addressing (`ADR-008`), cache-line-aligned partitioned sorted flat-range VMA (`ADR-009`), placeholder splitting/coalescing (`MEM_RESERVE_PLACEHOLDER`), physical aliasing (`MapViewOfFile3`), partial unmapping with transactional rollback (`FaultInjectingOsMemoryProvider`).
  - `MemoryBudgetTracker` (`ADR-011`): 8-category accounting, `GiB` vs. `GB` distinction, configurable title-accessible budgets (console OS partition `[UNKNOWN]`), zero double-charging of aliases.
  - `PersistentBackingArena`: segregated size classes, lazy chunk commit, bounded thread-local caches, fragmentation metrics, and `ContentionMutex` instrumentation.
  - `RetirementManager`: multi-domain (`Cpu`, `GraphicsQueue`, `ComputeQueue`, `CopyQueue`) out-of-order retirement invoking `reclaim_fn` strictly outside locks (`ADR-010`).
  - `CoherencyTracker` + `probe_host_write_tracking_capabilities()` (`ADR-012`, gate **OPEN**): 9-dimension CPU-side coherency model and empirical write-detection evaluation (`MEM_WRITE_WATCH` vs. scoped ASan-safe `VEH` vs. Word/AVX2 dirty scan).
  - Verified 38/38 CTest + 190/190 stress-repeat PASS across Debug/Release/RelWithDebInfo/ASan and 1–32T hardware benchmarks.

### Milestone 3: PE/Module Loader & Native x86-64 Execution / ABI *(Completed — Tag `v0.3.0-native-execution`)*
- **Scope:**
  - Surgical Section 10 `pz_memory` hardening: fail-closed `VaSegmentState::Poisoned`, `VaPinGuard` pinning, `PhysicalBackingDesc::enforce_wx` cross-alias W^X enforcement, `4 KiB` placeholder view granularity, and `SECTION_MAP_EXECUTE` (`0x08`) fix.
  - Subsystem 1 (`pz_exec`): standalone bounds-checked PE32+ AMD64 parser (`PeParser`) + 10,000-seed fuzzer, deny-by-default `HostImportRegistry`, `DirectIdentity`-only W^X `ModuleLoader`, `UnwindRegistry`, FLS-backed `ExecutionContext` & `GuestTlsManager`, MASM64 Win64 ABI verifier (`win64_abi_verify.asm`), POD-only `seh_guard`, and `security_policy`.
  - Verified 53/53 CTest + 265/265 5× stress PASS across Debug/Release/RelWithDebInfo/ASan (1,272/1,272 total executions) with zero M2 benchmark regression.

### Milestone 4: Kernel Synchronization, Threading, & Storage I/O *(Completed — Tag `v0.4.0-kernel-compatibility`)*
- **Scope:**
  - Subsystem 6 (`pz_kernel`): intrusive ref-counted `KernelObject`/`WaitableObject`, 32-shard non-wrapping `GuestHandleTable`, `CancellationSource`/`CancellationToken`, `KernelEvent`/`KernelMutex`/`KernelSemaphore`, atomic two-phase ascending-`object_id` `WaitService`, `AddressWaitService` (`VaPinGuard`), 1:1 managed `GuestThreadManager` (`StrandedOnShutdown` without `TerminateThread`; Section 7 `gs:[58h]` static TLS blocker verified), per-handle high-res `KernelTimer`, contiguous-watermark `CpuCompletionTimeline`, post-open read-only `SandboxedFileSystem`, 5-state Overlapped + IOCP `AsyncIoEngine`, and deterministic multi-phase `KernelRuntime`.
  - Verified 68/68 CTest + 340/340 5× stress PASS across Debug/Release/RelWithDebInfo/ASan (1,632/1,632 executions) + 1–32T & OS-cached/unbuffered NVMe benchmarks.

### Milestone 5: D3D12 Command, Resource, Descriptor & Coherency Engine *(Completed — Tag `v0.5.0-graphics-foundation`)*
- **Scope:**
  - `D3d12DeviceContext`: vendor-neutral DXGI adapter enumeration, feature/SM/ReBAR/SDK-10.0.22621-safe `OPTIONS16`/`GPU_UPLOAD` dynamic probing, Debug Layer + GBV + DRED (`ID3D12DeviceRemovedExtendedDataSettings1`), `ID3D12InfoQueue` error counting, and live object leak summary.
  - `GpuMemoryManager`: live `IDXGIAdapter3::QueryVideoMemoryInfo` budgets, persistent `DEFAULT` `64 KiB` placed suballocator, fenced `UPLOAD` submission ring, `READBACK` buffers, capability-gated `GPU_UPLOAD`, placed resource aliasing, and multi-queue `RetirementManager` reclamation.
  - `GpuCoherencyManager` (`ADR-024`): closes `ADR-012` for 6 verified production classes (`ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff`, `ScopedEpochPageTrap`, `DirectGpuUploadHeap`) with immutable `UPLOAD` ring snapshot isolation, and deterministically rejects Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`).
  - `GpuQueueContext` × 3 (`Direct`/`Compute`/`Copy`, `Direct < Compute < Copy` ordering, `UINT64_MAX` device-loss guard, GPU-side `Wait`, pooled-event CPU wait, `GpuTimestampProfiler`), `DescriptorSystem` (40-bit CPU staging + persistent bindless + fence-gated transient ring), `CommandContextPool` + `DirectD3d12CommandRecorder` + optional `LinearCommandIrRecorder`, and `GraphicsRuntime`.
  - Verified 78/78 CTest + 1,872/1,872 5× stress PASS across Debug/Release/RelWithDebInfo/ASan (`0` `ID3D12InfoQueue` errors under Debug Layer + GBV, `0` leaked live D3D12 objects) and RX 9070 XT Release benchmarks vs. minimal raw D3D12 baseline.

### Milestone 6: Graphics Execution, Streaming, Presentation & Frame Pacing *(Current — `ADR-027`–`ADR-031`)*
- **Scope:**
  - **3-Layer Synthetic Guest Command Stream (`ADR-027`):** Original Project Zero synthetic `GuestCommandPacket` -> `ValidatedCommandStream` -> `DirectD3d12CommandRecorder` / opt-in `LinearCommandIrRecorder` (with opt-in conservative redundant/adjacent barrier coalescing verified bit-equivalent to Direct lowering).
  - **Deterministic `PipelineCache` & Validated `ExecuteIndirect` (`ADR-028`):** Canonical 128-bit `PipelineCacheKey`, concurrent `ContentionSharedMutex` lookup, async worker PSO compilation (`compile_graphics_async`), validated disk cache envelope (`ID3D12PipelineLibrary1` / blob fallback with strict version/adapter/driver/FNV-1a64 CRC rejection), and full `ExecuteIndirect` (`Draw`, `DrawIndexed`, `Dispatch`, root constants, buffer views) validation.
  - **Per-Mip `SubresourceStateTracker` & 10-State `AssetStreamer` (`ADR-029`):** Per-`(mip, slice, plane)` barrier tracking plus bounded async streaming (`Requested` -> `Reading` -> `CpuDataAvailable` -> `UploadPending` -> `GpuTransferSubmitted` -> `GpuResourceAvailable` -> `DescriptorPublished` -> `Retiring` -> `Reclaimed` + `FailedOrCanceled`) returning fallback checkerboard SRV strictly until `DescriptorPublished`.
  - **Windowed Flip-Model `SwapchainPresenter`, Waitable `FramePacer` & 13-Stage `FrameTelemetry` (`ADR-030`, `ADR-031`):** `DXGI_SWAP_EFFECT_FLIP_DISCARD`, safe `ResizeBuffers`, `GetFrameLatencyWaitableObject`, `1–3` FiF & `Uncapped/30/60/120` FPS targets, separate `Loading`/`Warmup`/`SteadyState` windows with exact `1%`/`0.1%` low FPS (percentile & mean-of-slowest), PIX/ETW/Tracy-seam telemetry, WIC lossless PNG screenshot capture, 3D synthetic scene application with 10-metric HUD overlay, 720p–4K benchmarks vs. minimal native D3D12 reference, Section 14 6-part allocation breakdown, and `>= 30-minute` (`1,815s`) continuous rendering + streaming endurance validation.
- **Exit Criteria:** Zero-warning Debug/Release/RelWithDebInfo/ASan builds across all M1–M6 targets (`0` GBV errors, `0` leaked live objects), bit-exact Direct vs. IR equivalence, verified PNG screenshots in `docs/screenshots/`, authentic 720p–4K RX 9070 XT benchmarks vs. native D3D12 reference, verified `>= 30-minute` endurance run with zero unbounded memory/VRAM/handle growth, and independent two-wave verification sign-off.

### Milestones 7–9: Audio/Input, Shader/ABI Translation Foundations & Extended System Services *(Planned)*
- **Scope:** Audio output & mixing pipelines, controller/HID input, shader/pipeline intermediate translation research, save/storage container services, and broader compatibility runtime infrastructure built cleanly atop locked M1–M6 foundations.

### Milestone 10: Integrated Hardware Raytracing (DXR) & Advanced GPU Features *(Deferred from M6 per `ADR-027`)*
- **Scope:**
  - Integrated DXR 1.0/1.1 support (`ID3D12Device5`), BLAS/TLAS build/refit dependency tracking in `LinearCommandIrRecorder` / `SubresourceStateTracker`, 256-byte aligned epoch-managed scratch arenas, and SBT epoch retirement (extensible enum seams such as `PipelineKind::RaytracingUnsupportedInM6` are reserved in Milestone 6).
- **Exit Criteria:** Clean DXR validation under D3D12 Debug Layer/GBV, zero scratch aliasing or UAV barrier hazards, and graceful fallback on non-DXR adapters.

---

## 2. Prevention Matrix: 14 Historical Runtime Failure Modes

Every major failure mode observed in historical console-to-PC compatibility runtimes is mapped below to its owning subsystem(s), preventative milestone, and architectural safeguard:

| # | Historical Runtime Failure Mode | Root Cause | Owning Subsystem(s) | Preventative Milestone | Project Zero Safeguard |
| :-: | :--- | :--- | :--- | :--- | :--- |
| **1** | **Guest-to-Host VA Collision & Granularity Mismatch** | Assuming 4 KiB reservation granularity or colliding with host DLLs/heaps. | Subsystem 2 | **M1 (Foundation Zero)** & M2 | `VirtualReservation` enforces `64 KiB` reserve vs. `4 KiB` page alignment and `VirtualAlloc2` `MEM_ADDRESS_REQUIREMENTS` bounded ranges. |
| **2** | **`VirtualProtect` Page-Fault Coherency Storms** | Using `PAGE_READONLY` + VEH write traps to emulate console UMA, triggering kernel TLB shootdowns. | Subsystem 4 | **M2** | Explicit ownership states (`CpuAuthoritative`, `GpuAuthoritative`, `SharedUploadOrReBar`, `ImmutableShared`) with explicit promotion/upload; blanket page-fault trapping banned (`ADR-002`). |
| **3** | **High-Frequency Page Remapping & Aliasing Thrash** | Calling `VirtualFree`/`MapViewOfFile` per draw/frame to emulate physical aliasing. | Subsystems 2, 3, 4 | **M2** & M5 | Persistent placeholder ranges, D3D12 placed resources in persistent heaps, and explicit aliasing barriers instead of OS VAD churn. |
| **4** | **Global Mutex Contention Across Worker & Render Threads** | Coarse global locks around VM tables, handles, or descriptors serializing multi-core titles. | Subsystems 2, 4, 8, 11 | **M1** (diagnostics) & **M2–M5** | Sharded cache-line-padded tables, thread-local staging arenas, immutable published tables, and lock-free `should_log()` fast path (`ADR-004`). |
| **5** | **Speculative Lock-Free Data Races & ABA Corruption** | Ad-hoc CAS loops or relaxed atomics without formal memory-ordering proofs. | All Subsystems | **M1** (policy) & all subsequent | Speculative lock-free code prohibited by `ADR-004`; requires benchmark proof + written acquire/release proof + independent verification. |
| **6** | **Premature CPU/GPU Resource Destruction (GPU Use-After-Free)** | Freeing buffers, textures, or command allocators while still referenced by in-flight GPU work. | Subsystems 5, 10 | **M2** & **M5** | Monotonic 64-bit timeline fence epochs; resources reclaimed strictly when `completed_epoch >= retirement_epoch`. |
| **7** | **Descriptor Heap Exhaustion & Bindless Publication Races** | Overwriting shader-visible descriptors in place or stalling on descriptor heap resets. | Subsystems 5, 8 | **M5** | Separated CPU staging heaps and epoch-versioned shader-visible ring/table publication; slots recycled only after fence completion. |
| **8** | **Redundant / Missing Resource Barriers & Subresource State Drift** | Emitting unbatched per-draw barriers or missing UAV/aliasing transitions causing GPU TDRs. | Subsystems 7, 10 | **M5 & M6** | Per-`(mip, slice, plane)` `SubresourceStateTracker`, opt-in conservative IR barrier coalescing verified bit-equivalent to Direct lowering, and D3D12 Debug Layer/GBV CI gate (`ADR-027`, `ADR-029`). |
| **9** | **Command Queue Submission Overhead & Micro-Batch Starvation** | Submitting tiny `ExecuteCommandLists` batches or synchronous CPU-GPU stalls on hot paths. | Subsystem 9 | **M5 & M6** | Dedicated queue batching layer, compute-driven `ExecuteIndirect` batching, and zero per-frame `wait_for_gpu_idle()` (`ADR-028`, `ADR-030`). |
| **10** | **ABI, Calling Convention, TEB/GS-Segment, & SEH Unwind Divergence** | Subtle Win64 ABI, TLS, or unwind-table mismatches causing silent stack corruption or crashes. | Subsystem 1 | **M3** | Explicit PE/COFF loader, isolated FLS-backed `GuestTlsManager` (zero TEB tampering; PE static TLS rejected per `ADR-016`), `RtlAddFunctionTable` registration, MASM64 Win64 ABI canary verifier, and synthetic x86-64 ABI compliance tests. |
| **11** | **Kernel Synchronization & Wait Semantics Drift** | Incorrect event/semaphore/mutex wake semantics or timer drift causing deadlocks or spin burn. | Subsystems 6, 10, 11 | **M1** (`MonotonicClock`) & **M4** | Overflow-free QPC `MonotonicClock`, faithful Win32 sync translation preserving `GetLastError()`, and repeated multi-threaded stress tests. |
| **12** | **Frame-Pacing Jitter & Presentation Queue Desynchronization** | Unbounded CPU-ahead-of-GPU queueing or non-deterministic present timing causing p99 stutter. | Subsystems 9, 11 | **M6** | Flip-model `SwapchainPresenter` (`GetFrameLatencyWaitableObject`), waitable `FramePacer` (`1–3` FiF, high-res timer, zero busy-spin), async `PipelineCache`/`AssetStreamer`, and 13-stage `FrameTelemetry` (`ADR-028`–`ADR-031`). |
| **13** | **VRAM Oversubscription & PCIe/ReBAR Residency Thrashing** | Treating discrete PC VRAM + DDR5 RAM like unified GDDR6, causing silent WDDM PCIe paging. | Subsystems 3, 4 | **M2, M5 & M6** | Explicit memory domains, live `DXGI_QUERY_VIDEO_MEMORY_INFO` budget tracking, ReBAR capability gating, bounded `AssetStreamer` staging pool, and verified `>= 30-min` sustained streaming/eviction endurance (`ADR-029`). |
| **14** | **DXR Acceleration Structure (BLAS/TLAS) Sync & Scratch Hazards** | Missing UAV barriers, overlapping scratch buffers, or stale instance/SBT buffers during raytracing. | Subsystems 5, 7, 10 | **M10** *(Deferred per `ADR-027`)* | Command IR BLAS/TLAS dependency pass, 256-byte aligned epoch-managed scratch arenas, and epoch-retired SBT/instance buffers (extensible enum seams preserved in M6). |
