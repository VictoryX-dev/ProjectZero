<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/assets/wordmark.svg" />
    <source media="(prefers-color-scheme: light)" srcset=".github/assets/wordmark-light.svg" />
    <img alt="Project Zero" src=".github/assets/wordmark.svg" width="560" />
  </picture>
</p>

<h3 align="center">Built from zero. Engineered for native execution. Designed for correctness, compatibility and performance.</h3>

<p align="center">
  <em>The foundation is built. Now it scales.</em>
</p>

<p align="center">
  <a href="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml"><img alt="CI — Windows x64 MSVC" src="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml/badge.svg" /></a>
  <img alt="Milestones: 7 / 10 Complete" src="https://img.shields.io/badge/Milestones-7%20%2F%2010%20Complete-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="CTest: 95 Cases" src="https://img.shields.io/badge/CTest-95%20Cases-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Status: v0.7.0-scale-compatibility" src="https://img.shields.io/badge/Status-v0.7.0--scale--compatibility-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="C++23" src="https://img.shields.io/badge/C%2B%2B-23-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Platform: Windows x86-64" src="https://img.shields.io/badge/Platform-Windows%20x86--64-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Graphics: Direct3D 12" src="https://img.shields.io/badge/Graphics-Direct3D%2012-A78BFA?style=flat-square&labelColor=09090B" />
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/License-GPL--3.0--or--later-8B5CF6?style=flat-square&labelColor=09090B" /></a>
</p>

---

Project Zero is an experimental C++23 compatibility runtime for Windows x86-64, built from first principles around explicit memory ownership, native x86-64 execution, deterministic synchronization, and modern Direct3D 12 graphics.

With **Milestone 7 (`v0.7.0-scale-compatibility`)**, Project Zero transitions from a graphics execution foundation into a high-scale compatibility runtime (**7 of 10 architectural milestones complete**; **Milestone 8 in active development**):

- **PE32+ Static TLS Donor Bank:** Native static TLS support via a host donor bank without TEB tampering or executable code patching (`8`-module / `64 KiB`-per-module envelope).
- **Console Memory Budget Profiles:** Configured guest memory budgets for **Series S (`7.6 GB`)** and **Series X (`13.5 GB`)** profiles.
- **Fence-Safe GPU Residency & Overcommit:** Live D3D12 `Evict` / `MakeResident` cycling under residency pressure (`37,786` evictions and `37,775` `MakeResident` operations during endurance).
- **High-Scale Parallel Graphics & Async PSOs:** Parallel command recording (**`2.79×`** faster; independent verifier **`3.22×`**), async PSO compilation storm protection (**`15.22×`** P99 main-thread reduction), and **`4,096` placed resources / `8,192` descriptors / `4,096` draw calls**.
- **Native Platform Services (`pz_services`):** Integrated **XInput** controller polling and **WASAPI** audio output alongside mixed Direct, Async Compute, and Copy execution.
- **Compatibility Matrix & Mixed Execution:** Programmatic **31-entry** capability registry ([`docs/architecture/compatibility-gaps.md`](docs/architecture/compatibility-gaps.md)) driving combined graphics, compute, copy, audio, and input workloads.
- **Verification Matrix:** **95 distinct CTest cases** / **1,900 / 1,900 successful repeated test executions** across 4 MSVC configurations (`Debug`, `Release`, `RelWithDebInfo`, `ASan`) with **`0` compiler warnings**, **`0` ASan/D3D12 validation errors**, and **`5` substantive correctness defects** independently identified and resolved.
- **15.50-Minute Heavy Hardware Endurance:** **`4,684,901` synthetic frames** rendered on bare-metal **AMD Radeon RX 9070 XT** at stable **`218.77 MiB`** DXGI VRAM with **`0` device losses, validation errors, or unbounded growth**.

---

## Visual Showcase (Hardware-Rendered Milestone 7 Captures)

Captured natively on bare-metal **AMD Radeon RX 9070 XT** hardware from `pz_m7_heavy_workload_app.exe` via lossless PNG export—no mockups or post-processing edits.

