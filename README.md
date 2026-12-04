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
  <img alt="Status: Early Runtime Foundation (v0.4.0)" src="https://img.shields.io/badge/Status-Early%20Runtime%20Foundation%20(v0.4.0)-8B5CF6?style=flat-square&labelColor=09090B" />
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/License-GPL--3.0--or--later-8B5CF6?style=flat-square&labelColor=09090B" /></a>
</p>

---

Project Zero is an experimental compatibility runtime built from the ground up to explore native Xbox Series execution on Windows PCs.

Instead of inheriting years of architectural compromises, Project Zero begins with a clean C++23 foundation designed around explicit memory ownership, native x86-64 execution, predictable synchronization and modern Direct3D 12 graphics architecture.

No shortcuts. No accumulated workarounds. Just engineering from first principles.

Designed as an ambitious next-generation experimental compatibility runtime from first principles—rather than a collection of game-specific patches—Project Zero prioritizes a clean C++23 architecture, native execution, efficient memory management, explicit resource ownership, modern Direct3D 12 graphics architecture, independent correctness verification, long-term scalability, and transparent development progress.

---

## Current Development Status

Project Zero is in **early foundational development** at **`v0.4.0-kernel-compatibility`** (4 verified milestones committed; **68 CTest cases**; **1,632 / 1,632** independent test executions passing across MSVC Debug, Release, RelWithDebInfo, and ASan with `0` compiler warnings).

At this stage, the runtime loads and executes **multi-threaded synthetic x86-64 PE32+ test payloads** with verified W^X enforcement, MASM64-backed Win64 ABI checking, FLS-backed TLS, SEH unwind registration, sharded kernel object handles, 1:1 native guest threading, synchronization primitives, and a sandboxed asynchronous IOCP storage backend.

> [!IMPORTANT]
> **Project Zero does NOT currently boot or run commercial/retail Xbox games, Xbox firmware, or dashboard software.**
>
> **Direct3D 12 graphics execution remains under development**, and `pz_exec` is an experimental research execution harness designed for deterministic validation of native loading, ABI transitions, and memory protection—**not a security sandbox**.

---

## Project Philosophy

- **Eliminate architectural debt** — Design subsystems cleanly from first principles instead of patching legacy assumptions or accumulating game-specific workarounds.
- **Minimize translation overhead** — Leverage native x86-64 execution on Windows rather than unnecessary instruction-level emulation layers.
- **Correctness before compatibility** — Establish strict invariants, independent correctness verification, and deterministic regression testing prior to pursuing application compatibility.
- **Explicit memory & resource ownership** — Track every virtual range, physical backing view, budget category, kernel handle, and timeline retirement state explicitly for long-term scalability.
- **Zero silent undefined behavior & transparent progress** — Enforce checked arithmetic, `std::expected` error propagation, strict compiler warnings (`PZ_WARNINGS_AS_ERRORS=ON`), AddressSanitizer validation, and openly documented milestones.

---

## Architecture Overview

The diagram below maps all ten architectural layers of Project Zero and distinguishes **verified implemented subsystems (M1–M4)** from **partial foundations** and **planned components (not yet operational)**.

```mermaid
flowchart TD
    L1["1. Native x86-64 Execution (pz_exec) — Implemented (Synthetic M3)"]
    L2["2. ABI Compatibility Layer (Win64 ABI / MASM64 / SEH / FLS) — Implemented (M3)"]
    L3["3. Kernel Services & Async I/O (pz_kernel: Sharded Handles, Sync, 1:1 Threads, Timelines, Sandboxed IOCP) — Implemented (M4)"]
    L4["4. Guest Virtual Address Management (GuestVaManager) — Implemented (M2)"]
    L5["5. Physical Memory Backing (PhysicalMemoryManager / PersistentBackingArena / MemoryBudgetTracker) — Partial: CPU-Side Implemented (VRAM/ReBAR Planned M5)"]
    L6["6. CPU/GPU Coherency (CoherencyTracker) — Partial: CPU Foundation (GPU Coherency Gate Open -> M5)"]
    L7["7. Graphics Command Processing — Planned (M5-M6)"]
    L8["8. Direct3D 12 Backend — Planned (M5-M6)"]
    L9["9. Synchronization & Resource Retirement (RetirementManager / Timelines) — Partial: Synthetic Timelines Implemented (D3D12 Fence Planned M5)"]
    L10["10. Native Windows Hardware Integration (Win32 VM / CPUID / QPC / WaitOnAddress / High-Res Timers / IOCP Implemented; D3D12 / DXGI / DXR Planned)"]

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

    class L1,L2,L3,L4 implemented;
    class L5,L6,L9,L10 partial;
    class L7,L8 planned;
```

