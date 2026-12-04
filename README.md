<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/assets/wordmark.svg" />
    <source media="(prefers-color-scheme: light)" srcset=".github/assets/wordmark-light.svg" />
    <img alt="Project Zero" src=".github/assets/wordmark.svg" width="560" />
  </picture>
</p>

<h3 align="center">Built from zero. Engineered for native execution. Designed for correctness, compatibility and performance.</h3>

<p align="center">
  <em>Beyond rendering. Towards compatibility.</em>
</p>

<p align="center">
  <a href="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml"><img alt="CI — Windows x64 MSVC" src="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml/badge.svg" /></a>
  <img alt="Milestones: 8 / 10 Complete" src="https://img.shields.io/badge/Milestones-8%20%2F%2010%20Complete-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="CTest: 104 Cases" src="https://img.shields.io/badge/CTest-104%20Cases-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Status: v0.8.0-translation-compat" src="https://img.shields.io/badge/Status-v0.8.0--translation--compat-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="C++23" src="https://img.shields.io/badge/C%2B%2B-23-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Platform: Windows x86-64" src="https://img.shields.io/badge/Platform-Windows%20x86--64-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Graphics: Direct3D 12" src="https://img.shields.io/badge/Graphics-Direct3D%2012-A78BFA?style=flat-square&labelColor=09090B" />
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/License-GPL--3.0--or--later-8B5CF6?style=flat-square&labelColor=09090B" /></a>
</p>

---

Project Zero is an experimental C++23 compatibility runtime for Windows x86-64, built from first principles around explicit memory ownership, native x86-64 execution, deterministic synchronization, and modern Direct3D 12 graphics.

With **Milestone 8 (`v0.8.0-translation-compat`)**, Project Zero progresses from individual architectural subsystems to executing a complete, independently authored multi-module PE32+ `.exe` + `.dll` guest application (**8 / 10 architectural milestones complete**; **Milestone 9 in active development**):

- **Clean-Room `PZSH` Shader IR & Live In-Process DXIL Compilation:** Serializes and verifies `PZSH` shader IR, compiles to hardware-signed SM 6.0 DXIL in-process via Windows SDK `IDxcCompiler3` (`dxil.dll` + `dxcompiler.dll`), and performs shader reflection & exact PSO reconstruction (`PZSH` is an independently developed IR, **not** an Xbox shader binary format).
- **Expanded D3D12 Pipeline & Format Parity:** Supports `BC1`–`BC7` block-compressed textures (plus channel swizzles and typeless depth views), multi-pass MRT, stencil operations, reversed-Z depth, and independent/additive blending under strict pipeline matching (`0` fallback PSO substitutions).
- **Bit-Exact Differential Rendering:** **14 / 14 differential rendering passes** (`Reversed-Z`, `Stencil Portal`, `2-RT MRT`, `Alpha + BlendFactor`, `BC1 + BGR1 Swizzle`, `Compute ToneMap`) match an independent native Direct3D 12 reference pixel-for-pixel across both `Direct` and `Command IR` lowering (`max_diff = 0`, `0` pixels > 1 ULP).
- **Multi-Module PE32+ Linking, Diagnostics & Atomic Saves:** Executes native multi-module PE32+ `.exe` + `.dll` payloads with guest-to-guest dependency ref-counting, opt-in ordinal imports, structured 7-category `CompatibilityDiagnostics` (including illegal/privileged instruction RVA capture), and crash-safe `SaveContainerService` atomic saves (**93 / 93** commits and CRC readbacks) + `SystemInfoService`.
- **Multi-Gigabyte Memory & Residency Validation:** Exercises live host RAM and GPU VRAM across **Series S (`6.281 GiB` / `6.745 GB` committed, `88.8%` of budget)** and **Series X (`9.531 GiB` / `10.234 GB` committed, `75.8%` of budget, `3.570 GiB` actively accessed)** tiers with `0` residual tracked allocations after teardown.
- **6-Stage Guest Application Gate & 4-Config Verification:** All **6 progressive guest application integration gates** pass (`pz_m8_complex_app_runner.exe`), backed by **104 distinct CTest entries** / **2,080 repeated executions** (`5×` stress across `Debug`, `Release`, `RelWithDebInfo`, and `ASan`) with `0` warnings, `0` ASan/D3D12 GBV errors, and **7 substantive correctness defects** independently identified and resolved.

