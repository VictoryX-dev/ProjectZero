# Changelog

All notable changes to Project Zero are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Milestone tags reflect verified engineering checkpoints on `master`, licensed under **GPL-3.0-or-later** ([`LICENSE`](LICENSE)).

## [Unreleased]

### Added
- **Licensing (`GPL-3.0-or-later`):** Adopted GNU General Public License v3.0 or later ([`LICENSE`](LICENSE)).
- **Presentation & Community Infrastructure:** Branding assets, public `README.md`, community governance documentation (`CONTRIBUTING.md`, `SECURITY.md`, `CODE_OF_CONDUCT.md`, `SUPPORT.md`), and GitHub Issue / Pull Request templates.
- **CI Workflows:** GitHub Actions build/test and manual Windows x64 benchmark workflow configurations.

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