**Architecture Legend:**
- **Purple solid border (`#8B5CF6` on `#1E1B4B`) — Implemented (Verified M1–M4):** Built, unit-tested, and verified on committed tags (`v0.1.0`–`v0.4.0`).
- **Violet solid border (`#A78BFA` on `#27272A`) — Partial / Foundation:** CPU-side or synthetic runtime infrastructure is implemented; hardware GPU, VRAM/ReBAR, or D3D12 fence integration remains planned.
- **Muted dashed border (`#52525B` on `#09090B`) — Planned (Not Yet Operational):** Scheduled for upcoming milestones and **not** currently implemented or functional.

---

## Technology Stack

| Component | Technology & Configuration |
| :--- | :--- |
| **Language** | `C++23` (`/permissive-`, `/Zc:__cplusplus`, `/Zc:preprocessor`) |
| **Assembly** | `MASM64` (`ml64`) for Win64 ABI verification |
| **Build System** | `CMake 3.28+`, `Ninja`, `CMakePresets.json` |
| **Compiler** | `MSVC 19.42+` (verified); `clang-cl` presets defined (pending host verification) |
| **OS & Platform APIs** | `Windows 11 x86-64` (`VirtualAlloc2`, `CreateFileMapping2`, `MapViewOfFile3`, `FlsAlloc`, `RtlAddFunctionTable`, `WaitOnAddress`, `IOCP`; `Direct3D 12` planned) |
| **Testing & Sanitization** | `GoogleTest v1.15.2`, `CTest`, MSVC AddressSanitizer (`ASan`) |

---

## Development Roadmap

- [x] **Milestone 1: Foundation Zero** (`v0.1.0-foundation-zero` — *Verified & Committed*)
- [x] **Milestone 2: Memory Core** (`v0.2.0-memory-core` — *Verified & Committed*)
- [x] **Milestone 3: Native Execution & ABI** (`v0.3.0-native-execution` — *Verified & Committed*)
- [x] **Milestone 4: Kernel Compatibility & Asynchronous I/O** (`v0.4.0-kernel-compatibility` — *Verified & Committed*)
- [ ] **Milestone 5: D3D12 Graphics Foundation** (*Next Milestone*)
- [ ] **Milestone 6: Graphics Execution** (*Planned*)
- [ ] **Milestone 7: System Integration** (*Planned*)
- [ ] **Milestone 8: Application Compatibility** (*Planned*)
- [ ] **Milestone 9: Performance Engineering** (*Planned*)
- [ ] **Milestone 10: Advanced Graphics & DXR** (*Planned*)

> *Completed milestones represent verified foundational runtime infrastructure and do not represent a percentage of retail Xbox game compatibility.*

---

## Verified Engineering Achievements

All achievements below are verified in committed tags `v0.1.0-foundation-zero`, `v0.2.0-memory-core`, `v0.3.0-native-execution`, and `v0.4.0-kernel-compatibility`:

