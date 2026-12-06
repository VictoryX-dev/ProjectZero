# Project Zero — Architectural Overview

> **Milestone Status:** **Milestone 6 — Graphics Execution, Presentation & Frame Pacing (building on `v0.1.0-foundation-zero`, `v0.2.0-memory-core`, `v0.3.0-native-execution`, `v0.4.0-kernel-compatibility`, and `v0.5.0-graphics-foundation`)**
> **Currency note (2026-12-05):** the body of this document was last revised at Milestone 6 and describes the architecture as of that milestone. Milestones 7–10 are complete and verified (`v0.7.0`–`v0.10.0-dxr-complete`); their additions are specified in the per-milestone specifications and `ADR-032`–`ADR-053`, and current status is tracked in [development-roadmap.md](development-roadmap.md). **Production DXR is implemented (Milestone 10, `ADR-049`), not deferred.** The limits stated at the end of the notice below still hold: native in-process execution is not a security sandbox, synthetic frame rates are not game frame rates, and Project Zero does not load or execute retail Xbox software.  
> **Execution Capability Notice (as written at Milestone 6):** Building on Milestone 5's vendor-neutral D3D12 foundation (`pz_graphics`), Milestone 6 adds a 3-layer synthetic guest command stream (`GuestCommandPacket` -> `ValidatedCommandStream` -> Direct / IR lowering), deterministic `PipelineCache` with async PSO preparation, validated `ExecuteIndirect`, per-mip `SubresourceStateTracker`, 10-state bounded `AssetStreamer`, windowed flip-model `SwapchainPresenter`, waitable `FramePacer`, and 13-stage `FrameTelemetry` (`ADR-027`–`ADR-031`). **At Milestone 6, production DXR was deferred to Milestone 10 (`ADR-027`); it has since been delivered. `ADR-012`/`ADR-024` Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains explicitly open/unsupported. Native in-process execution is NOT a security sandbox, synthetic 3D scene FPS is NOT retail Xbox game FPS, and Project Zero does NOT yet load, translate, or execute retail/commercial Xbox software, titles, shaders, or OS binaries.**

---

## 1. Vision & Mission

Project Zero is a clean-slate, high-performance Windows x86-64 systems foundation designed to eventually host an Xbox Series X|S compatibility and translation runtime on standard PC hardware. Rather than retrofitting an ad-hoc prototype into a production runtime, Project Zero establishes strict subsystem contracts, explicit memory/coherency models, disciplined concurrency invariants, and hardware-measured performance baselines *before* guest execution or graphics translation begins.

### Core Design Principles

1. **Explicit Contracts Over Implicit Coupling:** Every architectural boundary is defined by typed interfaces, ownership rules, and forbidden-dependency invariants (`docs/architecture/subsystem-boundaries.md`).
2. **Hardware-Honest Memory & Coherency Modeling:** Console unified memory (UMA) and discrete PC RAM + PCIe/ReBAR VRAM have fundamentally different performance and coherency characteristics. Project Zero models these explicitly via ownership states and promotion/invalidation transitions rather than hiding them behind `VirtualProtect` traps (`docs/architecture/memory-model.md`).
3. **Zero Global Locks, Zero Speculative Lock-Free Code:** Scalability is achieved by structural partitioning (shards, arenas, thread-local staging, immutable published tables, timeline-fence epoch retirement) rather than coarse global mutexes or unproven lock-free tricks (`docs/architecture/concurrency-model.md`).
4. **Correctness & Observability First:** All fallible runtime boundaries use C++23 `std::expected<T, pz::core::Error>` (`ADR-006`). Raw Win32 error codes (`GetLastError()`) are preserved without silent suppression. Every platform claim is explicitly classified as `[VERIFIED]`, `[INFERRED]`, or `[UNKNOWN]` (`ADR-007`).
5. **Measured Performance Discipline:** Performance claims are never guessed. Every milestone ships with repeatable microbenchmarks (`benchmarks/`) executed on real host hardware and recorded with full CPU/platform metadata.

---

## 2. Clean-Slate Rationale

Historical console compatibility layers and emulators frequently accumulate severe structural debt when early prototypes optimize for "getting a first triangle on screen" at the expense of architectural invariants:

- **Implicit UMA emulation via page-fault trapping** works for small demos but collapses under modern multi-threaded titles due to kernel TLB shootdowns (`VirtualProtect` storms).
- **Monolithic global locks** protecting memory tables, handle maps, or descriptor heaps scale poorly beyond 2–4 threads and induce severe frame-time jitter.
- **Tangled guest/host object lifetimes** lead to use-after-free GPU hangs (TDRs) and non-deterministic crashes when resources are destroyed while still referenced by in-flight command lists.
- **Unbounded direct-only or heavy IR-only graphics translation** either makes barrier coalescing and validation impossible or injects unacceptable CPU overhead on every draw call.

Project Zero takes a clean-slate approach so that Foundation Zero establishes the exact primitives, types, error discipline, virtual memory invariants, and architectural blueprints needed to prevent these failure modes by construction.

---

## 3. Target Console Profiles

Project Zero targets two hardware profiles representing the Xbox Series generation:

| Profile | Total Physical GDDR6 | Title-Accessible Budget | Architecture | Evidence Classification |
| :--- | :--- | :--- | :--- | :--- |
| **Xbox Series X** (`TargetConsoleProfile::SeriesX`) | **16 GiB** (`17,179,869,184 B`; 10 GiB high-BW / 6 GiB standard-BW) | Runtime-configurable (exact OS/hypervisor reserve `[UNKNOWN]`) | Custom AMD Zen 2 x86-64 CPU + RDNA 2 GPU sharing unified physical memory | `[VERIFIED]` total physical hardware spec; OS partition `[UNKNOWN]` |
| **Xbox Series S** (`TargetConsoleProfile::SeriesS`) | **10 GiB** (`10,737,418,240 B`; 8 GiB high-BW / 2 GiB standard-BW) | Runtime-configurable (exact OS/hypervisor reserve `[UNKNOWN]`) | Custom AMD Zen 2 x86-64 CPU + RDNA 2 GPU sharing unified physical memory | `[VERIFIED]` total physical hardware spec; OS partition `[UNKNOWN]` |