<p align="center">
  <img src="docs/screenshots/m7_heavy_scene_series_x_1440p.png" alt="Milestone 7 2560x1440 heavy synthetic workload under Series X profile" width="100%" />
</p>
<p align="center">
  <em><strong>Series X Profile (2560×1440):</strong> Heavy synthetic workload with <code>4,096</code> objects, <code>4,109</code> active GPU resources, <code>192 MiB</code> residency cap, and mixed Direct / Async Compute / Copy / Audio / Input execution on AMD Radeon RX 9070 XT.</em>
</p>

<p align="center">
  <img src="docs/screenshots/m7_heavy_scene_series_s_residency_pressure.png" alt="Milestone 7 1920x1080 residency-pressure workload under Series S profile" width="100%" />
</p>
<p align="center">
  <em><strong>Series S Residency Pressure (1920×1080):</strong> <code>3,072</code> objects constrained under a <code>64 MiB</code> residency cap with live fence-safe <code>Evict</code> / <code>MakeResident</code> cycling.</em>
</p>

> Preserved **Milestone 6** hardware-rendered showcase (1080p steady-state Command IR, 1440p `ExecuteIndirect` compute-cull, and async streaming fallback): [`docs/benchmarks/milestone-6-execution-benchmarks.md`](docs/benchmarks/milestone-6-execution-benchmarks.md) · [`1080p Steady`](docs/screenshots/m6_synthetic_scene_1080p_steady.png) · [`1440p Indirect`](docs/screenshots/m6_synthetic_scene_1440p_indirect.png) · [`Streaming Fallback`](docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png).

---

## Architecture Overview

```mermaid
flowchart TD
    L12["1–2. Native x86-64 Execution & Win64 ABI + PE32+ Static TLS Donor Bank (pz_exec, M3/M7)"]
    L3["3. Kernel Services & Async I/O (pz_kernel: Sharded Handles, Sync, 1:1 Threads, IOCP — M4)"]
    L4["4. Guest Virtual Address Management (GuestVaManager — M2)"]
    L5["5. Physical Memory Backing, Series S/X Budgets & Fence-Safe GPU Residency/Overcommit (pz_memory / GpuResidencyManager — M2/M5/M7)"]
    L6["6. CPU/GPU Coherency — 6 Verified Classes; Class 7 Open"]
    L7["7. Graphics Command Processing — Parallel Lowering, Direct & Coalesced Command IR (M5–M7)"]
    L8["8. Direct3D 12 Backend — Queues, Fences, Async PSO Storm Protection, ExecuteIndirect, Streaming & Flip Swapchain (M5–M7; DXR M10)"]
    L9["9. Synchronization & Multi-Domain Resource Retirement (CPU + Direct/Compute/Copy Fences — M2/M5–M7)"]
    L10["10. Native Windows Hardware Integration (Win32 VM / IOCP / D3D12 / DXGI / XInput / WASAPI / ETW Implemented; Save Containers M8–M9, DXR M10)"]
    L11["11. Platform Services & Compatibility Matrix — Native XInput, WASAPI Audio & 31-Entry Capability Registry (pz_services, M7)"]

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

**Legend:** **Purple solid (`#8B5CF6`)** = Implemented (Verified M1–M7) · **Violet solid (`#A78BFA`)** = Partial / Open Boundary (Class 7 Coherency, Save Containers M8–M9, DXR M10) · **Muted dashed (`#52525B`)** = Planned.

---

## Performance Highlights

### Milestone 7 Scale & Residency Benchmarks

Measured on **AMD Ryzen 9 9950X3D** + **AMD Radeon RX 9070 XT**, Windows 11 Build 26300, MSVC `19.42.34436.0` Release.

