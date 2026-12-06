# Project Zero — Post-Milestone 10 Architectural Readiness Assessment & Phase II Roadmap (`ADR-053`)

> **Authority:** Milestone 10 (`v0.10.0-dxr-complete`) — Final Milestone of the Original 10-Milestone Project Zero Architectural Roadmap ([development-roadmap.md](development-roadmap.md)).  
> **Status (2026-12-05):** Milestone 10 is **complete, independently verified and architecturally approved with recorded limitations** ([milestone-10-verification.md](../verification/milestone-10-verification.md), [milestone-10-architectural-approval.md](../verification/milestone-10-architectural-approval.md)). The assessment in sections 1–2 describes that baseline and is unchanged except for two clarifications marked *(clarified)*. Phase II has started; `ADR-059` fixes the build order of the Milestone 11 content (section 3).  
> **Governing ADRs:** `ADR-001`–`ADR-053` ([decisions.md](decisions.md))  
> **Companion Documents:** [compatibility-gaps.md](compatibility-gaps.md) (live matrix, 59 entries since the Milestone 11-A additions), [application-compatibility-readiness.md](application-compatibility-readiness.md) (M9 external baseline), [retail-readiness-blockers.md](retail-readiness-blockers.md) (explicit non-goals & hardware limits).  
> **Honesty & Scope Statement (`ADR-007`, `ADR-053`):** Completing Milestone 10 completes Project Zero's **clean-room foundational runtime architecture** (`M1`–`M10`). It **does NOT** represent commercial retail Xbox Series X|S game compatibility or end-user production readiness. Every verified capability, boundary, hardware constraint, and remaining compatibility gap is stated explicitly below.

---

## 1. End-to-End Foundational Architecture Summary (`M1`–`M10`)

Across Milestones 1 through 10, Project Zero built and verified a zero-UB, lock-ordered (`Levels 0.30`–`5.80`), W^X-enforced, clean-room Windows x86-64 compatibility runtime on live desktop hardware (**AMD Ryzen 9 9950X3D + AMD Radeon RX 9070 XT**, `31.19 GiB` RAM, `15.42 GiB` VRAM, Windows 11, Feature Level `12_2`, Shader Model `6.7`):

| Layer | Milestones | Verified Core Capabilities |
| :--- | :--- | :--- |
| **Core & Platform (`pz_core`, `pz_platform_vm`)** | M1, M8–M10 | `CPUID`/`_xgetbv` feature probing, tri-state VBS/HVCI capability detection, overflow-free QPC monotonic clock, `VirtualAlloc2` `64 KiB` placeholder / `4 KiB` page VM, lock-free atomic logging, `53`-entry `CompatibilityMatrix`, `7`-category `CompatibilityDiagnostics` ring & JSON export. |
| **Memory & Coherency (`pz_memory`, `pz_graphics`)** | M2, M5, M7–M10 | `DirectIdentity` & `ApertureRebased` `GuestVaManager`, `MapViewOfFile3` section aliasing, decimal `GB` (`7.6 GB` Series S / `13.5 GB` Series X) vs. binary `GiB` `MemoryBudgetTracker` (`5` categories + `ResidencyOverheadBreakdown`), fence-driven `RetirementManager`, `6`-class verified CPU/GPU coherency engine (with Class 7 deterministically rejected per `ADR-024`), full-budget active sweeps (`99.01%` Series S / `97.50%` Series X). |
| **Native Execution & Loader (`pz_exec`, `pz_win32_shim`)** | M3, M7–M10 | PE32+ `.exe` & `.dll` loader, strict W^X staging (`0` RWX pages), `DIR64` relocations, `.pdata`/`UNWIND_INFO` SEH containment, `8`-slot OS-sanctioned host static-TLS donor bank (`0` TEB writes), multi-module DAG ref-counted unload, opt-in ordinal & delay-load IAT binding, transitive forwarded exports (depth `<= 8`, cycle-checked), budgeted/sandboxed `Win32ShimContext` (`KERNEL32`, `KERNELBASE`, `api-ms-win-core-*`, `ucrtbase`, `VCRUNTIME140`, `XInput1_4`, plus opt-in standard Windows `d3d12.dll`/`dxgi.dll` COM bridge). |
| **Kernel & Services (`pz_kernel`, `pz_services`)** | M4, M7–M9 | Non-wrapping 32-shard `GuestHandleTable` (`40`-bit generation), atomic multi-object `wait_all`, `1:1` cooperative `GuestThread` lifecycle (`StrandedOnShutdown`, zero `TerminateThread`), canonical `SandboxedFileSystem` + Win32 IOCP async I/O, transactional CRC-protected `SaveContainerService` (`PZSV`), `4`-port `InputService` (`XInput1_4`), `48 kHz` `32`-voice `AudioService` (`5.1`/`7.1` ITU-R BS.775 downmix, clean-room `IMA-ADPCM`, 3D spatial panning, deterministic `XMA2` rejection). |
| **Graphics, Shaders & Modern GPU (`pz_graphics`)** | M5–M10 | Multi-queue D3D12 (`Direct`/`Compute`/`Copy`), `128`-bit `PipelineCache` + `ID3D12PipelineLibrary1` + `StrictExactOnly` (`0` fallbacks), `10`-state `AssetStreamer`, LRU `GpuResidencyManager`, validated `ExecuteIndirect`, flip-model `SwapchainPresenter` + waitable `FramePacer`, `PZSH` Shader IR -> live `dxcompiler.dll`/`dxil.dll` SM `6.0..6.6`, external `.dxil` ingestion (`IDxcValidator` + `PSV0` `-Qstrip_reflect`), SM 6.6 bindless (`ResourceDescriptorHeap[]` + `NonUniformResourceIndex`), `64 KiB` 2D Morton detiling + `CreateReservedResource`/`UpdateTileMappings`, **production DXR 1.0 `DispatchRays` & DXR 1.1 inline `RayQuery`** (`RaytracingManager`, `256 B` AS/scratch, fence-gated BLAS compaction, `64 B`/`32 B` SBT), **Mesh/Amplification Shaders (`DispatchMesh`)**, **Tier-1/Tier-2 VRS**, **capability-gated Sampler Feedback**, and **native `ID3D12GraphicsCommandList7` Enhanced Barriers**. |

