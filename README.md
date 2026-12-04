<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/assets/wordmark.svg" />
    <source media="(prefers-color-scheme: light)" srcset=".github/assets/wordmark-light.svg" />
    <img alt="Project Zero" src=".github/assets/wordmark.svg" width="560" />
  </picture>
</p>

<h3 align="center">Built from zero. Engineered for native execution. Designed for correctness, compatibility and performance.</h3>

<p align="center">
  <em>The architecture is complete. The real challenge begins.</em>
</p>

<p align="center">
  <a href="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml"><img alt="CI — Windows x64 MSVC" src="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml/badge.svg" /></a>
  <img alt="Phase I: 10 / 10 Milestones Complete" src="https://img.shields.io/badge/Phase%20I-10%20%2F%2010%20Milestones-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="CTest: 114 Cases" src="https://img.shields.io/badge/CTest-114%20Cases-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Status: v0.10.0-dxr-complete" src="https://img.shields.io/badge/Status-v0.10.0--dxr--complete-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="C++23" src="https://img.shields.io/badge/C%2B%2B-23-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Platform: Windows x86-64" src="https://img.shields.io/badge/Platform-Windows%20x86--64-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Graphics: Direct3D 12" src="https://img.shields.io/badge/Graphics-Direct3D%2012-A78BFA?style=flat-square&labelColor=09090B" />
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/License-GPL--3.0--or--later-8B5CF6?style=flat-square&labelColor=09090B" /></a>
</p>

---

Project Zero is an experimental C++23 compatibility runtime for Windows x86-64, built from first principles around explicit memory ownership, native x86-64 execution, deterministic synchronization, and modern Direct3D 12 graphics.

