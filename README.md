<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/assets/wordmark.svg" />
    <source media="(prefers-color-scheme: light)" srcset=".github/assets/wordmark-light.svg" />
    <img alt="Project Zero" src=".github/assets/wordmark.svg" width="560" />
  </picture>
</p>

<h3 align="center">Built from zero. Engineered for native execution. Designed for correctness, compatibility and performance.</h3>

<p align="center">
  <em>Beyond Synthetic Boundaries.</em>
</p>

<p align="center">
  <a href="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml"><img alt="CI — Windows x64 MSVC" src="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml/badge.svg" /></a>
  <img alt="Milestones: 9 / 10 Complete" src="https://img.shields.io/badge/Milestones-9%20%2F%2010%20Complete-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="CTest: 109 Cases" src="https://img.shields.io/badge/CTest-109%20Cases-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Status: v0.9.0-external-compat" src="https://img.shields.io/badge/Status-v0.9.0--external--compat-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="C++23" src="https://img.shields.io/badge/C%2B%2B-23-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Platform: Windows x86-64" src="https://img.shields.io/badge/Platform-Windows%20x86--64-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Graphics: Direct3D 12" src="https://img.shields.io/badge/Graphics-Direct3D%2012-A78BFA?style=flat-square&labelColor=09090B" />
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/License-GPL--3.0--or--later-8B5CF6?style=flat-square&labelColor=09090B" /></a>
</p>

---

Project Zero is an experimental C++23 compatibility runtime for Windows x86-64, built from first principles around explicit memory ownership, native x86-64 execution, deterministic synchronization, and modern Direct3D 12 graphics.

With **Milestone 9 (`v0.9.0-external-compat`)**, **9 of 10 architectural milestones are complete**; **Milestone 10** (the final milestone of the original architectural roadmap) is now in active development. Milestone 9 moves beyond self-hosted `PZSH` payloads to executing an independently authored, external-style multi-module PE32+ application compiled with **zero Project Zero headers**:

- **External Precompiled DXIL Ingestion & Validation:** `ExternalDxilIngestor` ingests offline-compiled `.dxil` binaries via `IDxcValidator` and reflects full or `-Qstrip_reflect` shaders using `IDxcContainerReflection` / `ID3D12ShaderReflection` with `PSV0`/`ISG1`/`OSG1` chunk fallback.
- **Shader Model 6.6 Bindless Semantics & Direct Heap Indexing:** Supports `ResourceDescriptorHeap[]`, `SamplerDescriptorHeap[]`, `NonUniformResourceIndex`, and generation/bounds-checked `DescriptorSystem` direct descriptor heap indexing.
- **Documented `64 KiB` Morton-Tiled Textures & Packed Formats:** Decodes documented `64 KiB` 2D Morton-tiled `RGBA8`, `RGBA16F`, `BC1`, and `BC7` textures and converts legacy 16-bit packed formats (`B5G6R5`, `B5G5R5A1`, `B4G4R4A4`).
- **Hardware Reserved Tiled Resources:** Probes `TiledResourcesTier 4` and binds `64 KiB` virtual tile pools via `CreateReservedResource` and queue-fenced `UpdateTileMappings`.
- **Delay-Loaded PE Imports & Forwarded Exports:** Binds `IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT` (`.didat`) eagerly during W^X staging and resolves transitive forwarded exports (`DLL.Symbol` / `DLL.#Ordinal`) with cycle detection.
- **Budgeted Win32/UCRT ABI Shims (`pz_win32_shim`):** Routes `KERNEL32`, `KERNELBASE`, `ucrtbase`, `VCRUNTIME140`, and `XInput1_4` calls strictly into budgeted `pz_memory`, `pz_kernel`, and sandboxed `pz_services` subsystems.
- **Spatial 3D Audio, Multichannel Downmixing & `IMA-ADPCM`:** Adds `5.1`/`7.1` ITU-R BS.775 downmixing, 3D distance/panning emitters, and clean-room `IMA-ADPCM` (`4:1`) decoding while deterministically rejecting `XMA2`.
- **8/8 External-Style Application Gates Passed:** Executes `external_untailored_app.exe` (zero Project Zero header includes) across all 8 progressive compatibility gates (`pz_m9_external_app_runner.exe`).
- **8/8 Bit-Exact Differential Rendering Passes:** External SM 6.6 bindless + Morton/reserved tiled output matches an independent native D3D12 reference pixel-for-pixel across `Direct` and `Command IR` lowering (`max_diff = 0`, `0` fallback PSOs).
- **109-Case 4-Config Verification:** **109 distinct CTest entries** / **2,180 repeated executions** (`5×` stress across `Release`, `Debug`, `RelWithDebInfo`, and `ASan`) passed with `0` warnings/errors and **6 independently identified correctness issues resolved**.

