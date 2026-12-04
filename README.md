<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/assets/wordmark.svg" />
    <source media="(prefers-color-scheme: light)" srcset=".github/assets/wordmark-light.svg" />
    <img alt="Project Zero" src=".github/assets/wordmark.svg" width="560" />
  </picture>
</p>

<h3 align="center">Built from zero. Engineered for native performance.</h3>

<p align="center">
  <em>Rethinking Xbox Series compatibility from the ground up.</em>
</p>

<p align="center">
  <img alt="C++23" src="https://img.shields.io/badge/C%2B%2B-23-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Platform: Windows x86-64" src="https://img.shields.io/badge/Platform-Windows%20x86--64-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Build: CMake 3.28+ / Ninja" src="https://img.shields.io/badge/Build-CMake%203.28%2B%20%2F%20Ninja-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Graphics Target: Direct3D 12" src="https://img.shields.io/badge/Graphics%20Target-Direct3D%2012-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Status: Graphics Foundation (v0.5.0)" src="https://img.shields.io/badge/Status-Graphics%20Foundation%20(v0.5.0)-8B5CF6?style=flat-square&labelColor=09090B" />
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/License-GPL--3.0--or--later-8B5CF6?style=flat-square&labelColor=09090B" /></a>
</p>

---

Project Zero is an experimental compatibility runtime built from the ground up to explore native Xbox Series execution on Windows PCs.

Instead of inheriting years of architectural compromises, Project Zero begins with a clean C++23 foundation designed around explicit memory ownership, native x86-64 execution, predictable synchronization and modern Direct3D 12 graphics architecture.

No shortcuts. No accumulated workarounds. Just engineering from first principles.

Designed as an ambitious next-generation experimental compatibility runtime from first principles—rather than a collection of game-specific patches—Project Zero prioritizes a clean C++23 architecture, native execution, efficient memory management, explicit resource ownership, modern Direct3D 12 graphics architecture, independent correctness verification, long-term scalability, and transparent development progress.

---

## Current Development Status

Project Zero is at **`v0.5.0-graphics-foundation`** (**5 completed development milestones** verified and committed). Across the full suite, **78 distinct CTest cases** achieved **1,872 successful test executions** across 4 MSVC configurations (Debug, Release, RelWithDebInfo, and ASan — baseline + 5× stress repeats per configuration), with **`0`** D3D12 validation errors, **`0`** ASan violations, **`0`** GPU resource leaks, and **`0`** compiler warnings or errors. During independent milestone audit prior to approval, **7 implementation defects and 4 validation gaps** were caught and corrected.

> Note: The **`1,872`** figure represents repeated stress and multi-configuration executions of the **`78` distinct CTest cases**—not 1,872 separate test cases.

With Milestone 5 complete, Project Zero has evolved from foundational systems infrastructure into a runtime capable of executing original native synthetic applications and rendering through its own native **Direct3D 12 graphics backend** (validated on bare-metal **AMD Radeon RX 9070 XT** hardware alongside W^X `pz_exec`, MASM64 Win64 ABI checks, FLS-backed TLS, SEH unwind registration, sharded `pz_kernel` handles, 1:1 guest threading, synchronization primitives, and sandboxed asynchronous IOCP storage).

> [!IMPORTANT]
> **Transparency & Limitations**
> - **Retail Xbox software is not currently supported:** Project Zero does not boot or run commercial/retail Xbox games, Xbox firmware, or dashboard software.
> - **Synthetic rendering does not establish Xbox GPU command compatibility:** Milestone 5 compute and off-screen rendering tests validate Project Zero's own native Direct3D 12 backend, not Xbox GPU command buffers.
> - **Proprietary shader translation is not implemented:** Shaders in Milestone 5 are original HLSL shaders compiled offline via Windows SDK `dxc.exe`, not translated Xbox binaries.
> - **Production DXR is not implemented:** Hardware ray tracing (BLAS/TLAS, SBT, `DispatchRays`) remains planned for **Milestone 10**.
> - **Unsynchronized concurrent CPU/GPU aliased memory (Class 7) remains unsupported:** `UnsynchronizedConcurrentCpuGpuAliased` is deterministically rejected with `UnsupportedFeature`.
> - **PE static TLS remains unsupported:** Synthetic PE32+ modules requiring static TLS are explicitly rejected.
> - **Five completed milestones do not mean 50% retail game compatibility:** Completed milestones measure verified foundational runtime subsystems, not commercial application coverage.
> - **Native in-process execution (`pz_exec`) is not a security sandbox:** `pz_exec` is an experimental execution harness for correctness and memory-protection validation, not isolation against untrusted code.