---

## Visual Showcase (Hardware-Rendered Milestone 8 Captures)

Captured natively on bare-metal **AMD Radeon RX 9070 XT** hardware via lossless PNG export—no mockups or post-processing edits.

<p align="center">
  <img src="docs/screenshots/m8_differential_guest_vs_native.png" alt="Milestone 8 3-column differential triptych comparing Project Zero PZSH-translated D3D12 against native D3D12 reference" width="100%" />
</p>
<p align="center">
  <em><strong>Differential Rendering Triptych (Path A vs. Path B vs. Zero-Diff Map):</strong> Side-by-side comparison of Project Zero's <code>PZSH</code>-translated D3D12 pipeline (left), independent native D3D12 reference (center), and per-pixel difference map (right). <strong>14 / 14 passes</strong> bit-exact (<code>max_diff = 0</code>, <code>0</code> fallback PSOs).</em>
</p>

<p align="center">
  <img src="docs/screenshots/m8_complex_app_multigb_series_x.png" alt="Milestone 8 multi-module PE32+ EXE plus DLL guest application rendering BC-compressed geometry under multi-GB Series X memory validation" width="100%" />
</p>
<p align="center">
  <em><strong>Multi-Module Guest Application (2560×1440, Series X Profile):</strong> Independently authored PE32+ <code>.exe</code> + <code>.dll</code> guest application (<code>payload_m8_complex_app.exe</code> + <code>payload_m8_engine_lib.dll</code>) executing live <code>PZSH</code>-compiled shaders, <code>BC1</code> compressed geometry, audio/input services, and atomic saves under multi-GB Series X memory and residency pressure.</em>
</p>

> Preserved hardware-rendered showcases from earlier milestones: **Milestone 7** ([`Series X 1440p`](docs/screenshots/m7_heavy_scene_series_x_1440p.png) · [`Series S Residency Pressure`](docs/screenshots/m7_heavy_scene_series_s_residency_pressure.png) · [`M7 Benchmarks`](docs/benchmarks/milestone-7-scale-benchmarks.md)) and **Milestone 6** ([`1080p Steady`](docs/screenshots/m6_synthetic_scene_1080p_steady.png) · [`1440p Indirect`](docs/screenshots/m6_synthetic_scene_1440p_indirect.png) · [`Streaming Fallback`](docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png) · [`M6 Benchmarks`](docs/benchmarks/milestone-6-execution-benchmarks.md)).

---

## Architecture Overview

```mermaid
flowchart TD
    L12["1–2. Native x86-64 Execution, PE32+ EXE+DLL & Ordinal Resolution, Static TLS & Compatibility Diagnostics (pz_exec — M3/M7/M8)"]
    L3["3. Kernel Services & Async I/O (pz_kernel: Sharded Handles, Sync, 1:1 Threads, IOCP — M4)"]
    L4["4. Guest Virtual Address Management (GuestVaManager — M2)"]
    L5["5. Physical Memory Backing, Multi-GB Series S/X Budgets & Fence-Safe GPU Residency (pz_memory / GpuResidencyManager — M2/M5/M7/M8)"]
    L6["6. CPU/GPU Coherency — 6 Verified Classes; Class 7 Open"]
    L7["7. Shader & Command Processing — PZSH IR, Live IDxcCompiler3 DXIL, Reflection/PSO Reconstruction, Direct & Command IR (M5–M8)"]
    L8["8. Direct3D 12 Backend — Queues, BC1-BC7, MRT, Stencil, Reversed-Z, StrictExactOnly PSOs, ExecuteIndirect & Swapchain (M5–M8; DXR M10)"]
    L9["9. Synchronization & Multi-Domain Resource Retirement (CPU + Direct/Compute/Copy Fences — M2/M5–M8)"]
    L10["10. Native Windows Hardware Integration (Win32 VM / IOCP / D3D12 / DXGI / XInput / WASAPI / Atomic Save Containers & SystemInfo — M1–M8; DXR M10)"]
    L11["11. Platform Services & Diagnostics — XInput, WASAPI, SaveContainerService, SystemInfoService & Compatibility Matrix (pz_services — M7/M8)"]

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

**Legend:** **Purple solid (`#8B5CF6`)** = Implemented (Verified M1–M8) · **Violet solid (`#A78BFA`)** = Partial / Open Boundary (Class 7 Coherency, External Precompiled DXIL / Console System ABI M9, Production DXR M10) · **Muted dashed (`#52525B`)** = Planned.

