<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/assets/wordmark.svg" />
    <source media="(prefers-color-scheme: light)" srcset=".github/assets/wordmark-light.svg" />
    <img alt="Project Zero" src=".github/assets/wordmark.svg" width="560" />
  </picture>
</p>

<h3 align="center">Built from zero. Engineered for native execution. Designed for correctness, compatibility and performance.</h3>

<p align="center">
  <em>An independently developed, C++23 experimental Xbox Series compatibility runtime for Windows x86-64.</em>
</p>

<p align="center">
  <img alt="C++23" src="https://img.shields.io/badge/C%2B%2B-23-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Platform: Windows x86-64" src="https://img.shields.io/badge/Platform-Windows%20x86--64-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Graphics: Direct3D 12" src="https://img.shields.io/badge/Graphics-Direct3D%2012-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Milestones: 6 / 10 Complete" src="https://img.shields.io/badge/Milestones-6%20%2F%2010%20Complete-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="CTest: 87 Cases" src="https://img.shields.io/badge/CTest-87%20Cases-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Status: v0.6.0-graphics-execution" src="https://img.shields.io/badge/Status-v0.6.0--graphics--execution-8B5CF6?style=flat-square&labelColor=09090B" />
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/License-GPL--3.0--or--later-8B5CF6?style=flat-square&labelColor=09090B" /></a>
</p>

---

Project Zero is an experimental compatibility runtime built from first principles to explore native Xbox Series execution on Windows x86-64 PCs.

Instead of inheriting legacy architectural compromises or accumulating game-specific workarounds, Project Zero builds from a clean C++23 core grounded in explicit memory ownership, native x86-64 execution, deterministic synchronization, and modern Direct3D 12 graphics execution.

---

## Current Development Status

Project Zero has completed **6 of 10 planned architectural milestones** (`v0.6.0-graphics-execution`); **Milestone 7 is now in active development**.

- **Verification Matrix:** **87 distinct CTest cases** across 6 test suites (`pz_tests`, `pz_memory_tests`, `pz_exec_tests`, `pz_kernel_tests`, `pz_graphics_tests`, `pz_m6_tests`) achieved **1,740 / 1,740 successful repeated test executions** (`87 × 5` stress repeats × `4` MSVC configurations: `Debug`, `Release`, `RelWithDebInfo`, and `ASan`), with **`0` compiler warnings**, **`0` ASan errors**, **`0` D3D12 validation errors**, and **`0` leaked GPU objects**. During independent verification prior to Milestone 6 approval, **9 substantive correctness defects** were identified and resolved.
- **30.25-Minute Continuous Hardware Endurance:** Executed continuously on bare-metal **AMD Radeon RX 9070 XT** hardware (`1,815 s` wall-clock, `pz_synthetic_scene_app.exe` in Release): **20,328,974 synthetic frames rendered** (`11,200.57 FPS` mean, `0.0893 ms` mean / `0.0829 ms` P50 / `0.1945 ms` P99), **33,605 textures streamed & published** (`33,603` evicted & reclaimed), **zero measured VRAM growth** (`0` bytes drift across minutes 1–30 at `122.26 MiB`), and **`0` device losses or validation errors**.

> Note: The **`1,740`** execution total reflects repeated stress runs (`5×` across `4` build configurations) of the **`87` distinct CTest cases**—not 1,740 separate test cases.

With Milestone 6 complete, `pz_graphics` supports real-time D3D12 graphics execution across a 3-layer synthetic guest command stream (`Direct` and coalescing `LinearCommandIrRecorder`), GPU-driven `ExecuteIndirect` compute-culling and draw submission, per-mip `SubresourceStateTracker`, 10-state bounded asynchronous `AssetStreamer`, persistent `PipelineCache` (`ID3D12PipelineLibrary1`), windowed DXGI flip-model presentation (`SwapchainPresenter`), waitable `FramePacer`, and 13-stage ETW-enabled `FrameTelemetryCollector`.