---

## Project Philosophy

- **Eliminate architectural debt** — Design subsystems cleanly from first principles instead of patching legacy assumptions or accumulating game-specific workarounds.
- **Minimize translation overhead** — Leverage native x86-64 execution on Windows rather than unnecessary instruction-level emulation layers.
- **Correctness before compatibility** — Establish strict invariants, independent correctness verification, and deterministic regression testing prior to pursuing application compatibility.
- **Explicit memory & resource ownership** — Track every virtual range, physical backing view, budget category, kernel handle, descriptor slot, and multi-domain timeline retirement state explicitly for long-term scalability.
- **Zero silent undefined behavior & transparent progress** — Enforce checked arithmetic, `std::expected` error propagation, strict compiler warnings (`PZ_WARNINGS_AS_ERRORS=ON`), AddressSanitizer, D3D12 Debug Layer / GBV / DRED validation, and openly documented limitations.

---

## Architecture Overview

The diagram below maps all ten architectural layers of Project Zero and distinguishes **verified implemented subsystems (M1–M5)** from **partial foundations** and **planned components (not yet operational)**.

```mermaid
flowchart TD
    L1["1. Native x86-64 Execution (pz_exec) — Implemented (Synthetic M3)"]
    L2["2. ABI Compatibility Layer (Win64 ABI / MASM64 / SEH / FLS) — Implemented (M3)"]
    L3["3. Kernel Services & Async I/O (pz_kernel: Sharded Handles, Sync, 1:1 Threads, Timelines, Sandboxed IOCP) — Implemented (M4)"]
    L4["4. Guest Virtual Address Management (GuestVaManager) — Implemented (M2)"]
    L5["5. Physical Memory Backing & GPU Residency (PhysicalMemoryManager / PersistentBackingArena / GpuMemoryManager / Placed 64 MiB Heaps / DXGI Budget) — Implemented (M2/M5)"]
    L6["6. CPU/GPU Coherency (CoherencyTracker: 6 Verified Production Classes; Class 7 Unsynchronized Aliasing Open) — Partial (M2/M5)"]
    L7["7. Graphics Command Processing (DirectD3d12CommandRecorder + Optional LinearCommandIrRecorder) — Implemented (M5)"]
    L8["8. Direct3D 12 Backend (Queues, Fences, Descriptors, Compute & Off-Screen Render; Swapchain/Presentation M6, DXR M10) — Partial (M5 Core Implemented)"]
    L9["9. Synchronization & Multi-Domain Resource Retirement (CPU + Direct/Compute/Copy D3D12 Fences) — Implemented (M2/M5)"]
    L10["10. Native Windows Hardware Integration (Win32 VM / IOCP / D3D12 Core Implemented; DXGI Swapchain M6, DXR M10) — Partial"]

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

    class L1,L2,L3,L4,L5,L7,L9 implemented;
    class L6,L8,L10 partial;
```

**Architecture Legend:**
- **Purple solid border (`#8B5CF6` on `#1E1B4B`) — Implemented (Verified M1–M5):** Built, unit-tested, and verified on committed tags (`v0.1.0`–`v0.5.0`).
- **Violet solid border (`#A78BFA` on `#27272A`) — Partial / Foundation:** Core runtime subsystems are implemented and hardware-verified; remaining boundaries (Class 7 unsynchronized CPU/GPU aliasing, DXGI swapchain presentation in M6, and DXR in M10) are scoped to later milestones.
- **Muted dashed border (`#52525B` on `#09090B`) — Planned (Not Yet Operational):** Scheduled for upcoming milestones and **not** currently implemented or functional.

---

## Technology Stack

| Component | Technology & Configuration |
| :--- | :--- |
| **Language** | `C++23` (`/permissive-`, `/Zc:__cplusplus`, `/Zc:preprocessor`) |
| **Assembly** | `MASM64` (`ml64`) for Win64 ABI verification |
| **Build System** | `CMake 3.28+`, `Ninja`, `CMakePresets.json` |
| **Compiler** | `MSVC 19.42+` (verified); `clang-cl` presets defined (pending host verification) |
| **OS & Platform APIs** | `Windows 11 x86-64` (`VirtualAlloc2`, `CreateFileMapping2`, `MapViewOfFile3`, `FlsAlloc`, `RtlAddFunctionTable`, `WaitOnAddress`, `IOCP`, `Direct3D 12`, `DXGI 1.6`, Windows SDK `dxc.exe`) |
| **Testing & Sanitization** | `GoogleTest v1.15.2`, `CTest`, MSVC AddressSanitizer (`ASan`), D3D12 Debug Layer, GBV & DRED |