---

## Verified Engineering Results (M8 Benchmarks & Endurance)

Measured on bare-metal **AMD Ryzen 9 9950X3D** + **AMD Radeon RX 9070 XT** (Windows 11 Build 26300, MSVC `19.42.34436.0` Release, `/W4 /WX`, Windows SDK `10.0.22621.0` `dxil.dll` + `dxcompiler.dll`, **synthetic workloads only**).

### Milestone 8 Core Measurements (`pz_m8_benchmarks.exe` & `pz_m8_complex_app_runner.exe`)

| Category | Verified Result | Notes / Methodology |
| :--- | :--- | :--- |
| **Differential Rendering Correctness** | **14 / 14 passes bit-exact** (`max_diff = 0`, `0` pixels > 1 ULP, **`0` fallback PSOs**) | `PZSH` -> D3D12 vs. independent native D3D12 across both `Direct` and `Command IR` (`Reversed-Z`, `Stencil`, `MRT`, `Blend`, `BC1+BGR1`, `Compute`) |
| **Cold DXIL Compilation vs. Warm Cache Lookup** | Cold compile **`3.36 ms` P50** (`3,359.1 µs`) vs. warm cache lookup **`2.3 µs` P50** (≈ **`1,460×`** lower warm-cache latency) | Explicitly separates full in-process `IDxcCompiler3` SM 6.0 DXIL compilation (`avg_dxil = 2,781 B`) from 128-bit hash cache lookup (`1,000` hits / `32` misses) |
| **Multi-GB Series S Tier (`7.6 GB` cap)** | **Committed:** `6.281 GiB` / `6.745 GB` (`88.8%`) · **Reserved:** `7.750 GiB` · **Resident:** `4.841 GiB` (`DXGI_VRAM = 2.514 GiB` under `2.500 GiB` cap) · **Mapped:** `2.281 GiB` · **Actively Accessed:** `2.297 GiB` | Distinct 5-category accounting (`Reserved`, `Committed`, `Resident`, `Mapped`, `ActivelyAccessed`); CPU/GPU FNV-1a64 touch checksums verified; **`0` residual allocations** after teardown |
| **Multi-GB Series X Tier (`13.5 GB` cap)** | **Committed:** `9.531 GiB` / `10.234 GB` (`75.8%`) · **Reserved:** `11.000 GiB` · **Resident:** `7.587 GiB` (`DXGI_VRAM = 4.014 GiB` under `4.000 GiB` cap) · **Mapped:** `3.531 GiB` · **Actively Accessed:** `3.570 GiB` | Committed memory spans Guest RAM + placed GPU slabs (not equated with physical VRAM); `158` `MakeResident` / `190` `Evict` ops; **`0` residual allocations** after teardown |
| **15.50-Min Multi-Module Endurance (`5.019 GiB` committed, `2.000 GiB` residency cap)** | **`7,994,576` synthetic frames** (`8,596.37 FPS` mean, `0.235 ms` P99) · **`2.105 GiB` stable DXGI VRAM** (`0 B` drift Min 1–15) · **`133,263` `Evict` / `133,242` `MakeResident`** · **`93 / 93` atomic saves** | Multi-module `payload_m8_complex_app.exe` + `payload_m8_engine_lib.dll`; **`0`** audio underruns, **`0`** fallback PSOs, **`0`** diagnostics, **`0`** validation errors, **`0`** leaks |

### Historical Milestones Summary (M2–M7)