> [!IMPORTANT]
> **Transparency & Limitations**
> - **Retail Xbox software is not supported:** Project Zero does not boot or run retail/commercial Xbox games, Xbox firmware, or dashboard software.
> - **Synthetic benchmarks do not predict retail game FPS:** All frame-time, FPS, and endurance measurements reflect synthetic Direct3D 12 workloads, not commercial Xbox titles, and synthetic rendering does not establish Xbox GPU command compatibility.
> - **Proprietary shader translation is not implemented:** Shaders are original HLSL shaders compiled offline via Windows SDK `dxc.exe`, not translated Xbox shader binaries.
> - **Production DXR is not implemented:** Hardware ray tracing (BLAS/TLAS, SBT, `DispatchRays`) is planned for **Milestone 10**; raytracing PSOs and opcodes deterministically return `UnsupportedFeature`.
> - **Class 7 unsynchronized concurrent CPU/GPU aliasing is unsupported:** `UnsynchronizedConcurrentCpuGpuAliased` remains explicitly unsupported and deterministically returns `UnsupportedFeature`.
> - **PE static TLS is unsupported:** Synthetic PE32+ modules requiring static TLS are explicitly rejected.
> - **`pz_exec` is not a security sandbox:** Native in-process execution enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness, not isolation against untrusted code.
> - **6 / 10 milestones does not equal 60% retail game compatibility:** Milestone completion measures verified runtime architecture progress, not commercial game coverage.

---

## Visual Showcase (Genuine M6 Hardware-Rendered Captures)

All screenshots below were captured natively on bare-metal **AMD Radeon RX 9070 XT** hardware from `pz_synthetic_scene_app.exe` via WIC lossless PNG export—no mockups or post-processing edits.

<p align="center">
  <img src="docs/screenshots/m6_synthetic_scene_1080p_steady.png" alt="Milestone 6 1920x1080 steady-state Command IR rendering" width="100%" />
</p>
<p align="center">
  <em><strong>1080p Steady-State (Command IR):</strong> 1920×1080 steady-state Command IR rendering (<code>2 FiF</code>, <code>128</code> indirect-culled crystals, streamed multi-mip textures, live 13-stage HUD &amp; frame-time graph, <code>122 MiB</code> VRAM).</em>
</p>

<p align="center">
  <img src="docs/screenshots/m6_synthetic_scene_1440p_indirect.png" alt="Milestone 6 2560x1440 ExecuteIndirect compute-cull and draw pipeline" width="100%" />
</p>
<p align="center">
  <em><strong>1440p GPU-Driven Indirect Execution:</strong> 2560×1440 GPU-driven <code>ExecuteIndirect</code> compute-cull + draw pipeline (<code>P95: 0.21 ms</code>, <code>P99: 0.23 ms</code>, <code>154 MiB</code> VRAM on AMD Radeon RX 9070 XT).</em>
</p>

<p align="center">
  <img src="docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png" alt="Milestone 6 deterministic fallback checkerboard SRV prior to async streaming publication" width="100%" />
</p>
<p align="center">
  <em><strong>Deterministic Fallback Before Publication:</strong> Deterministic fallback checkerboard SRV active (<code>Stream Pub: 0</code>) prior to asynchronous multi-mip texture publication (<code>Stream Pub: 2</code> in steady-state captures), verifying non-blocking streaming with zero frame stalls.</em>
</p>

---

## Architecture Overview

The diagram below maps all ten architectural layers of Project Zero across **verified implemented subsystems (M1–M6)** and **partial / upcoming boundaries**.

```mermaid
flowchart TD
    L1["1. Native x86-64 Execution (pz_exec) — Implemented (Synthetic M3)"]
    L2["2. ABI Compatibility Layer (Win64 ABI / MASM64 / SEH / FLS) — Implemented (M3)"]
    L3["3. Kernel Services & Async I/O (pz_kernel: Sharded Handles, Sync, 1:1 Threads, Timelines, Sandboxed IOCP) — Implemented (M4)"]
    L4["4. Guest Virtual Address Management (GuestVaManager) — Implemented (M2)"]
    L5["5. Physical Memory Backing & GPU Residency (PhysicalMemoryManager / PersistentBackingArena / GpuMemoryManager / Placed 64 MiB Heaps / DXGI Budget) — Implemented (M2/M5)"]
    L6["6. CPU/GPU Coherency — 6 Verified Classes; Class 7 Open"]
    L7["7. Graphics Command Processing (3-Layer Guest Stream, DirectD3d12CommandRecorder + LinearCommandIrRecorder) — Implemented (M5/M6)"]
    L8["8. Direct3D 12 Backend (Queues, Fences, Descriptors, PSO Cache, ExecuteIndirect, Async Streaming, Flip Swapchain, Frame Pacer) — Implemented (M5/M6; DXR M10)"]
    L9["9. Synchronization & Multi-Domain Resource Retirement (CPU + Direct/Compute/Copy D3D12 Fences) — Implemented (M2/M5/M6)"]
    L10["10. Native Windows Hardware Integration (Win32 VM / IOCP / D3D12 / DXGI Flip Swapchain / ETW Implemented; Audio/Input M7-M9, DXR M10)"]

    L1 --> L2
    L2 --> L3
    L1 --> L4
    L3 --> L4
    L4 --> L5
    L5 --> L6
    L3 --> L7
    L6 --> L7
    L7 --> L8
    L5 --> L9
    L8 --> L9
    L4 --> L10
    L5 --> L10
    L8 --> L10
    L9 --> L10

    classDef implemented fill:#1E1B4B,stroke:#8B5CF6,stroke-width:2px,color:#FAFAFA;
    classDef partial fill:#27272A,stroke:#A78BFA,stroke-width:2px,color:#FAFAFA;
    classDef planned fill:#09090B,stroke:#52525B,stroke-width:2px,stroke-dasharray: 5 5,color:#A1A1AA;

    class L1,L2,L3,L4,L5,L7,L8,L9 implemented;
    class L6,L10 partial;
```

