# Changelog

All notable changes to Project Zero are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Milestone tags reflect verified engineering checkpoints on `master`, licensed under **GPL-3.0-or-later** ([`LICENSE`](LICENSE)).

## [Unreleased]

### Added
- **Licensing (`GPL-3.0-or-later`):** Adopted GNU General Public License v3.0 or later ([`LICENSE`](LICENSE)).
- **Presentation & Community Infrastructure:** Branding assets, public `README.md`, community governance documentation (`CONTRIBUTING.md`, `SECURITY.md`, `CODE_OF_CONDUCT.md`, `SUPPORT.md`), and GitHub Issue / Pull Request templates.
- **CI Workflows:** GitHub Actions build/test and manual Windows x64 benchmark workflow configurations.

---

## [0.11.0-boot-candidate.2] — Application-Boot Candidate 2 (Pre-release, Unverified Development Checkpoint)

**Not a playable release.** A frozen development checkpoint for application-driven compatibility work ([`ADR-063`](docs/architecture/decisions.md)). It makes no claim of compatibility with any commercial title: **no authorized console application has been run**; everything is proven on the project's own probe guests. The latest *verified* milestone remains `0.10.0-dxr-complete`.

### Added
- **Updated in `.2` (15 engineering commits after `.1`):** PE32+ loader function-table and relocation bounds are derived from the image instead of fixed caps; a gate run reports every failed check; the runtime executable gains digest-pinned `--play` and `--inspect-json` modes (kept separate from the developer gate run); the launcher separates production play from the developer gate run; desktop fixes (window-menu keys, focus on play, launcher layout).
- **Guest process runtime (Milestone 11-A, `ADR-054`–`ADR-062`; unverified):** `GuestProcess` with a dedicated guest main thread and per-guest startup/exit state, a virtual package root over `SandboxedFileSystem`, modular ABI providers with an import ledger (`Interposed` / `HostForwarded` / `Rejected`), a guest-private instance of the Microsoft C/C++ runtime, a window provider and a DXGI/D3D12 bridge, and progressive application gates `G1`–`G7` with evidence, diagnostics and exit codes. Three independent verification waves were run; the final verification was stopped by direction of the project owner before completion ([report](docs/verification/milestone-11a-verification.md)).
- **Console runtime provider (`ADR-064`):** provider modules with no host DLL behind them; unimplemented entry points are explicit, recorded refusals. Console command queue/list layouts (older and newer), command signatures and `ExecuteIndirect`, query heaps, page pools, console shader container handling ("original bitcode" path), render-target/depth/UAV textures at title addresses, and pipe/bank-XOR texture layouts following AMD's addrlib (MIT) with explicitly supplied parameters only.
- **Ownership-aware, on-demand texture coherency:** per-subresource ownership (CPU / GPU), uploads only before a reading submission, readbacks only on CPU access with fence waits limited to that subresource, backing-page-aware protection and alias synchronisation, claims so the title keeps seeing its own page protection, write-watched title reservations with page harvest, and G5 reporting of transfers and costs.
- **Input system:** `gameinput` provider over the host's XInput controllers; trigger and stick dead zones, button remapping and vibration strength applied by the runtime.
- **Performance overlay:** `Minimal` / `Detailed` / `Developer` panels, quick-settings menu (including vibration) and gamepad navigation via a present hook.
- **Launcher:** Tauri 2 + React desktop application over a JSON-Schema-validated shared configuration (`schemas/`); a run made with `diagnostics.textureSwizzle` is shown as **Diagnostic**.
- **Publication provenance:** [release provenance manifest](docs/verification/release-provenance.md) and `tools/verify_publication_provenance.py`.

### Measured (one development machine, `msvc-release`; not game performance)
- **Title-texture change detection** (256 MiB of title textures, 24 submissions, detection only): hashing `36.4 ms` per submission; **write watch `0.25 ms`** (`0.34 ms` with 8,192 pages written per frame); page guards (measured only, not used) `3.5 ms` with re-arming. With a concurrent writer: hashing `60.9 ms` (max `73 ms`) vs write watch `0.43 ms` (max `0.72 ms`).
- **`before_submission` cost** with nothing changed: about `67 µs` at 2,000 and `0.97 ms` at 20,000 write-watched subresources.

### Verified at `v0.11.0-boot-candidate.1` (targeted suites only; no full regression; not repeated for `.2`)
- `msvc-release`: whole preset builds; Console 167 passed (3 benchmarks skipped by design); Gate 154/154; RuntimeConfig 17/17; Overlay 52/52; WindowProviderTest 26/26; M11GuestProcess 12/12; M11WritableDrive 7/7; M11PrivateWin32 3/3; GuestMemoryObserver 1/1; launcher `cargo test --lib` 13 passed; `tsc --noEmit` clean.