| Benchmark / Workload | Verified Result | Notes / Independent Verification |
| :--- | :--- | :--- |
| **Parallel Command Recording (`4,096` draws, `4T` vs `1T`)** | **`2.79×` faster** (`51.8 µs` vs. `144.6 µs` P50) | Independent verifier measured **`3.22×`** speedup |
| **Cold PSO Compilation Storm (`64` permutations)** | **`15.22×` lower P99** main-thread latency (`71.5 µs` vs. `1,087.8 µs`) | Background compilation queue; verifier measured **`25.67×`** |
| **High-Scale Scene Footprint** | **`4,096` placed resources · `8,192` active descriptors · `4,096` draw calls** | Live mixed graphics, async compute, copy, audio, and input |
| **15.50-Min Heavy Endurance (`2560×1440`, `128 MiB` cap)** | **`4,684,901` frames** (`5,037.56 FPS` mean, `0.196 ms` P50 / `0.325 ms` P99) | **`37,786` Evict / `37,775` MakeResident**; stable **`218.77 MiB`** VRAM; **`0`** device losses/errors |

### Cross-Milestone Summary (M2–M6)

- **M2 Memory Core:** `PersistentBackingArena` reached **`47.3×`** higher throughput than `VirtualAlloc2` at 32 threads (`6,481,773` vs. `137,177 ops/s`) with **`122.9×` lower P99** (`9.2 µs` vs. `1,126.4 µs`) — [`milestone-2-memory-benchmarks.md`](docs/benchmarks/milestone-2-memory-benchmarks.md).
- **M3 Native Execution:** Batched `ExecutionEngine::invoke` (`batch=128`) achieved **`117.2 ns`** per call (`8.52M ops/s`, `0.000 OS/op`; `126.7 ns` with MASM64 Win64 ABI verification) — [`milestone-3-execution-benchmarks.md`](docs/benchmarks/milestone-3-execution-benchmarks.md).
- **M4 Kernel & I/O:** 32-shard `GuestHandleTable` reached **`4.21×`** Win32 handle throughput (`21.74M` vs. `5.16M ops/s`, `606.2 ns` P50, `0.00%` contention) — [`milestone-4-kernel-benchmarks.md`](docs/benchmarks/milestone-4-kernel-benchmarks.md).
- **M5 D3D12 Foundation:** `16 MiB` Copy DMA measured **`15.09 GiB/s` upload** and **`36.65 GiB/s` readback** — [`milestone-5-graphics-benchmarks.md`](docs/benchmarks/milestone-5-graphics-benchmarks.md).
- **M6 Graphics Execution:** **20,328,974 synthetic frames** in 30.25-min endurance (`11,200.57 FPS`, `0 B` VRAM drift) plus 720p–4K RX 9070 XT parity across `Direct`, `Command IR`, and `ExecuteIndirect` — [`milestone-6-execution-benchmarks.md`](docs/benchmarks/milestone-6-execution-benchmarks.md).

> [!NOTE]
> **Synthetic Benchmark Scope:** All figures represent synthetic engineering benchmarks (`pz_m7_benchmarks.exe`, `pz_m7_heavy_workload_app.exe`, and M2–M6 suites), **not** retail Xbox game performance. Additionally, while the **Series S (`7.6 GB`)** and **Series X (`13.5 GB`)** console memory budget profiles were boundary-tested, they were **not** fully exercised at capacity by the `218.77 MiB` endurance workload.

---

## Development Roadmap (7 / 10 Complete)

- [x] **Milestone 1: Foundation Zero** (`v0.1.0-foundation-zero` — *Complete*)
- [x] **Milestone 2: Memory Core** (`v0.2.0-memory-core` — *Complete*)
- [x] **Milestone 3: Native Execution & ABI** (`v0.3.0-native-execution` — *Complete*)
- [x] **Milestone 4: Kernel Compatibility & Asynchronous I/O** (`v0.4.0-kernel-compatibility` — *Complete*)
- [x] **Milestone 5: Direct3D 12 Graphics Foundation** (`v0.5.0-graphics-foundation` — *Complete*)
- [x] **Milestone 6: Graphics Execution, Presentation & Frame Pacing** (`v0.6.0-graphics-execution` — *Complete*)
- [x] **Milestone 7: Scale, Residency, Static TLS & Platform Services** (`v0.7.0-scale-compatibility` — *Complete*)
- [ ] **Milestones 8–9: Shader/ABI Translation Foundations, Save Containers & Extended System Services** (*Milestone 8 In Active Development*)
- [ ] **Milestone 10: Integrated Hardware Raytracing (DXR) & Advanced GPU Features** (*Planned — Production DXR*)