**Architecture Legend:**
- **Purple solid border (`#8B5CF6` on `#1E1B4B`) — Implemented (Verified M1–M6):** Built, stress-tested, and hardware-verified on committed tags (`v0.1.0`–`v0.6.0`).
- **Violet solid border (`#A78BFA` on `#27272A`) — Partial / Open Boundary:** Core infrastructure is implemented and verified; remaining scoped boundaries (Class 7 unsynchronized concurrent CPU/GPU aliasing, Audio/Input in M7–M9, and production DXR in M10) are explicitly deferred.
- **Muted dashed border (`#52525B` on `#09090B`) — Planned (Not Yet Operational):** Scheduled for upcoming milestones and not currently implemented.

---

## Development Roadmap (6 / 10 Complete)

- [x] **Milestone 1: Foundation Zero** (`v0.1.0-foundation-zero` — *Complete*)
- [x] **Milestone 2: Memory Core** (`v0.2.0-memory-core` — *Complete*)
- [x] **Milestone 3: Native Execution & ABI** (`v0.3.0-native-execution` — *Complete*)
- [x] **Milestone 4: Kernel Compatibility & Asynchronous I/O** (`v0.4.0-kernel-compatibility` — *Complete*)
- [x] **Milestone 5: Direct3D 12 Graphics Foundation** (`v0.5.0-graphics-foundation` — *Complete*)
- [x] **Milestone 6: Graphics Execution, Presentation & Frame Pacing** (`v0.6.0-graphics-execution` — *Complete*)
- [ ] **Milestone 7: Audio/Input, Shader/ABI Translation Foundations & Extended System Services** (*In Active Development*)
- [ ] **Milestones 8–9: Extended Compatibility Runtime Infrastructure & System Services** (*Planned*)
- [ ] **Milestone 10: Integrated Hardware Raytracing (DXR) & Advanced GPU Features** (*Planned — Production DXR*)

> *6 of 10 architectural milestones completed — milestone completion tracks runtime architecture progress, not a retail game compatibility percentage.*

---

## Milestone 6 & Full-Stack Performance Benchmarks

### 720p–4K Hardware Benchmark Comparison (Synthetic 3D Lit Multi-Mip Workload)

Measured on **AMD Ryzen 9 9950X3D** + **AMD Radeon RX 9070 XT**, Windows 11 Build 26300, MSVC `19.42.34436.0` Release (`2 FiF`, `200` `SteadyState` frames after `30` `Warmup`, `0` slow frames dropped). All 4 rendering paths produce a **bit-exact identical 720p image** (FNV-1a64 checksum `0x696d9bad55b75b41`).

