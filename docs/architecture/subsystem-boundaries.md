# Project Zero — Subsystem Boundaries & Contracts

> **Authority:** Formalizes `ADR-001` and `ADR-008`–`ADR-031` from [foundation-zero-spec.md](foundation-zero-spec.md), [milestone-2-memory-core-spec.md](milestone-2-memory-core-spec.md), [milestone-3-native-execution-spec.md](milestone-3-native-execution-spec.md), [milestone-4-kernel-spec.md](milestone-4-kernel-spec.md), [milestone-5-graphics-spec.md](milestone-5-graphics-spec.md), and [milestone-6-graphics-execution-spec.md](milestone-6-graphics-execution-spec.md).
> **Currency note (2026-12-05):** the body of this document was last revised at Milestone 6 and describes the architecture as of that milestone. Milestones 7–10 are complete and verified (`v0.7.0`–`v0.10.0-dxr-complete`); their additions are specified in the per-milestone specifications and `ADR-032`–`ADR-053`, and current status is tracked in [development-roadmap.md](development-roadmap.md). Subsystem 12 (Milestone 11-A) is specified at the end of section 2.  
> **Status at the time of writing (Milestone 6):** All 11 core subsystems have active implementations across `pz_core`, `pz_platform_vm`, `pz_memory`, `pz_exec`, `pz_kernel`, and `pz_graphics` — extended in Milestone 6 with `SubresourceStateTracker`, `PipelineCache`, `IndirectExecutionManager`, `GuestCommandValidator`, `AssetStreamer`, `SwapchainPresenter`, `FramePacer`, and `FrameTelemetryCollector` (`ADR-027`–`ADR-031`). At Milestone 6, production DXR was deferred to Milestone 10 (`ADR-027`); it was delivered there (`ADR-049`). `ADR-012`/`ADR-024` Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains explicitly open/unsupported. All 11 subsystem boundaries remain strictly binding.

---

## 1. Architectural Layering Principles

Project Zero is decomposed into **11 core subsystems** (Milestones 1–10) plus **Subsystem 12, ABI providers and the guest process runtime** (Milestone 11-A, layered above Subsystems 1 and 6) with its application gate layer (`pz::app`), arranged in a directed acyclic dependency graph (DAG). No circular dependencies are permitted between subsystems. Cross-subsystem communication must occur exclusively through narrow, strongly typed public headers (`include/pz/<subsystem>/...`) returning `pz::core::Result<T>` or `pz::core::Status`.

```mermaid
flowchart TD
    S11["11. Diagnostics & Profiling (pz::core)"]
    S2["2. Guest VA & Host VM Primitives (pz::platform::vm)"]
    S3["3. CPU/GPU Memory Domains"]
    S4["4. Coherency & Ownership State Machine"]
    S5["5. Resource Lifetime & Epoch Retirement"]
    S6["6. Windows OS / Kernel Surface Translation"]
    S1["1. Native Execution & ABI Compatibility"]
    S7["7. Graphics Command Processing (Direct + Optional IR)"]
    S8["8. Descriptor Heap & Publication Management"]
    S9["9. Queue Submission & Batching"]
    S10["10. Synchronization & Dependency DAG / Timelines"]

    S2 --> S11
    S3 --> S2
    S3 --> S5
    S3 --> S11
    S4 --> S2
    S4 --> S3
    S4 --> S5
    S4 --> S10
    S5 --> S10
    S5 --> S11
    S6 --> S2
    S6 --> S4
    S6 --> S5
    S6 --> S10
    S6 --> S11
    S1 --> S2
    S1 --> S3
    S1 --> S4
    S1 --> S6
    S1 --> S11
    S7 --> S4
    S7 --> S5
    S7 --> S8
    S7 --> S10
    S8 --> S5
    S8 --> S10
    S9 --> S5
    S9 --> S7
    S9 --> S10
    S9 --> S11
    S10 --> S11
    S12["12. ABI Providers & Guest Process Runtime (pz::abi)"]
    S12 --> S1
    S12 --> S6
    S12 --> S11
    S12G["12. Application Gate Layer (pz::app)"]
    S12G --> S12
    S12G --> S1
    S12G --> S11
```