---

## Visual Showcase (Hardware-Rendered Milestone 9 Captures)

Captured natively on bare-metal **AMD Radeon RX 9070 XT** hardware via lossless PNG export—no mockups or post-processing edits.

<p align="center">
  <img src="docs/screenshots/m9_external_sm66_bindless_diff.png" alt="Milestone 9 3-column differential triptych comparing external precompiled SM 6.6 bindless DXIL and Morton/reserved tiled output against native D3D12 reference" width="100%" />
</p>
<p align="center">
  <em><strong>External SM 6.6 Bindless & Tiled Differential Triptych:</strong> 3-column comparison of external precompiled SM 6.6 bindless DXIL + Morton/reserved tiled output (left), independent native D3D12 reference (center), and zero-diff map (right). <strong>8 / 8 passes</strong> bit-exact (<code>max_diff = 0</code>, <code>0</code> fallback PSOs).</em>
</p>

<p align="center">
  <img src="docs/screenshots/m9_external_untailored_app_1440p.png" alt="Milestone 9 1440p hardware output from the independently authored external-style test payload compiled with zero Project Zero headers" width="100%" />
</p>
<p align="center">
  <em><strong>External-Style Untailored Application (2560×1440):</strong> 1440p hardware output from the independently authored external-style test payload (<code>external_untailored_app.exe</code>, zero Project Zero headers; Win32/UCRT shims, delay-loaded/forwarded DLLs, precompiled SM 6.6 bindless DXIL, Morton/reserved tiled resources, spatial/<code>IMA-ADPCM</code> audio, and atomic saves).</em>
</p>

> Preserved hardware-rendered captures from earlier milestones: **Milestone 8** ([`M8 Differential Triptych`](docs/screenshots/m8_differential_guest_vs_native.png) · [`M8 Multi-Module Series X`](docs/screenshots/m8_complex_app_multigb_series_x.png) · [`M8 Benchmarks`](docs/benchmarks/milestone-8-compat-memory-benchmarks.md)), **Milestone 7** ([`Series X 1440p`](docs/screenshots/m7_heavy_scene_series_x_1440p.png) · [`Series S Residency Pressure`](docs/screenshots/m7_heavy_scene_series_s_residency_pressure.png) · [`M7 Benchmarks`](docs/benchmarks/milestone-7-scale-benchmarks.md)), and **Milestone 6** ([`1080p Steady`](docs/screenshots/m6_synthetic_scene_1080p_steady.png) · [`1440p Indirect`](docs/screenshots/m6_synthetic_scene_1440p_indirect.png) · [`Streaming Fallback`](docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png) · [`M6 Benchmarks`](docs/benchmarks/milestone-6-execution-benchmarks.md)).

---

## Architecture Overview

```mermaid
flowchart TD
    L12["1–2. Native x86-64 Execution, PE32+ Delay-Load (.didat) & Forwarded Exports, Static TLS & Diagnostics (pz_exec — M3/M7–M9)"]
    L3["3. Kernel Services, Async I/O & Budgeted Win32/UCRT Shim ABI (pz_kernel / pz_win32_shim — M4/M9)"]
    L4["4. Guest Virtual Address Management (GuestVaManager — M2)"]
    L5["5. Physical Memory Backing, Full-Budget Series S/X Active Sweeps & Fence-Safe GPU Residency (pz_memory / GpuResidencyManager — M2/M5/M7–M9)"]
    L6["6. CPU/GPU Coherency — 6 Verified Classes; Class 7 Open"]
    L7["7. Shader & Command Processing — External Precompiled DXIL (IDxcValidator/PSV0), SM 6.6 Bindless, PZSH IR, Direct & Command IR (M5–M9)"]
    L8["8. Direct3D 12 Backend — Direct Descriptor Heap Indexing, Morton/Reserved Tiled Textures (Tier 4), StrictExactOnly PSOs & ExecuteIndirect (M5–M9; DXR M10)"]
    L9["9. Synchronization & Multi-Domain Resource Retirement (CPU + Direct/Compute/Copy Fences — M2/M5–M9)"]
    L10["10. Native Windows Hardware Integration (Win32 VM / D3D12 / DXGI / XInput / WASAPI / Atomic Saves — M1–M9; Console ABI Open; DXR/Mesh/VRS/EB M10)"]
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

**Legend:** **Purple solid (`#8B5CF6`)** = Implemented (Verified M1–M9) · **Violet solid (`#A78BFA`)** = Partial / Open Boundary (Class 7 Coherency, Console-Specific OS/GPU ABI, M10 DXR / Mesh / VRS / Sampler Feedback / Enhanced Barriers) · **Muted dashed (`#52525B`)** = Planned.