---

## 2. Eight-Dimension Objective Post-M10 Readiness Assessment

### 2.1 Binary & Executable Compatibility Readiness
- **What Works Today (`[VERIFIED]`):** Unmodified x86-64 PE32+ `.exe` and `.dll` images compiled with zero `pz/` headers — including multi-module DLL DAGs, `/DELAYLOAD` import directories, transitive forwarded exports (`depth <= 8`), `.pdata` SEH unwind tables, well-formed dedicated `.tls` static TLS (`<= 64 KiB`), standard `KERNEL32`/`KERNELBASE`/`api-ms-win-core-*`/`ucrtbase`/`XInput1_4` imports, and, on opt-in, binaries that use the standard Windows `d3d12.dll`/`dxgi.dll` COM interfaces (`standalone_win32_d3d12_app.exe`). *(clarified)* Every one of these verified guests is an in-tree test payload built freestanding (`/NODEFAULTLIB`, custom entry point): "unmodified" here means built without Project Zero headers or source changes, not obtained from a third party, and none of them links the Microsoft C/C++ runtime.
- **What Remains Missing (`[VERIFIED]` via `IndependentBinaryAuditor`):** *(clarified)* Any application linked against the Microsoft C/C++ runtime: a stock `/MD` C++23 windowed D3D12 program imports 140 symbols from 14 DLLs, of which the `v0.10.0` shim resolves fewer than 15 — process start-up/exit, the runtime heap, C++ exceptions, standard streams, `std::thread`, windowing and swapchain presentation are all absent (Milestone 11-A). Desktop Windows GUI tools (`dxcapsviewer.exe`, `d3dconfig.exe`; audited read-only, never executed) require `USER32.dll`, `GDI32.dll`, `COMCTL32.dll`, `COMDLG32.dll`, `ole32.dll`, `ADVAPI32.dll`, `SHLWAPI.dll`, `SHELL32.dll`, `VERSION.dll`, `XmlLite.dll`, and private UCRT entrypoints (`api-ms-win-crt-private-*`). Console binaries additionally require Xbox GDK/console DLL ABIs (`kernelx.dll`, `d3d12_x.dll`, `xg_x.dll`, `xaudio2_9.dll`, `xcrypt.dll`, `GameInput`). Static TLS is capped at `8` simultaneous donor slots (`<= 64 KiB` each), and Control Flow Guard (`CFG`) / dynamic JIT code generation (`VirtualAlloc(..., PAGE_EXECUTE_READWRITE)`) remain deliberately blocked under `ADR-014` W^X.