---

## 2. Subsystem Contracts (1–12)

### Subsystem 1: Native Execution & ABI Compatibility (`pz_exec` — Implemented in Milestone 3)
- **Responsibility:** Bounds-checked standalone PE32+ AMD64 parsing (`PeParser`), deny-by-default synthetic host import binding (`HostImportRegistry`), W^X `DirectIdentity`-only module loading (`ModuleLoader` with `ModuleExecutionLease` + `VaPinGuard`), `.pdata`/`UNWIND_INFO` validation & `RtlAddFunctionTable` lifecycle (`UnwindRegistry`), `FlsAlloc`-backed reentrant `ExecutionContext` & isolated `GuestTlsManager` (rejecting PE static TLS with zero TEB tampering), MASM64 Win64 ABI canary boundary (`win64_abi_verify.asm`), POD-only SEH guard (`seh_guard.cpp`), and process mitigation probing (`security_policy`).
- **Inputs:** Synthetic PE32+ image bytes, registered `HostImportRegistry` symbols, `DirectIdentity` `GuestVaManager` & `PhysicalMemoryManager` (Subsystems 2 & 3), future translated kernel primitives (Subsystem 6).
- **Outputs:** Pinned W^X executable guest mappings (`ModuleHandle`), verified Win64 ABI / SEH-guarded invocation results, structured diagnostics to Subsystem 11.
- **Forbidden Couplings:**
  - Must **not** directly call D3D12 APIs or inspect GPU resource states (Subsystems 7–9).
  - Must **not** directly invoke raw Win32 `VirtualAlloc`/`VirtualFree` bypassing Subsystem 2 (`GuestVaManager` / `PhysicalMemoryManager`).
  - Must **not** map any page `RWX`, allow simultaneous `RW + RX` aliases, accept `ApertureRebased` for native execution (`ADR-013`), or mutate undocumented TEB fields (`ADR-016`).
  - Must **not** mutate memory coherency states directly without going through Subsystem 4.

### Subsystem 2: Guest Virtual Address Management (& Host VM Primitives)
- **Responsibility:**
  - *Tier 1 (Foundation Zero — Implemented):* `pz::platform::vm` — deterministic, RAII-managed Windows host virtual memory primitives (`VirtualReservation`, `VirtualAlloc2`/`VirtualAlloc`, `VirtualFree`, `VirtualProtect`, `VirtualQuery`) enforcing `64 KiB` allocation granularity vs. `4 KiB` page granularity.
  - *Tier 2 (Milestone 2 — Implemented):* `GuestVaManager` (`pz_memory`) — partitioned sorted flat-range VMA (`ADR-009`), immutable `DirectIdentity`/`ApertureRebased` addressing (`ADR-008`), placeholder splitting/coalescing, physical aliasing views (`MapViewOfFile3`), partial unmapping with transactional rollback, and Series S/X VA layout support.
- **Inputs:** `ByteSize`, `HostVirtAddr`/`GuestVirtAddr`, alignment/granularity constraints, `ReserveOptions`, `PageAccess`.
- **Outputs:** `VirtualReservation` handles, `MemoryRegionInfo`, guest-to-host VA translation records.
- **Forbidden Couplings:**
  - Must **not** depend on D3D12 heap types (`D3D12_HEAP_TYPE`), GPU descriptors, or graphics command lists.
  - Must **not** embed page-fault trapping heuristics or implicit GPU upload triggers inside VM allocation primitives.