---

## Verified Engineering Results (M9 Benchmarks & Endurance)

Measured on bare-metal **AMD Ryzen 9 9950X3D** + **AMD Radeon RX 9070 XT** (Windows 11 Build 26300, MSVC `19.42.34436.0` Release, `/W4 /WX`, Windows SDK `10.0.22621.0` `dxil.dll` + `dxcompiler.dll`, **synthetic workloads only**).

### Milestone 9 Core Measurements (`pz_m9_benchmarks.exe` & `pz_m9_external_app_runner.exe`)

| Category | Verified Result | Notes / Methodology |
| :--- | :--- | :--- |
| **Differential Rendering Parity** | **`8 / 8` bit-exact passes** (`max_diff = 0`, **`0` fallback PSOs**) | External SM 6.6 bindless (`ResourceDescriptorHeap[]`, `NonUniformResourceIndex`), Morton `BC7`/reserved tiled & placed aliasing vs. native D3D12 across `Direct` and `Command IR` |
| **Full-Budget Active Working Sets** | **Series X:** **`12.250 GiB`** actively accessed (`97.5%` of `13.5 GB` cap; `12.258 GiB` committed) · **Series S:** **`7.000 GiB`** actively accessed (`99.0%` of `7.6 GB` cap; `7.008 GiB` committed) · **`0 B` post-teardown leak** | Active CPU + GPU compute `4 KiB` page sweeps (`FNV-1a64` checksums) under bounded `GpuResidencyManager` caps (`5.000 GiB` / `3.000 GiB`) with `ResidencyOverheadBreakdown` (`13.93 MiB` driver/metadata overhead) |
| **15.5-Min External-Style App Endurance (`2560×1440`)** | **`17,529,418` synthetic frames** (`18,848.8 FPS` mean, `0.095 ms` P95 / `0.135 ms` P99) · **`6.014 GiB` active working set** · **`143,883` `Evict` / `143,859` `MakeResident`** · **`93 / 93` atomic saves** | Independently authored external-style payload (`external_untailored_app.exe`); **`0`** errors, **`0`** leaks, **`0`** fallback PSO substitutions, and **`0`** audio underruns (`17,529,417` `5.1` + `IMA-ADPCM` quanta) |
| **Verification Matrix (`5×` Stress)** | **`109` CTest entries / `2,180` repeated executions** across 4 MSVC configs (`Release`, `Debug`, `RelWithDebInfo`, `ASan`) · **`6` correctness issues resolved** | `0` compiler warnings (`/W4 /WX`), `0` ASan errors, `0` D3D12 InfoQueue/GBV errors, `0` flakes |

### Historical Milestones Summary (M2–M8)