---

## Development Roadmap

- [x] **Milestone 1: Foundation Zero** (`v0.1.0-foundation-zero` — *Verified & Committed*)
- [x] **Milestone 2: Memory Core** (`v0.2.0-memory-core` — *Verified & Committed*)
- [x] **Milestone 3: Native Execution & ABI** (`v0.3.0-native-execution` — *Verified & Committed*)
- [x] **Milestone 4: Kernel Compatibility & Asynchronous I/O** (`v0.4.0-kernel-compatibility` — *Verified & Committed*)
- [x] **Milestone 5: D3D12 Graphics Foundation** (`v0.5.0-graphics-foundation` — *Verified & Committed*)
- [ ] **Milestone 6: Graphics Execution, Presentation, Asset Streaming & Frame Pacing** (*In Development* — `ExecuteIndirect`, PSO & shader caching, DXGI swapchain presentation, continuous synthetic 3D rendering, async texture streaming, frame pacing, end-to-end performance telemetry)
- [ ] **Milestone 7: System Integration** (*Planned*)
- [ ] **Milestone 8: Application Compatibility** (*Planned*)
- [ ] **Milestone 9: Performance Engineering** (*Planned*)
- [ ] **Milestone 10: Advanced Graphics & DXR** (*Planned — Production DXR*)

> *Five completed milestones represent verified foundational runtime infrastructure and do not mean 50% retail Xbox game compatibility.*

---

## Verified Engineering Achievements

All achievements below are verified across committed tags `v0.1.0-foundation-zero` through `v0.5.0-graphics-foundation`, backed by **78 distinct CTest cases** and **1,872 successful test executions** across 4 MSVC configurations (Debug, Release, RelWithDebInfo, ASan — baseline + 5× stress repeats per configuration) with **`0`** D3D12 validation errors, **`0`** ASan violations, **`0`** GPU resource leaks, **`0`** compiler warnings/errors, and **7 implementation defects and 4 validation gaps** caught and resolved during independent audit:

### Milestones 1–4: Core, Memory, Native Execution & Kernel Foundation
1. **C++23 native runtime foundation** — `pz_core` and `pz_platform_vm` with `std::expected` error handling, checked arithmetic, `CPUID`/`XGETBV` feature detection, and a monotonic QPC clock.
2. **Persistent virtual memory arenas & guest VA management** — `PersistentBackingArena` with lazy `2 MiB` chunk commits and `GuestVaManager` (`DirectIdentity` / `ApertureRebased`, partitioned sorted flat-range VMA, `CreateFileMapping2` + `MapViewOfFile3` multi-view aliasing, and `SECTION_MAP_EXECUTE`).
3. **Explicit memory budget accounting** — `MemoryBudgetTracker` spanning 8 distinct categories, explicit binary GiB vs. decimal GB separation, and an anti-double-charging invariant.
4. **Native x86-64 synthetic PE execution, W^X & MASM64 Win64 ABI verification** — `PeParser` (hardened by a 10,000-seed deterministic mutation fuzzer), W^X `ModuleLoader` (zero `RWX` mappings), `ExecutionEngine`, `DIR64` relocations, `HostImportRegistry`, FLS-backed TLS, `RtlAddFunctionTable` SEH unwind registration, and `win64_abi_verify.asm`.
5. **32-shard `GuestHandleTable`, 1:1 threading & synchronization primitives** — Lock-free/sharded handles, cooperative `GuestThread` with zero `TerminateThread`, `KernelEvent`, `KernelMutex`, `KernelSemaphore`, deadlock-free `WaitService`, and `WaitOnAddress` futex waiting.
6. **Sandboxed asynchronous IOCP storage backend** — Windows I/O Completion Port worker pipeline scoped to sandboxed virtual filesystem roots with buffered and `FILE_FLAG_NO_BUFFERING` paths.

