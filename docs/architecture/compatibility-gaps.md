# Project Zero — Runtime Compatibility Matrix & Gap Audit (`ADR-036`)

> **Authority:** Milestone 7 (`v0.7.0`) — Mirrors `pz::core::query_compatibility_matrix()` (`include/pz/core/compatibility_matrix.hpp`, `src/core/compatibility_matrix.cpp`) 1:1.  
> **Scope Notice (`ADR-007`):** Project Zero is a clean-room Windows x86-64 compatibility runtime validated exclusively on original synthetic workloads. Every unsupported or deferred feature fails deterministically with a documented `pz::core::ErrorCategory` — zero silent no-op stubs.

---

## 1. CPU Execution & Win64 ABI (`CpuExecutionAndAbi`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `exec.win64_native_abi` | Native x86-64 Win64 ABI (`DirectIdentity`, `XMM6–15`, `MXCSR`, stack align) | `Supported` | `None` | Direct native x86-64 execution with ABI verifier trampoline and 16-byte stack alignment. | `pz_exec_tests: Win64AbiTest.*` |
| `exec.seh_unwind_pdata` | PE32+ `.pdata` / `UNWIND_INFO` & SEH Fault Containment | `Supported` | `None` | `RtlAddFunctionTable` registration with bounded `UNWIND_INFO` validation and SEH guard. | `pz_exec_tests: UnwindAndSehTest.*` |
| `exec.static_tls_well_formed` | PE32+ Static TLS (`__declspec(thread)` + `PIMAGE_TLS_CALLBACK`) | `SupportedWithConstraints` | `UnsupportedFeature` | OS-sanctioned 8-slot host donor bank (`<= 64 KiB`, `<= 64 B` alignment, dedicated non-exec `.tls` section). Zero `gs:[58h]`/`TEB` writes or `.text` patching (`ADR-032`). Returns `OutOfMemory` when all 8 slots are leased. | `pz_m7_tests: StaticTlsAndCompatTest.*` |
| `exec.static_tls_malformed_or_merged` | Malformed / Mid-Section Merged `.tls` or Oversized (`> 64 KiB`) Static TLS | `DeterministicallyRejected` | `UnsupportedFeature` | Deterministically rejected to prevent `SECREL` out-of-bounds corruption (`ADR-032`). | `pz_kernel_tests: ThreadAndTlsTest.StaticTlsPayloadDeterministicallyRejected` |

---

## 2. PE32+ Module Loader (`PeModuleLoader`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `pe.wx_sections` | Writable + Executable (`W+X`) PE Sections | `DeterministicallyRejected` | `UnsupportedFeature` | Strict `W^X` enforcement (`ADR-014`). | `pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically` |
| `pe.clr_managed` | CLR / `.NET` Managed PE Images | `DeterministicallyRejected` | `UnsupportedFeature` | Only native unmanaged AMD64 PE32+ modules are supported. | `pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically` |
| `pe.delay_imports` | PE Delay-Load Import Directory | `DeterministicallyRejected` | `UnsupportedFeature` | All imports must be eagerly bound through deny-by-default `HostImportRegistry`. | `pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically` |
| `pe.ordinal_imports` | PE Ordinal-Based Imports | `DeterministicallyRejected` | `UnsupportedFeature` | Imports must resolve explicitly by symbol name. | `pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically` |
| `pe.forwarded_exports` | PE Forwarded Exports | `DeterministicallyRejected` | `UnsupportedFeature` | Export targets must resolve directly inside the loaded module image. | `pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically` |
| `pe.relocations_dir64` | PE32+ `DIR64` Base Relocations | `Supported` | `None` | Supports `ABSOLUTE` and `DIR64`; rejects `RELOCS_STRIPPED` when relocated. | `pz_exec_tests: ModuleLoaderTest.*` |

---