- **M2 Memory Core:** `PersistentBackingArena` reached **`47.3×`** higher throughput than `VirtualAlloc2` at 32 threads (`6,481,773` vs. `137,177 ops/s`) with **`122.9×` lower P99** — [`milestone-2-memory-benchmarks.md`](docs/benchmarks/milestone-2-memory-benchmarks.md).
- **M3 Native Execution:** Batched `ExecutionEngine::invoke` achieved **`117.2 ns`** per call (`8.52M ops/s`, `0.000 OS/op`) with MASM64 Win64 ABI verification — [`milestone-3-execution-benchmarks.md`](docs/benchmarks/milestone-3-execution-benchmarks.md).
- **M4 Kernel & I/O:** 32-shard `GuestHandleTable` reached **`4.21×`** Win32 handle throughput (`21.74M` vs. `5.16M ops/s`, `0.00%` contention) — [`milestone-4-kernel-benchmarks.md`](docs/benchmarks/milestone-4-kernel-benchmarks.md).
- **M5 D3D12 Foundation:** `16 MiB` Copy DMA measured **`15.09 GiB/s` upload** and **`36.65 GiB/s` readback** — [`milestone-5-graphics-benchmarks.md`](docs/benchmarks/milestone-5-graphics-benchmarks.md).
- **M6 Graphics Execution:** **`20,328,974` synthetic frames** in 30.25-min endurance (`0 B` VRAM drift) with 720p–4K parity across `Direct`, `Command IR`, and `ExecuteIndirect` — [`milestone-6-execution-benchmarks.md`](docs/benchmarks/milestone-6-execution-benchmarks.md).
- **M7 Scale & Residency:** **`4,684,901` synthetic frames** in 15.50-min heavy endurance (`2.79×` parallel command recording speedup, `15.22×` async PSO storm P99 reduction) — [`milestone-7-scale-benchmarks.md`](docs/benchmarks/milestone-7-scale-benchmarks.md).
- **M8 Translation & Multi-GB:** **`14 / 14`** `PZSH` differential passes bit-exact (`max_diff = 0`) and **`7,994,576` synthetic frames** in 15.50-min multi-module endurance (`93 / 93` atomic saves, `0 B` drift) — [`milestone-8-compat-memory-benchmarks.md`](docs/benchmarks/milestone-8-compat-memory-benchmarks.md).

---

## Development Roadmap (9 / 10 Complete)

- [x] **Milestone 1: Foundation Zero** (`v0.1.0-foundation-zero` — *Complete*)
- [x] **Milestone 2: Memory Core** (`v0.2.0-memory-core` — *Complete*)
- [x] **Milestone 3: Native Execution & ABI** (`v0.3.0-native-execution` — *Complete*)
- [x] **Milestone 4: Kernel Compatibility & Asynchronous I/O** (`v0.4.0-kernel-compatibility` — *Complete*)
- [x] **Milestone 5: Direct3D 12 Graphics Foundation** (`v0.5.0-graphics-foundation` — *Complete*)
- [x] **Milestone 6: Graphics Execution, Presentation & Frame Pacing** (`v0.6.0-graphics-execution` — *Complete*)
- [x] **Milestone 7: Scale, Residency, Static TLS & Platform Services** (`v0.7.0-scale-compatibility` — *Complete*)
- [x] **Milestone 8: Shader/Pipeline Translation, Differential Validation, Multi-Module Execution & Multi-GB Memory** (`v0.8.0-translation-compat` — *Complete*)
- [x] **Milestone 9: External Precompiled DXIL, SM 6.6 Bindless, Tiled Resources, Delay-Load/Win32 Shims & Full-Budget Memory** (`v0.9.0-external-compat` — *Complete*)
- [ ] **Milestone 10: Integrated Hardware Raytracing (DXR) & Advanced Graphics** (*In Active Development* — Production DXR, mesh shaders, VRS, Sampler Feedback, Enhanced Barriers)

> *Nine completed architectural milestones do not mean 90% retail game compatibility, and completing 10 architectural milestones will not automatically establish complete commercial Xbox game compatibility.*

---

## Documentation Navigation

