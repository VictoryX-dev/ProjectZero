# Project Zero — Milestone 6 Independent Verification & Correctness Report

**Milestone:** Milestone 6 (`v0.6.0-graphics-execution`) — Graphics Execution, Presentation, Streaming & Frame Pacing  
**Baseline Tag Verified:** `v0.5.0-graphics-foundation` (`c1c168416ae6c4115a89a71073dec138ba7f44b8`)  
**Verifier Role:** Independent Verification & Correctness Engineer (independent verification, strict read-only across all runtime/test/benchmark/architecture files)  
**Specification Audited:** [`docs/architecture/milestone-6-graphics-execution-spec.md`](../architecture/milestone-6-graphics-execution-spec.md)  
**Verdict:** **PASS — SIGNED OFF FOR MILESTONE 6 APPROVAL (Stage 1 + Wave 1 + Wave 2 Complete; 0 Unresolved Defects)**

> **Honest Scope & Evidence Notice (`ADR-007`):**  
> - All claims below are strictly labeled `[VERIFIED]` (directly observed in source, compiler/CTest output, GPU readbacks, rendered PNGs, or telemetry JSON on this host), `[INFERRED]`, or `[UNKNOWN]`.  
> - Project Zero **does not** execute retail Xbox Series S/X game binaries or console graphics drivers. All FPS, frame-time, and endurance metrics in Milestone 6 measure a **synthetic D3D12 3D lit textured/instanced/indirect + HUD + async-streaming + guest-payload workload** running through Project Zero's own host-native stack (`pz_core`, `pz_platform_vm`, `pz_memory`, `pz_exec`, `pz_kernel`, `pz_graphics`).  
> - **DXR / Raytracing** remains explicitly deferred to Milestone 10 (`ADR-027`); raytracing PSOs and command opcodes deterministically fail with `ErrorCategory::UnsupportedFeature`.  
> - **Coherency Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`)** remains explicitly open and unsupported (`ADR-012` / `ADR-024`) and deterministically returns `ErrorCategory::UnsupportedFeature`.  
> - **`clang-cl.exe` is absent on this host (`[VERIFIED]` via `where.exe clang-cl -> CLANG_CL_NOT_FOUND`)**; all 4 verification builds were compiled and verified under MSVC (`cl.exe 19.42.34436.0`) + MASM64 (`ml64.exe 14.42.34436.0`) + `dxc.exe` (`Windows Kits 10.0.22621.0`).

---

## 1. Host Verification Environment (`[VERIFIED]`)

| Component | Verified Value |
| :--- | :--- |
| **Operating System** | Windows `10.0` (Build `26300`), x86-64, QPC `10,000,000 Hz` |
| **CPU** | AMD Ryzen 9 9950X3D (16 cores / 32 threads, dual CCD) |
| **GPU Adapter** | AMD Radeon RX 9070 XT 16 GB (`VID=0x1002`, `DID=0x7550`, `Software=no`) |
| **D3D12 Capabilities** | Feature Level `12_2` (`0xc200`), Shader Model `6.7` (`0x67`), `GPU_UPLOAD=yes`, `ReBAR_L1=yes`, `EnhancedBarriers=yes`, DXGI Local Budget `15,419 MiB` |
| **Validation Layers** | `d3d12SDKLayers.dll` active (`ID3D12Debug` + GPU-Based Validation + `ID3D12InfoQueue` + live-object leak reporting) |
| **Toolchain** | MSVC `19.42.34436.0`, MASM64 `14.42.34436.0`, `dxc.exe` (`10.0.22621.0`), Ninja + CMake `3.29`, `PZ_WARNINGS_AS_ERRORS=ON` (`/W4 /WX`). `clang-cl.exe`: **absent on host** |

---

## 2. Stage 1 — Independent Architectural & Roadmap Review (`[VERIFIED]` — PASS)

All 7 living architecture documents (`overview.md`, `subsystem-boundaries.md`, `memory-model.md`, `concurrency-model.md`, `graphics-model.md`, `development-roadmap.md`, `decisions.md`) and the Milestone 5 benchmark clarification note (`docs/benchmarks/milestone-5-graphics-benchmarks.md`) were audited line-by-line against `milestone-6-graphics-execution-spec.md`:

- **`ADR-027` (Deferred DXR to Milestone 10):** Recorded in `decisions.md`, `graphics-model.md`, `overview.md`, `subsystem-boundaries.md`, and `development-roadmap.md` (Milestone 10 slot). Verified enforced in code (`PipelineCache` + `GuestCommandValidator` return `UnsupportedFeature`).
- **`ADR-028` (3-Layer Guest Command Stream, PSO Cache & `ExecuteIndirect` Safety):** Documented cleanly with strict separation between untrusted guest command wire format, validated execution layer, and direct/IR D3D12 lowering; PSO identity hashing + envelope invalidation + `ExecuteIndirect` validation documented.
- **`ADR-029` (10-State `AssetStreamer` Lifetime & Bounded Staging):** All 10 states (`Requested`, `Reading`, `CpuDataAvailable`, `UploadPending`, `GpuTransferSubmitted`, `GpuResourceAvailable`, `DescriptorPublished`, `EvictionPending`, `Reclaimed`, `FailedOrCanceled`) documented with the hard invariant that a streamed SRV is never published before Copy-queue completion and Direct-queue visibility, and fallback checkerboard SRV is returned beforehand.
- **`ADR-030` (Flip-Model Presentation, Waitable `FramePacer`, `1%/0.1%` Low FPS & Telemetry):** Documented with zero `timeBeginPeriod`, zero `wait_for_gpu_idle()` in steady state, explicit `Loading`/`Warmup`/`SteadyState` phase isolation, both `1%`/`0.1%` low FPS definitions without ever discarding slow outlier frames, and bounded O(1) histogram telemetry.
- **`ADR-031` (Section 14 6-Part Allocation Taxonomy & M5 `600 ns` Clarification):** Verified both in `decisions.md` / `memory-model.md` and as an explicit clarification note in `docs/benchmarks/milestone-5-graphics-benchmarks.md` distinguishing metadata suballocation, `CreatePlacedResource` on a pre-resident heap, `CreateCommittedResource`, placed+DMA init, WDDM `Evict`/`MakeResident`, and deferred retirement.
- **Lock Hierarchy (`concurrency-model.md`):** Extended cleanly across `Levels 0.3–6.0` with no cycle introductions (`AssetStreamer` Level `0.35`, `SwapchainPresenter` Level `0.40`, `PipelineCache` Level `0.45`, `IndirectExecutionManager` Level `0.48`, `CommandContextPool` Level `0.68`, `FramePacer` Level `5.5`, `FrameTelemetryCollector` Level `6.0`).
- **Coherency Class 7 (`ADR-012` / `ADR-024`):** Remains explicitly documented as open/unsupported with zero false claims.

---

## 3. Wave 1 — Code Audit, 13-Dimension Correctness Matrix & Defects Resolved (`[VERIFIED]`)

### 3.1 Defects Caught by Independent Audit & Verified Fixed Prior to Sign-Off

Every defect discovered during line-by-line review of Milestone 6 shaders, runtime modules, app, and tests was reported directly to the owning author, patched, and re-verified under all 4 build presets:

| # | Area / File | Defect Identified During Independent Audit | Owner & Verification Status |
| :-: | :--- | :--- | :--- |
| 1 | `shaders/scene_cull_indirect_cs.hlsl` | Initial compute shader used `gResetCounterInThread0` + `GroupMemoryBarrierWithGroupSync()`, which only synchronizes within threadgroup 0 and races when `gInstanceCount > 128` (`>1` threadgroup). | Fixed by the build & test subsystem: host clears indirect args/count via `CopyBufferRegion` prior to dispatch; shader uses atomic `InterlockedAdd(4u, 1u, slot)` + `slot == 0u` metadata store. **Verified.** |
| 2 | `src/graphics/pipeline_cache.cpp` | (a) Unbounded `async_jobs` map retention of `OwnedGraphicsDesc` DXIL bytecode copies; (b) `retire_pipeline` / `retire_root_signature` erased map entries before `retirement.retire()` succeeded, risking premature COM release on OOM/error. | Fixed by the memory subsystem: clears `OwnedGraphicsDesc` immediately on worker dequeue + bounds retained async jobs (`kMaxRetainedAsyncJobs = 256`); restores map entries if `retirement.retire()` fails. **Verified.** |
| 3 | `src/graphics/command_submission.cpp` | `LinearCommandIrRecorder` barrier coalescing could merge across `ALL_SUBRESOURCES` vs per-subresource scope conflict and could cancel `UNORDERED_ACCESS -> X -> UNORDERED_ACCESS` round-trips without emitting an ordering UAV barrier. | Fixed by the memory subsystem: flushes on subresource-scope conflict and lowers `UAV -> X -> UAV` round-trips into an explicit `uav_barrier`. **Verified.** |
| 4 | `src/graphics/execute_indirect.{hpp,cpp}` & `guest_command_stream.cpp` | Direct-queue Compute `ExecuteIndirect` validated against `bound_gfx_rs` instead of `bound_cmp_rs`; `ResourceTransition` inside `validate_stream` lacked queue-legal state validation. | Fixed by the memory subsystem: added `is_dispatch_signature()` to select `bound_cmp_rs` vs `bound_gfx_rs` and enforced queue-legal state validation for `ResourceTransition`. **Verified.** |
| 5 | `src/graphics/subresource_state.cpp` | Non-uniform `kAllSubresources` re-merge into `UNORDERED_ACCESS` could skip a UAV barrier when `pending_uav_hazard` was set and at least one subresource was already `UNORDERED_ACCESS`. | Fixed by the memory subsystem: emits `BarrierKind::Uav` on re-merge into `UNORDERED_ACCESS` when `pending_uav_hazard` is active. **Verified.** |
| 6 | `src/graphics/asset_streamer.cpp` | (a) Dead-code early `return {}` prevented `async_io->cancel_request()` from running outside `s.mutex`; (b) evicting an asset in `GpuTransferSubmitted` leaked `staging_bytes_reserved`; (c) missing `upload_in_progress` guard in Phase 4 & descriptor cleanup on concurrent cancel/evict in Phase 3; (d) transient IOCP `query_completion()` `InvalidState` race right after `query_state() == TerminalCompleted` (caught by the build & test subsystem under ASan/RelWithDebInfo). | Fixed by the performance & architecture baseline: all 4 issues resolved cleanly; `pump()` retries `InvalidState` on next tick while keeping staging VA pinned. **Verified across 4-config 5× stress + 30.25-min endurance.** |
| 7 | `src/graphics/swapchain_presenter.cpp` | Missing `DXGI_CREATE_FACTORY_DEBUG` when debug layer active; `capture_resource_to_png` needed fence dependency on `retire_resource` if `wait_for_epoch_cpu` failed; post-`Present()` Direct-queue fence flush needed before `ResizeBuffers()`/`shutdown()`. | Fixed by the performance & architecture baseline. **Verified (0 `InfoQueue` errors, 0 live D3D12 leaks).** |
| 8 | `src/graphics/command_submission.cpp` | `CommandContextPool::reclaim_queue_unlocked()` moved completed command lists to `ready` without calling `Reset()`, causing parked command lists to retain internal D3D12 COM refs to swapchain back buffers and triggering a Debug Layer `0x87D` break on `IDXGISwapChain3::ResizeBuffers()`. | Fixed by the memory subsystem: `reclaim_queue_unlocked()`, `reclaim_completed()`, and `return_unsubmitted()` immediately `Reset()` completed/unsubmitted allocators+lists (`is_open_and_clean = true`), and `shutdown()` closes parked open lists cleanly. **Verified across all 4 configs × 5× stress.** |
| 9 | `src/graphics/frame_pacer.cpp` & `src/app/synthetic_scene_app.cpp` | `synthetic_scene_app.cpp` called `pacer->set_phase(...)` on every frame and `FramePacer::set_phase()` unconditionally wiped `has_last_end = false` and `next_target_deadline_ns = 0`, excluding `begin_frame()` pacing waits from frame intervals and disabling `--target-fps`. Additionally, calling `compute_stats()` every frame sorted up to 65,536 doubles per frame in the hot loop, and spawning a guest OS thread every 60 frames would skew P99 over 30 minutes. | Fixed by the performance & architecture baseline (`set_phase`/`set_target_fps` idempotent early-return) and the build & test subsystem (phase transitions only on `0`/`10`/`30`, HUD stats cached every 30 frames, wall-clock 1 Hz guest payload ticks, `.has_value()` guards, `errors`/`device_lost`/`minute: 0` JSON fields, and 3 screenshots re-captured). **Verified.** |

### 3.2 Section 16 — 13-Dimension Verification Checklist (`[VERIFIED]`)

| # | Verification Dimension (Spec Section 16) | Status | Verification Evidence |
| :-: | :--- | :---: | :--- |
| 1 | 3-layer guest command semantics & validation | **PASS** | `M6CommandAndPsoTest.GuestCommandValidationAndBitExactDirectVsIrEquivalence` (truncated stream, illegal Copy-queue draw, DXR `UnsupportedFeature`, bit-exact Direct vs IR-coalesced render hash). |
| 2 | PSO cache identity, async compile, envelope invalidation & DXR rejection | **PASS** | `M6CommandAndPsoTest.PipelineCacheIdentityAsyncBlobEnvelopeAndDxrRejection` (128-bit key differentiation, 8-thread concurrent hits, async compile, blob save/load + corrupt CRC & bad magic rejection, DXR `UnsupportedFeature`). |
| 3 | `ExecuteIndirect` stride/alignment/bounds/root-sig/`INDIRECT_ARGUMENT` & GPU cull-to-draw | **PASS** | `M6SubresourceAndIndirectTest.ExecuteIndirectValidationAndComputeCullToDraw` + live 128-crystal compute-cull -> `ExecuteIndirect` in `pz_synthetic_scene_app` (0 GBV errors) and `pz_m6_benchmarks` (`0x696d9bad55b75b41` bit-exact match vs native D3D12). |
| 4 | Per-mip subresource state tracking, UAV/aliasing barriers & illegal queue rejection | **PASS** | `M6SubresourceAndIndirectTest.PerMipSubresourceTrackingAndIllegalQueueTransitions` (4-mip texture footprint 512B/256B alignment, mip 0 split & re-merge, Copy/Compute illegal state rejections, 0 GBV errors). |
| 5 | Cross-queue `Copy -> Compute -> Direct` synchronization | **PASS** | Verified in `AssetStreamer` (`copy_queue` -> `direct_queue.insert_gpu_wait`) + M5/M6 multi-queue tests (`pz_graphics_tests`, `pz_m6_tests`) under Debug Layer + GBV with 0 synchronization errors. |
| 6 | 10-state `AssetStreamer` lifetimes & fallback-before-publication invariant | **PASS** | `M6StreamingAndCoherencyTest.AssetStreamerTenStatesFallbackDiskIoBackpressureAndEviction` (disk async I/O + 64 KiB staging backpressure + cancel + eviction reverting immediately to fallback) + visual checkerboard fallback screenshot + 33,605 stream/evict cycles in 30-min stress. |
| 7 | Descriptor ring/bindless safety & persistent span recycling | **PASS** | Verified in `descriptors.cpp` (`return_persistent_span_unlocked` coalescing) + flat `11 -> 11` descriptors across 33,605 publish/evict cycles and 20.33M frames. |
| 8 | Sustained 6-class coherency, concurrent multi-writer alias traps & Class 7 rejection | **PASS** | `M6StreamingAndCoherencyTest.ConcurrentScopedPageTrapWritersAndClass7Rejection` (4 concurrent writers across primary & alias VA views, exact `16 KiB` dirty upload delta, `Class 7 -> UnsupportedFeature`). |
| 9 | DXGI flip-model swapchain, waitable latency & safe `ResizeBuffers` / zero leaks | **PASS** | `M6SwapchainPacingAndSceneTest.WindowedSwapchainPresentResizeAndZeroLeaks` (`640×360 -> 800×600` resize after present, `0` `InfoQueue` errors, `0` live D3D12 objects on shutdown). |
| 10 | Waitable `FramePacer` phases, `1%/0.1%` low FPS (no dropped slow frames) & `FrameTelemetry` | **PASS** | `M6SwapchainPacingAndSceneTest.FramePacerPhasesLowFpsMathAndTelemetryRing` (100 ms outlier retained, both `1%`/`0.1%` definitions verified, bounded ring + JSON export) + `18.8 ns` P50 overhead in Release bench. |
| 11 | 720p–4K benchmark parity vs native D3D12, Section 14 6-part breakdown & M5 4T P99.9 investigation | **PASS** | Independently reproduced via `msvc-release/pz_m6_benchmarks.exe` (Section 6 below); all 4 render paths match pixel-for-pixel (`0x696d9bad55b75b41`). |
| 12 | Visual inspection of rendered 3D scene PNG screenshots | **PASS** | All 3 PNGs in `docs/screenshots/` visually inspected directly via image viewer (Section 4 below). |
| 13 | Full M1–M6 regression matrix (`Debug`, `Release`, `RelWithDebInfo`, `ASan` + GBV + 0 unrelated diffs) | **PASS** | `87/87` CTest × `5×` stress across all 4 isolated builds (`1,740/1,740` executions), `pz_synthetic_scene_app --frames=60 --debug-layer=1` (`0` GBV errors), `0` M1–M4 diffs, `0` touches to presentation files. |

---

## 4. Visual Screenshot Verification (`[VERIFIED]`)

All three Release screenshots generated by `pz_synthetic_scene_app.exe --capture-screenshots` were visually inspected directly:

1. **[`docs/screenshots/m6_synthetic_scene_1080p_steady.png`](../screenshots/m6_synthetic_scene_1080p_steady.png)** (`1920×1080`, steady-state): Crisp 3D perspective lit scene with cyan tiled floor grid, 8 shaded pillars, central illuminated crystal, and 128 colored/textured indirect-drawn orbiting crystals (`D32_FLOAT` depth testing clearly active). Top-left bordered HUD cleanly displays all 10 live metrics (`PROJECT ZERO v0.6.0 - SYNTHETIC D3D12 WORKLOAD`, `RES: 1920x1080 | FiF: 2 | Mode: CommandIR`, `FPS: 6628.2 | Frame: 0.15 ms (N=41)`, `P95: 0.27 ms | P99: 0.32 ms | P99.9: 0.33 ms`, `1% Low: 3121.5 FPS | 0.1% Low: 3009.5 FPS`, `GPU Cull+Draw: Active | Indirect: 128 crystals`, `Draws: 10 + Indirect | Dispatches: 1`, `PSO Hits: 0 | Miss: 3`, `Stream Pub: 2 | Evict: 0 | Staging: 0 KiB`, `VRAM: 122/15419 MiB | WS: 98 MiB | Res: 16`), with a live frametime bar graph in the top-right box.
2. **[`docs/screenshots/m6_synthetic_scene_1440p_indirect.png`](../screenshots/m6_synthetic_scene_1440p_indirect.png)** (`2560×1440`, indirect instanced): Cleanly scaled 1440p rendering of the identical 3D lit scene and 128 indirect orbiting crystals (`FPS: 6224.7 | Frame: 0.16 ms (N=41)`, `P95: 0.21 ms | P99: 0.23 ms | P99.9: 0.23 ms`, `1% Low: 4437.1 FPS | 0.1% Low: 4389.3 FPS`, `VRAM: 154/15419 MiB | WS: 124 MiB | Res: 16`).
3. **[`docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png`](../screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png)** (`1920×1080`, fallback-only prior to async streaming publication): Visibly renders the high-contrast magenta/dark checkerboard fallback texture across the floor, all 8 pillars, central crystal, and all 128 indirect orbiting crystals (`Stream Pub: 0 | Evict: 0 | Staging: 0 KiB`, `VRAM: 121/15419 MiB | WS: 137 MiB | Res: 14`), visually confirming the `ADR-029` invariant that unstreamed assets safely bind the fallback SRV rather than uninitialized/untransitioned GPU memory.

---

## 5. Independent 4-Configuration Clean Build & 5× Stress CTest Matrix (`[VERIFIED]`)

All 4 builds were configured from scratch in isolated verifier directories with `-G Ninja -DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded -DPZ_BUILD_TESTS=ON -DPZ_BUILD_BENCHMARKS=ON -DPZ_WARNINGS_AS_ERRORS=ON` (`231/231` build targets including all 10 DXIL shaders, 13 freestanding guest PE payloads including `payload_m6_scene_app.dll`, `pz_synthetic_scene_app.exe`, `pz_m6_benchmarks.exe`, and all 6 test suites totaling **87 CTest cases**):

| Isolated Build Directory | Configuration | Warnings (`/W4 /WX`) | Single CTest Run | 5× Stress (`--repeat until-fail:5`) | Real Time (5×) | Result |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: |
| `msvc-debug` | `Debug` | **0** | **87/87 PASS** | **435/435 PASS** | `20.13s` | **PASS** |
| `msvc-release` | `Release` | **0** | **87/87 PASS** | **435/435 PASS** | `19.26s` | **PASS** |
| `msvc-relwithdebinfo` | `RelWithDebInfo` | **0** | **87/87 PASS** | **435/435 PASS** | `19.18s` | **PASS** |
| `msvc-asan` | `RelWithDebInfo` + `PZ_ENABLE_ASAN=ON` | **0** | **87/87 PASS** | **435/435 PASS** | `40.17s` | **PASS (0 ASan errors)** |

Additional independent checks executed on `msvc-release/pz_synthetic_scene_app.exe`:
- `--frames=60 --debug-layer=1` (live D3D12 Debug Layer + GBV across full 3D compute-cull + `ExecuteIndirect` + streaming + HUD + flip-model present): **`GBV_EXIT=0` (`0` `ID3D12InfoQueue` errors)**.
- `--stress-duration-sec=5 --json-out=msvc-release/smoke5s.json`: **`STRESS5S_EXIT=0`** (`34,591` frames, `6,922.8 FPS`, `errors=0`, `device_lost=0`, `guest_payload_ticks=5`).
- `git diff --name-status v0.5.0-graphics-foundation`: Confirmed **0 modifications** to Milestone 1–4 runtime/test/benchmark/verification files and **0 modifications** to repository presentation files (`.github/**`, `README.md`, `CHANGELOG.md`, `LICENSE`, `CONTRIBUTING.md`, `SECURITY.md`, `CODE_OF_CONDUCT.md`, `SUPPORT.md`).
- Note on `M6SwapchainPacingAndSceneTest.FullStackGuestPayloadM6SceneAppExecution`: runs with D3D12 Debug Layer enabled (`info_queue_error_count() == 0`, `report_live_device_objects_summary() == 0`) and GBV disabled on that single guest-payload test, while all other 8/9 `pz_m6_tests` and the `pz_synthetic_scene_app --debug-layer=1` check run with both Debug Layer and GBV enabled (`0` errors).

---

## 6. Independent RX 9070 XT Release Benchmark Reproduction (`[VERIFIED]`)

Executed `msvc-release/pz_m6_benchmarks.exe` independently in isolated build environment and cross-checked against [`docs/benchmarks/milestone-6-execution-benchmarks.md`](../benchmarks/milestone-6-execution-benchmarks.md):

### 6.1 720p–4K 3D Lit Multi-Mip Scene Parity vs Minimal Native D3D12 Reference (Synthetic Workload, NOT Retail Xbox FPS)

- **720p Bit-Exact Pixel Equivalence Checksum (`[VERIFIED]`):**  
  `Native = 0x696d9bad55b75b41` | `Direct = 0x696d9bad55b75b41` | `CommandIR = 0x696d9bad55b75b41` | `ExecuteIndirect = 0x696d9bad55b75b41` -> **ALL 4 BIT-EXACT MATCH**.

| Resolution / Workload | Native D3D12 Ref (Mean FPS / P50 / P99) | `pz_direct_stream` (Mean FPS / P50 / P99) | `pz_command_ir_coal` (Mean FPS / P50 / P99) | `pz_cull+execute_indirect` (Mean FPS / P50 / P99) |
| :--- | :--- | :--- | :--- | :--- |
| **720p** (`1280×720`) | `24,062.5 FPS` / `0.036 ms` / `0.118 ms` | `22,081.9 FPS` / `0.041 ms` / `0.096 ms` | `21,751.4 FPS` / `0.044 ms` / `0.123 ms` | `18,728.7 FPS` / `0.051 ms` / `0.156 ms` |
| **1080p** (`1920×1080`) | `16,615.4 FPS` / `0.054 ms` / `0.235 ms` | `18,602.9 FPS` / `0.050 ms` / `0.137 ms` | `19,712.2 FPS` / `0.049 ms` / `0.135 ms` | `17,122.7 FPS` / `0.061 ms` / `0.148 ms` |
| **1440p** (`2560×1440`) | `15,423.1 FPS` / `0.063 ms` / `0.153 ms` | `15,842.2 FPS` / `0.059 ms` / `0.165 ms` | `16,401.5 FPS` / `0.056 ms` / `0.157 ms` | `14,867.3 FPS` / `0.065 ms` / `0.152 ms` |
| **4K** (`3840×2160`) | `11,162.9 FPS` / `0.088 ms` / `0.192 ms` | `11,353.1 FPS` / `0.086 ms` / `0.174 ms` | `12,206.8 FPS` / `0.079 ms` / `0.153 ms` | `11,325.7 FPS` / `0.087 ms` / `0.158 ms` |
| **1080p-512d** (512 draws) | `10,510.8 FPS` / `0.094 ms` / `0.169 ms` | `6,169.6 FPS` / `0.153 ms` / `0.269 ms` | — | `8,332.2 FPS` / `0.118 ms` / `0.223 ms` |
| **4K-512d** (512 draws) | `5,755.0 FPS` / `0.170 ms` / `0.279 ms` | `5,308.5 FPS` / `0.205 ms` / `0.431 ms` | — | **`5,996.9 FPS` / `0.165 ms` / `0.270 ms`** |

### 6.2 Section 14 6-Part Allocation Breakdown, `PipelineCache`, M5 4T P99.9 Investigation & Telemetry (`[VERIFIED]`)

- **Section 14 6-Part GPU Allocation (`64 KiB` / `1 MiB` P50):**
  1. Metadata suballoc only: `100.0 ns` / `100.0 ns` (`8.6M–8.8M ops/s`)
  2. `CreatePlacedResource` (pre-resident heap, no init): `600.0 ns` / `600.0 ns` (`1.27M–1.30M ops/s`)
  3. `CreateCommittedResource` (implicit heap + `MakeResident`): `253.45 µs` / `291.95 µs` (`~422×–487×` slower than Placed)
  4. Placed create + `memcpy` + Copy DMA upload init: `69.40 µs` / `128.30 µs`
  5. `Evict + MakeResident` WDDM residency pair: `7.60 µs` / `7.30 µs`
  6. Deferred retire + poll: `200.0 ns` / `200.0 ns` (`1.29M ops/s`)
- **`PipelineCache`:** Cold compile (12 permutations) `41.05 µs` P50; warm 1T hit `11.50 µs` P50 (`86,345 ops/s`); warm 4T concurrent hit `12.40 µs` P50 (`313,979 ops/s`); disk blob load+warm create `122.90 µs` (`2 KiB`, `ID3D12PipelineLibrary` active).
- **M5 4T Recording P99.9 Root-Cause Investigation (10,000 samples × 256 cmds):**
  - `cold_pool_unpinned`: `36.3 µs` P99.9 (`502.8 µs` max, `7,230/20,007` lock contentions)
  - `prewarmed_pool_unpinned`: `33.4 µs` P99.9 (`252.0 µs` max, `6,238/20,013` contentions)
  - `prewarmed_pool_CCD0_pinned`: `62.2 µs` P99.9 (`213.8 µs` max, `8,130/20,013` contentions)
  - `thread_local_CCD0_pinned`: **`9.1 µs` P99.9** (`56.5 µs` max, **`0/13` contentions**, `1.46M ops/s`) — confirms `PerQueuePool::mutex` contention (`~36%–41%` contention rate), not cross-CCD migration, drove M5 4T P99.9 tail variance.
- **`FrameTelemetryCollector` & `AssetStreamer`:** Disabled `6.2 ns` P50, Ring-only `18.8 ns` P50, Ring+ETW `18.8 ns` P50; `AssetStreamer` `256×256` 9-mip 10-state full cycle (100 iterations): `597.3 µs` P50, `pub=100`, `recl=100`, `peak_stg=351 KiB`.

---

## 7. Wave 2 — `>= 30-Minute` Sustained Endurance Audit (`[VERIFIED]`)

Audited [`docs/benchmarks/milestone-6-30min-stress.json`](../benchmarks/milestone-6-30min-stress.json) and Section 7 of [`docs/benchmarks/milestone-6-execution-benchmarks.md`](../benchmarks/milestone-6-execution-benchmarks.md) generated by the continuous Release run (`pz_synthetic_scene_app.exe --stress-duration-sec=1815 --json-out="docs/benchmarks/milestone-6-30min-stress.json"`):

| Endurance Acceptance Criterion | Verified Measurement (`milestone-6-30min-stress.json`) | Pass/Fail |
| :--- | :--- | :---: |
| **Authentic Wall-Clock Duration (`>= 1,800s`)** | **`1,815 s`** (`30.25 minutes`; `1,814,991.26 ms` `SteadyState` window; `31` minute samples `minute 0..30`) | **PASS** |
| **Continuous Frame Execution & Guest Stack Ticks** | **`20,328,974` total frames** (`20,328,944` `SteadyState`, `0` frames dropped) + **`1,815` full-stack `pz_exec`+`pz_kernel` guest payload ticks** | **PASS** |
| **Errors & Device-Loss Events** | **`0` errors**, **`0` device-loss events** | **PASS** |
| **Steady-State Frame-Time Distribution** | **`11,200.57 FPS`** mean (`mean = 0.0893 ms`, `median = 0.0829 ms`, `min = 0.0292 ms`, `P95 = 0.1547 ms`, `P99 = 0.1945 ms`, `P99.9 = 0.5949 ms`, `max = 4.8942 ms`, `var = 0.0020 ms²`) | **PASS** |
| **1% Low / 0.1% Low FPS (Both Definitions)** | `1% Low`: **`5,140.45 FPS`** (P99) / **`2,981.96 FPS`** (mean slowest 1%); `0.1% Low`: **`1,681.08 FPS`** (P99.9) / **`1,228.86 FPS`** (mean slowest 0.1%) | **PASS** |
| **DXGI Local VRAM Leak Check (`min 1 -> min 30`)** | `128,196,608 B` (`122.26 MiB`) -> **`128,196,608 B` (`122.26 MiB`)** (**`0` bytes drift** across every single minute `1..30`!) | **PASS** |
| **Process Working Set Leak Check (`min 1 -> min 30`)** | `105,144,320 B` (`100.27 MiB`) -> **`105,189,376 B` (`100.32 MiB`)** (`+44 KiB` net delta across 20.33M frames; peak `105,332,736 B` at min 5, declined to `105,189,376 B` by min 24–30) | **PASS** |
| **Active GPU Resources & Descriptors (`min 1 -> min 30`)** | Active Resources: **`16 -> 16`** (flat); Active CPU Descriptors: **`11 -> 11`** (flat) | **PASS** |
| **Continuous Async Streaming & Eviction Churn** | **`33,605` textures published / `33,603` textures evicted & reclaimed** (constant `2` active steady-state textures) | **PASS** |

Every figure in Section 7 of `docs/benchmarks/milestone-6-execution-benchmarks.md` was cross-checked directly against `milestone-6-30min-stress.json` and matches verbatim.

---

## 8. Final Sign-Off

Milestone 6 (`v0.6.0-graphics-execution`) meets **100% of all acceptance criteria** in [`milestone-6-graphics-execution-spec.md`](../architecture/milestone-6-graphics-execution-spec.md) across Stage 1 architecture review, Wave 1 code audit, visual screenshot verification, 4-configuration clean builds + 5× stress CTest (`1,740/1,740` passes, `0` warnings, `0` ASan errors, `0` GBV/`ID3D12InfoQueue` errors, `0` live D3D12 leaks), independent RX 9070 XT 720p–4K + Section 14 + M5 4T P99.9 benchmark reproduction, and Wave 2 `30.25-minute` (`1,815s`, `20.33M`-frame) sustained endurance verification with zero memory, VRAM, handle, descriptor, or resource leaks.

**Signed off:** independent verification (Independent Verification & Correctness Engineer)  
**Date:** `2026-12-04`