## 3. Memory & CPU/GPU Coherency (`MemoryAndCoherency`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `mem.guest_va_and_aliasing` | Guest VA Placeholders & Multi-View `MapViewOfFile3` Aliasing | `Supported` | `None` | `DirectIdentity` and `ApertureRebased` modes with `VirtualAlloc2` placeholders and section aliasing. | `pz_memory_tests: GuestVaAndAliasTest.*` |
| `mem.console_pressure_profiles` | Series S (`7.6 GB`) & Series X (`13.5 GB`) Guest Budget Pressure Profiles | `Supported` | `OutOfMemory` | Explicit decimal `GB` (`10^9`) vs. binary `GiB` (`2^30`) enforcement (`ADR-011`, `ADR-033`). | `pz_m7_tests: ResidencyAndBudgetTest.*` |
| `mem.coherency_6_verified_classes` | `ADR-012` Verified 6-Class CPU/GPU Coherency Engine | `Supported` | `None` | `ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff` (`<= 64 KiB` AVX2), `ScopedEpochPageTrap` (VEH), `DirectGpuUploadHeap` (capability-gated). | `pz_graphics_tests: CoherencyTest.*` |
| `mem.coherency_class7_unsync_aliased` | Unsynchronized Concurrent CPU+GPU Aliased VRAM (`ADR-012` Class 7) | `DeterministicallyRejected` | `UnsupportedFeature` | Hardware-bounded on discrete PCIe GPUs: `ID3D12Heap` cannot back Win32 `CreateFileMapping2` CPU views (`ADR-024`). | `pz_graphics_tests: CoherencyTest.WorkloadH_SixVerifiedClassesAndClass7Rejection` |

---

## 4. Kernel, Threading & Storage I/O (`KernelAndThreading`, `StorageAndIo`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `kernel.handle_table_nonwrapping` | 32-Shard 40-Bit Generation Non-Wrapping `GuestHandleTable` | `Supported` | `OutOfMemory` | Permanent slot retirement at generation cap; zero wraparound (`ADR-018`). | `pz_kernel_tests: HandleTableTest.*` |
| `kernel.sync_and_wait_all` | Kernel Event/Mutex/Semaphore, Atomic Non-Destructive `wait_all`, `WaitOnAddress` | `Supported` | `None` | Ascending `object_id` lock order, auto-reset signal preservation, cooperative cancellation. | `pz_kernel_tests: SyncPrimitivesTest.*` |
| `kernel.guest_threads_1to1` | 1:1 OS-Backed Guest Threads with Cooperative Cancellation & `StrandedOnShutdown` | `SupportedWithConstraints` | `InvalidState` | Never calls `TerminateThread`; non-cooperative threads strand safely with pinned `ModuleExecutionLease` (`ADR-020`). | `pz_kernel_tests: KernelRuntimeTest.NonCooperativeThreadStrandedOnShutdownInChildProcess` |
| `kernel.mn_user_fibers` | M:N User-Mode Cooperative Fiber Scheduler | `DeferredToFutureMilestone` | `UnsupportedFeature` | Not implemented; 1:1 OS threads preserve native SEH/TLS compatibility. | `pz_m7_tests: StaticTlsAndCompatTest.CompatibilityMatrixCoversAllRejections` |
| `io.sandboxed_readonly_iocp` | Sandboxed Read-Only Filesystem & Win32 IOCP Async I/O | `Supported` | `PermissionDenied` | Post-open `GetFinalPathNameByHandleW` containment; 5-state IOCP request ownership. | `pz_kernel_tests: AsyncIoTest.*` |
| `io.guest_fs_escape_or_write` | Guest Path Traversal, UNC/Absolute Escape, or Unsandboxed Writes | `DeterministicallyRejected` | `PermissionDenied` | Strictly blocked by `SandboxedFileSystem` canonical containment. | `pz_kernel_tests: FilesystemTest.RejectsTraversalAbsoluteUncAndDirectory` |

---