### Milestone 5: Direct3D 12 Graphics Foundation (`v0.5.0-graphics-foundation`)
1. **Vendor-neutral D3D12 device initialization & capability probing** — `D3d12DeviceContext` selecting discrete GPUs via `IDXGIFactory6::EnumAdapterByGpuPreference`, probing Feature Level `12_2`, Shader Model `6.7`, Enhanced Barriers, and `OPTIONS16` / `GPU_UPLOAD` (ReBAR), with Debug Layer, GPU-Based Validation (GBV), and DRED integration.
2. **Three-queue GPU architecture & device-loss fence guard** — `GpuQueueManager` and `GpuQueueContext` managing `Direct`, `Compute`, and `Copy` queues with atomic `ExecuteCommandLists + Signal`, pooled Win32 fence events, cross-queue GPU `Wait`, and mandatory `UINT64_MAX` device-loss guard.
3. **Placed `64 MiB` GPU heap suballocation & DXGI budget integration** — `GpuMemoryManager` managing `64 KiB`-aligned placed resources inside persistent `64 MiB` `ID3D12Heap` pools, `UPLOAD`/`READBACK` staging rings, `MemoryBudgetTracker` synchronization, and `IDXGIAdapter3` local VRAM budget polling.
4. **40-bit generation-checked CPU descriptors & fence-retired shader-visible rings** — `DescriptorSystem` separating generation-validated CPU staging pools (`CBV_SRV_UAV`, `RTV`, `DSV`, `SAMPLER`) from persistent bindless regions and fence-gated transient shader-visible descriptor rings.
5. **Dual-path command recording & fence-gated allocator pooling** — `CommandContextPool` with default `DirectD3d12CommandRecorder`, opt-in `LinearCommandIrRecorder` (`enable_experimental_command_ir`), explicit `Transition`/`UAV`/`Aliasing` barrier batching, and fence-gated `ID3D12CommandAllocator::Reset`.
6. **Extended lock hierarchy (`Levels 0.3–6.0`) & multi-domain retirement** — `MultiDomainTimelineHost` bridging `RetirementManager` across CPU + `Direct`, `Compute`, and `Copy` D3D12 fences for deterministic deferred lifetime reclamation.
7. **Tiered CPU/GPU coherency across 6 verified production classes** — `GpuCoherencyManager` supporting `ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, AVX2 `SmallBufferShadowDiff`, `ScopedEpochPageTrap`, and `DirectGpuUploadHeap` (`GPU_UPLOAD`/ReBAR), while deterministically rejecting unsupported Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`).
8. **Hardware GPU timestamp profiling** — `GpuTimestampProfiler` resolving `ID3D12QueryHeap(TIMESTAMP)` and `GetTimestampFrequency` into nanosecond GPU execution timings.
9. **Offline HLSL-to-DXIL/DXBC shader build pipeline** — Build-time compilation of original synthetic compute, vertex, and pixel shaders via Windows SDK `dxc.exe`.
10. **Async Compute execution & dual-recorder equivalence** — `WorkloadC` validating `buffer_hash_cs` compute dispatch and bit-exact readback across both `DirectD3d12CommandRecorder` and `LinearCommandIrRecorder`.
11. **Off-screen 3D rasterization & depth-occlusion rendering** — `WorkloadD` rendering geometry with depth testing and occlusion verified through deterministic readback.
12. **Textured quad rendering with point sampling & CBV tinting** — `WorkloadE` verifying SRV texture sampling, static/dynamic sampler binding, and constant buffer view tinting via off-screen readback.
13. **Cross-queue GPU synchronization & placed aliasing barriers** — `WorkloadF` validating a `Copy -> Compute -> Direct` three-queue chain with placed-resource aliasing barriers on live discrete hardware.
14. **Full-stack M1–M5 synthetic guest execution** — `WorkloadI` executing multi-threaded `pz_exec` guest code coordinating `pz_kernel` handles, IOCP async I/O, and `GraphicsRuntime` D3D12 compute/readback end to end.
15. **Repeated lifecycle stress & zero-leak verification** — `WorkloadG` and `WorkloadJ` verifying multi-threaded descriptor wraparound/exhaustion, stale handle rejection, and repeated `GraphicsRuntime` create/shutdown cycles with `0` D3D12 Debug Layer / GBV errors and `0` leaked COM/GPU objects.

---

## Benchmark Results

### Milestone 5: Direct3D 12 Graphics Foundation (Synthetic Benchmarks)