With **Milestone 10 (`v0.10.0-dxr-complete`)**, **all 10 milestones of the original architectural roadmap are complete** (Phase I). That means the foundational runtime architecture has been built and verified on desktop hardware. It does **not** mean retail Xbox games run: Phase II is real-world compatibility engineering (see [Phase II](#phase-ii--real-world-compatibility-engineering)).

Milestone 10 adds hardware raytracing and the advanced D3D12 feature set on top of the Milestone 9 external-binary baseline:

- **Production DXR 1.0 and 1.1:** `RaytracingManager` implements BLAS/TLAS lifecycle with dynamic updates, two-phase fence-gated BLAS compaction (`49.5%` size reduction in the 20,000-triangle benchmark), validated shader binding tables (`64 B` table base / `32 B` record stride), `DispatchRays`, and inline `RayQuery`.
- **Mesh & Amplification Shaders:** `as_6_5` / `ms_6_5` pipelines with `DispatchMesh`.
- **Variable Rate Shading, Sampler Feedback & Enhanced Barriers:** Tier-1/Tier-2 VRS, capability-gated Sampler Feedback, and native `ID3D12GraphicsCommandList7` Enhanced Barriers.
- **Standard External DXIL & SM 6.6 Bindless:** Builds on Milestone 9's validated ingestion of standard precompiled DXIL and SM 6.6 `ResourceDescriptorHeap[]` indexing. This is **standard Windows DXIL only** and does not establish proprietary console shader compatibility.
- **Native Execution & Memory Architecture:** PE32+ loading under strict W^X, budgeted Win32/UCRT shims, Series S / Series X budget profiles (`7.6 GB` / `13.5 GB`), and six verified CPU/GPU coherency classes.
- **Audio, Controller & Storage:** `48 kHz` spatial/multichannel audio with clean-room `IMA-ADPCM`, `XInput1_4`, and atomic CRC-verified saves.
- **Structured Compatibility Diagnostics:** A `53`-entry, machine-queryable compatibility matrix and categorized `CompatibilityDiagnostics` export.
- **Read-Only Binary Audit & In-Tree Standalone Sample:** Two existing third-party host D3D12 tools (`dxcapsviewer.exe`, `d3dconfig.exe`) were **audited read-only and never executed** (identical SHA-256 before and after), recording which Windows GUI/console DLL imports are still unimplemented. Separately, **an in-tree standalone Win32 D3D12 sample built without Project Zero headers** (`standalone_win32_d3d12_app.exe`, written for this project) was **executed**, producing bit-identical GPU checksums natively and under Project Zero. No third-party application has been executed by Project Zero, and no CRT-linked application ran in M10.
- **114-Case 4-Config Verification:** **114 distinct CTest entries** / **2,280 repeated executions** (`5×` across `Release`, `Debug`, `RelWithDebInfo`, and `ASan`) passed with `0` warnings/errors; **7 / 7** differential rendering passes were bit-exact (`max_diff = 0`, `0` fallback PSOs).

> **All figures are from synthetic test workloads on one development machine** (AMD Ryzen 9 9950X3D + AMD Radeon RX 9070 XT). They are not commercial game performance and do not predict it.

---

## Visual Showcase (Hardware-Rendered Milestone 10 Captures)

Captured natively on **AMD Radeon RX 9070 XT** hardware via lossless PNG export from the project's own synthetic test scenes. No mockups or post-processing edits, and no game content.

<p align="center">
  <img src="docs/screenshots/m10_dxr_mesh_differential_triptych.png" alt="Milestone 10 three-panel differential: Project Zero DXR, mesh shader and VRS output, independent native D3D12 reference, and an all-zero difference heatmap" width="100%" />
</p>
<p align="center">
  <em><strong>DXR / Mesh / VRS Differential Triptych:</strong> Project Zero output (DXR 1.0 reflections, DXR 1.1 <code>RayQuery</code> shadows, <code>as_6_5</code>/<code>ms_6_5</code> meshlets, Tier-2 VRS rings with Enhanced Barriers) | independent native D3D12 reference | zero-diff heatmap. <strong>7 / 7</strong> passes bit-exact (<code>max_diff = 0</code>, <code>0</code> fallback PSOs).</em>
</p>

<p align="center">
  <img src="docs/screenshots/m10_integrated_flagship_dxr_1440p.png" alt="Milestone 10 2560x1440 four-quadrant integrated synthetic render showing DXR reflections, RayQuery shadows and procedural mesh-shader meshlets" width="100%" />
</p>
<p align="center">
  <em><strong>Integrated Synthetic Flagship (2560×1440):</strong> four-quadrant render of the project's synthetic DXR scene (DXR 1.0 reflections, DXR 1.1 <code>RayQuery</code> hard shadows, and 16 procedural <code>DispatchMesh</code> meshlets). It is a runtime test scene, not game content.</em>
</p>

> Preserved hardware-rendered captures from earlier milestones: **Milestone 9** ([`M9 Differential`](docs/screenshots/m9_external_sm66_bindless_diff.png) · [`M9 External-Style App`](docs/screenshots/m9_external_untailored_app_1440p.png)), **Milestone 8** ([`M8 Differential Triptych`](docs/screenshots/m8_differential_guest_vs_native.png) · [`M8 Multi-Module Series X`](docs/screenshots/m8_complex_app_multigb_series_x.png) · [`M8 Benchmarks`](docs/benchmarks/milestone-8-compat-memory-benchmarks.md)), **Milestone 7** ([`Series X 1440p`](docs/screenshots/m7_heavy_scene_series_x_1440p.png) · [`Series S Residency Pressure`](docs/screenshots/m7_heavy_scene_series_s_residency_pressure.png) · [`M7 Benchmarks`](docs/benchmarks/milestone-7-scale-benchmarks.md)), and **Milestone 6** ([`1080p Steady`](docs/screenshots/m6_synthetic_scene_1080p_steady.png) · [`1440p Indirect`](docs/screenshots/m6_synthetic_scene_1440p_indirect.png) · [`Streaming Fallback`](docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png) · [`M6 Benchmarks`](docs/benchmarks/milestone-6-execution-benchmarks.md)).

---

## Architecture Overview

```mermaid
flowchart TD
    L12["1–2. Native x86-64 Execution, PE32+ Delay-Load (.didat) & Forwarded Exports, Static TLS & Diagnostics (pz_exec — M3/M7–M9)"]
    L3["3. Kernel Services, Async I/O & Budgeted Win32/UCRT Shim ABI (pz_kernel / pz_win32_shim — M4/M9)"]
    L4["4. Guest Virtual Address Management (GuestVaManager — M2)"]
    L5["5. Physical Memory Backing, Full-Budget Series S/X Active Sweeps & Fence-Safe GPU Residency (pz_memory / GpuResidencyManager — M2/M5/M7–M9)"]
    L6["6. CPU/GPU Coherency — 6 Verified Classes; Class 7 Unsupported"]
    L7["7. Shader & Command Processing — External Precompiled DXIL (IDxcValidator/PSV0), SM 6.6 Bindless, PZSH IR, Direct & Command IR (M5–M10)"]
    L8["8. Direct3D 12 Backend — Direct Descriptor Heap Indexing, Morton/Reserved Tiled Textures (Tier 4), StrictExactOnly PSOs, ExecuteIndirect, DXR 1.0/1.1, Mesh/Amplification, VRS, Sampler Feedback & Enhanced Barriers (M5–M10)"]
    L9["9. Synchronization & Multi-Domain Resource Retirement (CPU + Direct/Compute/Copy Fences — M2/M5–M9)"]
    L10["10. Native Windows Hardware Integration (Win32 VM / D3D12 / DXGI / XInput / WASAPI / Atomic Saves — M1–M9; Console ABI Open)"]
    L11["11. Platform Services & Diagnostics — Spatial 3D / 5.1–7.1 ITU-R BS.775 / IMA-ADPCM Audio, XInput, Atomic Saves & SystemInfo (pz_services — M7–M9)"]

    L12 --> L3
    L12 --> L4
    L3 --> L4
    L4 --> L5
    L5 --> L6
    L3 --> L7
    L6 --> L7
    L7 --> L8
    L5 --> L9
    L8 --> L9
    L3 --> L11
    L4 --> L10
    L5 --> L10
    L8 --> L10
    L9 --> L10
    L11 --> L10

    classDef implemented fill:#1E1B4B,stroke:#8B5CF6,stroke-width:2px,color:#FAFAFA;
    classDef partial fill:#27272A,stroke:#A78BFA,stroke-width:2px,color:#FAFAFA;
    classDef planned fill:#09090B,stroke:#52525B,stroke-width:2px,stroke-dasharray: 5 5,color:#A1A1AA;

    class L12,L3,L4,L5,L7,L8,L9,L11 implemented;
    class L6,L10 partial;
```

**Legend:** **Purple solid (`#8B5CF6`)** = Implemented (Verified M1–M10) · **Violet solid (`#A78BFA`)** = Partial / Open Boundary (Class 7 Coherency, Console-Specific OS/GPU ABI) · **Muted dashed (`#52525B`)** = Planned.

---

## Verified Engineering Results (M10 Benchmarks & Endurance)

Measured on **AMD Ryzen 9 9950X3D** + **AMD Radeon RX 9070 XT** (Windows 11 Build 26300, MSVC `19.42.34436.0` Release, `/W4 /WX`, Windows SDK `10.0.22621.0`, **synthetic workloads only**). Sources: [M10 verification report](docs/verification/milestone-10-verification.md), [M10 benchmarks](docs/benchmarks/milestone-10-dxr-advanced-benchmarks.md), [endurance telemetry JSON](docs/benchmarks/milestone-10-integrated-dxr-endurance.json).

### Milestone 10 Core Measurements (`pz_m10_benchmarks.exe` & `pz_m10_flagship_runner.exe`)

| Category | Verified Result | Notes / Methodology |
| :--- | :--- | :--- |
| **Differential Rendering Parity** | **`7 / 7` bit-exact passes** (`max_diff = 0`, **`0` fallback PSOs**) | DXR, mesh, VRS and barrier scenes vs. independent native D3D12 references across `Direct` and `Command IR`, under `StrictExactOnly` |
| **BLAS Compaction** | `3,561.00 KiB` → `1,798.25 KiB` (**`49.502%`** saved) | 20,000-triangle BLAS; dynamic `update_blas` `p50 = 0.494 ms` (independent re-run) |
| **Raytracing Dispatch (`1024×1024`)** | DXR 1.0 `DispatchRays` `0.276 ms` vs. DXR 1.1 `RayQuery` `0.153 ms` | Synthetic scene against a 1,024-instance TLAS; primary-ray throughput is a synthetic microbenchmark figure |
| **Mesh / VRS / Barriers** | `DispatchMesh` `p50 = 0.087 ms` (528 meshlets @ 1440p) · VRS `2×2` **`4.223×`** faster than `1×1` · Enhanced Barrier `114.2 ns` vs. legacy `136.3 ns` | Per-operation timings on the reference GPU |
| **15.5-Min Integrated DXR Endurance (`2560×1440`)** | **`883,542` synthetic frames** (mean **`950.044 FPS`**, `p99 = 1.483 ms`) · **`6.105 GiB`** committed / `6.062 GiB` actively accessed · `883,542` `DispatchRays` + TLAS updates · **`92 / 92`** atomic saves | `930.001 s` continuous run; **`0 B`** drift in VRAM, acceleration-structure and scratch memory between minute 1 and minute 15; `0` fallback PSOs, `0` D3D12 InfoQueue errors, `0` device losses, `0` audio underruns |
| **Full-Budget Memory Profiles** | Series X `12.258 GiB` (`97.495%` of `13.5 GB`) · Series S `7.008 GiB` (`99.009%` of `7.6 GB`) · `0 B` post-teardown | Active CPU+GPU working-set sweeps under bounded residency |
| **Verification Matrix (`5×` Stress)** | **`114` CTest entries / `2,280` repeated executions** across 4 MSVC configs (`Release`, `Debug`, `RelWithDebInfo`, `ASan`) | `0` compiler warnings (`/W4 /WX`), `0` ASan errors, `0` flakes; D3D12 Debug Layer + GBV smoke run with `0` errors |

> `950 FPS` is a mean over a lightweight synthetic scene and says nothing about how real games would perform.

### Historical Milestones Summary (M2–M9)

- **M2 Memory Core:** `PersistentBackingArena` reached **`47.3×`** higher throughput than `VirtualAlloc2` at 32 threads (`6,481,773` vs. `137,177 ops/s`) with **`122.9×` lower P99** — [`milestone-2-memory-benchmarks.md`](docs/benchmarks/milestone-2-memory-benchmarks.md).
- **M3 Native Execution:** Batched `ExecutionEngine::invoke` achieved **`117.2 ns`** per call (`8.52M ops/s`, `0.000 OS/op`) with MASM64 Win64 ABI verification — [`milestone-3-execution-benchmarks.md`](docs/benchmarks/milestone-3-execution-benchmarks.md).
- **M4 Kernel & I/O:** 32-shard `GuestHandleTable` reached **`4.21×`** Win32 handle throughput (`21.74M` vs. `5.16M ops/s`, `0.00%` contention) — [`milestone-4-kernel-benchmarks.md`](docs/benchmarks/milestone-4-kernel-benchmarks.md).
- **M5 D3D12 Foundation:** `16 MiB` Copy DMA measured **`15.09 GiB/s` upload** and **`36.65 GiB/s` readback** — [`milestone-5-graphics-benchmarks.md`](docs/benchmarks/milestone-5-graphics-benchmarks.md).
- **M6 Graphics Execution:** **`20,328,974` synthetic frames** in 30.25-min endurance (`0 B` VRAM drift) with 720p–4K parity across `Direct`, `Command IR`, and `ExecuteIndirect` — [`milestone-6-execution-benchmarks.md`](docs/benchmarks/milestone-6-execution-benchmarks.md).
- **M7 Scale & Residency:** **`4,684,901` synthetic frames** in 15.50-min heavy endurance (`2.79×` parallel command recording speedup, `15.22×` async PSO storm P99 reduction) — [`milestone-7-scale-benchmarks.md`](docs/benchmarks/milestone-7-scale-benchmarks.md).
- **M8 Translation & Multi-GB:** **`14 / 14`** `PZSH` differential passes bit-exact (`max_diff = 0`) and **`7,994,576` synthetic frames** in 15.50-min multi-module endurance (`93 / 93` atomic saves, `0 B` drift) — [`milestone-8-compat-memory-benchmarks.md`](docs/benchmarks/milestone-8-compat-memory-benchmarks.md).
- **M9 External-Style Application:** **`8 / 8`** bit-exact SM 6.6 bindless/tiled differential passes and **`17,529,418` synthetic frames** in 15.5-min endurance with an independently authored external-style payload — [`milestone-9-compat-memory-benchmarks.md`](docs/benchmarks/milestone-9-compat-memory-benchmarks.md).

---

## Phase II — Real-World Compatibility Engineering

**The architecture is complete. The real challenge begins.**

Phase I proved that the foundations (memory, native execution, kernel services, D3D12 graphics, raytracing) work together on desktop hardware, using standard Windows binaries and synthetic scenes. Phase II shifts from building architecture to compatibility engineering: closing the gap between synthetic validation and real, authorized applications, then validating rendering correctness and, eventually, real-world performance.

The direction below is taken from the [Post-M10 Readiness Assessment & Phase II Roadmap](docs/architecture/post-m10-readiness-and-roadmap.md). It is a plan, not a promise: scope and ordering may change, and no dates or gameplay commitments are made.

- **Milestone 11:** Broader Win32 / GDK-style system DLL ABI layer (windowed/headless redirection, clean-room user-mode game-runtime surfaces for authorized unencrypted builds) and static-TLS / C++ runtime scaling.
- **Milestone 12:** Bring-up of authorized, unencrypted D3D12 applications and engines (such as open-source samples) with no source modifications; legacy DXBC and tessellation-stage support where real engines need them; PSO pre-warming.
- **Milestone 13:** Rendering fidelity (texture layouts, HDR presentation), audio DSP parity, and automated frame-by-frame regression comparison against real D3D12 renderers.
- **Milestone 14:** Multi-vendor hardware validation (NVIDIA, AMD, Intel, including `8 GiB` VRAM systems) and multi-compiler CI including `clang-cl`.

Standing invariants carry into Phase II: no retail-compatibility overclaims, no DRM or encrypted-container circumvention, Class 7 CPU/GPU aliasing stays rejected on discrete GPUs, no silent fallbacks, and no per-application hacks.

---

## Development Roadmap

**Phase I — Foundational Architecture: 10 / 10 Complete**

- [x] **Milestone 1: Foundation Zero** (`v0.1.0-foundation-zero`)
- [x] **Milestone 2: Memory Core** (`v0.2.0-memory-core`)
- [x] **Milestone 3: Native Execution & ABI** (`v0.3.0-native-execution`)
- [x] **Milestone 4: Kernel Compatibility & Asynchronous I/O** (`v0.4.0-kernel-compatibility`)
- [x] **Milestone 5: Direct3D 12 Graphics Foundation** (`v0.5.0-graphics-foundation`)
- [x] **Milestone 6: Graphics Execution, Presentation & Frame Pacing** (`v0.6.0-graphics-execution`)
- [x] **Milestone 7: Scale, Residency, Static TLS & Platform Services** (`v0.7.0-scale-compatibility`)
- [x] **Milestone 8: Shader/Pipeline Translation, Differential Validation, Multi-Module Execution & Multi-GB Memory** (`v0.8.0-translation-compat`)
- [x] **Milestone 9: External Precompiled DXIL, SM 6.6 Bindless, Tiled Resources, Delay-Load/Win32 Shims & Full-Budget Memory** (`v0.9.0-external-compat`)
- [x] **Milestone 10: Integrated Hardware Raytracing (DXR), Mesh/VRS/Sampler Feedback/Enhanced Barriers & D3D12 Binary Audit** (`v0.10.0-dxr-complete`)

**Phase II — Real-World Compatibility Engineering:** planned (Milestones 11–14 above); not started.

> *Ten completed architectural milestones do not mean retail game compatibility. Milestone progress measures verified runtime architecture, not commercial game coverage.*

---

## Documentation Navigation

| Category | Key Documents |
| :--- | :--- |
| **Milestone 10 Core Docs** | [**Post-M10 Readiness & Phase II Roadmap**](docs/architecture/post-m10-readiness-and-roadmap.md) · [M10 Spec](docs/architecture/milestone-10-dxr-advanced-gpu-spec.md) · [M10 Verification](docs/verification/milestone-10-verification.md) · [M10 Benchmarks](docs/benchmarks/milestone-10-dxr-advanced-benchmarks.md) · [M10 Endurance JSON](docs/benchmarks/milestone-10-integrated-dxr-endurance.json) · [Independent D3D12 Binary Audit (JSON)](docs/verification/m10-independent-d3d12-binary-audit.json) · [Compatibility Gaps (53-entry matrix)](docs/architecture/compatibility-gaps.md) |
| **Architecture & Decisions** | [Overview](docs/architecture/overview.md) · [Subsystem Boundaries](docs/architecture/subsystem-boundaries.md) · [Memory Model](docs/architecture/memory-model.md) · [Concurrency Model](docs/architecture/concurrency-model.md) · [Graphics Model](docs/architecture/graphics-model.md) · [Roadmap](docs/architecture/development-roadmap.md) · [ADRs (`decisions.md`)](docs/architecture/decisions.md) · [External App Readiness (M9 baseline)](docs/architecture/application-compatibility-readiness.md) · [Retail-Readiness Blockers (M8-era audit)](docs/architecture/retail-readiness-blockers.md) |
| **M1–M10 Specifications** | [M1](docs/architecture/foundation-zero-spec.md) · [M2](docs/architecture/milestone-2-memory-core-spec.md) · [M3](docs/architecture/milestone-3-native-execution-spec.md) · [M4](docs/architecture/milestone-4-kernel-spec.md) · [M5](docs/architecture/milestone-5-graphics-spec.md) · [M6](docs/architecture/milestone-6-graphics-execution-spec.md) · [M7](docs/architecture/milestone-7-scale-compatibility-spec.md) · [M8](docs/architecture/milestone-8-translation-compat-spec.md) · [M9](docs/architecture/milestone-9-external-compat-spec.md) · [M10](docs/architecture/milestone-10-dxr-advanced-gpu-spec.md) |
| **M1–M9 Benchmarks** | [M1](docs/benchmarks/foundation-zero-benchmarks.md) · [M2](docs/benchmarks/milestone-2-memory-benchmarks.md) · [M3](docs/benchmarks/milestone-3-execution-benchmarks.md) · [M4](docs/benchmarks/milestone-4-kernel-benchmarks.md) · [M5](docs/benchmarks/milestone-5-graphics-benchmarks.md) · [M6](docs/benchmarks/milestone-6-execution-benchmarks.md) · [M7](docs/benchmarks/milestone-7-scale-benchmarks.md) · [M8](docs/benchmarks/milestone-8-compat-memory-benchmarks.md) ([JSON](docs/benchmarks/milestone-8-multigb-endurance.json)) · [M9](docs/benchmarks/milestone-9-compat-memory-benchmarks.md) ([JSON](docs/benchmarks/milestone-9-external-app-endurance.json)) |
| **M1–M9 Verification** | [M1](docs/verification/foundation-zero-verification.md) · [M2](docs/verification/milestone-2-verification.md) · [M3](docs/verification/milestone-3-verification.md) · [M4](docs/verification/milestone-4-verification.md) · [M5](docs/verification/milestone-5-verification.md) · [M6](docs/verification/milestone-6-verification.md) · [M7](docs/verification/milestone-7-verification.md) · [M8](docs/verification/milestone-8-verification.md) · [M9](docs/verification/milestone-9-verification.md) |
| **Community & Policies** | [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Security Policy](SECURITY.md) · [Support](SUPPORT.md) · [Code of Conduct](CODE_OF_CONDUCT.md) · [License](LICENSE) |

---

## Building from Source

### Prerequisites

- **OS:** Windows 11 x86-64
- **Toolchain:** Visual Studio 2022 with MSVC `19.42+` (C++23), MASM (`ml64`), CMake `3.28+`, Ninja
- **Windows SDK & GPU:** Windows SDK `dxcompiler.dll` / `dxil.dll` / `dxc.exe`, Windows Graphics Tools (`d3d12SDKLayers.dll`), and a Direct3D 12 hardware GPU (`TiledResourcesTier 4` / SM 6.6+ capable; DXR 1.1, Mesh Shader Tier 1 and VRS Tier 2 for the Milestone 10 tests) for GPU-dependent tests

> GoogleTest `v1.15.2` is fetched automatically via CMake `FetchContent` if `third_party/googletest` is absent.

### Configure, Build, and Test

Run from a **Visual Studio 2022 x64 Native Tools** environment:

```powershell
# Configure and build (Release)
cmake --preset msvc-release
cmake --build --preset msvc-release

# Full hardware validation (all 114 CTest entries — requires D3D12 GPU + Graphics Tools)
ctest --preset msvc-release

# CPU-only subset (78 CTest entries — suitable for GPU-less CI runners)
ctest --preset msvc-release -E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"

# GPU-dependent subset only (36 CTest entries)
ctest --preset msvc-release -R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"

# Optional: build and run with AddressSanitizer enabled
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan

# Run Milestone 10 benchmarks & integrated DXR flagship runner (Release; requires DXR/Mesh-capable D3D12 GPU)
.\build\msvc-release\pz_m10_benchmarks.exe
.\build\msvc-release\pz_m10_flagship_runner.exe

# Earlier milestone runners remain available, e.g.
.\build\msvc-release\pz_m9_benchmarks.exe
.\build\msvc-release\pz_m9_external_app_runner.exe
```

---

## Transparency & Limitations

> [!IMPORTANT]
> 1. **Retail Xbox gameplay remains unsupported:** Project Zero does not boot or run commercial Xbox titles, firmware, or dashboard software. Completing Phase I does not mean 100% (or any specific percentage of) Xbox game compatibility.
> 2. **Console-specific system-service and graphics ABI gaps remain:** Console/GDK system DLLs (`kernelx`, `xgameruntime`, `d3d12_x`), undocumented console texture layouts, `XMA2` audio, and other console-only interfaces deterministically fail closed with diagnostics. The independent binary audit also lists unimplemented desktop Windows imports (`USER32`, `GDI32`, `COMCTL32`, and others), so unmodified GUI tools such as `dxcapsviewer.exe` do not run yet.
> 3. **Synthetic rendering is not Xbox GPU compatibility:** Bit-exact differential results compare Project Zero against standard desktop D3D12 on test scenes. They do not show that console GPU command streams, memory layouts or proprietary shader binaries work.
> 4. **Standard DXIL ingestion is not proprietary shader compatibility:** Project Zero ingests and validates standard Windows SDK `.dxil` containers. It does not ingest Xbox shader binaries.
> 5. **Class 7 CPU/GPU aliasing remains unsupported:** Unsynchronized concurrent CPU/GPU access to the same physical memory cannot be emulated on discrete PCIe GPUs and is deterministically rejected (`ADR-012`, `ADR-024`).
> 6. **Encrypted retail package handling is out of scope:** Decryption of `XVC`/`MSIXVC` packages is permanently excluded.
> 7. **Native in-process execution is not a security sandbox:** `pz_exec` enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness, not for isolation against untrusted code.
> 8. **Compiler coverage:** All four MSVC configurations build with `/W4 /WX`. Full `clang-cl` compilation is **unverified**: the offline development host lacks the component, so LLVM `clang-tidy` 18.1.8 was used to check C++23 AST compatibility only. Multi-compiler CI is a Phase II goal.
> 9. **Single-machine, synthetic measurements:** All benchmarks come from one AMD RDNA4 desktop. Multi-vendor GPUs and `8 GiB`-VRAM systems are unvalidated. Synthetic FPS (`950 FPS` in the M10 endurance run) does not predict commercial game frame rates.
> 10. **Some older documents predate Milestone 10:** For example, [`retail-readiness-blockers.md`](docs/architecture/retail-readiness-blockers.md) is an M8-era audit that still lists DXR as deferred. The current picture is in the [Post-M10 assessment](docs/architecture/post-m10-readiness-and-roadmap.md). Likewise, the tagged M10 verification report calls the audited host tools and the standalone sample "independent"/"unmodified"; the accurate description is in the Milestone 10 summary above (read-only audit of third-party tools, never executed; in-tree sample executed).

---

## FAQ

<details>
<summary><strong>Can Project Zero run retail Xbox Series games right now?</strong></summary>

No. At `v0.10.0-dxr-complete`, Project Zero executes standard x86-64 PE32+ applications (including an unmodified standalone Win32 D3D12 test application and an independently authored external-style payload) using documented Win32/UCRT/XInput shims and D3D12 graphics. Retail Xbox games remain unsupported; see the [Post-M10 assessment](docs/architecture/post-m10-readiness-and-roadmap.md).

</details>

<details>
<summary><strong>What does "10 / 10 milestones complete" mean?</strong></summary>

It means the original architectural roadmap (M1–M10) is implemented and independently verified on desktop hardware. It is not a compatibility percentage. Phase II is about making real, authorized applications work, and it has not started.

</details>

<details>
<summary><strong>Does Project Zero accept console shader binaries?</strong></summary>

No. It ingests standard precompiled SM 6.0–6.6 `.dxil` containers validated by Windows SDK `dxil.dll`, plus its own clean-room `PZSH` shader IR. Proprietary Xbox shader binaries are not supported.

</details>

<details>
<summary><strong>How are GPU tests validated against CPU-only CI?</strong></summary>

Standard GitHub-hosted Windows runners lack discrete D3D12 hardware GPUs, so CPU-only CI runs the **78 CPU-only CTest entries** (`-E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"`). The remaining **36 entries are deferred on CI** and were run on bare-metal Direct3D 12 hardware under the D3D12 Debug Layer and GPU-Based Validation (verified on AMD Radeon RX 9070 XT). Of the five Milestone 10 entries: four create their device through the runtime, which rejects software adapters by design (one of them additionally needs VRS Tier 2 hardware); the fifth, the read-only binary audit, may be able to run without a physical GPU, but that has **not been verified on a GPU-less runner**, so it stays deferred.

</details>

<details>
<summary><strong>Is the native loader a security sandbox?</strong></summary>

No. `pz_exec` enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness, not isolation against untrusted code.

</details>

---

## License & Legal Disclaimer

Project Zero is licensed under the **GNU General Public License v3.0 or later** (`SPDX-License-Identifier: GPL-3.0-or-later`). See [LICENSE](LICENSE) for details. Third-party dependency **GoogleTest** (`v1.15.2`, fetched via CMake `FetchContent`) remains under its original **BSD-3-Clause** license.

Project Zero is an independent experimental research project. It is **not** affiliated with, authorized by, sponsored by, or endorsed by Microsoft Corporation or Xbox. Project Zero does **not** include, distribute, or provide commercial games, system firmware, proprietary SDKs, encryption keys, or copyrighted game assets. All trademarks belong to their respective owners.