| Resolution / Workload | Native D3D12 Ref (FPS · P50 / P99 ms) | PZ Direct (FPS · P50 / P99 ms) | PZ Command IR (FPS · P50 / P99 ms) | PZ ExecuteIndirect (FPS · P50 / P99 ms) |
| :--- | :--- | :--- | :--- | :--- |
| **720p (64d)** | `24,908.2` (`0.036 / 0.103`) | `20,663.1` (`0.043 / 0.158`) | `20,860.3` (`0.046 / 0.123`) | `18,160.7` (`0.050 / 0.181`) |
| **1080p (64d)** | `18,080.1` (`0.049 / 0.246`) | **`18,316.5`** (`0.050 / 0.134`) | **`18,461.9`** (`0.050 / 0.145`) | `16,805.0` (`0.057 / 0.137`) |
| **1440p (64d)** | `15,366.1` (`0.063 / 0.178`) | **`15,651.5`** (`0.060 / 0.124`) | **`16,418.6`** (`0.056 / 0.147`) | `14,861.6` (`0.065 / 0.168`) |
| **4K / 2160p (64d)** | `11,164.4` (`0.088 / 0.206`) | **`11,366.3`** (`0.086 / 0.172`) | **`12,153.5`** (`0.080 / 0.188`) | **`11,295.4`** (`0.087 / 0.138`) |
| **1080p (512d)** | `10,572.1` (`0.093 / 0.147`) | `6,265.4` (`0.137 / 0.292`) | `—` | `8,385.0` (`0.119 / 0.202`) |
| **4K / 2160p (512d)** | `5,738.9` (`0.170 / 0.296`) | `5,199.9` (`0.174 / 0.282`) | `—` | **`6,015.3`** (`0.165 / 0.232`) |

> **Hardware Parity Highlight:** In these synthetic workloads, Project Zero's `PZ Command IR` and `PZ Direct` paths outperform the minimal native D3D12 reference at **1080p, 1440p, and 4K (64 draws)** with substantially lower P99 tail latency (`0.134–0.145 ms` vs. `0.246 ms` at 1080p; `0.124–0.147 ms` vs. `0.178 ms` at 1440p), while `PZ ExecuteIndirect` outperforms native CPU draw loops at **4K 64 draws** (`11,295.4` vs. `11,164.4 FPS`, P99 `0.138` vs. `0.206 ms`) and **4K 512 draws** (`6,015.3` vs. `5,738.9 FPS`, P99 `0.232` vs. `0.296 ms`).

### Milestone 6 Subsystem & Endurance Highlights

| Subsystem / Metric | Verified Result | Scope / Notes |
| :--- | :--- | :--- |
| **`PipelineCache` concurrent scaling & disk reload** | **`3.91×` 4T scaling** (`336,518 ops/s`) · **`6.7×` disk reload** (`132.2 µs` vs. `~888 µs` first cold compile) | `ID3D12PipelineLibrary1` + CRC/adapter envelope validation (`11.7 µs` 4T warm hit P50) |
| **`FrameTelemetryCollector` overhead** | **`+18.8 ns/frame`** (`25.0 ns` ring/ETW vs. `6.2 ns` disabled atomic fast-path) | 13-stage per-frame telemetry + ETW `TraceLoggingWrite` markers |
| **`AssetStreamer` 10-state cycle** | **`663.3 µs` P50** (`256×256` 9-mip texture, `351 KiB` peak staging) | `100/100` deterministic publications and reclamations; fallback SRV before publish |
| **30.25-minute continuous hardware endurance** | **`20,328,974` frames** (`11,200.57 FPS` mean, `0.0893 ms` mean / `0.0829 ms` P50 / `0.1945 ms` P99) | `33,605` streamed / `33,603` evicted & reclaimed; **`0 B` VRAM drift** (`122.26 MiB`) |

### Milestones 2–5 Core Subsystem Highlights

| Subsystem / Operation | Verified Measurement | Notes |
| :--- | :--- | :--- |
| **`PersistentBackingArena` vs. `VirtualAlloc2` (32T `4 KiB`)** | **`47.3×`** (`6,481,773` vs. `137,177 ops/s`) | `9.2 µs` vs. `1,126.4 µs` P99 (`122.9×` lower P99) |
| **Batched native `ExecutionEngine::invoke` (`batch=128`)** | **`117.2 ns`** (`8.52M ops/s`, `0.000 OS/op`) | With MASM64 Win64 ABI verification: `126.7 ns` (`+9.5 ns` canary overhead) |
| **32-shard `GuestHandleTable` (`insert_resolve_close`, 16T)** | **`4.21×`** (`21.74M` vs. `5.16M ops/s` Win32 `CreateEventW+CloseHandle`) | `606.2 ns` P50, `0.00%` contention |
| **D3D12 upload / readback bandwidth (`16 MiB` Copy DMA)** | **`15.09 GiB/s` upload · `36.65 GiB/s` readback** | `UPLOAD` ring -> `DEFAULT` VRAM and `DEFAULT` VRAM -> `READBACK` heap |