### Subsystem 3: CPU-Visible & GPU-Visible Memory Domains
- **Responsibility:** Managing physical backing allocations across distinct host memory domains (`HostRamSection`, `HostGpuSimulated` / future `GpuLocal`, `TemporaryStaging`, and optional `GpuUploadReBar`) plus `PersistentBackingArena` sub-allocation. Enforces 8-category accounting (`ADR-011`) distinguishing total console physical capacity (`16 GiB` Series X / `10 GiB` Series S) from runtime-configurable title-accessible budgets (OS partition `[UNKNOWN]`), and never double-charges aliased views against `committed_physical_backing_bytes`.
- **Inputs:** Backing allocation requests with domain hints, alignment, size, and budget class; host capability profile.
- **Outputs:** Opaque physical backing handles (`StrongId`), sub-allocated arena slices, residency telemetry.
- **Forbidden Couplings:**
  - Must **not** assume console UMA or vendor-specific (e.g., AMD-only) VRAM layouts.
  - Must **not** bypass Subsystem 5 when releasing GPU-visible backing memory.
  - Must **not** directly modify guest page tables (owned by Subsystem 2).

### Subsystem 4: Memory Coherency & Ownership State Machine
- **Responsibility:** Tracking explicit per-region ownership states (`CpuAuthoritative`/`CpuExclusive`, `GpuAuthoritative`/`GpuExclusive`, `SharedUploadOrReBar`/`SharedExplicit`, `ImmutableShared`, transitional `Invalidated`/`Unowned`) via Milestone 2's 9-dimension deterministic `CoherencyTracker` (plus `probe_host_write_tracking_capabilities()`, `ADR-012`) and orchestrating explicit promotion, upload, readback, and invalidation transitions between CPU-visible and GPU-visible domains.
- **Inputs:** Guest address ranges, explicit read/write access declarations from Subsystems 1, 6, and 7, timeline fence completions from Subsystem 10.
- **Outputs:** Coherency transition plans (copy/upload/readback/barrier requests), validated domain bindings.
- **Forbidden Couplings:**
  - Must **not** implement blanket `VirtualProtect` write-watch storms as the primary coherency mechanism.
  - Must **not** hold a single global mutex across all memory regions; must use sharded/interval-partitioned ownership tables.
  - Must **not** execute D3D12 `ExecuteCommandLists` directly (delegated to Subsystem 9).

### Subsystem 5: Resource Lifetime & Epoch/Fence Retirement
- **Responsibility:** Guaranteeing that no CPU-visible backing buffer, GPU resource, descriptor slice, command allocator, or host VA alias is destroyed or recycled while still referenced by in-flight CPU or GPU work. Tracks deferred retirements keyed by monotonic `uint64_t` timeline fence epochs.
- **Inputs:** Retire requests `(ResourceHandle, TimelineId, CompletionEpoch)` from Subsystems 3, 7, 8, and 9; completed timeline values from Subsystem 10.
- **Outputs:** Deterministic deferred reclamation batches executed only once `completed_epoch >= retirement_epoch`.
- **Forbidden Couplings:**
  - Must **not** rely on non-deterministic reference-counting races or synchronous `WaitForGpuIdle()` stalls to free normal per-frame resources.
  - Must **not** directly mutate graphics pipeline state or guest VA trees.