### 2.2 Graphics, Raytracing & Modern GPU Feature Readiness
- **What Works Today (`[VERIFIED]`):** Full Direct3D 12 Feature Level `12_2` / Shader Model `6.6` graphics pipeline including MRT, Reversed-Z, stencil, `BC1`–`BC7`, typeless depth SRVs, SM 6.6 dynamic resource/sampler heap indexing, `64 KiB` 2D Morton detiling, D3D12 Reserved (`UpdateTileMappings`) sparse tiled textures, `ExecuteIndirect`, Async Compute, production DXR 1.0 (`DispatchRays` + compacted BLAS + dynamic TLAS + validated SBT) & DXR 1.1 (`RayQuery`), `as_6_5`/`ms_6_5` Mesh Shaders (`DispatchMesh`), Tier-1/Tier-2 VRS, capability-gated Sampler Feedback, and native Enhanced Barriers — all differentially verified against standalone raw D3D12 references with `0` fallback PSO substitutions (`StrictExactOnly`).
- **What Remains Missing:** Proprietary console-specific GPU memory swizzles (`ConsoleTiledUnsupported` / AMD RDNA2/3 DCC/64KB_S/64KB_D proprietary micro-tiling beyond standard 2D Morton), `d3d12_x.dll` console-only extensions (direct command-buffer patching, console-specific fast-clear metadata), Geometry/Hull/Domain legacy tessellation stages (`GS`/`HS`/`DS` remain deterministically rejected), Shader Model `6.8+` Work Graphs / Opacity Micromaps (`OMM`) / Shader Execution Reordering (`SER`), and real-time hardware video decode (`NV12`/`P010` planar surfaces).

### 2.3 Shader Compilation, Ingestion & Caching Readiness
- **What Works Today (`[VERIFIED]`):** Both clean-room `PZSH` IR -> HLSL -> signed DXIL (`IDxcCompiler3`) and external precompiled `.dxil` ingestion (`IDxcValidator` + `IDxcContainerReflection` + bounds-checked `PSV0` fallback for `-Qstrip_reflect` binaries), supporting `vs/ps/cs/as/ms/lib_6_5`..`6_6`, `128`-bit pipeline caching, and versioned `ID3D12PipelineLibrary1` disk persistence.
- **What Remains Missing:** Legacy DXBC Shader Model `5.0`/`5.1` bytecode ingestion/translation, full shader-binary patching for console-proprietary root-signature/resource-binding conventions, and background pre-warming across multi-thousand-PSO game shader packs without compile-time hitches.

### 2.4 Memory Architecture, Budgets & Discrete PCIe Coherency Boundaries
- **What Works Today (`[VERIFIED]`):** Full-budget active working-set validation (`7.008 GiB` = `99.01%` of `7.6 GB` Series S; `12.258 GiB` = `97.50%` of `13.5 GB` Series X) with hardware-verified `ActivelyAccessed` CPU+GPU checksums, explicit `ResidencyOverheadBreakdown` separating logical placed heaps from DXGI local/non-local usage and WDDM/driver metadata (`~13.9–58 MiB`), and `6` verified CPU/GPU coherency classes.
- **What Remains Permanent Hardware Boundary (`ADR-012`, `ADR-024`):** Class 7 coherency (`UnsynchronizedConcurrentCpuGpuAliased` — unified console UMA where CPU and GPU concurrently lock-free alias the same physical VRAM page without fences or copies) **cannot** be emulated transparently on discrete PCIe Windows GPUs because Win32 `CreateFileMapping2` sections cannot alias `ID3D12Heap` device-local VRAM. Any future workload relying on Class 7 requires either an explicit synchronization boundary (`Classes 1–6`) or APU/coherent-UMA hardware.

### 2.5 Audio, Input, Storage & System Services Readiness
- **What Works Today (`[VERIFIED]`):** `48 kHz` `32`-voice zero-allocation mixer with `5.1`/`7.1` ITU-R BS.775 downmix, clean-room `IMA-ADPCM` `4:1` codec, 3D spatial attenuation/panning, `4`-port `XInput1_4`, canonical `SandboxedFileSystem` + Win32 IOCP async I/O, and atomic CRC-verified `SaveContainerService`.
- **What Remains Missing:** Proprietary `XMA2` hardware audio decoding (deterministically rejected per `ADR-046`), full `XAudio2` mastering/submix DSP graph API (reverb/xAPO/voice-send matrices), `GameInput` modern controller/keyboard/mouse API, cloud/networked save sync, and real-time voice/chat or networking (`WinSock`/`XboxLive`) services.