> [!NOTE]
> **Synthetic Benchmark Scope:** Every measurement above is an engineering benchmark of **synthetic workloads** (`pz_m6_benchmarks.exe`, `pz_synthetic_scene_app.exe`, and M2–M5 subsystem benchmarks) on `AMD Ryzen 9 9950X3D` / `AMD Radeon RX 9070 XT` (Windows 11 Build 26300, MSVC `19.42.34436.0`). They do **not** represent retail Xbox game performance.
>
> Full reports and raw telemetry: [`docs/benchmarks/milestone-6-execution-benchmarks.md`](docs/benchmarks/milestone-6-execution-benchmarks.md), [`docs/benchmarks/milestone-6-30min-stress.json`](docs/benchmarks/milestone-6-30min-stress.json), [`docs/benchmarks/foundation-zero-benchmarks.md`](docs/benchmarks/foundation-zero-benchmarks.md), [`docs/benchmarks/milestone-2-memory-benchmarks.md`](docs/benchmarks/milestone-2-memory-benchmarks.md), [`docs/benchmarks/milestone-3-execution-benchmarks.md`](docs/benchmarks/milestone-3-execution-benchmarks.md), [`docs/benchmarks/milestone-4-kernel-benchmarks.md`](docs/benchmarks/milestone-4-kernel-benchmarks.md), and [`docs/benchmarks/milestone-5-graphics-benchmarks.md`](docs/benchmarks/milestone-5-graphics-benchmarks.md).

---

## Documentation Navigation

| Category | Key Documents |
| :--- | :--- |
| **Architecture & Decisions** | [Overview](docs/architecture/overview.md) · [Subsystem Boundaries](docs/architecture/subsystem-boundaries.md) · [Memory Model](docs/architecture/memory-model.md) · [Concurrency Model](docs/architecture/concurrency-model.md) · [Graphics Model](docs/architecture/graphics-model.md) · [Roadmap](docs/architecture/development-roadmap.md) · [ADRs (`decisions.md`)](docs/architecture/decisions.md) |
| **Milestone Specifications** | [M1 Foundation Zero](docs/architecture/foundation-zero-spec.md) · [M2 Memory Core](docs/architecture/milestone-2-memory-core-spec.md) · [M3 Native Execution](docs/architecture/milestone-3-native-execution-spec.md) · [M4 Kernel & I/O](docs/architecture/milestone-4-kernel-spec.md) · [M5 D3D12 Foundation](docs/architecture/milestone-5-graphics-spec.md) · [M6 Graphics Execution](docs/architecture/milestone-6-graphics-execution-spec.md) |
| **Benchmark Reports** | [M1](docs/benchmarks/foundation-zero-benchmarks.md) · [M2](docs/benchmarks/milestone-2-memory-benchmarks.md) · [M3](docs/benchmarks/milestone-3-execution-benchmarks.md) · [M4](docs/benchmarks/milestone-4-kernel-benchmarks.md) · [M5](docs/benchmarks/milestone-5-graphics-benchmarks.md) · [M6 Execution & Parity](docs/benchmarks/milestone-6-execution-benchmarks.md) · [M6 30.25-Min JSON](docs/benchmarks/milestone-6-30min-stress.json) |
| **Verification Reports** | [M1](docs/verification/foundation-zero-verification.md) · [M2](docs/verification/milestone-2-verification.md) · [M3](docs/verification/milestone-3-verification.md) · [M4](docs/verification/milestone-4-verification.md) · [M5](docs/verification/milestone-5-verification.md) · [M6 Independent Sign-Off](docs/verification/milestone-6-verification.md) |
| **Community & Policies** | [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Code of Conduct](CODE_OF_CONDUCT.md) · [Security Policy](SECURITY.md) · [Support](SUPPORT.md) · [License](LICENSE) |

---

## Building from Source

### Prerequisites

- **OS:** Windows 11 x86-64
- **Compiler & Assembler:** Visual Studio 2022 with MSVC `19.42+` (C++23 support) and MASM (`ml64`)
- **Build Tools:** CMake `3.28+` and Ninja
- **Windows SDK & Graphics Validation:** Windows SDK **`dxc.exe`** (offline HLSL-to-DXIL compilation), **Windows Graphics Tools** optional feature (`d3d12SDKLayers.dll`), and a **Direct3D 12 hardware GPU** (required for `pz_graphics_tests` and `pz_m6_tests`)

> GoogleTest `v1.15.2` is automatically fetched via CMake `FetchContent` if `third_party/googletest` is not present locally.