## 5. Direct3D 12 Graphics & Extended System Services (`GraphicsD3d12`, `SystemServices`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `gfx.d3d12_multi_queue_sync` | D3D12 Direct + Async Compute + Copy Queues & Parallel Command Batching | `Supported` | `None` | GPU-side cross-queue waits, `UINT64_MAX` device-loss guard, batch `ExecuteCommandLists` (`ADR-034`). | `pz_m7_tests: ScaleComputePsoTest.*` |
| `gfx.gpu_residency_lru` | Multi-Heap Placed Allocator & Fence-Safe LRU `GpuResidencyManager` | `Supported` | `OutOfMemory` | Priority-aware `Evict`/`MakeResident` paging; never evicts in-flight or `CriticalPinned` heaps (`ADR-033`). | `pz_m7_tests: ResidencyAndBudgetTest.*` |
| `gfx.pipeline_cache_async` | 128-Bit `PipelineCache`, `ID3D12PipelineLibrary1` & Async Graphics/Compute PSOs | `Supported` | `ConfigError` | Strict vendor/device/driver/FNV-1a64 envelope validation + non-blocking fallback PSO substitution (`ADR-028`, `ADR-035`). | `pz_m7_tests: ScaleComputePsoTest.*` |
| `gfx.execute_indirect` | Validated `ExecuteIndirect` (`Draw`, `DrawIndexed`, `Dispatch`, Root Constants/Views) | `Supported` | `InvalidArgument` | Validates stride, 4-byte alignment, ordering, root-sig match, bounds/non-overlap, `UAV -> INDIRECT_ARGUMENT`. | `pz_m6_tests: M6ExecuteIndirectTest.*` |
| `gfx.asset_streamer_10state` | 10-State Bounded Async `AssetStreamer` with Fallback SRV | `Supported` | `None` | Never exposes SRV before `Copy -> Direct` visibility completes (`ADR-029`). | `pz_m6_tests: M6AssetStreamerTest.*` |
| `gfx.dxgi_flip_swapchain_pacer` | Windowed Flip-Model DXGI Swapchain & Waitable `FramePacer` | `Supported` | `None` | Flip-discard, capability-gated tearing, waitable latency object, zero busy-spin (`ADR-030`). | `pz_m6_tests: M6SwapchainAndPacerTest.*` |
| `gfx.dxr_raytracing` | Hardware Raytracing (DXR `BLAS`/`TLAS`/`DispatchRays`) | `DeferredToFutureMilestone` | `UnsupportedFeature` | Explicitly deferred to **Milestone 10** (`ADR-027`); enum seams return `UnsupportedFeature`. | `pz_m6_tests: M6PipelineAndCommandStreamTest.RejectsDxrSeamDeterministically` |
| `gfx.mesh_amplification_shaders` | Mesh & Amplification Shader Pipelines (`AS`/`MS`) | `DeferredToFutureMilestone` | `UnsupportedFeature` | Deferred to future graphics expansion milestone. | `pz_m7_tests: StaticTlsAndCompatTest.CompatibilityMatrixCoversAllRejections` |
| `gfx.enhanced_barriers` | D3D12 Enhanced Barriers (`ID3D12GraphicsCommandList7`) | `DeferredToFutureMilestone` | `UnsupportedFeature` | Bounded by Windows SDK `10.0.22621.0` headers; legacy D3D12 barriers are the verified baseline. | `pz_m6_tests: M6SubresourceStateTest.*` |
| `services.input_gamepad` | 4-Port `InputService` (`SyntheticScripted` & Dynamic `XInput1_4`) | `Supported` | `None` | Radial deadzone normalization, vibration state, zero hot-path allocations (`ADR-036`). | `pz_m7_tests: ServicesAndPacingTest.*` |
| `services.audio_48khz_mixer` | `48 kHz` Stereo 32-Voice `AudioService` (`NullDeterministic` & Optional WASAPI Shared) | `Supported` | `None` | Bounded lock-ordered ring mixer, `[-1, +1]` clamp, clean headless fallback (`ADR-036`). | `pz_m7_tests: ServicesAndPacingTest.*` |