### 2.6 Toolchain & Compiler Portability Readiness (`ADR-053`)
- **What Works Today (`[VERIFIED]`):** Full 4-configuration MSVC C++23 (`Debug`, `Release`, `RelWithDebInfo`, `ASan`) builds with `/W4 /WX` (`0` warnings / `0` errors), D3D12 Debug Layer + GPU-Based Validation (`0` errors / `0` live child leaks), plus LLVM Clang C++23 AST validation via host VS 2022 `clang-tidy.exe` (`--extra-arg=/std:c++latest`).
- **Host Blocker Documented Honestly:** Optional VS 2022 component `Microsoft.VisualStudio.Component.VC.Llvm.Clang` (`clang-cl.exe` / `lld-link.exe`) is not installed on the offline development host. Full `clang-cl` codegen/linking CI parity requires installing that VS 2022 component on a networked CI runner.

### 2.7 Security, Sandboxing & Legal Clean-Room Boundaries
- **Enforced Invariants (`[VERIFIED]`):** Strict `W^X` (zero RWX pages in `GuestVaManager` or `Win32ShimContext`), canonical post-open `GetFinalPathNameByHandleW` filesystem containment, zero host-path escapes (`ERROR_ACCESS_DENIED` + diagnostic), zero raw TEB/`gs:[58h]` writes, zero application-specific compatibility hacks, and **zero encrypted retail container (`XVC`/`MSIXVC`) decryption or DRM circumvention** (permanently out of scope).

### 2.8 Multi-Subsystem Endurance & Hardware Diversity Readiness
- **What Works Today (`[VERIFIED]`):** Continuous `>= 15`-minute (`930 s`) `2560×1440` multi-GB endurance runs on AMD RDNA4 (`RX 9070 XT` + `Ryzen 9 9950X3D`) with flat memory footprints (`0 B` leak), continuous BLAS/TLAS/compaction/scratch retirement churn, continuous `Evict`/`MakeResident` paging, `0` audio underruns, `0` fallbacks, and `0` D3D12 device loss.
- **What Remains Unvalidated:** Multi-vendor GPU validation (NVIDIA Ada/Blackwell, Intel Arc Battlemage/Alchemist, AMD RDNA2/3/iGPU), constrained `8 GiB` VRAM / `16 GiB` RAM PCs where Series X (`13.5 GB`) forces heavy `NON_LOCAL` PCIe spill, and variable-refresh / multi-monitor desktop presentation stress.

---

## 3. Phase II Real-World Compatibility Roadmap (`Milestones 11–14`)

Completing the foundational architecture (`M1`–`M10`) transitions Project Zero into **Phase II: Real-World External & Authorized Application Compatibility Engineering**:

### Revision of 2026-12-06 — application-driven order (`ADR-063`)
The milestones below remain the inventory of known work. Their **order** is replaced by stages driven by one authorized, unencrypted console application at a time:

| Stage | Goal | Evidence |
| :--- | :--- | :--- |
| **C0** intake | The application's real requirements: modules and symbols it imports, loader features it needs. Nothing is executed. | `pz_app_gate_runner --exe <app> --manifest <authorization> --audit-only --report <json>` (`G1`, `G2`) |
| **C1** initialization | Initializers and entry point run. Only what C0 or a run shows to be missing is implemented. | `G3`, `G4` |
| **C2** first frame | Device, swapchain, first valid rendered frame. | `G5`-`G7` |
| **C3** interactive | Input, audio, sustained frame loop. | `G8` and later |
| **C4** stability and performance | Fixes and tuning from measurements of that workload. | workload telemetry |

- Items of 11-B, 11-C, 12 and 13 are implemented when an intake report or a run shows the application needs them.
- Milestone 11-A closes as a checkpoint: verified, or explicitly named unverified. Findings about hostile guest behaviour or edge cases no application has hit are recorded as known limits.
- Work happens on branch `console-integration`.
- **First dependency (outside the code base):** an authorized, unencrypted console build supplied by a rights holder. Console-only system libraries have no public headers; they are approached only from that build's observed imports and behaviour.

