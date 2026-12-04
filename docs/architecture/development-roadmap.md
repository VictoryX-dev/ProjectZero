# Project Zero — Phased Development Roadmap & Risk Prevention Matrix

> **Current Phase:** **Milestone 4 — Kernel Compatibility & Asynchronous I/O** *(Baselines `v0.1.0-foundation-zero`, `v0.2.0-memory-core`, and `v0.3.0-native-execution` locked and verified)*
> **Status Notice:** Project Zero is at Milestone 4 (*Kernel Compatibility & Asynchronous I/O*). It provides sharded handle management, Win32-backed synchronization, 1:1 managed guest threads, per-handle high-resolution timers, out-of-order CPU completion timelines, and sandboxed Overlapped + IOCP async storage I/O (`pz_kernel`). **Native execution is NOT a security sandbox, `ADR-012` CPU/GPU coherency remains OPEN, and Project Zero does NOT yet execute retail/commercial Xbox software.**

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

### Milestone 4: Kernel Synchronization, Threading, & Storage I/O *(Current)*
- **Scope:**
  - Subsystem 6 (`pz_kernel`): intrusive ref-counted `KernelObject`/`WaitableObject` (`object_id` total ordering); 32-shard non-wrapping `GuestHandleTable` (`[shard:5 | slot:19 | generation:40]` with permanent slot retirement & ref-drop outside locks); `CancellationSource`/`CancellationToken`; `KernelEvent` (manual/auto-reset preserving signals across unsatisfied `wait_all`), recursive/abandonable `KernelMutex`, bounded `KernelSemaphore`; `WaitService` (single-object fast path, `wait_any`, atomic non-destructive two-phase `wait_all` via `WaitOnAddress`); `AddressWaitService` (`VaPinGuard`).
  - 1:1 managed `GuestThreadManager` integrated with `pz_exec` (`ModuleExecutionLease` released in host wrapper after guest return/unwind; non-cooperative `StrandedOnShutdown` leak-over-UAF policy without `TerminateThread`; Section 7 PE static TLS `gs:[58h]` blocker verified via `payload_tls_static_rejected`).
  - Per-handle `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` `KernelTimer` (zero global `timeBeginPeriod`) + `MultiDomainTimelineHost` & contiguous-watermark out-of-order `CpuCompletionTimeline` advancing `RetirementManager`'s `Cpu` domain without touching GPU/Compute/Copy domains.
  - Read-only `SandboxedFileSystem` (post-open `BY_HANDLE_FILE_INFORMATION` + `GetFinalPathNameByHandleW` symlink/junction rejection) + replaceable `IAsyncIoBackend` / `Win32IocpBackend` 5-state `AsyncIoEngine` (`CancelIoEx` never reclaiming before terminal IOCP harvest, `VaPinGuard` across pending I/O, callbacks strictly outside locks) + deterministic multi-phase `KernelRuntime` shutdown.
- **Exit Criteria:** Zero-warning Debug/Release/RelWithDebInfo/ASan builds across all M1–M4 targets (`pz_tests`, `pz_memory_tests`, `pz_exec_tests`, `pz_kernel_tests`), seeded randomized concurrency & Section 13 full-stack integrated workload pass, 1–32T kernel + OS-cached/unbuffered storage benchmarks, zero M1–M3 regressions, and independent 13-gate verification sign-off.

### Milestone 5: D3D12 Command, Resource, & Descriptor Engine
- **Scope:**
  - Subsystems 7, 8, 9, and 10 (GPU): Vendor-neutral D3D12 device/queue management (Direct, Compute, Copy), Direct lowering fast path + optional linear arena Command IR, barrier coalescing, CPU-to-GPU descriptor publication with epoch safety, batched `ExecuteCommandLists`, and bounded-latency swap-chain frame pacing.
  - Residency manager enforcing discrete PC VRAM budgets (including ReBAR capability gating and graceful demotion on 8–12 GB GPUs).
- **Exit Criteria:** Synthetic multi-threaded D3D12 rendering/compute stress workloads passing D3D12 Debug Layer + GPU-Based Validation (GBV) with zero barrier/lifetime errors and stable p99 frame times across AMD/NVIDIA/Intel hardware.

### Milestone 6: Integrated DXR & End-to-End Validation
- **Scope:**
  - Integrated DXR 1.0/1.1 support (`ID3D12Device5`), BLAS/TLAS build/refit dependency tracking in the linear Command IR, 256-byte aligned epoch-managed scratch arenas, and SBT epoch retirement.
  - Comprehensive profiling integration (ETW/PIX/Tracy hooks) and end-to-end validation harnesses.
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
| **8** | **Redundant / Missing Resource Barriers & Subresource State Drift** | Emitting unbatched per-draw barriers or missing UAV/aliasing transitions causing GPU TDRs. | Subsystems 7, 10 | **M5** | Optional linear arena Command IR with barrier coalescing + hazard validation pass + D3D12 Debug Layer/GBV CI gate. |
| **9** | **Command Queue Submission Overhead & Micro-Batch Starvation** | Submitting tiny `ExecuteCommandLists` batches or synchronous CPU-GPU stalls on hot paths. | Subsystem 9 | **M5** | Dedicated queue batching layer collecting parallel worker command lists into coalesced submissions; no hot-path `WaitForGpuIdle`. |
| **10** | **ABI, Calling Convention, TEB/GS-Segment, & SEH Unwind Divergence** | Subtle Win64 ABI, TLS, or unwind-table mismatches causing silent stack corruption or crashes. | Subsystem 1 | **M3** | Explicit PE/COFF loader, isolated FLS-backed `GuestTlsManager` (zero TEB tampering; PE static TLS rejected per `ADR-016`), `RtlAddFunctionTable` registration, MASM64 Win64 ABI canary verifier, and synthetic x86-64 ABI compliance tests. |
| **11** | **Kernel Synchronization & Wait Semantics Drift** | Incorrect event/semaphore/mutex wake semantics or timer drift causing deadlocks or spin burn. | Subsystems 6, 10, 11 | **M1** (`MonotonicClock`) & **M4** | Overflow-free QPC `MonotonicClock`, faithful Win32 sync translation preserving `GetLastError()`, and repeated multi-threaded stress tests. |
| **12** | **Frame-Pacing Jitter & Presentation Queue Desynchronization** | Unbounded CPU-ahead-of-GPU queueing or non-deterministic present timing causing p99 stutter. | Subsystems 9, 11 | **M5** | Bounded frame-latency waitable swap-chain depth, isolated background shader/PSO threads, and QPC frame-time telemetry. |
| **13** | **VRAM Oversubscription & PCIe/ReBAR Residency Thrashing** | Treating discrete PC VRAM + DDR5 RAM like unified GDDR6, causing silent WDDM PCIe paging. | Subsystems 3, 4 | **M2** & **M5** | Explicit memory domains, live `DXGI_QUERY_VIDEO_MEMORY_INFO` budget tracking, ReBAR capability gating, and LRU demotion of cold resources. |
| **14** | **DXR Acceleration Structure (BLAS/TLAS) Sync & Scratch Hazards** | Missing UAV barriers, overlapping scratch buffers, or stale instance/SBT buffers during raytracing. | Subsystems 5, 7, 10 | **M6** | Command IR BLAS/TLAS dependency pass, 256-byte aligned epoch-managed scratch arenas, and epoch-retired SBT/instance buffers. |