- **M2 Memory Core:** `PersistentBackingArena` reached **`47.3×`** higher throughput than `VirtualAlloc2` at 32 threads (`6,481,773` vs. `137,177 ops/s`) with **`122.9×` lower P99** — [`milestone-2-memory-benchmarks.md`](docs/benchmarks/milestone-2-memory-benchmarks.md).
- **M3 Native Execution:** Batched `ExecutionEngine::invoke` achieved **`117.2 ns`** per call (`8.52M ops/s`, `0.000 OS/op`) with MASM64 Win64 ABI verification — [`milestone-3-execution-benchmarks.md`](docs/benchmarks/milestone-3-execution-benchmarks.md).
- **M4 Kernel & I/O:** 32-shard `GuestHandleTable` reached **`4.21×`** Win32 handle throughput (`21.74M` vs. `5.16M ops/s`, `0.00%` contention) — [`milestone-4-kernel-benchmarks.md`](docs/benchmarks/milestone-4-kernel-benchmarks.md).
- **M5 D3D12 Foundation:** `16 MiB` Copy DMA measured **`15.09 GiB/s` upload** and **`36.65 GiB/s` readback** — [`milestone-5-graphics-benchmarks.md`](docs/benchmarks/milestone-5-graphics-benchmarks.md).
- **M6 Graphics Execution:** **`20,328,974` synthetic frames** in 30.25-min endurance (`0 B` VRAM drift) with 720p–4K parity across `Direct`, `Command IR`, and `ExecuteIndirect` — [`milestone-6-execution-benchmarks.md`](docs/benchmarks/milestone-6-execution-benchmarks.md).
- **M7 Scale & Residency:** **`4,684,901` synthetic frames** in 15.50-min heavy endurance (`2.79×` parallel command recording speedup, `15.22×` async PSO storm P99 reduction) — [`milestone-7-scale-benchmarks.md`](docs/benchmarks/milestone-7-scale-benchmarks.md).

---

## Development Roadmap (8 / 10 Complete)

- [x] **Milestone 1: Foundation Zero** (`v0.1.0-foundation-zero` — *Complete*)
- [x] **Milestone 2: Memory Core** (`v0.2.0-memory-core` — *Complete*)
- [x] **Milestone 3: Native Execution & ABI** (`v0.3.0-native-execution` — *Complete*)
- [x] **Milestone 4: Kernel Compatibility & Asynchronous I/O** (`v0.4.0-kernel-compatibility` — *Complete*)
- [x] **Milestone 5: Direct3D 12 Graphics Foundation** (`v0.5.0-graphics-foundation` — *Complete*)
- [x] **Milestone 6: Graphics Execution, Presentation & Frame Pacing** (`v0.6.0-graphics-execution` — *Complete*)
- [x] **Milestone 7: Scale, Residency, Static TLS & Platform Services** (`v0.7.0-scale-compatibility` — *Complete*)
- [x] **Milestone 8: Shader/Pipeline Translation, Differential Validation, Multi-Module Execution & Multi-GB Memory** (`v0.8.0-translation-compat` — *Complete*)
- [ ] **Milestone 9: Expanded Compatibility, External Shader Ingestion, System-Service ABI & Bindless Resources** (*In Active Development*)
- [ ] **Milestone 10: Integrated Hardware Raytracing (DXR) & Advanced Graphics** (*Planned — Production DXR, mesh shaders, VRS*)

> *Completing ten architectural milestones will not automatically establish complete commercial Xbox game compatibility, and 8/10 milestones does not mean 80% retail game compatibility.*

---

## Documentation Navigation

| Category | Key Documents |
| :--- | :--- |
| **Milestone 8 Core Docs** | [M8 Spec](docs/architecture/milestone-8-translation-compat-spec.md) · [Compatibility Gaps](docs/architecture/compatibility-gaps.md) · [**Retail-Readiness Blockers (Candid Audit)**](docs/architecture/retail-readiness-blockers.md) · [M8 Compat & Memory Benchmarks](docs/benchmarks/milestone-8-compat-memory-benchmarks.md) · [M8 Endurance JSON](docs/benchmarks/milestone-8-multigb-endurance.json) · [M8 Verification](docs/verification/milestone-8-verification.md) |
| **Architecture & Decisions** | [Overview](docs/architecture/overview.md) · [Subsystem Boundaries](docs/architecture/subsystem-boundaries.md) · [Memory Model](docs/architecture/memory-model.md) · [Concurrency Model](docs/architecture/concurrency-model.md) · [Graphics Model](docs/architecture/graphics-model.md) · [Roadmap](docs/architecture/development-roadmap.md) · [ADRs (`decisions.md`)](docs/architecture/decisions.md) |
| **M1–M7 Specifications** | [M1](docs/architecture/foundation-zero-spec.md) · [M2](docs/architecture/milestone-2-memory-core-spec.md) · [M3](docs/architecture/milestone-3-native-execution-spec.md) · [M4](docs/architecture/milestone-4-kernel-spec.md) · [M5](docs/architecture/milestone-5-graphics-spec.md) · [M6](docs/architecture/milestone-6-graphics-execution-spec.md) · [M7](docs/architecture/milestone-7-scale-compatibility-spec.md) |
| **M1–M7 Benchmarks** | [M1](docs/benchmarks/foundation-zero-benchmarks.md) · [M2](docs/benchmarks/milestone-2-memory-benchmarks.md) · [M3](docs/benchmarks/milestone-3-execution-benchmarks.md) · [M4](docs/benchmarks/milestone-4-kernel-benchmarks.md) · [M5](docs/benchmarks/milestone-5-graphics-benchmarks.md) · [M6](docs/benchmarks/milestone-6-execution-benchmarks.md) · [M7](docs/benchmarks/milestone-7-scale-benchmarks.md) |
| **M1–M7 Verification** | [M1](docs/verification/foundation-zero-verification.md) · [M2](docs/verification/milestone-2-verification.md) · [M3](docs/verification/milestone-3-verification.md) · [M4](docs/verification/milestone-4-verification.md) · [M5](docs/verification/milestone-5-verification.md) · [M6](docs/verification/milestone-6-verification.md) · [M7](docs/verification/milestone-7-verification.md) |
| **Community & Policies** | [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Security Policy](SECURITY.md) · [Support](SUPPORT.md) · [Code of Conduct](CODE_OF_CONDUCT.md) · [License](LICENSE) |