> *7 of 10 architectural milestones completed — milestone progress does not mean 70% retail game compatibility.*

---

## Documentation Navigation

| Category | Key Documents |
| :--- | :--- |
| **Milestone 7 Core Docs** | [M7 Spec](docs/architecture/milestone-7-scale-compatibility-spec.md) · [31-Entry Compatibility Gaps](docs/architecture/compatibility-gaps.md) · [M7 Scale Benchmarks](docs/benchmarks/milestone-7-scale-benchmarks.md) · [M7 Endurance JSON](docs/benchmarks/milestone-7-heavy-endurance.json) · [M7 Verification](docs/verification/milestone-7-verification.md) |
| **Architecture & Decisions** | [Overview](docs/architecture/overview.md) · [Subsystem Boundaries](docs/architecture/subsystem-boundaries.md) · [Memory Model](docs/architecture/memory-model.md) · [Concurrency Model](docs/architecture/concurrency-model.md) · [Graphics Model](docs/architecture/graphics-model.md) · [Roadmap](docs/architecture/development-roadmap.md) · [ADRs (`decisions.md`)](docs/architecture/decisions.md) |
| **M1–M6 Specifications** | [M1](docs/architecture/foundation-zero-spec.md) · [M2](docs/architecture/milestone-2-memory-core-spec.md) · [M3](docs/architecture/milestone-3-native-execution-spec.md) · [M4](docs/architecture/milestone-4-kernel-spec.md) · [M5](docs/architecture/milestone-5-graphics-spec.md) · [M6](docs/architecture/milestone-6-graphics-execution-spec.md) |
| **M1–M6 Benchmarks** | [M1](docs/benchmarks/foundation-zero-benchmarks.md) · [M2](docs/benchmarks/milestone-2-memory-benchmarks.md) · [M3](docs/benchmarks/milestone-3-execution-benchmarks.md) · [M4](docs/benchmarks/milestone-4-kernel-benchmarks.md) · [M5](docs/benchmarks/milestone-5-graphics-benchmarks.md) · [M6 Execution](docs/benchmarks/milestone-6-execution-benchmarks.md) · [M6 Endurance JSON](docs/benchmarks/milestone-6-30min-stress.json) |
| **M1–M6 Verification** | [M1](docs/verification/foundation-zero-verification.md) · [M2](docs/verification/milestone-2-verification.md) · [M3](docs/verification/milestone-3-verification.md) · [M4](docs/verification/milestone-4-verification.md) · [M5](docs/verification/milestone-5-verification.md) · [M6](docs/verification/milestone-6-verification.md) |
| **Community & Policies** | [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Security Policy](SECURITY.md) · [Support](SUPPORT.md) · [Code of Conduct](CODE_OF_CONDUCT.md) · [License](LICENSE) |

---

## Building from Source

### Prerequisites

- **OS:** Windows 11 x86-64
- **Toolchain:** Visual Studio 2022 with MSVC `19.42+` (C++23), MASM (`ml64`), CMake `3.28+`, Ninja
- **Windows SDK & GPU:** Windows SDK `dxc.exe`, Windows Graphics Tools (`d3d12SDKLayers.dll`), and a Direct3D 12 hardware GPU for GPU-dependent tests

> GoogleTest `v1.15.2` is fetched automatically via CMake `FetchContent` if `third_party/googletest` is absent.

### Configure, Build, and Test

Run from a **Visual Studio 2022 x64 Native Tools** environment:

```powershell
# Configure and build (Release)
cmake --preset msvc-release
cmake --build --preset msvc-release

# Full hardware validation (all 95 CTest cases — requires D3D12 GPU + Graphics Tools)
ctest --preset msvc-release

# CPU-only subset (73 CTest cases — suitable for GPU-less CI runners)
ctest --preset msvc-release -E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap)"

# GPU-dependent subset only (22 CTest cases)
ctest --preset msvc-release -R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap)"

# Optional: build and run with AddressSanitizer enabled
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan

# Run Milestone 7 scale benchmarks & heavy workload app (Release)
.\build\msvc-release\pz_m7_benchmarks.exe
.\build\msvc-release\pz_m7_heavy_workload_app.exe
```