> **Units & Evidence Boundary (`ADR-011`):** Project Zero strictly distinguishes binary **GiB** (`1 GiB = 1,073,741,824 B`) from decimal **GB** (`1 GB = 1,000,000,000 B`) and **never** equates total console GDDR6 capacity with title-accessible memory. Exact undocumented Xbox OS hypervisor internals, proprietary memory-partitioning constants, and private kernel ABI details remain `[UNKNOWN]` unless verified from public Microsoft GDK documentation and are therefore runtime-configurable in `MemoryBudgetConfig`. Project Zero never fabricates undocumented platform behavior.

---

## 4. Vendor-Neutral PC Hardware Model

Project Zero is designed to run on **any modern Windows 10/11 x86-64 PC** with a Direct3D 12-capable discrete or integrated GPU from **AMD, NVIDIA, or Intel**.

- **No Vendor-Specific Interface Assumptions:** Core runtime subsystems, memory residency policies, and the D3D12 graphics architecture must never assume AMD-only GPU extensions, vendor-specific memory layouts, or proprietary driver intrinsics. Any optional vendor extension (if ever added in future milestones) must be capability-gated behind a standard D3D12 fallback path.
- **Reference Development Hardware Profile:** Architectural capacity planning and budgeting examples in these documents reference a representative modern high-end PC configuration (`[VERIFIED]` reference target class):
  - **CPU:** High-core-count x86-64 desktop processor (e.g., AMD Ryzen 9 9950X3D, 16 cores / 32 threads, AVX2/AVX-512)
  - **System RAM:** ~32 GB DDR5
  - **GPU:** Discrete Direct3D 12 Ultimate-class GPU with 16 GB device-local VRAM and PCIe Resizable BAR (ReBAR) support (e.g., Radeon RX 9070 XT 16 GB)
- **Graceful Scaling:** All subsystems query actual host CPU features (`pz::core::cpu_features()`) and OS/memory capabilities (`pz::core::platform_capabilities()`) dynamically at runtime, adapting to lower VRAM budgets (e.g., 8–12 GB GPUs), systems without ReBAR, or CPUs without AVX-512.

---

## 5. Foundation Zero Scope Summary

Milestone 1 (**Foundation Zero**) delivers:

1. **Architecture Specification & ADR Suite (`docs/architecture/`):** Complete blueprints for subsystem boundaries, memory/coherency, concurrency, graphics, roadmap, and architectural decisions.
2. **Core Runtime Library (`pz_core`):**
   - Strongly typed address/size/ID primitives (`GuestVirtAddr`, `GuestPhysAddr`, `HostVirtAddr`, `ByteSize`, `StrongId`).
   - Exception-free error handling (`Error`, `Result<T>`, `Status`) preserving Win32 `GetLastError()`.
   - Overflow-safe arithmetic and alignment utilities (`checked_add/sub/mul`, `align_up/down`, `validate_subrange`).
   - RAII scope/resource helpers (`ScopeExit`, `UniqueResource`).
   - Runtime CPU ISA detection (`CPUID` + `_xgetbv(0)` XMM/YMM/ZMM OS-state verification) and host Windows platform capability probing (with honest tri-state `CapabilityState::{Disabled, Enabled, Unknown}` for VBS/HVCI).
   - Overflow-free monotonic QPC clock (`MonotonicClock`), strict configuration parser (`ConfigStore`, `RuntimeConfig`), and lock-free-fast-path diagnostics (`DiagnosticsSystem`, `MemoryRingLogSink`).
3. **Host Virtual Memory Primitive Layer (`pz_platform_vm`):**
   - RAII `VirtualReservation` wrapping Win32 `VirtualAlloc2` / `VirtualAlloc`, `VirtualFree`, `VirtualProtect`, and `VirtualQuery`, strictly enforcing Windows `64 KiB` allocation granularity vs. `4 KiB` page granularity.
4. **Offline-Capable CMake/Ninja Build, GoogleTest Suite, & Hardware Benchmarks:**
   - Reproducible MSVC (and portable `clang-cl`-ready) CMake presets, unit/stress test suite (`pz_tests`), and hardware microbenchmark suite (`pz_benchmarks`).

---

## 6. Document Map

- [subsystem-boundaries.md](subsystem-boundaries.md) — Explicit contracts, inputs/outputs, and forbidden couplings across all 11 subsystems.
- [memory-model.md](memory-model.md) — Series S/X UMA vs. discrete PC RAM + PCIe/ReBAR VRAM, guest VA decoupling, and coherency state machine.
- [concurrency-model.md](concurrency-model.md) — Sharded/arena concurrency, prohibition of speculative lock-free code, timeline-fence epoch retirement, and frame pacing.
- [graphics-model.md](graphics-model.md) — D3D12 primary backend, direct command lowering vs. optional lightweight command IR, descriptor publication, batching, and future DXR.
- [development-roadmap.md](development-roadmap.md) — Phased milestones and prevention matrix mapping all 14 historical runtime failure modes.
- [decisions.md](decisions.md) — Centralized Architectural Decision Record (ADR) log with evidence tags (`[VERIFIED]`, `[INFERRED]`, `[UNKNOWN]`).