### Subsystem 6: Windows OS / Kernel Surface Translation (`pz_kernel` — Implemented in Milestone 4)
- **Responsibility:** Providing opaque 64-bit sharded handle management (`GuestHandleTable`, `[shard:5 | slot:19 | generation:40]` with permanent slot retirement and ref-drop outside shard locks), kernel waitable synchronization (`KernelEvent`, `KernelMutex` with abandonment, `KernelSemaphore`, atomic two-phase ascending-`object_id` `WaitService`, `AddressWaitService` with `VaPinGuard`), 1:1 managed `GuestThread`s (`GuestThreadManager` holding `ModuleExecutionLease` across guest execution and enforcing non-cooperative `StrandedOnShutdown` without `TerminateThread`), per-handle `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` `KernelTimer`s (zero global `timeBeginPeriod`), contiguous-watermark out-of-order `CpuCompletionTimeline` + `MultiDomainTimelineHost`, read-only `SandboxedFileSystem` (post-open `BY_HANDLE_FILE_INFORMATION` + `GetFinalPathNameByHandleW` containment), 5-state Overlapped + IOCP `AsyncIoEngine` behind replaceable `IAsyncIoBackend` (future `DirectStorage` seam), and deterministic multi-phase `KernelRuntime` lifecycle.
- **Inputs:** Guest/host kernel API invocations, `GuestVaManager` (`VaPinGuard`), `ModuleLoader` (`ModuleExecutionLease`), `ExecutionEngine`, `RetirementManager`, and `MonotonicClock`.
- **Outputs:** Opaque `GuestHandle`s, wait results, managed thread lifecycles, async I/O completions, monotonically advancing `Cpu` timeline epochs, and structured `Error` diagnostics.
- **Forbidden Couplings:**
  - Must **not** expose raw Win32 `HANDLE`s as `GuestHandle` values or hold any lock across blocking OS waits (`WaitOnAddress`, `GetQueuedCompletionStatusEx`, `thread::join`) or completion callbacks (`ADR-018`).
  - Must **not** call `TerminateThread`, mutate undocumented TEB `gs:[58h]` static TLS arrays (`ADR-020`), or advance `GraphicsQueue`/`ComputeQueue`/`CopyQueue` domains from `CpuCompletionTimeline` (`ADR-021`).
  - Must **not** directly allocate or mutate GPU resources or descriptor heaps.
  - Must **not** silently swallow Win32 `GetLastError()` failures; every failure must map to `pz::core::Error` with `os_code` preserved.

### Subsystem 7: Graphics Command Processing (`pz_graphics::command_submission` — Implemented in Milestone 5)
- **Responsibility:** Translating graphics/compute operations via replaceable `ICommandRecorder` with a default direct lowering path (`DirectD3d12CommandRecorder`) and an optional configurable compact linear Command IR (`LinearCommandIrRecorder` when `enable_experimental_command_ir == true`), explicit subresource `Transition`/`UAV`/`Aliasing` barrier batching (zero speculative barrier removal), PIX/debug command markers, and fence-gated `CommandContextPool` recycling `ID3D12CommandAllocator` strictly after GPU fence completion (`ADR-026`).
- **Inputs:** Resource bindings, barriers, descriptor tables (Subsystems 4 & 8), pipeline/shader state, queue type, runtime config.
- **Outputs:** Recorded `ID3D12GraphicsCommandList`s ready for Subsystem 9.
- **Forbidden Couplings:**
  - Must **not** call `ID3D12CommandQueue::ExecuteCommandLists` directly (owned by Subsystem 9).
  - Must **not** mutate shader-visible descriptor heaps in place without going through Subsystem 8's publication protocol.
  - Must **not** reset an `ID3D12CommandAllocator` before its associated GPU fence epoch completes.
  - Must **not** directly allocate raw OS virtual memory (owned by Subsystem 2).

### Subsystem 8: Descriptor Heap & Publication Management (`pz_graphics::descriptors` — Implemented in Milestone 5)
- **Responsibility:** Managing 40-bit generation-validated CPU staging descriptor pools (`CBV_SRV_UAV`, `RTV`, `DSV`, `SAMPLER`) and shader-visible GPU heaps (`CBV_SRV_UAV` partitioned into Persistent Bindless Region + Submission Ring Region, plus `SAMPLER`), publishing contiguous descriptor tables via `CopyDescriptorsSimple`, retiring persistent bindless ranges via `RetirementManager`, and reclaiming transient ring slots strictly by completed multi-queue fence watermarks (`OutOfMemory` on exhaustion — never overwriting live GPU descriptors, `ADR-025`).
- **Inputs:** Descriptor creation/publication requests from Subsystem 7; multi-queue timeline epochs from Subsystem 10.
- **Outputs:** Generation-checked `CpuDescriptorHandle`s and shader-visible `GpuDescriptorTableHandle`s; retired ranges handed to Subsystem 5.
- **Forbidden Couplings:**
  - Must **not** overwrite shader-visible descriptor slots whose retirement epoch has not completed across all referencing queues.
  - Must **not** serialize all threads behind a single global descriptor mutex across unrelated heap kinds.

