# Project Zero — Graphics Architecture

> **Authority:** Formalizes `ADR-005` and `ADR-023`–`ADR-026` from [foundation-zero-spec.md](foundation-zero-spec.md) and [milestone-5-graphics-spec.md](milestone-5-graphics-spec.md).
> **Status:** **Implemented in Milestone 5 (`pz_graphics`)** for vendor-neutral Direct3D 12 compute, off-screen rendering, multi-queue sync, descriptor publication, and class-specific CPU/GPU coherency (`ADR-024`). `ADR-012` is **closed** for 6 verified resource classes and remains **explicitly open/unsupported** for `UnsynchronizedConcurrentCpuGpuAliased`. DXR (Section 5) remains planned for Milestone 6.

---

## 1. Primary Backend: Direct3D 12 (Vendor-Neutral)

**Direct3D 12** is Project Zero's primary and canonical graphics backend on Windows x86-64:
- **Conceptual Alignment (`[VERIFIED]`):** Xbox Series X|S titles target a Direct3D 12-derived graphics programming model (explicit command lists, root signatures, descriptor heaps, pipeline state objects, explicit resource barriers, multi-queue Direct/Compute/Copy execution, and hardware raytracing). Lowering onto PC Direct3D 12 avoids the semantic impedance mismatch of translating to higher-level APIs.
- **Vendor Neutrality:** All core rendering, compute, copy, descriptor, and raytracing paths must be built on standard Direct3D 12 / Direct3D 12 Ultimate interfaces (`ID3D12Device5+`, Enhanced Barriers where supported with Legacy Barrier fallback, Agility SDK-compatible feature checks). Project Zero **must not** hard-code AMD-only, NVIDIA-only, or Intel-only assumptions.

---

## 2. Dual-Path Command Processing Architecture (`ADR-005`)

Graphics command translation faces a classic trade-off:
- **Direct 1:1 Lowering** minimizes CPU overhead per draw/dispatch when guest state maps cleanly to D3D12, but makes barrier coalescing, redundant-state elimination, and complex indirect/DXR lowering difficult.
- **Mandatory Full IR** enables global optimization and validation, but can add unnecessary allocation and double-traversal cost on simple draw-heavy frames.

Project Zero resolves this with a **Dual-Path Command Architecture** gated by workload needs and `RuntimeConfig::enable_experimental_command_ir`:

```mermaid
flowchart LR
    GuestCmd["Guest Command Stream"] --> Router{"Path Selector"}
    Router -->|"1:1 Fast Path"| Direct["Direct D3D12 Lowering"]
    Router -->|"Coalescing / Validation / DXR / Replay"| IR["Compact Linear Arena Command IR"]
    IR --> Opt["Barrier Coalescing & Hazard Pass"]
    Opt --> Lower["D3D12 Command List Lowering"]
    Direct --> Sub["Subsystem 9: Queue Batching & Submission"]
    Lower --> Sub
```

### 2.1 Direct D3D12 Fast Path
- Translates straightforward state sets, draw calls, dispatches, and copy commands directly onto a thread-local `ID3D12GraphicsCommandList`.
- Zero intermediate packet heap allocation; relies on lightweight local state-shadowing to filter redundant bindings.

### 2.2 Optional Lightweight Linear Command IR
- **Storage:** Strictly flat, linear, cache-friendly byte/struct packets allocated from a **thread-local bump arena** (zero per-command `malloc`/`new`, bulk-reset on epoch completion).
- **Use Cases:**
  1. **Barrier Coalescing:** Merges adjacent resource transitions and eliminates redundant UAV/state barriers before issuing a single batched `ResourceBarrier` call.
  2. **Validation & Diagnostics:** Captures deterministic command streams for bug reproduction, offline inspection, and PIX/ETW marker correlation.
  3. **Complex Lowering:** Handles indirect/predicated execution, aliasing transitions, and future DXR BLAS/TLAS synchronization passes cleanly.

---

## 3. Descriptor Heap & Publication Safety (Subsystem 8)

Shader-visible descriptor heaps (`D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV` and `D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER`) are one of the highest-risk concurrency surfaces in D3D12:

1. **Separated Staging & Publication:**
   - Guest descriptor writes target **CPU-only staging heaps** (`D3D12_DESCRIPTOR_HEAP_FLAG_NONE`) partitioned per thread or per shard.
   - Before submission, active descriptor ranges are copied (`CopyDescriptorsSimple`) into a **shader-visible ring/epoch heap** or bound via immutable versioned descriptor tables.