1. **C++23 native runtime foundation** — `pz_core` and `pz_platform_vm` with `std::expected` error handling, checked arithmetic, `CPUID`/`XGETBV` feature detection, and a monotonic QPC clock.
2. **Persistent virtual memory arenas** — `PersistentBackingArena` with lazy `2 MiB` chunk commits, segregated size classes, sharded free lists, and bounded thread-local caches.
3. **Guest virtual address management & physical memory aliasing** — `GuestVaManager` (`DirectIdentity` and `ApertureRebased` modes, partitioned sorted flat-range VMA, placeholder split/coalesce, transactional rollback, `VaPinGuard`) paired with `CreateFileMapping2` + `MapViewOfFile3` multi-view aliasing and `SECTION_MAP_EXECUTE`.
4. **Explicit memory budget accounting** — `MemoryBudgetTracker` spanning 8 distinct categories, explicit binary GiB vs decimal GB separation, and an anti-double-charging invariant.
5. **Multi-domain resource retirement** — `RetirementManager` coordinating CPU, Graphics, Compute, and Copy timelines via `SyntheticTimelineProvider`.
6. **Native x86-64 synthetic PE execution & W^X enforcement** — `PeParser` (validated by a 10,000-seed deterministic mutation fuzzer), W^X `ModuleLoader` (zero `RWX` mappings, `W+X` rejection, `enforce_wx`), `ExecutionEngine`, `DIR64` base relocations, `HostImportRegistry`, FLS-backed TLS, and `RtlAddFunctionTable` SEH unwind registration.
7. **MASM64 Win64 ABI verification** — `win64_abi_verify.asm` verifying non-volatile GPRs, `XMM6`–`XMM15`, `RSP` alignment, and shadow space preservation across native calls.
8. **32-shard `GuestHandleTable` & kernel object model** — Lock-free/sharded handle resolution, reference-counted kernel objects, and clean handle lifecycle semantics.
9. **Native 1:1 guest threading** — `GuestThread` mapped 1:1 to native Windows threads with cooperative lifecycle management and zero `TerminateThread`.
10. **Synchronization primitives** — `KernelEvent`, `KernelMutex`, `KernelSemaphore`, deadlock-free multi-object `WaitService`, and `WaitOnAddress`-backed futex waiting.
11. **Sandboxed asynchronous IOCP storage backend** — Windows I/O Completion Port worker pipeline scoped to sandboxed virtual filesystem roots with buffered and `FILE_FLAG_NO_BUFFERING` paths.
12. **Integrated multi-threaded synthetic guest execution** — `payload_m4_integrated` executing multi-threaded guest code across `pz_exec` and `pz_kernel` handles, synchronization, threading, and async storage I/O.
13. **Independent correctness verification & regression testing** — Independent verifier sign-offs across all 4 committed milestones with 0 unresolved critical defects, backed by **68 CTest cases** and **1,632 / 1,632** successful independent test executions across MSVC Debug, Release, RelWithDebInfo, and ASan with `0` compiler warnings.

---

## Benchmark Results

### Persistent Backing Arena vs. Direct Windows Allocation (32-Thread `4 KiB` Synthetic Workload)

| Workload / Measurement | `PersistentBackingArena` | Direct `VirtualAlloc2` | Verified Comparison |
| :--- | :--- | :--- | :--- |
| **Warmed-up Aggregate Throughput (32T)** | `6,481,773 ops/s` | `137,177 ops/s` | **47.3x higher throughput** |
| **Warmed-up P99 Latency (32T)** | `9.2 µs` | `1,126.4 µs` | **122.9x lower P99** (`9.3x` lower P99.9) |
| **Cold-Start / Sustained Churn / Verifier** | — | — | **55.6x** cold-start · **59.8x** churn · **49.8x** verifier repro |

### Memory, Execution & Kernel Subsystem Microbenchmarks

