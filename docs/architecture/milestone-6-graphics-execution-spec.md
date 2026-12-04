# Project Zero — Milestone 6: Graphics Execution, Presentation & Frame Pacing Specification

> **Authority:** Lead Architect & Coordinator (Architecture Lead)
> **Locked Baselines:**
> - `v0.1.0-foundation-zero` (`be44ce12e3f58f56bc10e4ea315afa8e4650ce94`)
> - `v0.2.0-memory-core` (`07e44e7f1dd66cbd638a484870195f780a84a84c`)
> - `v0.3.0-native-execution` (`172fddee56cd562e3d73b06d2f69b37eae23a078`)
> - `v0.4.0-kernel-compatibility` (`58091da14bfa35575c3df5e46136371480483073`)
> - `v0.5.0-graphics-foundation` (`3092c824c4edfb991e36dfa3bd9808a93d3918b2`)
> **Status:** Binding contract for Milestone 6. **Production DXR is explicitly deferred to Milestone 10** (preserve clean enum/interface seams only; do NOT implement BLAS/TLAS builds or `DispatchRays` in Milestone 6).

---

## 1. Repository Coexistence & Disjoint File Ownership


| Worker | Model | Owned Paths (Write Access) | Isolated Build Directories |
| :--- | :--- | :--- | :--- |

---

## 2. Core Architectural Decisions (`ADR-027`–`ADR-031` & M5 Benchmark Correction)

1. **ADR-027 — Reprioritized Roadmap (Rasterization, Streaming & Pacing Before Milestone 10 DXR) & 3-Layer Synthetic Guest Command Architecture:**
   - Update `development-roadmap.md` so Milestone 6 delivers complete synthetic rasterization/compute execution, `ExecuteIndirect`, async streaming, DXGI presentation, frame pacing, and telemetry, while **Production DXR moves to Milestone 10** (retaining extensible enum values such as `PipelineKind::RaytracingUnsupportedInM6` returning `UnsupportedFeature`).
   - Explicitly separate: (1) **Guest-Visible Synthetic Command Packet Stream** (`GuestCommandPacket` in guest memory — **explicitly documented as an original Project Zero synthetic vocabulary, NOT undocumented Xbox GPU packets**), (2) **Validated Runtime Command Stream** (`ValidatedCommandList` resolving handles, checking subresource/buffer/stride/root-sig bounds, and binding `RetirementManager` dependencies), and (3) **Lowering** via `DirectD3d12CommandRecorder` (correctness baseline) or opt-in `LinearCommandIrRecorder` (supporting an independently configurable conservative redundant/adjacent barrier-coalescing pass verified bit-equivalent against Direct lowering).
2. **ADR-028 — Deterministic Pipeline State Cache (`ID3D12PipelineLibrary1` + Async Preparation) & Validated `ExecuteIndirect`:**
   - Canonical 128-bit `PipelineCacheKey` hashing shader DXIL bytes + full pipeline state + root-signature layout; concurrent `ContentionSharedMutex` lookup; async worker PSO compilation (`compile_graphics_async`) allowing non-blocking fallback material rendering until ready; fence-gated PSO/root-signature retirement via `RetirementManager`.
   - Persistent serialized cache blob (`ID3D12PipelineLibrary1` where driver supports it, with validated PSO blob serialization fallback) wrapped in a strict envelope header (`magic`, `runtime_version`, `vendor_id`, `device_id`, `driver_version`, `arch_bits`, `fnv1a64_payload_crc`): **any mismatch or corruption deterministically invalidates/rejects the cache entry rather than reusing it silently**.
   - `ExecuteIndirect` supports `Draw`, `DrawIndexed`, `Dispatch`, root constants, and VB/IB/CBV/SRV/UAV argument views, strictly validating stride, 4-byte alignment, argument ordering (state-changing args before draw/dispatch + valid `ID3D12RootSignature*`), `max_command_count` buffer bounds, optional `count_buffer` bounds/non-overlap, and explicit `UAV -> INDIRECT_ARGUMENT` transitions.