---

## Building from Source

### Prerequisites

- **OS:** Windows 11 x86-64
- **Toolchain:** Visual Studio 2022 with MSVC `19.42+` (C++23), MASM (`ml64`), CMake `3.28+`, Ninja
- **Windows SDK & GPU:** Windows SDK `dxcompiler.dll` / `dxil.dll` / `dxc.exe`, Windows Graphics Tools (`d3d12SDKLayers.dll`), and a Direct3D 12 hardware GPU for GPU-dependent tests

> GoogleTest `v1.15.2` is fetched automatically via CMake `FetchContent` if `third_party/googletest` is absent.

### Configure, Build, and Test

Run from a **Visual Studio 2022 x64 Native Tools** environment:

```powershell
# Configure and build (Release)
cmake --preset msvc-release
cmake --build --preset msvc-release

# Full hardware validation (all 104 CTest entries — requires D3D12 GPU + Graphics Tools)
ctest --preset msvc-release

# CPU-only subset (76 CTest entries — suitable for GPU-less CI runners)
ctest --preset msvc-release -E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb))"

# GPU-dependent subset only (28 CTest entries)
ctest --preset msvc-release -R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb))"

# Optional: build and run with AddressSanitizer enabled
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan

# Run Milestone 8 benchmarks & multi-module complex guest application runner (Release)
.\build\msvc-release\pz_m8_benchmarks.exe
.\build\msvc-release\pz_m8_complex_app_runner.exe
```

---

## Transparency & Limitations

> [!IMPORTANT]
> 1. **Retail Xbox gameplay has not yet been demonstrated:** Project Zero does not boot or run commercial Xbox titles, firmware, or dashboard software.
> 2. **`PZSH` is an independently developed shader IR, not an Xbox shader format:** Live `IDxcCompiler3` compilation translates clean-room `PZSH` modules to SM 6.0 DXIL; it does not ingest proprietary Xbox shader binaries.
> 3. **Actual Xbox GPU command compatibility remains unproven:** All rendering, differential checks, and endurance runs execute Project Zero's clean-room guest command stream and synthetic workloads, not commercial Xbox GPU command streams.
> 4. **External precompiled DXIL ingestion and Shader Model 6.6+ bindless compatibility remain upcoming work:** Parsing external precompiled DXIL containers and dynamic bindless descriptor indexing are targeted for Milestone 9+.
> 5. **Xbox-specific operating system and DLL ABI coverage remains incomplete:** Console/GDK system DLLs (`kernelx`, `xgameruntime`, `d3d12_x`, etc.) remain unimplemented beyond clean-room host stubs and diagnostics (see [`retail-readiness-blockers.md`](docs/architecture/retail-readiness-blockers.md)).
> 6. **Encrypted retail container processing is outside the clean-room project scope:** Encrypted `XVC` / `MSIXVC` package decryption and proprietary key handling are excluded.
> 7. **Production DXR, mesh shaders, and VRS remain planned for Milestone 10:** Hardware ray tracing (`BLAS`/`TLAS`, SBT, `DispatchRays`), mesh/amplification shaders, and Variable Rate Shading remain deferred.
> 8. **Class 7 unsynchronized CPU/GPU aliasing remains unsupported:** `UnsynchronizedConcurrentCpuGpuAliased` deterministically returns `UnsupportedFeature`.
> 9. **Native in-process execution is not a security sandbox:** `pz_exec` enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness, not isolation against untrusted code.
> 10. **Eight completed milestones do not mean 80% retail game compatibility:** Milestone progress measures verified runtime architecture, not commercial game coverage.
> 11. **Synthetic FPS does not predict actual gameplay FPS:** High synthetic frame rates (`8,596 FPS` in M8 endurance) reflect lightweight test payloads and do not predict commercial game frame rates.