### Configure, Build, and Test

Run from a **Visual Studio 2022 x64 Native Tools** environment:

```powershell
# Configure and build (Release)
cmake --preset msvc-release
cmake --build --preset msvc-release

# Full hardware validation (all 87 CTest cases — requires D3D12 GPU + Graphics Tools)
ctest --preset msvc-release

# CPU-only subset (68 CTest cases — suitable for GPU-less CI runners)
ctest --preset msvc-release -E "^(Graphics|M6)"

# GPU-dependent subset only (19 CTest cases across pz_graphics_tests and pz_m6_tests)
ctest --preset msvc-release -R "^(Graphics|M6)"

# Optional: build and run with AddressSanitizer enabled
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan

# Optional: run synthetic hardware microbenchmarks & 3D scene app (Release)
.\build\msvc-release\pz_benchmarks.exe
.\build\msvc-release\pz_memory_benchmarks.exe
.\build\msvc-release\pz_exec_benchmarks.exe
.\build\msvc-release\pz_kernel_benchmarks.exe
.\build\msvc-release\pz_graphics_benchmarks.exe
.\build\msvc-release\pz_m6_benchmarks.exe
.\build\msvc-release\pz_synthetic_scene_app.exe
```

---

## FAQ

<details>
<summary><strong>Can Project Zero run retail Xbox Series games or Xbox shaders right now?</strong></summary>

No. Project Zero is at `v0.6.0-graphics-execution` and executes original synthetic x86-64 PE32+ payloads alongside real-time native Direct3D 12 rendering, `ExecuteIndirect`, async texture streaming, and flip-model presentation driven by original HLSL shaders (`dxc.exe`). Retail Xbox software, Xbox GPU command streams, and proprietary Xbox shader translation are not implemented.

</details>

<details>
<summary><strong>Is hardware ray tracing (DXR) implemented?</strong></summary>

No. Production hardware ray tracing (DXR — BLAS/TLAS acceleration structures, shader binding tables, and `DispatchRays`) is planned for **Milestone 10**. In Milestone 6, raytracing PSOs and command opcodes deterministically fail with `UnsupportedFeature`.

</details>

<details>
<summary><strong>How are GPU tests validated against CPU-only CI?</strong></summary>

Standard GitHub-hosted CI runners do not provide discrete Direct3D 12 hardware GPUs, so CPU-only test execution uses `ctest --preset <preset> -E "^(Graphics|M6)"` (`68` CTest cases). Full validation of all **87 CTest cases**—including all **19 GPU-dependent cases** (`-R "^(Graphics|M6)"`) across `pz_graphics_tests` and `pz_m6_tests` under the D3D12 Debug Layer, GPU-Based Validation, and DRED—is executed on bare-metal Direct3D 12 hardware (verified on AMD Radeon RX 9070 XT).

</details>

<details>
<summary><strong>Why build from scratch in C++23?</strong></summary>

Starting from a clean C++23 baseline avoids legacy architectural compromises and enables explicit memory ownership, checked arithmetic, `std::expected` error propagation, and independent verification from the first milestone.

</details>

<details>
<summary><strong>Is the native loader a security sandbox?</strong></summary>

No. `pz_exec` enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI verification for correctness and stability, but executing native host instructions within the process is not a security boundary against untrusted code.

</details>

<details>
<summary><strong>What license is Project Zero released under?</strong></summary>

Project Zero is licensed under the GNU General Public License v3.0 or later (`GPL-3.0-or-later`). See [LICENSE](LICENSE) for full terms. Third-party dependency GoogleTest (`v1.15.2`, fetched via CMake `FetchContent`) remains under its original BSD-3-Clause license.

</details>

---

## License

Project Zero is licensed under the **GNU General Public License v3.0 or later** (`SPDX-License-Identifier: GPL-3.0-or-later`). See [LICENSE](LICENSE) for details.

Third-party dependency **GoogleTest** (`v1.15.2`, fetched via CMake `FetchContent`) remains under its original **BSD-3-Clause** license.

---

## Legal Disclaimer

Project Zero is an independent experimental research project. It is **not** affiliated with, authorized by, sponsored by, or endorsed by Microsoft Corporation or Xbox.

Project Zero does **not** include, distribute, or provide commercial games, system firmware, proprietary SDKs, encryption keys, or copyrighted game assets. All trademarks, service marks, and product names referenced in documentation belong to their respective owners.