### Known limitations
- **Known defects at this candidate (not yet fixed):** under AddressSanitizer the game-save submit path (`console_service_gamesave.cpp`) reports a stack use-after-poison, and in Debug builds the keyboard-name lookup (`virtual_key_from_name`) reads past an empty name. Several other suites are failing on the hosted CI runner and have not yet been classified (path-form and module-name comparisons against the runner's native behaviour, native fast-fail statuses, two timing-sensitive tests). The public CI is red for these reasons; see the pull request.
- **Test results were measured on the `.1` baseline** on the development machine and have **not** been repeated for `.2`.
- Default (pipe / bank XOR) texture layouts for render targets and depth textures in title memory stay host-only for both console profiles; the pipe / packer configuration and the origin of a texture's base XOR are not established from a usable source. Multisampled addressing, layout 3 and render-target / depth metadata are unsupported.
- `diagnostics.textureSwizzle` takes explicitly supplied, unverified parameters; a run with it is classified `DIAGNOSTIC` (`run_classification`, runner exit code 6) and is never a verified pass.
- Claim windows: in three documented cases the title can briefly see `PAGE_NOACCESS` or read-write instead of its own protection on pages the GPU owns.
- No physical controller, keyboard or vibration hardware has been validated; mouse readings are not served. The launcher and overlay UI have not been exercised in a window. Production store entitlement queries are unsupported by decision.
- Milestone 11-A is unverified (see above). Console interfaces are known only through ReVIctory's reading of them until an authorized console executable is available.

### Attribution
- Console runtime work adapts the general parts of ReVIctory (GPL-3.0-or-later, studied at commit `22c60db`) with the source named in each file; swizzle addressing follows AMD's addrlib (MIT). See the README's third-party attribution.

### Changed
- Engineering documentation refreshed for Phase I completion and the application-driven Phase II order (`development-roadmap.md`, `retail-readiness-blockers.md`, `post-m10-readiness-and-roadmap.md`, and others); `.gitignore` extended with private-file patterns.

---

## [0.10.0-dxr-complete] — The Architecture Is Complete: Production DXR, Mesh/VRS/Sampler Feedback/Enhanced Barriers & D3D12 Binary Audit

Completes the original ten-milestone architectural roadmap (Phase I). This is not a retail-compatibility milestone; Phase II (real-world compatibility engineering) is planned in [`docs/architecture/post-m10-readiness-and-roadmap.md`](docs/architecture/post-m10-readiness-and-roadmap.md).

### Added
- **Production Hardware Raytracing (`RaytracingManager`, `ADR-049`):** DXR 1.0 `DispatchRays` and DXR 1.1 inline `RayQuery`; BLAS/TLAS lifecycle with dynamic updates; two-phase fence-gated BLAS compaction; `256 B`-aligned acceleration-structure and scratch allocations with fence-retired scratch; validated shader binding tables (`64 B` table base / `32 B` record stride).
- **Mesh & Amplification Shaders, Variable Rate Shading, Sampler Feedback & Enhanced Barriers (`ADR-050`, `ADR-051`):** `as_6_5` / `ms_6_5` pipelines with `DispatchMesh`, Tier-1/Tier-2 VRS, capability-gated Sampler Feedback, and native `ID3D12GraphicsCommandList7` Enhanced Barriers.
- **Read-Only Binary Audit & Standalone D3D12 Sample (`ADR-052`):** Read-only audit (never executed) of existing third-party host D3D12 tools (`dxcapsviewer.exe`, `d3dconfig.exe`; identical SHA-256 before and after) with a structured import-gap report. Separately, an in-tree standalone Win32 D3D12 sample built without Project Zero headers (written for this project) was executed and produced bit-identical GPU checksums natively and under Project Zero. No third-party application was executed in M10.
- **Integrated DXR Flagship Runner (`pz_m10_flagship_runner`):** Synthetic DXR + mesh + audio + save scene with endurance telemetry export.
- **Compatibility Matrix & Diagnostics:** `53`-entry machine-queryable compatibility matrix.
- **Toolchain Validation (`ADR-053`):** LLVM `clang-tidy` 18.1.8 C++23 AST check on the new M10 headers.
- **Documentation:** Milestone 10 specification, verification report, benchmarks, `ADR-049`–`ADR-053`, and the [Post-M10 Readiness Assessment & Phase II Roadmap](docs/architecture/post-m10-readiness-and-roadmap.md).

### Benchmarks & Endurance (`pz_m10_benchmarks.exe`, `pz_m10_flagship_runner.exe`, `msvc-release`, AMD Ryzen 9 9950X3D + AMD Radeon RX 9070 XT; synthetic workloads only)
- **Differential Rendering:** `7/7` bit-exact passes (`max_diff = 0`) with `0` fallback PSOs.
- **BLAS Compaction:** `3,561.00 KiB` → `1,798.25 KiB` (`49.502%` saved) on a 20,000-triangle BLAS.
- **Mesh / VRS / Barriers:** VRS `2×2` `4.223×` faster than `1×1`; `DispatchMesh` `p50 = 0.087 ms` (528 meshlets @ 1440p).
- **930-Second Integrated Endurance (`2560×1440`):** `883,542` synthetic frames (mean `950.044 FPS`), `6.105 GiB` committed, `0 B` drift in VRAM / acceleration-structure / scratch memory, `92/92` saves, `0` fallbacks, `0` InfoQueue errors, `0` device losses, `0` audio underruns. Synthetic FPS does not predict game performance.

### Corrections
- **Wording correction (post-release):** Earlier text described the audited host tools and the standalone sample as "independent" / "unmodified" applications. Accurate description: the host tools were audited read-only and never executed; the standalone sample is an in-tree, project-authored sample. The M10 verification report in the tagged commit still uses the earlier wording.

### Verified
- **Hardware Reference Run:** **114 distinct CTest entries** passing across **2,280 / 2,280** repeated runs spanning 4 MSVC configurations (`Release`, `Debug`, `RelWithDebInfo`, `ASan`) with `0` warnings/errors and `0` ASan errors; D3D12 Debug Layer + GBV smoke run clean.
- **Known limits:** Retail Xbox gameplay unsupported; console-specific ABI gaps remain; Class 7 CPU/GPU aliasing unsupported; encrypted retail packages out of scope; native in-process execution is not a security sandbox; full `clang-cl` compilation unverified.

### Changed
- **CI:** CPU-only / GPU-dependent CTest split updated to `78` CPU-only + `36` GPU-dependent entries (four `M10` suites create their device through the runtime, which rejects software adapters by design, and one also needs VRS Tier 2 hardware; the fifth, the read-only binary audit, may run without a physical GPU but is not yet verified on a GPU-less runner); manual benchmark workflow gains an `m10` suite.
- **Docs & Policies:** README, CONTRIBUTING, SUPPORT, SECURITY and issue/PR templates updated for `v0.10.0-dxr-complete`.

---

## [0.9.0-external-compat] — External Application Compatibility, Precompiled DXIL, SM 6.6 Bindless & Full-Budget Validation

### Added
- **Precompiled DXIL Ingestion (`ExternalDxilIngestor`, `ADR-043`):**
  - Added `ExternalDxilIngestor` for clean-room ingestion of precompiled DXIL shader blobs with `IDxcValidator` verification and `PSV0` reflection fallback.
- **Shader Model 6.6 Bindless & Direct Descriptor Heap Indexing (`ADR-044`):**
  - Extended `pz_graphics` descriptor and shader binding pipelines to support SM 6.6 dynamic resources (`ResourceDescriptorHeap` / `SamplerDescriptorHeap`) and direct descriptor heap indexing.
- **Morton-Tiled Textures & Hardware Reserved Resources (`TiledTextureManager`, `ADR-045`):**
  - Added `TiledTextureManager` supporting `64 KiB` Morton-tiled textures backed by hardware D3D12 `CreateReservedResource` and `UpdateTileMappings`.
- **Delay-Loaded PE Imports, Forwarded Exports & Budgeted Win32/UCRT ABI Shims (`pz_win32_shim`, `ADR-046`):**
  - Extended PE32+ loading and import resolution with delay-loaded imports (`.didat`) and forwarded exports.
  - Added `pz_win32_shim` providing budgeted Win32 and UCRT ABI shims for external-style native payloads.
- **Spatial/Multichannel Audio Downmixing & `IMA-ADPCM` Decoding (`ADR-047`):**
  - Added multichannel (`5.1`/`7.1`) ITU-R BS.775 spatial downmixing and `IMA-ADPCM` decoding in `pz_services`, while explicitly rejecting `Xma2Unsupported`.
- **External Application Compatibility Harness & Readiness Assessment (`ExternalAppCompatibilityHarness`, `ADR-048`):**
  - Added `ExternalAppCompatibilityHarness` and `pz_m9_external_app_runner` executing **`8/8`** external-style application compatibility gates with zero Project Zero headers included by the guest payloads.
  - Accepted `ADR-043` through `ADR-048` in `docs/architecture/decisions.md` and published `docs/architecture/application-compatibility-readiness.md`.

### Benchmarks & Endurance (`pz_m9_benchmarks.exe`, `pz_m9_external_app_runner.exe`, `msvc-release`, AMD Ryzen 9 9950X3D + AMD Radeon RX 9070 XT)
- **SM 6.6 Differential Render Parity:** **`8/8` bit-exact** SM 6.6 differential passes with **`0` fallback PSOs**.
- **`ExternalAppCompatibilityHarness`:** **`8/8` gates** passing (zero Project Zero headers).
- **Full-Budget Active Working-Set Sweeps:** Validated **`12.250 GiB`** active working set on Xbox Series X and **`7.000 GiB`** active working set on Xbox Series S with **`0 B` leaks**.
- **15.5-Minute Endurance Run:** **`17,529,418` frames** executed at **`6.014 GiB`** active working set, with **`143,883` `Evict` / `143,859` `MakeResident`** operations, **`93/93` saves**, **`0` errors**, **`0` leaks**, **`0` fallbacks**, and **`0` audio underruns**.

### Verified
- **Hardware Reference Run (`AMD Ryzen 9 9950X3D` + `AMD Radeon RX 9070 XT`, Windows 11):** **109 distinct CTest entries** (`78` CPU-only + `31` GPU-dependent: `10` `pz_graphics_tests` + `9` `pz_m6_tests` + `3` M7 GPU tests + `6` M8 GPU tests + `3` M9 GPU tests) passing across **2,180 / 2,180** repeated runs spanning 4 MSVC configurations.
- **Correctness Hardening:** **6 substantive correctness issues** resolved during Milestone 9 verification.

---

## [0.8.0-translation-compat] — Translation Completeness, Multi-Module Execution & Multi-GB Compatibility

### Added
- **`PZSH` Shader IR & Live DXIL Compilation (`ShaderTranslator`, `ADR-037`):**
  - Clean-room `PZSH` shader IR translation paired with live `IDxcCompiler3` DXIL compilation (`ShaderTranslator`), persistent disk/memory shader caching, and `0` runtime translation fallbacks.
- **Graphics Pipeline Reconstruction & Format Compatibility (`PipelineReconstructor`, `FormatCompatibility`, `ADR-038`, `ADR-039`):**
  - Added `PipelineReconstructor` supporting multi-pass rendering, MRT, stencil operations, reversed-Z depth, and independent per-render-target blending under `PipelineFallbackPolicy::StrictExactOnly` (`0` fallbacks).
  - Added `FormatCompatibility` covering `BC1`–`BC7` block-compressed formats, component swizzles, and typeless depth formats.
  - Added `DifferentialRenderValidator` verifying bit-exact parity against native D3D12 reference rendering (**`14/14` bit-exact**, **`max_diff = 0`**).
- **Multi-Module PE32+ Execution & Compatibility Diagnostics (`CompatibilityDiagnostics`, `ADR-040`):**
  - Extended native PE32+ execution to multi-module `.exe` + `.dll` dependency graphs with ordinal import resolution and `CompatibilityDiagnostics` capturing `UD2` / privileged instruction fault RVAs deterministically.
- **Host Save Container & System Info Services (`SaveContainerService`, `SystemInfoService`, `ADR-041`):**
  - Added `SaveContainerService` providing `PZSV` atomic save containers with `FNV-1a64` CRC integrity verification, plus `SystemInfoService` in `pz_services`.
- **Multi-GB Memory Validation & Application Harness (`GuestApplicationHarness`, `pz_m8_app_harness`, `pz_m8_complex_app_runner`, `ADR-042`):**
  - Validated 5-category multi-GB console memory profiles across Xbox Series S (**`6.281 GiB` / `6.745 GB`**, **`88.8%`** of budget) and Xbox Series X (**`9.531 GiB` / `10.234 GB`**, **`75.8%`** of budget, **`3.570 GiB`** active).
  - Added `GuestApplicationHarness` (**`6/6` gates** passing) and `pz_m8_complex_app_runner` exercising multi-module execution, shader translation, multi-pass rendering, audio, input, and atomic saves.
- **Architecture & Retail-Readiness Documentation:**
  - Accepted `ADR-037` through `ADR-042` in `docs/architecture/decisions.md` and documented remaining retail-readiness gaps in `docs/architecture/retail-readiness-blockers.md`.

### Benchmarks & Endurance (`pz_m8_benchmarks.exe`, `pz_m8_complex_app_runner.exe`, `msvc-release`, AMD Ryzen 9 9950X3D + AMD Radeon RX 9070 XT)
- **`ShaderTranslator` Warm vs. Cold Cache:** **`3.36 ms`** cold `IDxcCompiler3` DXIL compilation vs. **`2.3 µs`** warm cache lookup (**`~1,460×`** speedup).
- **`DifferentialRenderValidator` & Strict Pipeline Policy:** **`14/14` bit-exact** (`max_diff = 0`) with `PipelineFallbackPolicy::StrictExactOnly` (**`0` fallbacks**).
- **`GuestApplicationHarness`:** **`6/6` gates** passing.
- **15.50-Minute Multi-GB Endurance Run:** **`7,994,576` frames** executed at **`5.019 GiB`** committed memory and **`2.105 GiB`** DXGI VRAM residency, with **`133,263` `Evict` / `133,242` `MakeResident`** operations, **`93/93` atomic saves**, **`0` audio underruns**, **`0` D3D12 validation errors**, and **`0` resource leaks**.

### Verified
- **Hardware Reference Run (`AMD Ryzen 9 9950X3D` + `AMD Radeon RX 9070 XT`, Windows 11):** **104 distinct CTest entries** (`76` CPU-only + `28` GPU-dependent: `10` `pz_graphics_tests` + `9` `pz_m6_tests` + `3` M7 GPU tests + `6` M8 GPU tests) passing across **2,080 / 2,080** repeated runs spanning 4 MSVC configurations (`0` compiler warnings, `0` ASan errors, and `0` D3D12 validation errors).
- **Correctness Hardening:** **7 substantive correctness issues** independently identified and resolved during Milestone 8 verification.

---

## [0.7.0-scale-compatibility] — Scale Hardening, Static TLS Donor Bank, Host Services & Compatibility

### Added
- **PE32+ Static TLS Donor Bank (`StaticTlsSlotBank`, `pz_tls_donor_0..7.dll`):**
  - Pre-allocated native static TLS donor DLL bank supporting an **8-module / 64 KiB-per-module** envelope with zero TEB tampering and zero code patching.
- **Console-Scale VRAM Budget Profiles & Fence-Safe Multi-Heap Residency (`GpuResidencyManager`):**
  - Added Xbox Series S (`7.6 GB`) and Series X (`13.5 GB`) budget profiles, fence-safe `GpuResidencyManager` eviction/residency tracking, and multi-heap placed slab growth.
- **High-Scale Parallel Command Recording:**
  - Added `lower_stream_parallel` paired with RAII `ParallelPool` and `submit_batch_and_recycle` for scalable multi-threaded command list lowering and submission.
- **Async PSO Compilation Storm Protection:**
  - Added `compile_compute_async` with deterministic fallback substitution to prevent main-thread hitches during cold PSO compilation storms.
- **Host Services (`pz_services`):**
  - Added clean-room `InputService` (XInput controller state) and `AudioService` (WASAPI audio playback/mixing).
- **Compatibility Matrix & Scale Workloads:**
  - Added a 31-entry programmatic compatibility matrix (`docs/architecture/compatibility-gaps.md`), standalone scale workload app `pz_m7_heavy_workload_app`, and synthetic guest payloads `payload_m7_static_tls` and `payload_m7_heavy_workload`.
- **Architecture Decisions:** Accepted `ADR-032` through `ADR-036` in `docs/architecture/decisions.md`.

### Benchmarks & Endurance (`pz_m7_benchmarks.exe`, `msvc-release`, AMD Ryzen 9 9950X3D + AMD Radeon RX 9070 XT)
- **4-Thread Parallel Command Recording:** **`2.79x` faster** (`3.22x` verifier repro) via `lower_stream_parallel` + RAII `ParallelPool`.
- **64-PSO Cold Storm Main-Thread P99 Latency:** **`15.22x` P99 latency reduction** on the main thread via `compile_compute_async` + fallback substitution.
- **Heavy Scale Stress Target:** Validated at **`4,096` placed resources / `8,192` descriptors / `4,096` draw calls**.
- **15.50-Minute Endurance Run:** **`4,684,901` frames** executed with **`37,786` `Evict` / `37,775` `MakeResident`** operations, stable **`218.77 MiB`** DXGI VRAM residency, **`0` device losses**, and **`0` D3D12 validation errors** (the `7.6 GB` Series S and `13.5 GB` Series X budget profiles were configured for validation, though not fully saturated by the endurance run).

### Verified
- **Hardware Reference Run (`AMD Ryzen 9 9950X3D` + `AMD Radeon RX 9070 XT`, Windows 11):** **95 distinct CTest cases** (`73` CPU-only + `22` GPU-dependent: `10` `pz_graphics_tests` + `9` `pz_m6_tests` + `3` M7 GPU tests) passing across **1,900 / 1,900** repeated runs spanning 4 MSVC configurations (`0` compiler warnings, `0` ASan errors, and `0` D3D12 validation errors).
- **Correctness Hardening:** **5 substantive correctness defects** independently identified and resolved during Milestone 7 verification.

---

## [0.6.0-graphics-execution] — Graphics Command Execution, Streaming, Presentation & Telemetry

### Added
- **3-Layer Synthetic Guest Command Stream (`ADR-027`):**
  - End-to-end synthetic guest command pipeline: `GuestCommandPacket` -> `GuestCommandValidator` -> `DirectD3d12CommandRecorder` / coalesced `LinearCommandIrRecorder` lowering.
- **Indirect Execution & Compute Culling (`IndirectExecutionManager`, `ADR-028`):**
  - GPU-driven `ExecuteIndirect` pipeline paired with 128-crystal compute culling (`cs_6_0`).
- **Bounded Texture & Asset Streaming (`AssetStreamer`, `ADR-029`):**
  - 10-state bounded asset streaming state machine with explicit VRAM residency budgets and deterministic eviction.
- **Concurrent Pipeline State Cache (`PipelineCache`, `ADR-030`):**
  - `ID3D12PipelineLibrary1`-backed PSO cache protected by concurrent `ContentionSharedMutex` synchronization and async background compilation.
- **Per-Subresource Hazard Tracking (`SubresourceStateTracker`):**
  - Fine-grained per-mip, per-slice, and per-plane resource state and hazard tracking across command recording.
- **Flip-Model Swapchain Presentation (`SwapchainPresenter`, `ADR-031`):**
  - DXGI flip-model swapchain presentation with waitable frame-latency object support and deterministic WIC PNG frame capture.
- **Frame Pacing & 13-Stage Telemetry (`FramePacer`, `FrameTelemetryCollector`):**
  - Waitable `FramePacer` paired with a 13-stage `FrameTelemetryCollector` exporting ETW, PIX markers, and structured JSON telemetry.
- **Synthetic Scene & Integrated M6 Payloads:**
  - Added `pz_synthetic_scene_app` (standalone synthetic D3D12 scene showcase/runner) and `payload_m6_scene_app` (full-stack guest execution payload).
- **Architecture Decisions:** Accepted `ADR-027` through `ADR-031` in `docs/architecture/decisions.md`.

### Benchmarks (`pz_m6_benchmarks.exe`, `msvc-release`, AMD Radeon RX 9070 XT, 720p–4K)
- **4K 64-Draw Command IR vs. Native D3D12 Reference:** **`12,153.5 FPS`** (`0.080 ms`) for coalesced `LinearCommandIrRecorder` vs. **`11,164.4 FPS`** (`0.088 ms`) Native D3D12 Reference.
- **4K 512-Draw `ExecuteIndirect` vs. Native D3D12 Reference:** **`6,015.3 FPS`** vs. **`5,738.9 FPS`** Native D3D12 Reference.
- **`PipelineCache` Multi-Thread Scaling (4T):** **`3.91x`** scaling over 1T.
- **13-Stage `FrameTelemetryCollector` Overhead:** **`+18.8 ns`** per collection.

### Verified
- **Hardware Reference Run (`AMD Ryzen 9 9950X3D` + `AMD Radeon RX 9070 XT`, Windows 11):** **87 distinct CTest cases** (`68` CPU-only + `19` GPU-dependent: `10` `pz_graphics_tests` + `9` `pz_m6_tests`) passing across **1,740 / 1,740** repeated executions spanning 4 MSVC configurations (`0` compiler warnings, `0` ASan errors, `0` D3D12 validation errors, and `0` leaked GPU/CPU objects).
- **Correctness Hardening:** **9 substantive correctness defects** independently identified and resolved during Milestone 6 verification.
- **30.25-Minute Endurance Run:** **`20,328,974` frames** rendered with **`33,605` streamed / `33,603` evicted textures**, **`0` bytes VRAM growth**, and **`0` device losses**.

---

## [0.5.0-graphics-foundation] — Direct3D 12 Graphics Foundation

### Added
- **`pz_graphics` Native Direct3D 12 Backend (7 Units, `ADR-023`–`ADR-026`):**
  - **`d3d12_device`:** Vendor-neutral `IDXGIFactory6::EnumAdapterByGpuPreference` hardware adapter selection, D3D12 device initialization, feature probing (Feature Level `12_2`, Shader Model `6.7`, `GPU_UPLOAD`/ReBAR, Enhanced Barriers), and D3D12 Debug Layer, GPU-Based Validation (GBV), and DRED diagnostics.
  - **`gpu_queues`:** Dedicated `Direct`, `Compute`, and `Copy` command queues backed by independent GPU fence timelines (`ID3D12Fence` + event wait) with a `UINT64_MAX` device-loss guard and cross-queue GPU `Wait` synchronization.
  - **`gpu_memory` (`GpuMemoryManager`):** Persistent `64 MiB` placed `DEFAULT` heaps (`ADR-023`), fence-tracked `UPLOAD` ring, `READBACK` buffers, `GPU_UPLOAD` / ReBAR heap detection, and live DXGI VRAM budget querying (`IDXGIAdapter3::QueryVideoMemoryInfo`).
  - **`descriptors`:** 40-bit generation-validated fence-tracked CPU staging descriptor pools and a contiguous fence-gated shader-visible transient descriptor ring (`ADR-025`).
  - **`command_submission`:** `DirectD3d12CommandRecorder` (default lowering path) and opt-in `LinearCommandIrRecorder` (`enable_experimental_command_ir`, `ADR-026`) with `CommandContextPool` per-thread recording leases and `submit_and_recycle`.
  - **`gpu_coherency`:** 6 verified CPU/GPU coherency classes (`ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff` with AVX2, `ScopedEpochPageTrap` opt-in, `DirectGpuUploadHeap`, and read-only immutable tracking) providing partial `ADR-012` closure (`ADR-024`); Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains explicitly unsupported and deterministically rejected with `ErrorCategory::UnsupportedFeature`.
  - **`graphics_runtime`:** Top-level lifecycle coordinator integrating `pz_memory` (`RetirementManager` multi-domain CPU + Direct + Compute + Copy timelines) and `pz_graphics` subsystems.
- **Offline `dxc.exe` HLSL Shaders:** Compiled `buffer_hash_cs` (`cs_6_0`), `offscreen_tri_vs_ps` (`vs_6_0`/`ps_6_0`), and `textured_quad_vs_ps` (`vs_6_0`/`ps_6_0`) offline to DXIL headers via `dxc.exe` (`-WX -Ges -O3`).
- **Full-Stack Synthetic Guest App:** Added `payload_m5_graphics` executing across `pz_exec`, `pz_kernel`, IOCP async storage, and `pz_graphics` D3D12 compute (`WorkloadI`).
- **Architecture Decisions:** Accepted `ADR-023` through `ADR-026` in `docs/architecture/decisions.md`.

### Benchmarks (`pz_graphics_benchmarks.exe`, `msvc-release`, D3D12 Debug/GBV/DRED OFF)
- **`DirectD3d12CommandRecorder` (1T, 256 cmds):** **`+7.9%`** P50 overhead vs. bare `ID3D12GraphicsCommandList` (`+7.9%–9.9%` across 64–1,024 commands).
- **4-Thread Parallel Direct Recording (256 cmds, 4T):** **`111,821 lists/s`** aggregate (`3.67x` vs. 1T, zero hot-path recording contention).
- **4-Thread Parallel `LinearCommandIrRecorder` (256 cmds, 4T):** **`107,753 lists/s`** aggregate (`3.94x` vs. 1T).
- **Queue Submission (`CommandContextPool::submit_and_recycle`, 2FiF):** **`+200 ns`** P50 overhead over bare `ExecuteCommandLists + Signal`.
- **Copy Queue `UPLOAD` Ring -> VRAM (`16 MiB`, CPU `memcpy` + DMA):** **`15.09 GiB/s`** (`1,019.1 µs` P50).
- **Copy Queue VRAM -> `READBACK` (`16 MiB`, PCIe DMA):** **`36.65 GiB/s`** (`425.2 µs` P50).
- **CPU Staging Descriptor Pool (`alloc + CreateSRV + free`, `batch=16`):** **`75 ns`** P50 (`75.0 ns`, `12.79M ops/s`).
- **Multi-Domain `RetirementManager` (`Direct + Compute + Copy` retire+poll, `batch=16`):** **`93.8 ns`** P50 (`9.45M ops/s`).

### Verified
- **Hardware Reference Run (`AMD Ryzen 9 9950X3D` + `AMD Radeon RX 9070 XT`, Windows 11):** **78 distinct CTest cases** (`68` CPU-only + `10` GPU-dependent `pz_graphics_tests`) passing across **1,872 test executions** spanning 4 MSVC configurations (repeated runs verify determinism and are not distinct test cases).
- **`0` D3D12 validation errors** (Debug Layer + GBV + DRED), **`0` ASan violations**, **`0` GPU resource leaks**, and **`0` compiler warnings** (`/W4 /WX`).
- **`7` implementation defects** and **`4` validation gaps** identified and resolved during Milestone 5 verification.

---

## [0.4.0-kernel-compatibility] — Kernel Compatibility & Async I/O

### Added
- **`pz_kernel` Subsystem (8 Units):**
  - **`KernelObject`:** Reference-counted kernel object base with waitable state dispatch and explicit type tags.
  - **`GuestHandleTable`:** 32-shard userspace handle table with non-wrapping generation-tagged handles (`ADR-018`).
  - **Synchronization & Wait Services:** `KernelEvent`, `KernelMutex` (recursive + abandonment), `KernelSemaphore`, `WaitService` (single & wait-all), and `AddressWaitService` (`WaitOnAddress`-backed futex primitives) (`ADR-019`).
  - **1:1 Guest Threading:** `GuestThread` and `GuestThreadManager` with zero `TerminateThread` usage, `ModuleExecutionLease` lifetime safety, and `StrandedOnShutdown` tracking (`ADR-020`).
  - **`KernelTimer`:** High-resolution waitable timers via `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` with zero global `timeBeginPeriod` calls.
  - **`CpuCompletionTimeline`:** Monotonic contiguous completion watermark timeline for ordered host/guest synchronization.
  - **`SandboxedFileSystem`:** Path-contained synthetic guest I/O root with post-open handle verification (`GetFinalPathNameByHandleW`) (`ADR-021`).
  - **`Win32IocpBackend` & `AsyncIoEngine`:** IOCP-backed asynchronous I/O engine with a 5-state request pool, `VaPinGuard` buffer pinning, `CancelIoEx` drain/reclaim, and `KernelRuntime` lifecycle coordinator (`ADR-022`).
- **Synthetic Payloads:** Added `payload_m4_integrated` (end-to-end kernel/thread/sync/timer/async-I/O guest payload) and `payload_tls_static_rejected` (verification of explicit static TLS rejection).
- **Architecture Decisions:** Accepted `ADR-018` through `ADR-022` in `docs/architecture/decisions.md`.

### Benchmarks (`pz_kernel_benchmarks.exe`, `msvc-release`)
- **32-Shard `GuestHandleTable`:** `11.94M ops/s` (1T) and `21.74M ops/s` (16T) insert+resolve+close with `0.00%` lock contention (**3.95x** faster at 1T and **4.21x** faster at 16T than Win32 `CreateEventW + CloseHandle`).
- **Userspace Sync & Wakeup:** Uncontended `KernelMutex` at `37.5 ns` P50 (`25.4M ops/s`, **5.26x** faster than Win32 `CreateMutexW`); `WaitOnAddress`-backed `KernelEvent` 1-way wakeup at `400 ns` P50 (`2.44M ops/s`, **3.25x** lower latency and **3.66x** higher throughput than Win32 `CreateEventW`).
- **Guest Thread & High-Res Timer:** Full `GuestThread` create + `ModuleExecutionLease` + SEH execution + join at `50.80 µs` P50 (`+0.25 µs` / `+0.5%` over bare `std::thread`); `KernelTimer` 1 ms overshoot at `524.2 µs` P50 without `timeBeginPeriod`.
- **IOCP Async I/O:** Reaches `8,029.2 MiB/s` (`128,468 IOPS`) OS-cached (`64 KiB QD=64`) and `2,540.8 MiB/s` unbuffered (`FILE_FLAG_NO_BUFFERING`, `256 KiB QD=64`) with zero memory retention leaks (`WorkingSet` `5 MiB -> 6 MiB`, `PrivateCommit` `0 MiB -> 1 MiB`) and zero `pz_exec` M3 regression.

### Verified
- **68 CTest cases** passing across 4 MSVC configurations (**1,632/1,632** multi-config passes) with **`0` compiler warnings** (`/W4 /WX`) and **`0` ASan reports**.

---

## [0.3.0-native-execution] (`172fdde`) — Native Execution & ABI Foundation

### Added
- **PE32+ Parser & Fuzzer:** Strict bounds-checked PE32+ parser hardened with a 10,000-seed mutation fuzzer.
- **W^X `ModuleLoader`:** Maps PE32+ images with separate physical backing regions, applies `DIR64` relocations and IAT resolution through temporary `ReadWrite` staging views, unmaps all staging views prior to mapping `ExecuteRead`/`ReadOnly` views, and issues `FlushInstructionCache` (zero persistent or transient `RWX`).
- **`HostImportRegistry`:** Controlled host-to-guest import resolution table.
- **FLS-Backed Guest TLS:** Dedicated `ExecutionContext` managed via `FlsAlloc` and isolated guest dynamic TLS without mutating host TEB structures.
- **SEH Unwind Lifecycle:** `UnwindRegistry` managing `RtlAddFunctionTable` / `RtlDeleteFunctionTable` lifetimes for native guest execution.
- **Win64 ABI Verification:** Auditable MASM64 verification routines (`win64_abi_verify.asm`) assembled via `ml64.exe` (`ADR-015`).
- **`ExecutionEngine`:** Native x86-64 execution harness with disposable child-process isolation for native execution and fault test suites (`ADR-014`).
- **Section 10 `pz_memory` Hardening:** Added `SECTION_MAP_EXECUTE` support and `PhysicalBackingDesc::enforce_wx` cross-alias `W^X` invariant enforcement (`ADR-017`).

### Verified
- **53 CTest cases** passing across multi-configuration matrices (**1,272/1,272** multi-config passes).

---

## [0.2.0-memory-core] (`07e44e7`) — Memory Core

### Added
- **`GuestVaManager`:** Explicit guest virtual address reservation and mapping supporting `DirectIdentity` and `ApertureRebased` addressing modes (`ADR-008`).
- **Partitioned Flat-Range VMA:** Sorted flat-range virtual memory area data structure (`ADR-009`).
- **`PhysicalMemoryManager`:** Host physical backing management supporting cross-alias views across distinct protection states.
- **`PersistentBackingArena`:** Reusable section-backed arena achieving **47.3x** 32-thread synthetic throughput over direct Win32 allocation baselines.
- **`MemoryBudgetTracker`:** 8-category memory budget accounting with strict GiB vs. GB unit discipline (`ADR-011`).
- **`RetirementManager`:** Explicit deferred reclamation and retirement tracking.
- **`CoherencyTracker`:** Explicit CPU/GPU ownership and coherency state tracking (`ADR-012`).

### Verified
- **38 CTest cases** passing across multi-configuration matrices (**912/912** multi-config passes).

---

## [0.1.0-foundation-zero] (`be44ce1`) — Foundation Zero

### Added
- **`pz_core` & `pz_platform_vm`:** Core utility primitives, checked arithmetic, `std::expected` error handling (`ADR-006`), `CPUID`/`XGETBV` capability probing, QPC high-resolution clock, and `VirtualReservation` host virtual memory primitives (`ADR-003`).
- **Build & Preset Infrastructure:** C++23 CMake **3.28+** + Ninja build configuration with MSVC 2022 and Clang-CL presets (`CMakePresets.json`) enforcing `/W4 /WX`.
- **Architecture Blueprints:** Initial system architecture specifications and Architecture Decision Records in `docs/architecture/`.

### Verified
- **21 CTest cases** passing across multi-configuration matrices (**378/378** multi-config passes).
