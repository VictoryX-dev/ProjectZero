# Project Zero — Graphics Architecture

> **Authority:** Formalizes `ADR-005` and `ADR-023`–`ADR-031` from [foundation-zero-spec.md](foundation-zero-spec.md), [milestone-5-graphics-spec.md](milestone-5-graphics-spec.md), and [milestone-6-graphics-execution-spec.md](milestone-6-graphics-execution-spec.md).
> **Currency note (2026-12-05):** the body of this document was last revised at Milestone 6 and describes the architecture as of that milestone. Milestones 7–10 are complete and verified (`v0.7.0`–`v0.10.0-dxr-complete`); their additions are specified in the per-milestone specifications and `ADR-032`–`ADR-053`, and current status is tracked in [development-roadmap.md](development-roadmap.md). **Production DXR (Section 6) is implemented** — `RaytracingManager`, Milestone 10, `ADR-049` — as are Mesh/Amplification shaders, VRS, Sampler Feedback and Enhanced Barriers (`ADR-050`).  
> **Status at the time of writing (Milestone 6):** Milestone 6 (*Graphics Execution, Presentation & Frame Pacing*) atop locked Milestone 5 (`v0.5.0-graphics-foundation`) adds 3-layer original synthetic guest command execution, deterministic `PipelineCache` (`ID3D12PipelineLibrary1` + async PSO compilation), validated `ExecuteIndirect`, per-mip `SubresourceStateTracker`, 10-state bounded `AssetStreamer`, windowed flip-model `SwapchainPresenter`, waitable `FramePacer`, and 13-stage `FrameTelemetry`. `ADR-012`/`ADR-024` remains **closed for 6 verified coherency classes** and **explicitly open/unsupported** for Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`). At Milestone 6, production DXR (Section 6) was deferred to Milestone 10 by `ADR-027`; it has since been delivered.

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

## 5. Milestone 6 Graphics Execution, Streaming, Presentation & Pacing (`ADR-027`–`ADR-031`)

1. **3-Layer Synthetic Guest Command Stream (`ADR-027`):** Strictly separates (1) **Guest-Visible Synthetic Command Packet Stream** (`GuestCommandPacket` in guest memory — an **original Project Zero synthetic vocabulary**, NOT Xbox GPU hardware packets), (2) **Validated Runtime Command Stream** (`GuestCommandValidator` -> `ValidatedCommandStream` resolving handles, validating bounds/strides/root signatures, and capturing `RetirementManager` dependencies), and (3) **Lowering** via `DirectD3d12CommandRecorder` (correctness baseline) or opt-in `LinearCommandIrRecorder` with independently configurable conservative redundant/adjacent barrier coalescing (`enable_ir_barrier_coalescing`) verified bit-equivalent against Direct lowering.
2. **Deterministic `PipelineCache` & Validated `ExecuteIndirect` (`ADR-028`):** Canonical 128-bit `PipelineCacheKey` hashing shader DXIL + full PSO state + root signature; concurrent `ContentionSharedMutex` lookup; non-blocking async PSO compilation (`compile_graphics_async`); fence-retired destruction; persistent disk blob (`ID3D12PipelineLibrary1` / fallback blob) wrapped in a strict validation envelope (`magic`, `runtime_version`, `vendor_id`, `device_id`, `driver_version`, `arch_bits`, `fnv1a64_payload_crc`) deterministically rejecting any mismatch/corruption. `IndirectExecutionManager` validates `Draw`, `DrawIndexed`, `Dispatch`, root constants, and buffer views (stride, 4-byte alignment, argument ordering, root-sig match, `max_command_count` / `count_buffer` bounds, `UAV -> INDIRECT_ARGUMENT` transitions, and `Copy -> Compute -> Direct` sync).
3. **Per-Mip `SubresourceStateTracker` & 10-State `AssetStreamer` (`ADR-029`):** Per-`(mip, slice, plane)` state tracking (`ALL_SUBRESOURCES` fast path + automatic split on per-mip streaming) handling RAW/WAR/WAW (`UAV`), `Aliasing`, `INDIRECT_ARGUMENT`, and `Copy` queue rules. `AssetStreamer` connects `pz::kernel::AsyncIoEngine` -> bounded upload staging budget (`Low/Normal/High` priority backpressure) -> Copy queue multi-mip `GetCopyableFootprints` (`512 B` placement, `256 B` pitch) -> Copy-to-Direct fence visibility -> `DescriptorSystem` publication across **10 states**: `Requested -> Reading -> CpuDataAvailable -> UploadPending -> GpuTransferSubmitted -> GpuResourceAvailable -> DescriptorPublished -> Retiring -> Reclaimed` (plus `FailedOrCanceled`). **Hard Invariant:** `get_descriptor_or_fallback()` **never** exposes an asset's SRV prior to `DescriptorPublished`, returning a pre-published synthetic fallback checkerboard SRV without blocking render threads.
4. **Windowed Flip-Model `SwapchainPresenter`, Waitable `FramePacer` & 13-Stage `FrameTelemetry` (`ADR-030`, `ADR-031`):** Windowed `HWND` (`WS_OVERLAPPEDWINDOW`, `SW_SHOWNOACTIVATE`, never exclusive fullscreen, zero frame generation), `DXGI_SWAP_EFFECT_FLIP_DISCARD` (`2`/`3` buffers), safe `ResizeBuffers` (releasing all back-buffer `ComPtr`s + draining swapchain epochs first), VSync on/off + capability-gated `DXGI_PRESENT_ALLOW_TEARING`, `GetFrameLatencyWaitableObject` (`SetMaximumFrameLatency(1..3)`), minimized/`DXGI_STATUS_OCCLUDED` handling, WIC (`windowscodecs.lib`) lossless PNG capture, and distinct telemetry for GPU completion vs. `Present()` duration vs. `IDXGISwapChain::GetFrameStatistics`. `FramePacer` supports `1–3` FiF and `Uncapped/30/60/120` FPS via waitable handle + per-handle `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` (zero busy-spin, zero per-frame GPU idle waits), recording `Loading`, `Warmup`, and `SteadyState` separately without dropping slow frames, and reporting both percentile and mean-of-slowest `1%`/`0.1%` low FPS. `FrameTelemetryCollector` records all 13 stages with PIX markers, ETW `TraceLoggingProvider.h` events, zero-dependency Tracy C-API hook seam, JSON export, and measured enable/disable overhead.

---

## 6. Integrated Raytracing (DXR) Architecture *(Implemented in Milestone 10 — `ADR-049`; design intent below recorded at Milestone 6)*

> **Implementation status:** delivered by `RaytracingManager` in Milestone 10 and verified in [milestone-10-verification.md](../verification/milestone-10-verification.md). The binding description of the implemented design is [milestone-10-dxr-advanced-gpu-spec.md](milestone-10-dxr-advanced-gpu-spec.md) and `ADR-049`. One point differs from the intent below: BLAS/TLAS dependency tracking and UAV barriers are enforced inside `RaytracingManager`, not by a Command IR pass.

Xbox Series X|S hardware includes raytracing acceleration (`[VERIFIED]`). The Milestone 6 design intent was **integrated DXR support** rather than bolting it on later:

- **Feature Detection:** Dynamically queries `D3D12_FEATURE_DATA_D3D12_OPTIONS5` (`RaytracingTier >= D3D12_RAYTRACING_TIER_1_0` / `1_1`) and falls back gracefully or reports `UnsupportedFeature` on non-DXR GPUs.
- **BLAS/TLAS Synchronization:**
  - Bottom-Level Acceleration Structure (BLAS) builds/refits and Top-Level Acceleration Structure (TLAS) builds require strict `D3D12_RESOURCE_BARRIER_TYPE_UAV` barriers before `DispatchRays` or inline `TraceRay` (RayQuery).
  - The optional linear Command IR (Section 2.2) provides the natural pass for tracking BLAS/TLAS build dependencies and coalescing UAV barriers across multi-object rebuilds.
- **Scratch & Instance Memory Management:**
  - Scratch buffers (`BuildRaytracingAccelerationStructure`) are allocated from dedicated epoch-managed GPU scratch arenas with strict 256-byte alignment (`[VERIFIED]` DXR specification) and explicit UAV aliasing barriers between sequential builds sharing scratch space.
  - Instance descriptor buffers (`D3D12_RAYTRACING_INSTANCE_DESC`) follow the `SharedUploadOrReBar` ownership state so CPU updates never race with in-flight TLAS builds.
- **Shader Binding Table (SBT) Lifetime:** SBT regions are treated as epoch-versioned immutable GPU buffers retired through Subsystem 5, preventing GPU faults when hit-group records change between frames.