| Category | Key Documents |
| :--- | :--- |
| **Milestone 9 Core Docs** | [M9 Spec](docs/architecture/milestone-9-external-compat-spec.md) · [**External App Readiness**](docs/architecture/application-compatibility-readiness.md) · [**Retail-Readiness Blockers**](docs/architecture/retail-readiness-blockers.md) · [M9 Compat & Memory Benchmarks](docs/benchmarks/milestone-9-compat-memory-benchmarks.md) · [M9 Endurance JSON](docs/benchmarks/milestone-9-external-app-endurance.json) · [M9 Verification](docs/verification/milestone-9-verification.md) |
| **Architecture & Decisions** | [Overview](docs/architecture/overview.md) · [Subsystem Boundaries](docs/architecture/subsystem-boundaries.md) · [Memory Model](docs/architecture/memory-model.md) · [Concurrency Model](docs/architecture/concurrency-model.md) · [Graphics Model](docs/architecture/graphics-model.md) · [Compatibility Gaps](docs/architecture/compatibility-gaps.md) · [Roadmap](docs/architecture/development-roadmap.md) · [ADRs (`decisions.md`)](docs/architecture/decisions.md) |
| **M1–M8 Specifications** | [M1](docs/architecture/foundation-zero-spec.md) · [M2](docs/architecture/milestone-2-memory-core-spec.md) · [M3](docs/architecture/milestone-3-native-execution-spec.md) · [M4](docs/architecture/milestone-4-kernel-spec.md) · [M5](docs/architecture/milestone-5-graphics-spec.md) · [M6](docs/architecture/milestone-6-graphics-execution-spec.md) · [M7](docs/architecture/milestone-7-scale-compatibility-spec.md) · [M8](docs/architecture/milestone-8-translation-compat-spec.md) |
| **M1–M8 Benchmarks** | [M1](docs/benchmarks/foundation-zero-benchmarks.md) · [M2](docs/benchmarks/milestone-2-memory-benchmarks.md) · [M3](docs/benchmarks/milestone-3-execution-benchmarks.md) · [M4](docs/benchmarks/milestone-4-kernel-benchmarks.md) · [M5](docs/benchmarks/milestone-5-graphics-benchmarks.md) · [M6](docs/benchmarks/milestone-6-execution-benchmarks.md) · [M7](docs/benchmarks/milestone-7-scale-benchmarks.md) · [M8](docs/benchmarks/milestone-8-compat-memory-benchmarks.md) ([JSON](docs/benchmarks/milestone-8-multigb-endurance.json)) |
| **M1–M8 Verification** | [M1](docs/verification/foundation-zero-verification.md) · [M2](docs/verification/milestone-2-verification.md) · [M3](docs/verification/milestone-3-verification.md) · [M4](docs/verification/milestone-4-verification.md) · [M5](docs/verification/milestone-5-verification.md) · [M6](docs/verification/milestone-6-verification.md) · [M7](docs/verification/milestone-7-verification.md) · [M8](docs/verification/milestone-8-verification.md) |
| **Community & Policies** | [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Security Policy](SECURITY.md) · [Support](SUPPORT.md) · [Code of Conduct](CODE_OF_CONDUCT.md) · [License](LICENSE) |

---

## Building from Source

### Prerequisites

- **OS:** Windows 11 x86-64
- **Toolchain:** Visual Studio 2022 with MSVC `19.42+` (C++23), MASM (`ml64`), CMake `3.28+`, Ninja
- **Windows SDK & GPU:** Windows SDK `dxcompiler.dll` / `dxil.dll` / `dxc.exe`, Windows Graphics Tools (`d3d12SDKLayers.dll`), and a Direct3D 12 hardware GPU (`TiledResourcesTier 4` / SM 6.6+ capable) for GPU-dependent tests

> GoogleTest `v1.15.2` is fetched automatically via CMake `FetchContent` if `third_party/googletest` is absent.

### Configure, Build, and Test

Run from a **Visual Studio 2022 x64 Native Tools** environment:

```powershell
# Configure and build (Release)
cmake --preset msvc-release
cmake --build --preset msvc-release

# Full hardware validation (all 109 CTest entries — requires D3D12 GPU + Graphics Tools)
ctest --preset msvc-release

# CPU-only subset (78 CTest entries — suitable for GPU-less CI runners)
ctest --preset msvc-release -E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget))"

# GPU-dependent subset only (31 CTest entries)
ctest --preset msvc-release -R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget))"

# Optional: build and run with AddressSanitizer enabled
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan

# Run Milestone 9 benchmarks & external-style application runner (Release)
.\build\msvc-release\pz_m9_benchmarks.exe
.\build\msvc-release\pz_m9_external_app_runner.exe
```

---

## Transparency & Limitations

> [!IMPORTANT]
> 1. **The external application is an independently authored project test payload:** `external_untailored_app.exe` uses external-style Win32/UCRT/XInput/D3D12/DXIL interfaces and zero Project Zero header includes—it is **not** an existing third-party commercial application.
> 2. **Retail Xbox gameplay remains unsupported:** Project Zero does not boot or run commercial Xbox titles, firmware, or dashboard software.
> 3. **Console-specific DLLs, proprietary texture layouts, `XMA2`, and Class 7 coherency remain unresolved:** Console/GDK system DLLs (`kernelx`, `xgameruntime`, `d3d12_x`), undocumented console macro-tile modes, `XMA2` audio, and Class 7 unsynchronized concurrent CPU/GPU aliasing deterministically fail closed with diagnostics (see [`retail-readiness-blockers.md`](docs/architecture/retail-readiness-blockers.md)).
> 4. **Production DXR, mesh shaders, VRS, Sampler Feedback, and Enhanced Barriers are planned for Milestone 10:** Hardware raytracing (`BLAS`/`TLAS`, SBT, `DispatchRays`), `AS`/`MS` shaders, Variable Rate Shading, Sampler Feedback, and D3D12 Enhanced Barriers remain in active development for Milestone 10.
> 5. **Encrypted retail container processing is outside clean-room scope; native in-process execution is not a security sandbox:** Encrypted `XVC`/`MSIXVC` package decryption is excluded, and `pz_exec` enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness rather than isolation against untrusted code.
> 6. **Nine completed architectural milestones do not mean 90% retail game compatibility:** Milestone progress measures verified runtime architecture, not commercial game coverage.
> 7. **Synthetic FPS does not predict actual gameplay FPS:** High synthetic frame rates (`18,848.8 FPS` in M9 endurance) reflect lightweight test payloads and do not predict commercial game frame rates.