### Subsystem 9: Queue Submission & Batching (`pz_graphics::gpu_queues` — Implemented in Milestone 5)
- **Responsibility:** Owning independent vendor-neutral `Direct`, `Compute`, and `Copy` `GpuQueueContext`s, pairing `ExecuteCommandLists` + `Signal` atomically under per-queue submission locks ordered `Direct(0) < Compute(1) < Copy(2)` (`ADR-023`), inserting GPU-side cross-queue `Wait`s without CPU stalls, guarding `ID3D12Fence::GetCompletedValue() == UINT64_MAX` device-loss faults, providing pooled-event CPU waits (`SetEventOnCompletion`), and exposing `GpuTimestampProfiler` (`D3D12_QUERY_HEAP_TYPE_TIMESTAMP`).
- **Inputs:** Recorded command lists from Subsystem 7, cross-queue fence edges from Subsystem 10, device health from `D3d12DeviceContext`.
- **Outputs:** Batched `ExecuteCommandLists` submissions, strictly monotonic `CommandSubmissionTicket` epochs advancing `MultiDomainTimelineHost`, GPU timestamp telemetry to Subsystem 11.
- **Forbidden Couplings:**
  - Must **not** parse guest command streams or rewrite shaders (owned by Subsystem 7).
  - Must **not** advance `MultiDomainTimelineHost` or `RetirementManager` to `UINT64_MAX` on device removal.
  - Must **not** use spin-wait loops for CPU fence waits or perform synchronous hot-path stalls except on explicit fence waits / shutdown.

### Subsystem 10: Synchronization & Dependency DAG / Timeline Tracking
- **Responsibility:** Maintaining monotonic `uint64_t` timeline counters across CPU threads and GPU queues (Direct/Compute/Copy), tracking cross-queue hazard edges, coalescing resource transition/UAV/aliasing barriers, and publishing completed epochs to Subsystems 4, 5, 8, and 9.
- **Inputs:** Resource access declarations (read/write/queue/subresource), fence signals from Subsystem 9, wait requests from Subsystems 4, 6, and 9.
- **Outputs:** Minimal barrier batches, cross-queue wait/signal directives, monotonically advancing completed epoch numbers.
- **Forbidden Couplings:**
  - Must **not** own physical memory allocations (Subsystem 3) or parse guest machine code (Subsystem 1).
  - Must **not** introduce unproven lock-free synchronization primitives (`ADR-004`).

### Subsystem 11: Structured Diagnostics & Profiling (`pz::core`)
- **Responsibility:** Providing low-overhead monotonic timing (`MonotonicClock`), structured logging (`DiagnosticsSystem`, `ILogSink`, `MemoryRingLogSink`), error taxonomy (`Error`, `ErrorCategory`), CPU/platform capability probing (`cpu_features`, `platform_capabilities`), strict configuration (`ConfigStore`, `RuntimeConfig`), and future ETW/PIX/Tracy instrumentation hooks.
- **Inputs:** Events, spans, error codes, config files, hardware queries from all other subsystems.
- **Outputs:** Structured log records, diagnostic counters, profiling markers, capability snapshots.
- **Forbidden Couplings:**
  - Must **not** depend on any higher-level subsystem (Subsystems 1–10). It is the leaf dependency of the entire runtime.
  - Fast-path disabled logging/profiling must perform **zero locks** and **zero heap allocations**.