3. **ADR-029 — Subresource Hazard Tracker & 10-State Bounded Asset Streaming Engine:**
   - `SubresourceStateTracker` tracks per-`(mip, slice, plane)` states (`D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES` fast path when uniform; automatic split on per-mip streaming transitions), RAW/WAR/WAW (`UAV` barriers), `Aliasing` barriers, `INDIRECT_ARGUMENT` transitions, and `Copy` queue common-state rules. Legacy D3D12 barriers are the baseline; capability-gated Enhanced Barriers (`ID3D12GraphicsCommandList7` if available in SDK/runtime, else documented SDK `10.0.22621.0` boundary) are independently toggleable.
   - `AssetStreamer` bridges `pz::kernel::AsyncIoEngine` -> bounded upload staging budget (backpressure without blocking render threads) -> `Copy` queue multi-mip `GetCopyableFootprints` (`512 B` placement, `256 B` pitch) uploads -> `Copy -> Direct` fence visibility -> `DescriptorSystem` publication across **all 10 mandatory states**:
     `Requested -> Reading -> CpuDataAvailable -> UploadPending -> GpuTransferSubmitted -> GpuResourceAvailable -> DescriptorPublished -> Retiring -> Reclaimed` (plus `FailedOrCanceled`).
     **Hard Invariant:** `get_ready_descriptor_or_fallback()` NEVER exposes the asset's SRV before `DescriptorPublished` (which requires GPU visibility satisfaction!), returning the pre-published synthetic fallback checkerboard SRV beforehand.
4. **ADR-030 — Windowed Flip-Model DXGI Presentation & Waitable Frame Pacing Controller:**
   - Windowed `HWND` (`WS_OVERLAPPEDWINDOW`, never exclusive fullscreen, no frame generation) + `DXGI_SWAP_EFFECT_FLIP_DISCARD` (`2` or `3` buffers), independent off-screen scene render resolution composited with HUD onto swapchain back-buffer, safe `ResizeBuffers` (releasing **all** back-buffer `ComPtr`s and waiting on swapchain presentation fences first!), VSync on/off + capability-gated `DXGI_PRESENT_ALLOW_TEARING`, `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` (`SetMaximumFrameLatency(1..3)`), minimized / `DXGI_STATUS_OCCLUDED` handling, and distinct telemetry for **(a) GPU Render Completion**, **(b) CPU `Present()` Call Duration**, and **(c) Observed Display Refresh (`IDXGISwapChain::GetFrameStatistics`)**.
   - `FramePacer` supports `1, 2, 3` frames-in-flight and `Uncapped / 30 / 60 / 120` FPS targets using the DXGI frame-latency waitable handle + per-handle `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` (zero busy-spin loops, zero per-frame `wait_for_gpu_idle()`). Records **Loading**, **Warm-Up**, and **Steady-State** windows separately, **never excludes slow frames**, and documents exact `1% low FPS` (`1000.0 / P99_frametime_ms` AND mean of slowest `1%` frames — report both clearly!) and `0.1% low FPS` (`1000.0 / P99.9_frametime_ms` AND mean of slowest `0.1%` frames).
5. **ADR-031 — Unified 13-Stage Frame Telemetry & Section 14 Benchmark Methodology Correction:**
   - Bounded ring-buffer telemetry covering all 13 runtime stages, PIX command/CPU markers, Windows SDK `TraceLoggingProvider.h` ETW events, documented zero-dependency compile-time Tracy C-API hook seam, JSON export, and measured telemetry-on vs telemetry-off overhead.
   - **Section 14 M5 Suballocation Correction:** Explicitly separate and benchmark (1) heap metadata block suballocation (`~hundreds of ns`, metadata-only), (2) `ID3D12Device::CreatePlacedResource` in a pre-resident heap, (3) `ID3D12Device::CreateCommittedResource` (heap + implicit `MakeResident`), (4) resource creation + upload/clear initialization, (5) explicit `MakeResident`/`Evict` residency cost, and (6) deferred `RetirementManager` reclamation. Add a formal clarification note to `docs/benchmarks/milestone-5-graphics-benchmarks.md` and `decisions.md` so metadata/suballocation timings are never conflated with full OS-resident resource creation + initialization.

---

## 3. Shared Interface & Build Contract