### Milestone 11 — Broad Win32 / GDK / Console System DLL ABI Layer & Static-TLS Scaling
- **Build order (`ADR-059`, 2026-12-05):** the content below is delivered as **11-A** — guest process runtime, modular ABI providers, C/C++ runtime, window provider and DXGI bridge, with application gates `G1`–`G7` ([milestone-11-guest-process-runtime-spec.md](milestone-11-guest-process-runtime-spec.md)); **11-B** — public GDK user-mode runtime and input (`G8`); **11-C** — static-TLS scaling. The order follows the dependency graph: nothing else can be exercised until a runtime-linked guest can start, present a frame and exit. Console-specific ABI work stays in Milestone 12 and requires authorized, unencrypted builds from a rights holder.
- Expand `Win32ShimContext` into modular, cleanly separated ABI providers:
  - **Windowed Desktop / Headless Redirector:** Minimal `USER32`/`GDI32` headless window/message-pump shim redirecting swapchain `HWND` targets cleanly so unmodified Windows D3D12 GUI tools (`dxcapsviewer.exe`-class utilities) can progress beyond PE import resolution without native desktop pollution.
  - **Clean-Room GDK User-Mode Shim Surface:** Documented clean-room implementations of public GDK / Win32 game-runtime APIs (`XGameRuntime`, `XAsync`, `XTaskQueue`, `XUser` offline stub, `GameInput`, `XAudio2` submix graph) strictly scoped to unencrypted authorized builds.
  - **Scalable Static-TLS & C++ Runtime Support:** Expand static-TLS capacity beyond `8` donor slots and add clean-room UCRT exception/stdio/locale shims so standard `/MD` MSVC C++20/23 applications link without freestanding stubs.

### Milestone 12 — Authorized Unencrypted Game/Engine Bring-Up & Shader Ecosystem Expansion
- Target unmodified, unencrypted open-source / authorized D3D12 applications and engines (e.g., official Microsoft DirectX-Graphics-Samples, MiniEngine, open-source C++ D3D12 renderers) booted end-to-end inside `GuestVaManager` with zero source modifications.
- Add legacy DXBC SM `5.0`/`5.1` -> DXIL ingestion/translation, `GS`/`HS`/`DS` tessellation stage support (closing M8/M9 deterministic rejections where required by real engines), and asynchronous multi-threaded PSO pre-warming with zero-hitch frame pacing.

### Milestone 13 — Rendering Fidelity, Advanced Texture Layouts & Audio DSP Parity
- Expand documented tile/swizzle decoders, HDR10/scRGB swapchain presentation (`DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020`), temporal upscaling / motion-vector validation hooks, and full `XAudio2` voice-graph / DSP effect chains (maintaining deterministic rejection for proprietary `XMA2` unless a clean-room legal path exists).
- Build automated regression suites comparing frame-by-frame perceptual + pixel-exact metrics (`PSNR`, `SSIM`, `0`-ULP integer masks) across real external D3D12 renderers.

### Milestone 14 — Multi-Vendor Hardware Diversity, `8 GiB` Spill Resilience & CI Release Engineering
- Validate the full M1–M13 suite across **NVIDIA, AMD, and Intel** discrete & integrated GPUs, including `8 GiB` VRAM / `16 GiB` RAM constrained hardware exercising sustained `DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL` PCIe spill without TDRs.
- Provision networked multi-compiler CI runners executing **both MSVC (`/W4 /WX` + ASan) and `clang-cl` + `lld-link`** plus automated D3D12 Debug Layer, GBV, and multi-hour DXR/streaming soak tests.

---

## 4. Non-Negotiable Permanent Invariants Carrying Into Phase II

1. **Zero Commercial/Retail Overclaim (`ADR-007`, `ADR-053`):** Never conflate clean-room runtime completeness or Windows `d3d12.dll` compatibility with retail console compatibility.
2. **Zero DRM/Encrypted Container Circumvention:** Encrypted `XVC`/`MSIXVC` packages remain permanently out of scope.
3. **Class 7 Hardware Truth (`ADR-012`, `ADR-024`):** `UnsynchronizedConcurrentCpuGpuAliased` remains deterministically rejected on discrete PCIe GPUs.
4. **Zero Silent Fallbacks (`ADR-038`, `ADR-051`):** `PipelineFallbackPolicy::StrictExactOnly` (`0` substitutions) and structured `CompatibilityDiagnostics` remain mandatory on all correctness gates.
5. **Zero Per-App Compatibility Hacks (`ADR-052`):** All compatibility fixes must be general, documented ABI/architecture improvements verified by regression tests.