### Subsystem 12: ABI Providers & Guest Process Runtime (`pz::abi` — Introduced in Milestone 11-A, `ADR-054`–`ADR-058`, `ADR-061`, `ADR-062`)
- **Responsibility:** Presenting documented user-mode ABI families to a guest image and owning the state each family implies: the guest process model (`GuestProcess`: dedicated main thread, per-guest startup/exit/handler state, virtual package root, non-returning exit, quarantine of the host process when guest threads are stranded), the KERNEL32 process/startup provider, the guest-private C/C++ runtime (each guest gets its own instance of the Microsoft runtime closure, mapped by the project loader as guest modules and served by interposed Win32 functions, `ADR-062`; until 2026-12-06 the default was a forwarded host runtime served by the provider `pz_crt`, which was deleted at `4f38306`), the window provider (real hidden host windows with faithful paint semantics and a fault guard on guest window procedures), and the DXGI/D3D12/D3DCompiler bridge (factory and swapchain proxies, presentation-boundary capture, sandboxed shader file access). Every import is classified `Interposed`, `HostForwarded` or `Rejected` and recorded in the `ImportLedger`.
- **Libraries and public headers:** `pz_abi` (`src/abi/core/`): `include/pz/abi/abi_provider.hpp` (the shared seam: `ImportDisposition`, `AbiProvider`, `GuestProcessServices`, `WindowMode`), `import_ledger.hpp`, `guest_process.hpp`. The directory `src/abi/crt/` and the header `crt_provider.hpp` no longer exist. `pz_abi_desktop` (`src/abi/window/`, `src/abi/dxgi/`): `window_provider.hpp`, `dxgi_bridge.hpp`, `frame_capture.hpp`. Everything else under `src/abi/` is private to its library.
- **Owns:** per-guest state (arguments, environment, command line, issued-handle records, guest thread handles, FLS slots, the guest heap and its virtual reservations, guest-owned duplicates of the standard handles), the guest's private runtime modules (whose own instance holds the `atexit` tables, handlers, standard streams and descriptor table), the import ledger, the window and class tables of a guest process, and the DXGI proxy shells and capture resources. All of it is released at guest exit, except after a quarantine, where it is deliberately kept for the life of the host process.
- **Allowed dependencies:** `pz_exec` (Subsystem 1: `HostImportRegistry`, `ModuleLoader`, `ExecutionEngine`, `Win32ShimContext` through `pz_win32_shim`), `pz_kernel` and `pz_services` (Subsystem 6: `GuestThreadManager`, `GuestHandleTable`, `SandboxedFileSystem`), `pz_core` (Subsystem 11), and the budget and guest heap through `Win32ShimContext` (Subsystems 2 and 3). `pz_abi_desktop` links `pz_core`, `pz_exec` and `pz_kernel` only and does not depend on `pz_abi`.
- **Inputs:** embedder configuration (`GuestProcessConfig`: package root, arguments, environment, `WindowMode`, additional providers, timeout, drain timeout; capture and debug-layer options of the bridge; there is no runtime-mode member).
- **Outputs:** Registered import bindings, `GuestExitStatus` (reason, exit code, fault, stranded threads, quarantine flag), `GuestRunFacts` (gate evidence), the import ledger, frame captures, D3D12 info-queue snapshots, structured diagnostics to Subsystem 11.
- **Layering:** Sits above Subsystems 1 and 6. Providers depend on the shared seam `include/pz/abi/abi_provider.hpp` and never on each other's internals; `pz_abi_desktop` (window, DXGI) does not depend on the runtime provider.
- **Forbidden Couplings:**
  - Must **not** bind any import without a ledger entry, forward a symbol absent from a policy table, or let a guest-supplied DLL satisfy a `HostForwarded` import (`ADR-054`).
  - Must **not** read or mutate the host process's CRT startup, atexit or handler state on behalf of a guest, return from a guest exit call, or call `TerminateThread` (`ADR-055`).
  - Must **not** run guest code after a fatal end of the guest process, and must **not** reset, close, free or unmap anything a stranded guest thread can reach (quarantine rule, spec section 9.2 and 9.3).
  - Must **not** pass a guest-supplied path to a host file API without `SandboxedFileSystem` containment (`ADR-022`, `ADR-056`).
  - Must **not** patch host DLL code or vtables, install hooks, or alter any result the application can observe when capturing a frame (`ADR-058`).
  - Must **not** hand a guest a host handle, descriptor or runtime object it was not issued (`ADR-061`; handle provenance, `classify_guest_handle`).
  - Must **not** store the bytes of a Microsoft runtime DLL in the repository, or redistribute them (`ADR-062`).
  - Must **not** call into `pz_graphics` resource, descriptor or queue management (Subsystems 7–9): Windows D3D12 applications drive the host API directly; console graphics ABIs are a separate future layer.