| Metric | Verified Result | Workload / Scope |
| :--- | :--- | :--- |
| **Direct command recording overhead vs. raw D3D12** | **`+7.9%`** (`32.7 µs` vs. `30.3 µs`) | `256` mixed compute commands, 1 thread (`DirectD3d12CommandRecorder`) |
| **Four-thread direct command recording** | **`111,821 lists/s`** | `256` commands/list across 4 independent recording threads |
| **Four-thread Command IR recording** | **`107,753 lists/s`** | `256` commands/list across 4 threads (`LinearCommandIrRecorder`) |
| **Additional median queue submission latency** | **`200 ns`** (`1,000 ns` vs. `800 ns` raw) | 2-frame-in-flight `submit_and_recycle` vs. bare `ExecuteCommandLists + Signal` |
| **CPU-to-VRAM upload bandwidth** | **`15.09 GiB/s`** | `16 MiB` CPU `memcpy` into `UPLOAD` ring -> Copy Queue DMA to `DEFAULT` VRAM |
| **VRAM-to-CPU readback bandwidth** | **`36.65 GiB/s`** | `16 MiB` Copy Queue DMA from `DEFAULT` VRAM -> `READBACK` heap |
| **Descriptor allocation, SRV creation and release** | **`75 ns`** amortized median | 40-bit generation-validated CPU descriptor pool (`batch=16`) |
| **Multi-domain resource retirement** | **`93.8 ns`** median | `RetirementManager` retire + poll across 3 GPU domains (`Direct + Compute + Copy`) |

### Milestones 2–4: Memory, Execution & Kernel Subsystem Benchmarks

| Subsystem / Operation | Verified Measurement | Notes |
| :--- | :--- | :--- |
| **`PersistentBackingArena` vs. `VirtualAlloc2` (32T `4 KiB`)** | `6,481,773 ops/s` vs. `137,177 ops/s` (**47.3x**) | `9.2 µs` vs. `1,126.4 µs` P99 (`122.9x` lower P99) |
| **Partitioned `GuestVaManager` lookup (32T)** | `165.3M ops/s` (`32` partitions) vs. `19.0M ops/s` (`1` partition) | **8.7x** throughput; **85.7x** lower P99.9 (`371.9 ns` vs. `31.9 µs`) |
| **Batched native `ExecutionEngine::invoke` (`batch=128`)** | `117.2 ns` (`8.52M ops/s`, `0.000 OS/op`) | With MASM64 Win64 ABI verification: `126.7 ns` (`+9.5 ns` canary overhead) |
| **`PeParser::parse` (`payload_a_minimal`)** | `321.3 ns` (`5,587.7 MiB/s`) | Bounds-checked PE32+ header, section, and directory validation |
| **32-shard `GuestHandleTable` (`insert_resolve_close`, 16T)** | `21.74M ops/s` (`606.2 ns` P50, `0.00%` contention) | **4.21x** faster than Win32 `CreateEventW+CloseHandle` (`5.16M ops/s`) |
| **`KernelMutex` uncontended (`1T`) & `KernelEvent` wakeup (`2T`)** | `25.41M ops/s` (`37.5 ns` P50) · `400.0 ns` P50 | `KernelMutex` **5.26x** faster than Win32 `Mutex`; `KernelEvent` **3.25x** lower latency vs. Win32 Event |
| **`GuestThread` 1:1 create + join** | `50.80 µs` P50 vs. `50.55 µs` native `std::thread` | `+0.25 µs` (`+0.5%`) overhead over native OS thread creation and join |
| **Sandboxed IOCP async I/O (`4` workers, `64 MiB` synthetic file)** | OS-cached `64 KiB QD=64`: `8,029.2 MiB/s` (`128,468 IOPS`) | Unbuffered (`FILE_FLAG_NO_BUFFERING`) `256 KiB QD=64`: `2,540.8 MiB/s` |

### Test Environment

- **CPU:** `AMD Ryzen 9 9950X3D` (16 cores / 32 threads, AVX2 / AVX-512, Invariant TSC)
- **GPU:** `AMD Radeon RX 9070 XT` (`16 GiB` dedicated VRAM, Direct3D Feature Level `12_2`, Shader Model `6.7`, `GPU_UPLOAD` + `ReBAR`)
- **Memory:** `31.19 GiB` RAM
- **OS:** Windows 11 x86-64 (Build 26300, QPC 10 MHz)
- **Toolchain:** MSVC `19.42.34436.0`, Ninja `Release`, `PZ_WARNINGS_AS_ERRORS=ON`

> [!NOTE]
> **Methodology & Limitations**
> - All numbers above measure **synthetic engineering microbenchmarks** across memory, execution, kernel, IOCP storage, and Direct3D 12 graphics subsystems. They are **NOT** Xbox game performance measurements or emulator FPS figures.
> - Full methodology and hardware reports: [`docs/benchmarks/milestone-2-memory-benchmarks.md`](docs/benchmarks/milestone-2-memory-benchmarks.md), [`docs/benchmarks/milestone-3-execution-benchmarks.md`](docs/benchmarks/milestone-3-execution-benchmarks.md), [`docs/benchmarks/milestone-4-kernel-benchmarks.md`](docs/benchmarks/milestone-4-kernel-benchmarks.md), and [`docs/benchmarks/milestone-5-graphics-benchmarks.md`](docs/benchmarks/milestone-5-graphics-benchmarks.md).