---

## Transparency & Limitations

> [!IMPORTANT]
> 1. **Retail Xbox game execution is not yet demonstrated or supported:** Project Zero does not boot or run commercial Xbox games, firmware, or dashboard software.
> 2. **Actual Xbox GPU command compatibility remains unproven:** All rendering and endurance runs use synthetic Direct3D 12 workloads, not commercial Xbox GPU command streams.
> 3. **Proprietary shader translation remains unimplemented:** Shaders are original HLSL shaders compiled offline via Windows SDK `dxc.exe`, not translated Xbox shader binaries.
> 4. **Production DXR remains deferred to Milestone 10:** Hardware ray tracing (BLAS/TLAS, SBT, `DispatchRays`) is unimplemented and deterministically returns `UnsupportedFeature`.
> 5. **Class 7 unsynchronized CPU/GPU aliasing remains unsupported:** `UnsynchronizedConcurrentCpuGpuAliased` deterministically returns `UnsupportedFeature`.
> 6. **Static TLS currently has an 8-module, 64 KiB-per-module envelope:** PE32+ modules exceeding the host donor bank limits are deterministically rejected.
> 7. **Native in-process execution is not a security sandbox:** `pz_exec` enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness, not isolation against untrusted code.
> 8. **Seven completed architectural milestones do not mean 70% retail game compatibility:** Milestone progress measures verified runtime architecture, not commercial game coverage.

---

## FAQ

<details>
<summary><strong>Can Project Zero run retail Xbox Series games or Xbox shaders right now?</strong></summary>

No. At `v0.7.0-scale-compatibility`, Project Zero executes synthetic x86-64 PE32+ payloads (including static TLS via the donor bank), mixed Direct/Compute/Copy D3D12 workloads, XInput/WASAPI services, and original HLSL shaders compiled with `dxc.exe`. Retail Xbox titles, Xbox GPU command streams, and proprietary shader translation are not implemented.

</details>

<details>
<summary><strong>How are GPU tests validated against CPU-only CI?</strong></summary>

Standard GitHub-hosted Windows runners lack discrete D3D12 hardware GPUs, so CI executes the **73 CPU-only CTest cases** (`-E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap)"`). Full validation of all **95 CTest cases**—including the **22 GPU-dependent cases** (`-R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap)"`) under the D3D12 Debug Layer, GPU-Based Validation, and DRED—runs on bare-metal Direct3D 12 hardware (verified on AMD Radeon RX 9070 XT).

</details>

<details>
<summary><strong>What does static TLS support in Milestone 7 cover?</strong></summary>

`pz_exec` supports native PE32+ static TLS through a host donor bank without TEB tampering or patching executable code, supporting up to **8 modules** with up to **64 KiB** per module.

</details>

<details>
<summary><strong>Is hardware ray tracing (DXR) implemented?</strong></summary>

No. Production DXR (`BLAS`/`TLAS`, shader binding tables, `DispatchRays`) is scheduled for **Milestone 10**.

</details>

<details>
<summary><strong>Is the native loader a security sandbox?</strong></summary>

No. `pz_exec` enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness and stability, not isolation against untrusted code.

</details>

---

## License & Legal Disclaimer

Project Zero is licensed under the **GNU General Public License v3.0 or later** (`SPDX-License-Identifier: GPL-3.0-or-later`). See [LICENSE](LICENSE) for details. Third-party dependency **GoogleTest** (`v1.15.2`, fetched via CMake `FetchContent`) remains under its original **BSD-3-Clause** license.

Project Zero is an independent experimental research project. It is **not** affiliated with, authorized by, sponsored by, or endorsed by Microsoft Corporation or Xbox. Project Zero does **not** include, distribute, or provide commercial games, system firmware, proprietary SDKs, encryption keys, or copyrighted game assets. All trademarks belong to their respective owners.