### 3.1 Extensions to Existing M5 Headers (memory subsystem & performance & architecture)
- `include/pz/graphics/gpu_memory.hpp` (memory subsystem):
  - Add `std::uint16_t mip_levels{1}; std::uint16_t array_size{1};` to `GpuTexture2DDesc` (default `1` preserves 100% M5 compatibility!).
  - Add `struct SubresourceFootprintInfo { std::uint64_t offset{0}; std::uint32_t width{0}; std::uint32_t height{0}; std::uint32_t row_pitch{0}; std::uint32_t num_rows{0}; std::uint64_t total_bytes{0}; };` and `query_texture_footprints(const GpuTexture2DDesc&, std::span<SubresourceFootprintInfo> out) -> core::Result<std::uint64_t>`.
  - Expose separate `allocate_placed_block_metadata_only` / breakdown helpers for Section 14 benchmarking.
- `include/pz/graphics/command_submission.hpp` (memory subsystem):
  - Extend `ICommandRecorder` (`DirectD3d12CommandRecorder` & `LinearCommandIrRecorder`) with:
    - `virtual void set_index_buffer(const D3D12_INDEX_BUFFER_VIEW* view) noexcept = 0;`
    - `virtual void draw_indexed_instanced(std::uint32_t index_count, std::uint32_t instance_count, std::uint32_t start_index = 0, std::int32_t base_vertex = 0, std::uint32_t start_instance = 0) noexcept = 0;`
    - `virtual void execute_indirect(ID3D12CommandSignature* cmd_sig, std::uint32_t max_cmd_count, ID3D12Resource* arg_buffer, std::uint64_t arg_offset, ID3D12Resource* count_buffer = nullptr, std::uint64_t count_offset = 0) noexcept = 0;`
  - Add `bool enable_ir_barrier_coalescing{false}` option on `LinearCommandIrRecorder` / `CommandContextPool`.