### Subsystem 12, application gate layer (`pz::app` — Introduced in Milestone 11-A, `ADR-059`)
- **Responsibility:** Judging how far an unmodified Windows x86-64 executable gets through the progressive gates G1–G10 (only G1–G7 are implemented in Milestone 11-A): authorization manifest and image validation (G1), import resolution from the real import ledger (G2), and evidence observed while the guest runs through `GuestProcess`, the window provider and the DXGI bridge with the D3D12 debug layer on (G3–G7). Producing the JSON report, captured frames and the `pz_app_gate_runner` exit code (spec section 9.1).
- **Libraries and public headers:** `pz_m11_gate` (`src/app/app_compat_gate.cpp`; header `include/pz/app/app_compat_gate.hpp`: gate model, evaluators, report, `AppGateReport`), `pz_m11_gate_run` (`src/app/app_gate_guest_run.cpp`; header `include/pz/app/app_gate_guest_run.hpp`: `run_application_gates`), executable `pz_app_gate_runner` (`src/app/app_gate_runner.cpp`). The other headers in `include/pz/app/` belong to earlier milestone harnesses and are not part of this layer.
- **Owns:** gate states and diagnostics, the report and its JSON form, the execution permit (nothing executes unless G1 and G2 passed, and the image hashed by G1 is the image loaded), and the record of an earlier run that stranded threads (later runs in that process are refused).
- **Allowed dependencies:** `pz_abi`, `pz_abi_desktop` (to run the guest), `pz_exec` (PE parsing, import registry), `pz_core`.
- **Forbidden Couplings:**
  - Must **not** pass a gate on mocked or placeholder behaviour, rewrite a gate state to express a later event (a later fault is reported beside the gates), or let a later gate pass after an earlier one failed (`ADR-059`).
  - Must **not** reach into provider internals: it reads `GuestRunFacts`, the import ledger, bridge and window statistics and info-queue snapshots through the public headers.
  - Must **not** execute a guest whose G1 or G2 did not pass, or an image other than the one G1 hashed.
  - Must **not** cite in-tree conformance guests as evidence about external software.

---

## 3. Forbidden Cross-Cutting Anti-Patterns

| Anti-Pattern | Violated Boundary | Enforcement Mechanism |
| :--- | :--- | :--- |
| Calling `VirtualAlloc` directly from graphics or kernel code | Subsystem 2 | Code review + CMake target isolation (`pz_platform_vm` and `pz_memory` via `IOsMemoryProvider` sole Win32 VM owners) |
| Freeing a GPU buffer immediately on guest `Release()` | Subsystem 5 | All GPU handles require epoch retirement via Subsystem 5 |
| Using `VirtualProtect` traps to detect every CPU write to GPU buffers | Subsystem 4 | Explicit ownership states + staging/ReBAR uploads |
| Acquiring a global lock during per-draw descriptor binding | Subsystem 8 | Thread-local staging + epoch-versioned publication |
| Submitting one `ExecuteCommandLists` per guest draw call | Subsystem 9 | Explicit queue batching boundary |
| Swallowing `GetLastError()` or returning `bool` without diagnostics | Subsystem 11 | Mandatory `pz::core::Result<T>` / `Status` with `Error::os_code` |
| Forwarding a guest import to a host DLL without a policy-table entry | Subsystem 12 | The import policy of the private runtime (`install_private_import_policy`) and the provider tables; an import without a disposition is `Rejected` and fails the load with a diagnostic naming it |
| Releasing state a stranded guest thread can still reach, or running a second guest in a quarantined host process | Subsystem 12 | Quarantine rule (spec section 9.2): `create()`/`load()` fail with a named cause; providers are leaked |
| Running guest code (callbacks, destructors, module entry points) after a fatal end of the guest | Subsystem 12 | `fatal_end` rule (spec section 9.3) |
| Rewriting a gate state to hide or express a later guest event | Subsystem 12 gate layer | Gate states stay as measured; `guest_ended_by_fault`, `stranded_threads` and exit codes 4 and 5 carry the event |