2. **Lifetime Invariant:** A shader-visible descriptor range is **never** overwritten or recycled until Subsystem 10 confirms `completed_epoch >= last_referencing_epoch`.
3. **Bindless & Dynamic Indexing:** Large bindless tables are backed by persistent shader-visible sub-ranges with epoch-deferred slot recycling, preventing torn descriptor reads on in-flight draws without stalling the GPU pipeline.
4. **Descriptor Heap Switch Minimization:** `SetDescriptorHeaps` is expensive on many GPUs (`[VERIFIED]` D3D12 IHV guidance). Project Zero keeps a single active CBV/SRV/UAV heap and a single Sampler heap per submission epoch whenever capacity permits.

---

## 4. Queue Submission, Batching, & Cross-Queue Sync (Subsystems 9 & 10)

- **Three Native Queues (`GpuQueueContext`):** Direct (3D), Async Compute, and Copy (DMA), mapped to independent `CompletionDomainType::{GraphicsQueue, ComputeQueue, CopyQueue}` timelines in `MultiDomainTimelineHost` + `RetirementManager`, with per-queue submission locks ordered **`Direct (0) < Compute (1) < Copy (2)`** (`ADR-023`).
- **`UINT64_MAX` Device-Loss Fence Guard (`ADR-023`):** Because `ID3D12Fence::GetCompletedValue()` returns `UINT64_MAX` on device removal, `GpuQueueContext::poll_completed_epoch()` explicitly guards `val == UINT64_MAX`, queries `GetDeviceRemovedReason()` + DRED (`ID3D12DeviceRemovedExtendedDataSettings1`), marks the device `DeviceLost`, and **never** advances `MultiDomainTimelineHost` or `RetirementManager` to `UINT64_MAX`.
- **Coherency Closure & Open Boundary (`ADR-024` / `ADR-012`):** `GpuCoherencyManager` closes `ADR-012` for 6 verified production classes (`ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff`, `ScopedEpochPageTrap`, and capability-gated `DirectGpuUploadHeap` probed via `D3D12_FEATURE_D3D12_OPTIONS16 = 45`), copying dirty CPU data into immutable `UPLOAD` ring snapshot slices at submission preparation. Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains **explicitly unsupported** (`UnsupportedFeature`).
- **Batching & Pooled Allocators (`ADR-026`):** `CommandContextPool` recycles `(ID3D12CommandAllocator, ID3D12GraphicsCommandList)` pairs strictly after GPU fence completion; `ICommandRecorder` supports `DirectD3d12CommandRecorder` (default) and optional `LinearCommandIrRecorder` (`enable_experimental_command_ir`), always preserving explicit `Transition`/`UAV`/`Aliasing` barriers (zero speculative barrier removal).
- **Cross-Queue Dependencies:** Whenever a Copy upload or Async Compute dispatch produces data consumed by the Direct queue, Subsystem 10 inserts an explicit `ID3D12CommandQueue::Signal` / `Wait` pair on the producer's monotonic timeline fence.
- **Barrier Hygiene:** Transition barriers are split (`BEGIN_ONLY` / `END_ONLY`) or expressed via D3D12 Enhanced Barriers (when supported by the host driver) to maximize GPU overlap while preventing missing-barrier corruption or TDRs.

---

## 5. Future Integrated Raytracing (DXR) Architecture (Milestone 6)

Xbox Series X|S hardware includes raytracing acceleration (`[VERIFIED]`). Project Zero plans **integrated DXR support** rather than bolting it on later:

- **Feature Detection:** Dynamically queries `D3D12_FEATURE_DATA_D3D12_OPTIONS5` (`RaytracingTier >= D3D12_RAYTRACING_TIER_1_0` / `1_1`) and falls back gracefully or reports `UnsupportedFeature` on non-DXR GPUs.
- **BLAS/TLAS Synchronization:**
  - Bottom-Level Acceleration Structure (BLAS) builds/refits and Top-Level Acceleration Structure (TLAS) builds require strict `D3D12_RESOURCE_BARRIER_TYPE_UAV` barriers before `DispatchRays` or inline `TraceRay` (RayQuery).
  - The optional linear Command IR (Section 2.2) provides the natural pass for tracking BLAS/TLAS build dependencies and coalescing UAV barriers across multi-object rebuilds.
- **Scratch & Instance Memory Management:**
  - Scratch buffers (`BuildRaytracingAccelerationStructure`) are allocated from dedicated epoch-managed GPU scratch arenas with strict 256-byte alignment (`[VERIFIED]` DXR specification) and explicit UAV aliasing barriers between sequential builds sharing scratch space.
  - Instance descriptor buffers (`D3D12_RAYTRACING_INSTANCE_DESC`) follow the `SharedUploadOrReBar` ownership state so CPU updates never race with in-flight TLAS builds.
- **Shader Binding Table (SBT) Lifetime:** SBT regions are treated as epoch-versioned immutable GPU buffers retired through Subsystem 5, preventing GPU faults when hit-group records change between frames.