- `include/pz/graphics/gpu_coherency.hpp` (memory subsystem):
  - Retain `ADR-012`/`ADR-024` 6-class support + deterministic rejection of Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`). Ensure `ScopedEpochPageTrap` serializes concurrent multi-thread alias faults + rearming cleanly under `trap.protect_lock` and exposes per-frame delta counters (`virtual_protect_calls`, `page_trap_faults`, `shadow_diff_scan_ns`, `uploaded_bytes`).

### 3.2 New M6 Headers (`include/pz/graphics/`)
1. `subresource_state.hpp` (memory subsystem): `SubresourceStateTracker` (per-mip/slice/plane state tracking, `require_state`, `record_uav_write`, `record_aliasing`, `emit_barriers(ICommandRecorder&)`).
2. `pipeline_cache.hpp` (memory subsystem): `RootSignatureDesc` / `GraphicsPipelineDesc` / `ComputePipelineDesc`, `PipelineCache` (in-memory concurrent lookup, `compile_graphics_async`, validated disk `save_cache_blob` / `load_cache_blob` checking adapter/driver/version/CRC, fence-retired destruction, hit/miss/compile-time metrics).
3. `execute_indirect.hpp` (memory subsystem): `IndirectArgDesc`, `IndirectSignatureDesc`, `IndirectExecutionManager` (`create_signature`, `validate_and_record_indirect` verifying alignment, stride, bounds, root-sig match, `UAV -> INDIRECT_ARGUMENT` state, and retirement deps).
4. `guest_command_stream.hpp` (memory subsystem): `GuestCommandOpcode`, POD `GuestCommandHeader` & packet structs, `GuestCommandValidator` (`validate_stream` -> `ValidatedCommandStream`), and `execute_validated_stream(const ValidatedCommandStream&, ICommandRecorder&)`.
5. `asset_streamer.hpp` (performance & architecture): `StreamAssetState` (all 10 states), `StreamTextureDesc` / `StreamBufferDesc`, `AssetStreamer` (`request_texture_stream`, `request_buffer_stream`, `cancel_stream`, `evict_asset`, `pump()`, `get_descriptor_or_fallback`, bounded staging bytes, priority queue `Low/Normal/High`, metrics).
6. `swapchain_presenter.hpp` (performance & architecture): `SwapchainConfig` (`width`, `height`, `buffer_count` 2 or 3, `vsync`, `allow_tearing`, `max_frame_latency` 1..3, `headless_offscreen_fallback` only if explicitly requested for headless unit tests while windowed DXGI tests use real `HWND` + `IDXGISwapChain3`), `PresentTimings` (`present_call_ns`, `observed_sync_qpc_ns`, `occluded`, `present_count`), `SwapchainPresenter` (`pump_window_messages`, `wait_for_frame_latency`, `acquire_back_buffer`, `present`, `resize`, `save_rgba8_png` via Windows WIC `windowscodecs.lib`).
7. `frame_pacer.hpp` (performance & architecture): `PacingPhase::{Loading, Warmup, SteadyState}`, `FramePacerConfig` (`frames_in_flight` 1..3, `target_fps` 0/30/60/120), `FrameDistributionStats` (`frame_count`, `mean_fps`, `median_ms`, `p95_ms`, `p99_ms`, `p99_9_ms`, `low_1pct_fps_percentile`, `low_1pct_fps_mean_slowest`, `low_0_1pct_fps_percentile`, `low_0_1pct_fps_mean_slowest`, `variance_ms2`), `FramePacer`.
8. `frame_telemetry.hpp` (performance & architecture): `TelemetryStage` (all 13 stages), `FrameTelemetrySample`, `FrameTelemetryCollector` (bounded ring, configurable enable toggle, PIX markers, ETW `TraceLoggingWrite`, JSON export).

### 3.3 Shaders, Application, Screenshots & Two-Wave Verification Protocol (build & test & independent verification)
- **DXC Shaders (`shaders/`):**
  - `scene_mesh_vs_ps.hlsl` (`vs_6_0` + `ps_6_0`): 3D perspective camera + directional/ambient lighting + instanced world transform + multi-mip `Texture2D` + anisotropic/trilinear `SamplerState` + dynamic CBV.
  - `scene_cull_indirect_cs.hlsl` (`cs_6_0`): Compute shader updating/culling procedural instance transforms and emitting `D3D12_DRAW_INDEXED_ARGUMENTS` + atomic instance count into UAV buffer for `ExecuteIndirect`!
  - `hud_overlay_vs_ps.hlsl` (`vs_6_0` + `ps_6_0`): Renders crisp embedded `8x8` ASCII bitmap font + live frametime bar graph + `"PROJECT ZERO v0.6.0 — SYNTHETIC D3D12 WORKLOAD"` header + all 10 required live telemetry readouts directly onto the back-buffer!
- **CMake Targets:** Link `windowscodecs` (`windowscodecs.lib` + `ole32.lib` + `user32.lib`) on `pz_graphics`. Build `payload_m6_scene_app` (freestanding C guest scene logic, NO ASan!), `pz_synthetic_scene_app` (`src/app/synthetic_scene_app.cpp`), `pz_m6_tests` (`gtest_discover_tests`), and `pz_m6_benchmarks` (`benchmarks/m6_execution_pacing_bench.cpp`).
- **Actual Screenshots (`docs/screenshots/` + Swarm UI):**
  - Capture genuine rendered lossless PNGs via WIC (`docs/screenshots/m6_synthetic_scene_1080p_steady.png`, `docs/screenshots/m6_synthetic_scene_1440p_indirect.png`, `docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png`) and copy to `<appData>/brain/<worker-conv-id>/` with `Screenshot: <abs_path> | <caption <= 10 words>` on its own board post line!
- **MANDATORY TWO-WAVE EXECUTION FOR THE >= 30-MINUTE STRESS TEST:**
  - **Wave 1:** Implement all M6 code, fast unit/integration CTest suites (`Debug`, `Release`, `RelWithDebInfo`, `ASan` with D3D12 Debug Layer + GBV), screenshots, and 720p/1080p/1440p/2160p benchmarks vs minimal native D3D12 reference. independent verification completes full Stage 1 & Stage 2 line-by-line audit and verifies **0 defects** across all 4 configs first!
  - **Wave 2:** Once independent verification confirms Wave 1 has **0 defects**, the build & test subsystem executes the single continuous **`>= 30-minute` (`1,815 seconds`)** sustained rendering + continuous async asset streaming/eviction/re-streaming stress run . the performance & architecture baseline documents the 30-minute time-series summary in `docs/benchmarks/milestone-6-execution-benchmarks.md`, and independent verification audits the 30-minute memory/VRAM/frametime stability before posting `the architecture lead [done]`!