---

## Building from Source

### Prerequisites

- **OS:** Windows 11 x86-64
- **Compiler & Assembler:** Visual Studio 2022 with MSVC `19.42+` (C++23 support) and MASM (`ml64`)
- **Build Tools:** CMake `3.28+` and Ninja
- **Windows SDK & Graphics Validation:** Windows SDK **`dxc.exe`** (required for offline HLSL shader compilation), **Windows Graphics Tools** optional feature (`d3d12SDKLayers.dll`), and a **Direct3D 12 hardware GPU** (required for running `pz_graphics_tests`)

> GoogleTest `v1.15.2` is automatically fetched via CMake `FetchContent` if `third_party/googletest` is not present locally.

### Configure, Build, and Test

Run from a **Visual Studio 2022 x64 Native Tools** environment:

```powershell
# Configure and build (Release)
cmake --preset msvc-release
cmake --build --preset msvc-release

# Full hardware validation (all 78 CTest cases — requires D3D12 GPU + Graphics Tools)
ctest --preset msvc-release

# CPU-only subset (68 CTest cases — as executed on GPU-less GitHub-hosted CI runners)
ctest --preset msvc-release -E "^Graphics"

# Optional: build and run with AddressSanitizer enabled
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan

# Optional: run synthetic hardware microbenchmarks (Release)
.\build\msvc-release\pz_benchmarks.exe
.\build\msvc-release\pz_memory_benchmarks.exe
.\build\msvc-release\pz_exec_benchmarks.exe
.\build\msvc-release\pz_kernel_benchmarks.exe
.\build\msvc-release\pz_graphics_benchmarks.exe
```

---

## Contributing & Community

- [Contributing Guide](CONTRIBUTING.md)
- [Code of Conduct](CODE_OF_CONDUCT.md)
- [Security Policy](SECURITY.md)
- [Support](SUPPORT.md)
- [Changelog](CHANGELOG.md)

---

## FAQ

<details>
<summary><strong>Can Project Zero run Xbox Series games or Xbox shaders right now?</strong></summary>

No. Project Zero is at `v0.5.0-graphics-foundation` and currently executes original synthetic x86-64 PE32+ payloads alongside native Direct3D 12 compute and off-screen rendering tests compiled from original HLSL shaders (`dxc.exe`). Retail Xbox software, Xbox GPU command streams, and proprietary Xbox shader translation are not implemented.

</details>

<details>
<summary><strong>Is ray tracing (DXR) implemented?</strong></summary>

No. Milestone 5 establishes the core Direct3D 12 device, queue, memory, descriptor, command, and coherency foundations, while production hardware ray tracing (DXR — BLAS/TLAS acceleration structures, shader binding tables, and `DispatchRays`) is planned for **Milestone 10**.

</details>

<details>
<summary><strong>How are GPU tests validated in CI vs. bare-metal hardware?</strong></summary>

Standard GitHub-hosted CI runners do not provide discrete Direct3D 12 hardware GPUs, so CI executes the 68 CPU-only CTest cases using `ctest --preset <preset> -E "^Graphics"`. Full validation of all **78 CTest cases**—including all 10 `pz_graphics_tests` suites under the D3D12 Debug Layer, GPU-Based Validation, and DRED—is executed on bare-metal Direct3D 12 hardware (validated on AMD Radeon RX 9070 XT).

</details>

<details>
<summary><strong>Why build from scratch in C++23?</strong></summary>

Starting from a clean C++23 baseline avoids legacy architectural compromises and enables strict memory ownership, checked arithmetic, `std::expected` error propagation, and deterministic verification from the very first milestone.

</details>

<details>
<summary><strong>Why target Windows x86-64 and Direct3D 12?</strong></summary>

Targeting Windows 11 x86-64 allows direct execution of native x86-64 machine code alongside modern Win32 virtual memory and synchronization primitives (`VirtualAlloc2`, `CreateFileMapping2`, `MapViewOfFile3`, `WaitOnAddress`, `IOCP`), while Direct3D 12 provides explicit resource, synchronization, and command-submission semantics aligned with modern GPU execution.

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