---

## FAQ

<details>
<summary><strong>Can Project Zero run retail Xbox Series games right now?</strong></summary>

No. At `v0.9.0-external-compat`, Project Zero executes independently authored external-style PE32+ applications with zero Project Zero headers using documented Win32/UCRT/XInput shims, delay-loaded/forwarded DLLs, precompiled SM 6.6 bindless DXIL, `64 KiB` Morton/reserved tiled textures, spatial/`IMA-ADPCM` audio, and atomic saves. Retail Xbox games remain unsupported; see [`docs/architecture/application-compatibility-readiness.md`](docs/architecture/application-compatibility-readiness.md) and [`docs/architecture/retail-readiness-blockers.md`](docs/architecture/retail-readiness-blockers.md).

</details>

<details>
<summary><strong>What shaders does Milestone 9 support, and does it accept console-proprietary shader binaries?</strong></summary>

Milestone 9 ingests external precompiled SM 6.0–6.6 `.dxil` binaries (`vs_6_x`, `ps_6_x`, `cs_6_x`, including `-Qstrip_reflect` containers) validated in-process by Windows SDK `dxil.dll` (`IDxcValidator`) alongside Project Zero's clean-room `PZSH` shader IR. It does **not** ingest proprietary Xbox shader binaries.

</details>

<details>
<summary><strong>How are GPU tests validated against CPU-only CI?</strong></summary>

Standard GitHub-hosted Windows runners lack discrete D3D12 hardware GPUs, so CPU-only CI runs the **78 CPU-only CTest entries** (`-E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget))"`). Full validation of all **109 CTest entries**—including the **31 GPU-dependent cases** under the D3D12 Debug Layer and GPU-Based Validation—runs on bare-metal Direct3D 12 hardware (verified on AMD Radeon RX 9070 XT).

</details>

<details>
<summary><strong>How does Milestone 9 verify 12.250 GiB / 7.000 GiB active working sets without leaking?</strong></summary>

`pz_m9_benchmarks.exe` executes `4 KiB`-stride CPU and GPU compute (`m9_active_vram_sweep_cs`) sweeps across every committed guest RAM section and GPU placed slab (`12.250 GiB` actively accessed on Series X / `7.000 GiB` on Series S), verifying `FNV-1a64` touch checksums while `GpuResidencyManager` bounds resident VRAM (`5.000 GiB` / `3.000 GiB`) and reports `ResidencyOverheadBreakdown` (`13.93 MiB` driver/metadata overhead, `0 B` post-teardown leak).

</details>

<details>
<summary><strong>Is hardware ray tracing (DXR) implemented, and is the native loader a security sandbox?</strong></summary>

Production DXR (`BLAS`/`TLAS`, shader binding tables, `DispatchRays`), mesh shaders, VRS, Sampler Feedback, and Enhanced Barriers are scheduled for **Milestone 10** (currently in active development). And no—`pz_exec` is not a security sandbox; it enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness rather than isolation against untrusted code.

</details>

---

## License & Legal Disclaimer

Project Zero is licensed under the **GNU General Public License v3.0 or later** (`SPDX-License-Identifier: GPL-3.0-or-later`). See [LICENSE](LICENSE) for details. Third-party dependency **GoogleTest** (`v1.15.2`, fetched via CMake `FetchContent`) remains under its original **BSD-3-Clause** license.

Project Zero is an independent experimental research project. It is **not** affiliated with, authorized by, sponsored by, or endorsed by Microsoft Corporation or Xbox. Project Zero does **not** include, distribute, or provide commercial games, system firmware, proprietary SDKs, encryption keys, or copyrighted game assets. All trademarks belong to their respective owners.