| Subsystem / Operation | Verified Measurement | Notes |
| :--- | :--- | :--- |
| **Partitioned `GuestVaManager` lookup (32T)** | `165.3M ops/s` (`32` partitions) vs `19.0M ops/s` (`1` partition) | **8.7x** throughput; **85.7x** lower P99.9 (`371.9 ns` vs `31.9 µs`) |
| **Batched native `ExecutionEngine::invoke` (`batch=128`)** | `117.2 ns` (`8.52M ops/s`, `0.000 OS/op`) | With MASM64 Win64 ABI verification: `126.7 ns` (`+9.5 ns` canary overhead) |
| **`PeParser::parse` (`payload_a_minimal`)** | `321.3 ns` (`5,587.7 MiB/s`) | Bounds-checked PE32+ header, section, and directory validation |
| **32-shard `GuestHandleTable` (`insert_resolve_close`, 16T)** | `21.74M ops/s` (`606.2 ns` P50, `0.00%` contention) | **4.21x** faster than Win32 `CreateEventW+CloseHandle` (`5.16M ops/s`); `1T`: `11.94M ops/s` (**3.95x**) |
| **`KernelMutex` uncontended (`1T`) & `KernelEvent` wakeup (`2T`)** | `25.41M ops/s` (`37.5 ns` P50) · `400.0 ns` P50 | `KernelMutex` **5.26x** faster than Win32 `Mutex`; `KernelEvent` **3.25x** lower latency / **3.66x** throughput vs Win32 Event |
| **`GuestThread` 1:1 create + join** | `50.80 µs` P50 vs `50.55 µs` native `std::thread` | `+0.25 µs` (`+0.5%`) overhead over native OS thread creation and join |
| **Sandboxed IOCP async I/O (`4` workers, `64 MiB` synthetic file)** | OS-cached `64 KiB QD=64`: `8,029.2 MiB/s` (`128,468 IOPS`) | Unbuffered (`FILE_FLAG_NO_BUFFERING`) `256 KiB QD=64`: `2,540.8 MiB/s` (`6,265.5 MiB/s` uncontended verifier run) |

### Test Environment

- **CPU:** `AMD Ryzen 9 9950X3D` (16 cores / 32 threads, AVX2 / AVX-512, Invariant TSC)
- **Memory:** `31.19 GiB` RAM
- **OS:** Windows 11 x86-64 (Build 26300, VBS Enabled, QPC 10 MHz)
- **Toolchain:** MSVC `19.42.34436.0`, Ninja `Release`, `PZ_WARNINGS_AS_ERRORS=ON`

> [!NOTE]
> **Methodology & Limitations**
> - All numbers above measure **synthetic memory, execution, kernel, and IOCP storage microbenchmarks**. They are **NOT** emulator FPS figures or retail application performance.
> - The warmed-up arena path operates over pre-warmed `2 MiB` chunks and a `1 MiB` thread-local cache (`0.000 OS/op`, `batch=16`), compared against direct Win32 `VirtualAlloc2` reserve + commit + touch + release (`3.000 OS/op`, `batch=1`).
> - Kernel root causes of Win32 negative scaling (such as VBS, VAD locking, and TLB shootdowns) are inferred pending ETW/PMU profiling.
> - Full methodology and hardware reports: [`docs/benchmarks/milestone-2-memory-benchmarks.md`](docs/benchmarks/milestone-2-memory-benchmarks.md), [`docs/benchmarks/milestone-3-execution-benchmarks.md`](docs/benchmarks/milestone-3-execution-benchmarks.md), and [`docs/benchmarks/milestone-4-kernel-benchmarks.md`](docs/benchmarks/milestone-4-kernel-benchmarks.md).

---

## Building from Source

### Prerequisites

- **OS:** Windows 11 x86-64
- **Compiler & Assembler:** Visual Studio 2022 with MSVC `19.42+` (C++23 support) and MASM (`ml64`)
- **Build Tools:** CMake `3.28+` and Ninja

> GoogleTest `v1.15.2` is automatically fetched via CMake `FetchContent` if `third_party/googletest` is not present locally.

### Configure, Build, and Test

Run from a **Visual Studio 2022 x64 Native Tools** environment:

```powershell
# Configure, build, and run all 68 CTest cases (Release)
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release

# Optional: build and run with AddressSanitizer enabled
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan

# Optional: run synthetic hardware microbenchmarks (Release)
.\build\msvc-release\pz_benchmarks.exe
.\build\msvc-release\pz_memory_benchmarks.exe
.\build\msvc-release\pz_exec_benchmarks.exe
.\build\msvc-release\pz_kernel_benchmarks.exe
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
<summary><strong>Can Project Zero run Xbox Series games right now?</strong></summary>

No. Project Zero is at `v0.4.0-kernel-compatibility` and currently executes only synthetic x86-64 PE32+ test payloads (including multi-threaded kernel and asynchronous I/O integration tests). Graphics command processing and the Direct3D 12 backend have not been implemented yet.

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