---

## FAQ

<details>
<summary><strong>Can Project Zero run retail Xbox Series games right now?</strong></summary>

No. At `v0.8.0-translation-compat`, Project Zero executes independently authored multi-module PE32+ `.exe` + `.dll` guest applications, clean-room `PZSH` shaders compiled in-process to SM 6.0 DXIL, D3D12 multi-pass/BC-compressed workloads, XInput/WASAPI services, and atomic save containers. Retail Xbox games, encrypted containers, and proprietary console OS/GPU interfaces remain outside current coverage; see [`docs/architecture/retail-readiness-blockers.md`](docs/architecture/retail-readiness-blockers.md) for the full technical breakdown.

</details>

<details>
<summary><strong>What is <code>PZSH</code>, and is it an Xbox shader binary format?</strong></summary>

`PZSH` is Project Zero's own clean-room binary shader IR (`"PZSH"` v1 with `FNV-1a64` checksum). It is **not** an Xbox shader format. In Milestone 8, `ShaderTranslator` validates `PZSH` modules, lowers them to HLSL, and compiles them in-process via Windows SDK `dxil.dll` + `dxcompiler.dll` (`IDxcCompiler3`) to hardware-signed SM 6.0 DXIL, caching compiled pipelines in a 128-bit hash cache. External precompiled DXIL ingestion is planned for Milestone 9.

</details>

<details>
<summary><strong>How are GPU tests validated against CPU-only CI?</strong></summary>

Standard GitHub-hosted Windows runners lack discrete D3D12 hardware GPUs, so CI executes the **76 CPU-only CTest entries** (`-E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb))"`). Full validation of all **104 CTest entries**—including the **28 GPU-dependent cases** under the D3D12 Debug Layer and GPU-Based Validation—runs on bare-metal Direct3D 12 hardware (verified on AMD Radeon RX 9070 XT).

</details>

<details>
<summary><strong>Does Milestone 8's multi-GB memory validation mean 9.5 GiB of physical VRAM was allocated?</strong></summary>

No. Project Zero tracks five distinct categories (`Reserved`, `Committed`, `Resident`, `Mapped`, `ActivelyAccessed`). In the Series X tier, **`9.531 GiB` (`10.234 GB`)** is combined **committed** Guest RAM (`3.500 GiB`) plus placed D3D12 GPU heaps (`6.000 GiB`), while **resident** GPU heaps are strictly capped at `4.000 GiB` (`4.014 GiB` live DXGI VRAM) via `Evict` / `MakeResident` paging, and **`3.570 GiB`** is actively touched and checksum-verified across CPU and GPU.

</details>

<details>
<summary><strong>Is hardware ray tracing (DXR) implemented, and is the native loader a security sandbox?</strong></summary>

Production DXR (`BLAS`/`TLAS`, shader binding tables, `DispatchRays`), mesh shaders, and VRS are scheduled for **Milestone 10**. And no—`pz_exec` is not a security sandbox; it enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness rather than isolation against untrusted code.

</details>

---

## License & Legal Disclaimer

Project Zero is licensed under the **GNU General Public License v3.0 or later** (`SPDX-License-Identifier: GPL-3.0-or-later`). See [LICENSE](LICENSE) for details. Third-party dependency **GoogleTest** (`v1.15.2`, fetched via CMake `FetchContent`) remains under its original **BSD-3-Clause** license.

Project Zero is an independent experimental research project. It is **not** affiliated with, authorized by, sponsored by, or endorsed by Microsoft Corporation or Xbox. Project Zero does **not** include, distribute, or provide commercial games, system firmware, proprietary SDKs, encryption keys, or copyrighted game assets. All trademarks belong to their respective owners.
