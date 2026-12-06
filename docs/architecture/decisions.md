# Project Zero — Architectural Decision Record (ADR) Log

> **Evidence Classification Taxonomy (`ADR-007`):**
> - `[VERIFIED]` — Directly verified from public hardware/OS specifications, Win32/D3D12 documentation, or empirical host measurements.
> - `[INFERRED]` — Architectural deduction grounded in verified hardware/OS principles, pending empirical confirmation in a later milestone.
> - `[UNKNOWN]` — Undocumented platform internals, private OS/hypervisor behavior, or unmeasured host characteristics; **never fabricated**.

---

## ADR-001: Explicit 11-Way Subsystem Boundary Architecture
- **Status:** Accepted (Foundation Zero Baseline)
- **Context:** Monolithic compatibility runtimes accumulate cyclic dependencies between VM management, OS translation, and GPU rendering, making correctness verification and multi-core scaling intractable.
- **Decision:** Partition Project Zero into 11 strictly layered subsystems (detailed in [subsystem-boundaries.md](subsystem-boundaries.md)) with narrow `include/pz/` public headers and explicit forbidden-coupling rules.
- **Rejected Alternatives:**
  - *Monolithic single-library runtime:* Rejected due to uncontrolled coupling between Win32 VM calls, D3D12 state, and guest execution.
  - *Micro-service / multi-process split:* Rejected due to IPC latency and shared-memory complexity on hot CPU/GPU paths (`[INFERRED]`).
- **Invariants:** Subsystem 11 (`pz::core`) is a strict leaf with zero upward dependencies; Subsystem 2 (`pz::platform::vm`) is the sole owner of raw Win32 virtual memory calls; no cyclic dependencies.
- **Unresolved Questions:** Exact internal sub-module split for Subsystem 1 (PE loader vs. dynamic thunking) will be finalized in Milestone 3 (`[UNKNOWN]` guest import surface breadth).

---

## ADR-002: Decoupled Guest Memory Model (Console UMA vs. Discrete PC Hardware)
- **Status:** Accepted (Updated in Milestone 2 — see `ADR-011` and `ADR-012`)
- **Context:** Xbox Series X (`16 GiB` unified GDDR6) and Series S (`10 GiB` unified GDDR6) share physical memory between CPU and GPU (`[VERIFIED]`), while exact console OS/hypervisor partition reserves remain `[UNKNOWN]`. Standard PCs separate system DDR5 RAM from discrete PCIe/ReBAR GPU VRAM (`[VERIFIED]`).
- **Decision:** Strictly decouple Guest VA reservations from host physical domains (`HostRam`, `TransferStaging`, `GpuLocal`, optional `GpuUploadReBar`). Track cross-domain coherency through an explicit ownership state machine paired with explicit write-detection/invalidation gates (`ADR-012`) rather than blanket `VirtualProtect` page-fault storms.
- **Rejected Alternatives:**
  - *Blanket `VirtualProtect` + VEH per-write UMA emulation:* Rejected due to high kernel exception/PTE/TLB update overhead; note that scoped one-shot `VEH` remains a targeted candidate for section-backed aliases in Milestone 5 (`ADR-012`).
  - *Assuming PCIe ReBAR makes VRAM behave like UMA:* Rejected because CPU reads over PCIe BAR remain far slower than DDR5 cached reads and WDDM can demote oversubscribed VRAM (`[VERIFIED]`).
  - *AMD-only unified/HSA memory shortcuts:* Rejected to preserve strict vendor neutrality across AMD, NVIDIA, and Intel PC GPUs.
- **Invariants:** Guest VA ranges never implicitly encode `D3D12_HEAP_TYPE`; coherency transitions are explicit; memory budgeting tracks 8 distinct categories (`ADR-011`) and never double-charges aliases.
- **Unresolved Questions:** Exact undocumented Xbox OS hypervisor memory reservation boundaries (`[UNKNOWN]`).

---

## ADR-003: Two-Tier Virtual Memory Architecture (Host Primitives vs. Guest VA Manager)
- **Status:** Accepted (Tier 1 Implemented in Foundation Zero; Tier 2 Implemented in Milestone 2 — see `ADR-008` and `ADR-009`)
- **Context:** Windows virtual memory enforces `64 KiB` allocation granularity for `MEM_RESERVE` and `4 KiB` page granularity for `MEM_COMMIT`/`MEM_DECOMMIT`/`VirtualProtect` (`[VERIFIED]` Win32 documentation). Mixing raw Win32 quirks with guest address-space policy leads to subtle alignment bugs and leaks.
- **Decision:** Implement Tier 1 (`pz::platform::vm::VirtualReservation`) in Foundation Zero as a deterministic, move-only RAII wrapper over `VirtualAlloc2` (dynamically resolved from `KernelBase.dll`) / `VirtualAlloc`, `VirtualFree`, `VirtualProtect`, and `VirtualQuery`. Build Tier 2 (guest VA reservation trees, placeholder splitting, `MapViewOfFile3` aliasing) cleanly atop Tier 1 in Milestone 2.
- **Rejected Alternatives:**
  - *Using `malloc`/`_aligned_malloc` for guest backing:* Rejected because CRT heaps cannot guarantee `64 KiB` alignment, bounded VA placement, guard pages, or explicit commit/decommit control (`[VERIFIED]`).
  - *Static linking against `mincore.lib` / `OneCore.lib` for `VirtualAlloc2`:* Rejected to avoid Windows SDK umbrella library conflicts; dynamic `GetModuleHandleW(L"KernelBase.dll")` + `GetProcAddress` keeps linking clean while preserving full Windows 10/11 functionality (`[VERIFIED]`).
- **Invariants:** `reserve()` never commits pages; unaligned `preferred_base` or `size` fails explicitly with `AlignmentViolation` rather than silently rounding down; `release()` always calls `VirtualFree(base, 0, MEM_RELEASE)` idempotently.
- **Unresolved Questions:** Optimal shard count and interval-tree structure for Tier 2 Guest VA tables under real multi-threaded title workloads (`[INFERRED]`, to be benchmarked in Milestone 2).

---

## ADR-004: Concurrency & Synchronization Discipline (No Global Mutexes, No Speculative Lock-Free)
- **Status:** Accepted (Foundation Zero Baseline)
- **Context:** Both coarse global locks and ad-hoc lock-free code are primary sources of runtime performance collapse and intermittent corruption in multi-threaded systems software.
- **Decision:** Achieve scalability via sharded tables, thread-local bump arenas, immutable published tables, and monotonic `uint64_t` timeline-fence epoch retirement. Prohibit speculative lock-free structures unless justified by measured contention and accompanied by a written memory-ordering proof (`acquire`/`release` or formal state invariant).
- **Rejected Alternatives:**
  - *Global recursive mutex for VM/resource tables:* Rejected due to linear scaling collapse beyond 2–4 threads.
  - *Lock-free everything by default:* Rejected due to high defect density (ABA hazards, missing release/acquire edges) and difficult verification without demonstrated contention.
- **Invariants:** `DiagnosticsSystem::should_log()` uses `std::atomic<LogLevel>` with `memory_order_relaxed` so disabled logs take zero locks/allocations; multi-shard locks are acquired strictly in ascending shard-index order; GPU resources are reclaimed strictly by timeline epoch.
- **Unresolved Questions:** Exact per-thread vs. pooled retirement ring sizing under high-frequency transient GPU resource workloads (`[INFERRED]`, Milestone 5).

---

## ADR-005: Dual-Path Graphics Command Architecture (Direct D3D12 + Optional Lightweight Command IR)
- **Status:** Accepted (Blueprint for Milestones 5–6)
- **Context:** Pure direct lowering minimizes CPU overhead on simple 1:1 draws but struggles with barrier coalescing, validation, and DXR acceleration-structure synchronization; mandatory full IR adds traversal overhead to every command.
- **Decision:** Target vendor-neutral Direct3D 12 as the primary backend with a direct lowering fast path paired with an optional compact, linear, thread-local arena Command IR (gated by workload needs and `RuntimeConfig::enable_experimental_command_ir`).
- **Rejected Alternatives:**
  - *Vulkan-primary backend on Windows:* Rejected because Xbox Series X|S graphics semantics are Direct3D 12-derived (`[VERIFIED]`), making D3D12 the lowest-impedance, highest-fidelity Windows backend.
  - *Heavy heap-allocated graph IR for all commands:* Rejected due to allocation pressure and cache-miss overhead on draw-heavy frames (`[INFERRED]`).
- **Invariants:** Command recording (Subsystem 7) never invokes `ExecuteCommandLists` directly (Subsystem 9); shader-visible descriptors (Subsystem 8) are never mutated while referenced by an incomplete epoch; DXR BLAS/TLAS builds always emit explicit UAV barriers and use 256-byte aligned epoch-managed scratch arenas (`[VERIFIED]` DXR spec).
- **Unresolved Questions:** Exact crossover threshold where barrier coalescing in the linear IR outweighs direct-lowering CPU savings (`[UNKNOWN]`, to be benchmarked in Milestone 5).

---

## ADR-006: Exception-Free Error Handling at Runtime Boundaries (`std::expected`)
- **Status:** Accepted (Foundation Zero Baseline)
- **Context:** C++ exceptions across low-level VM, kernel-translation, and graphics hot paths obscure control flow, complicate ABI boundaries, and risk inconsistent unwind behavior; meanwhile, raw `bool` or `HRESULT` returns lose diagnostic context.
- **Decision:** Use C++23 `std::expected<T, pz::core::Error>` (`pz::core::Result<T>` / `pz::core::Status`) across all fallible runtime APIs. Preserve exact Win32 `GetLastError()` codes in `Error::os_code` alongside `ErrorCategory`, static message view, and `std::source_location`.
- **Rejected Alternatives:**
  - *Exceptions for runtime control flow:* Rejected for predictability and ABI hygiene at low-level boundaries (note: `/EHsc` remains enabled for standard library compatibility such as `std::string`/`std::vector` in non-hot setup paths).
  - *Global `errno` / thread-local last-error only:* Rejected because callers easily forget to inspect side-channel error state.
- **Invariants:** Zero silent error suppression; `[[nodiscard]]` enforced on all fallible APIs; `Error::os_code` preserves exact OS failure codes.
- **Unresolved Questions:** None for Foundation Zero.

---

## ADR-007: Honest Platform & Evidence Taxonomy (`[VERIFIED]`, `[INFERRED]`, `[UNKNOWN]`)
- **Status:** Accepted (Foundation Zero Baseline)
- **Context:** Systems projects targeting proprietary consoles often conflate verified public facts with guesses, or fabricate capability probe results when OS sandboxes restrict system queries.
- **Decision:** Require explicit `[VERIFIED]`, `[INFERRED]`, and `[UNKNOWN]` classification for platform claims in documentation, and enforce tri-state capability reporting (`CapabilityState::{Disabled, Enabled, Unknown}`) in code (e.g., VBS/HVCI detection when registry/WMI/system queries are restricted by OS permissions or sandboxes).
- **Rejected Alternatives:**
  - *Boolean `bool vbs_enabled` defaulting to `false` on query failure:* Rejected because reporting `Disabled` when the query was denied fabricates a false negative.
  - *Omitting `clang-cl` support when `clang-cl.exe` is absent on the build host:* Rejected; presets and portable `#if defined(__clang__)` / `_MSC_VER` code must remain valid while verification reports honestly state that `clang-cl.exe` was not installed on the test host (`[VERIFIED]`).
- **Invariants:** Never fabricate undocumented Xbox internals, compiler execution results, or benchmark numbers.
- **Unresolved Questions:** Exact set of Windows 11 security/virtualization features (e.g., CET shadow stacks, VBS enclave impact) affecting guest execution in Milestone 3 (`[UNKNOWN]`).

---

## ADR-008: Explicit Guest-to-Host Addressing Model (No Silent Mixing)
- **Status:** Accepted (Milestone 2 — Implemented in `GuestVaManager`)
- **Context:** Compatibility runtimes that silently cast `GuestVirtAddr` to host pointers suffer subtle corruption when host DLLs, ASan shadow memory, or rebased apertures prevent 1:1 identity mapping.
- **Decision:** Configure `GuestVaManager` immutably at creation with `AddressingMode::DirectIdentity` (`GuestVirtAddr::value() == HostVirtAddr::value()`) or `AddressingMode::ApertureRebased` (`HostVirtAddr = host_aperture_base + (guest_va - guest_aperture_base)`). `GuestVirtAddr` exposes no `.as_ptr()`; all host pointers must be obtained via `GuestVaManager::translate(...) -> Result<HostVirtAddr>`.
- **Rejected Alternatives:**
  - *Implicit identity-or-rebase fallback per allocation:* Rejected because mixing addressing modes within one manager makes pointer provenance ambiguous and breaks bounds reasoning.
  - *Exposing `GuestVirtAddr::as_ptr()`:* Rejected because it invites unchecked `reinterpret_cast` bypassing access and bounds validation.
- **Invariants:** Zero silent `reinterpret_cast` of `GuestVirtAddr`; every `translate()` validates range containment, mapped state, and required `PageAccess`.
- **Unresolved Questions:** Resolved in Milestone 3 by `ADR-013` (`DirectIdentity` is strictly required for native x86-64 execution; `ApertureRebased` is deterministically rejected with `UnsupportedFeature`).

---

## ADR-009: Partitioned Sorted Flat-Range VMA Data Structure
- **Status:** Accepted (Milestone 2 — Implemented in `GuestVaManager`)
- **Context:** `GuestVaManager` must support concurrent lookups, arbitrary page-granularity splitting/merging, placeholder boundary tracking, and transactional rollback under OS fault injection across 1–32 threads.
- **Decision:** Adopt a **cache-line-aligned partitioned sorted flat-range VMA** (`K` partitions, default `16`, each owning an `alignas(64)` `ContentionSharedMutex` and a sorted non-overlapping `std::vector<VaSegment>`).
- **Rejected Alternatives:**
  - *Single global sorted flat range vector:* Rejected because a single `SRWLOCK` suffers severe cache-line bouncing across multi-CCD CPUs (e.g., Ryzen 9 9950X3D's 2 CCDs) under concurrent read/write load (`[INFERRED]`, empirically measurable via `partition_count = 1` vs `16/32`).
  - *Multi-level radix page table:* Rejected for Milestone 2 due to high metadata overhead for sparse 48-bit apertures and higher complexity for exact placeholder coalescing and transactional rollback.
  - *Lock-free skip list / RCU tree:* Rejected under `ADR-004` (no speculative lock-free code without measured contention and formal ordering/ABA proof).
- **Invariants:** Non-overlapping sorted segments per partition; exact standalone Win32 placeholder boundaries tracked deterministically; multi-partition operations lock strictly in ascending `partition_index` order.
- **Unresolved Questions:** Optimal `partition_count` under real title-scale VMA counts (10,000+ active segments) (`[INFERRED]`, to be re-profiled in Milestone 3).

---

## ADR-010: Strict 6-Level Global Lock Hierarchy & Contention Instrumentation
- **Status:** Accepted (Milestone 2 — Implemented across `pz_memory`)
- **Context:** Multi-layer memory systems (coherency, guest VA, physical backings, arenas, deferred retirement) are prone to lock-order inversions, particularly when deferred retirement callbacks free VA or physical resources.
- **Decision:** Wrap all runtime locks in cache-line-aligned (`alignas(64)`) `ContentionMutex` / `ContentionSharedMutex` and enforce a strict 6-level acquisition hierarchy: Level 1 `CoherencyTracker` -> Level 2 `GuestVaManager` -> Level 3 `PhysicalMemoryManager` -> Level 4 `PersistentBackingArena` -> Level 5 `RetirementManager` -> Level 6 atomic leaf counters (`MemoryBudgetTracker`, `OsMemoryCallCounts`, `DiagnosticsSystem`). **Mandatory Level 5 Invariant:** `RetirementManager::poll()` moves ready `reclaim_fn` callbacks to a local stack vector and invokes them **after releasing** `RetirementManager`'s lock.
- **Rejected Alternatives:**
  - *Recursive mutexes:* Rejected because they mask lock-order bugs and degrade performance.
  - *Invoking `reclaim_fn` while holding `RetirementManager`'s lock:* Rejected because callbacks freeing VA/physical/arena handles (Levels 2–4) would invert the global lock order and deadlock.
- **Invariants:** Zero lock-order inversions; `CoherencyTracker` locks are never held across OS VM syscalls; all lock acquisitions and contentions are empirically observable via `LockContentionSnapshot`.
- **Unresolved Questions:** None for Milestone 2.

---

## ADR-011: 8-Category Memory Budget Accounting & GiB vs. GB Discipline
- **Status:** Accepted (Milestone 2 — Corrects M1 simplification)
- **Context:** Milestone 1 informally referred to "16 GB / 10 GB" budgets without distinguishing binary `GiB` (`1,073,741,824 B`) from decimal `GB` (`1,000,000,000 B`) or separating total physical console GDDR6 from title-accessible memory. Furthermore, physical aliasing creates multiple VA views over a single physical backing and must never double-charge physical memory.
- **Decision:** Provide explicit `decimal_kb/mb/gb` and `binary_kib/mib/gib` helpers (`memory_units.hpp`), keep console OS/hypervisor partition sizes explicitly `[UNKNOWN]` and runtime-configurable in `MemoryBudgetConfig`, and track 8 distinct categories in `MemoryBudgetTracker` (`guest_physical_capacity`, `title_accessible_budget`, `guest_va_reserved`, `committed_physical_backing`, `host_ram_consumption`, `host_gpu_consumption`, `temporary_staging`, `aliased_mapping`).
- **Rejected Alternatives:**
  - *Hardcoding guessed console OS partition sizes as verified facts:* Rejected under `ADR-007`.
  - *Charging `committed_physical_backing_bytes` per mapped view:* Rejected because aliasing 4 views onto one `64 KiB` backing would falsely charge `256 KiB` of physical RAM.
- **Invariants:** Secondary/aliased views of an already-mapped `PhysicalAllocationId` increment `aliased_mapping_bytes` and `active_alias_view_count` only, never `committed_physical_backing_bytes`.
- **Unresolved Questions:** Exact retail Xbox Series X|S OS/hypervisor memory reserve sizes (`[UNKNOWN]`).

---

## ADR-012: CPU/GPU Coherency Correctness Gate & Host Write-Detection Evaluation
- **Status:** **PARTIALLY CLOSED in Milestone 5 (`ADR-024`)** — Closed for 6 Verified Production Resource Classes; **EXPLICITLY OPEN / UNSUPPORTED** for Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`)
- **Context:** An ownership state machine alone **cannot** detect unannounced native x86-64 CPU stores (`mov [reg], val`) to mapped guest memory (`[VERIFIED]`). Furthermore, Foundation Zero's M1 benchmark interpretation attributed multi-threaded `VirtualAlloc` scaling degradation to VBS/VAD/TLB shootdowns without ETW/PMU proof; those explanations are formally corrected to **`[INFERRED]` hypotheses**, while the poor native OS scaling itself remains **`[VERIFIED]`**.
- **Decision:** Implement the 9-dimension deterministic `CoherencyTracker` in Milestone 2 alongside `probe_host_write_tracking_capabilities()` and synthetic benchmarks evaluating four Windows x86-64 write-detection mechanisms:
  1. `MEM_WRITE_WATCH` (`GetWriteWatch`): `[VERIFIED]` supported on private `VirtualAlloc` memory, **`[VERIFIED]` unsupported (`ERROR_INVALID_PARAMETER`) on `CreateFileMapping2` / `MapViewOfFile3` section views**.
  2. Scoped ASan-safe one-shot `VEH` + `VirtualProtect(PAGE_READONLY -> PAGE_READWRITE)`: `[VERIFIED]` works on both private memory and `MapViewOfFile3` section views.
  3. Word / AVX2 dirty-page scan: `[VERIFIED]` OS-call-free for small hot buffers, bandwidth-bound for large buffers.
  4. PCIe Resizable BAR (`D3D12_HEAP_TYPE_GPU_UPLOAD`): `[INFERRED]` future D3D12 option for CPU-write-only regions only.
- **Rejected Alternatives:**
  - *Assuming `MEM_WRITE_WATCH` works on aliased section views:* Rejected by empirical Windows kernel behavior (`ERROR_INVALID_PARAMETER`, `[VERIFIED]`).
  - *Prematurely coupling Milestone 2 to production D3D12 heaps:* Rejected to keep `pz_memory` independently verifiable and vendor-neutral.
- **Invariants:** Scoped `VEH` handlers must strictly filter `ExceptionInformation[1]` to the exact target probe/resource range and return `EXCEPTION_CONTINUE_SEARCH` for all other faults (guaranteeing ASan shadow-memory safety).
- **Unresolved Questions / Milestone 5 Outcome (`ADR-024`):** Milestone 5 closes this gate for 6 verified production resource classes (`ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff`, `ScopedEpochPageTrap`, and capability-gated `DirectGpuUploadHeap`) using immutable `UPLOAD` ring snapshot slices at submission preparation. **Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains explicitly OPEN and deterministically rejected (`UnsupportedFeature`)** because discrete PCIe VRAM (`ID3D12Heap`) cannot back Win32 `MapViewOfFile3` CPU section views (`[VERIFIED]`).

---

## ADR-013: Native Execution Addressing Contract (6 Address Concepts & `DirectIdentity` Requirement)
- **Status:** Accepted (Milestone 3 — Implemented in `ModuleLoader`)
- **Context:** Native x86-64 machine code directly dereferences 64-bit pointers stored in globals, `.rdata` tables, vtables, and stack frames. Mixing logical guest addresses and host pointers causes silent corruption or hardware faults.
- **Decision:** Explicitly separate **6 address concepts**: (1) Guest Logical Address (`core::GuestVirtAddr`), (2) Host-Accessible CPU Pointer (`core::HostVirtAddr`), (3) Image-Relative Virtual Address (`exec::Rva`), (4) Preferred Image Base (`uint64_t` in PE optional header), (5) Actual Mapped Image Base (`GuestVirtAddr` + `HostVirtAddr`), and (6) Physical Backing Identity (`memory::PhysicalAllocationId`). **`ModuleLoader` strictly requires `AddressingMode::DirectIdentity` (`guest_va == host_va`) and deterministically rejects `ApertureRebased` (`ErrorCategory::UnsupportedFeature`).**
  - Within `DirectIdentity`, if `preferred_base` lies in-aperture and is free, map at `preferred_base` (`was_relocated = false`); otherwise, if `allow_relocation` and `.reloc` is present (without `IMAGE_FILE_RELOCS_STRIPPED`), map at an available `64 KiB`-aligned `DirectIdentity` address and apply `IMAGE_REL_BASED_DIR64` relocations to `actual_guest_base` (`== actual_host_base`); otherwise reject deterministically.
- **Rejected Alternatives:**
  - *Using PE relocations to support native execution under `ApertureRebased`:* Rejected (`[VERIFIED]` MMU semantics) — relocating `DIR64` pointers to guest logical addresses causes native x86-64 dereferences to fault on the host MMU, while relocating them to host addresses silently leaks host pointers into guest code and violates address-space separation.
- **Invariants:** `ModuleLoader::load_module` rejects `ApertureRebased` before reserving VA; zero silent `reinterpret_cast` of `GuestVirtAddr`.
- **Unresolved Questions:** Whether future Milestones 4+ will require host-side virtual-address reservation of specific low console address ranges (`[UNKNOWN]` until console binary layout requirements are empirically verified).

---

## ADR-014: Strict Write-Then-Execute (`W^X`) Without Persistent `RWX` & Non-Sandbox Disclosure
- **Status:** Accepted (Milestone 3 — Implemented in `PhysicalMemoryManager` & `ModuleLoader`)
- **Context:** Mapping guest code `PAGE_EXECUTE_READWRITE` (`RWX`) or holding simultaneous `ReadWrite` and `ExecuteRead` aliases to the same physical backing weakens memory integrity and conflicts with Windows security mitigations (ACG/CFG/CET/VBS).
- **Decision:** Never map any page `RWX`. Reject PE images containing sections with both `IMAGE_SCN_MEM_WRITE` and `IMAGE_SCN_MEM_EXECUTE`. Allocate separate per-region `PhysicalAllocationId`s (headers = `ReadOnly`, `.rdata`/`.pdata`/`.reloc` = `ReadOnly`, `.data`/`.bss` = `ReadWrite`, `.text` = `enforce_wx = true`). Stage image contents, `DIR64` relocations, and IAT resolution through temporary `ReadWrite` views, unmap **all** `ReadWrite` staging views (`writable_view_count == 0`), map final `ReadOnly`/`ExecuteRead`/`ReadWrite` views into the module's reserved `VaHandle`, and call `FlushInstructionCache` prior to execution.
  - **Explicit Security Disclosure:** **Native in-process x86-64 execution is NOT a security sandbox.** Untrusted, commercial, or proprietary binaries are strictly out of scope; Milestone 3 loads only original freestanding synthetic test payloads, and native execution / fault tests execute inside disposable child processes (`CreateProcessW`, `SEM_NOGPFAULTERRORBOX`, `5,000 ms` timeout). Process mitigations (`ACG`, `CFG`, `CET`, `MicrosoftSignedOnly`, `VBS`) are probed honestly via `query_process_mitigations()` without disabling OS protections.
- **Rejected Alternatives:**
  - *Map `.text` as `RWX` during load then `VirtualProtect` to `RX`:* Rejected because `RWX` exists transiently and violates zero-`RWX` invariants.
  - *Keep a persistent `ReadWrite` alias alongside an `ExecuteRead` view:* Rejected by `PhysicalBackingDesc::enforce_wx = true` (`PermissionDenied`).
- **Invariants:** Zero `PAGE_EXECUTE_READWRITE` views at any instant; zero simultaneous `writable_view_count > 0 && executable_view_count > 0` under `enforce_wx = true`; `FlushInstructionCache` invoked before returning `ModuleHandle`.
- **Unresolved Questions:** Impact of host ACG (`ProhibitDynamicCode`) or CET strict mode on future JIT/dynamic-code milestones (`[UNKNOWN]`, tracked via `ProcessMitigationReport`).

---

## ADR-015: Win64 ABI Boundary Discipline & Auditable MASM64 Verification (`ml64.exe`)
- **Status:** Accepted (Milestone 3 — Implemented in `win64_abi.{hpp,cpp}`, `win64_abi_verify.asm`)
- **Context:** Subtle Microsoft x64 ABI violations (clobbered nonvolatile GPRs `RBX..R15`, clobbered 128-bit `XMM6..XMM15`, misaligned `RSP`, missing 32-byte shadow space) cause latent stack corruption that standard C++ callers often mask.
- **Decision:** Standard host-to-guest and guest-to-host calls use compiler-generated Microsoft x64 ABI (`RCX/XMM0..R9/XMM3`, 32-byte shadow space, 16-byte stack alignment prior to `CALL`, stack args at `[RSP+0x20]..`, 1/2/4/8-byte aggregates by value, larger by pointer). Provide an auditable MASM64 (`ml64.exe`) boundary `pz_abi_checked_call` with complete x64 unwind directives (`.PROC FRAME`, `.pushreg`, `.allocstack`, `.savexmm128`, `.endprolog`) that seeds distinct non-zero canary patterns into `RBX, RBP, RDI, RSI, R12–R15` and full 128-bit `XMM6–XMM15`, verifies every bit plus `RSP` on return, and passes positive and negative (`payload_bad_abi`) tests.
- **Rejected Alternatives:**
  - *Inline assembly or compiler-generated C++ wrapper:* Rejected because MSVC x64 does not support inline `__asm` and C++ compilers freely optimize around register preservation checks.
- **Invariants:** `pz_abi_checked_call` preserves caller registers, maintains 16-byte stack alignment prior to `CALL`, and emits valid `.pdata`/`UNWIND_INFO` so Windows SEH unwinds cleanly through the verifier frame.
- **Unresolved Questions:** Any undocumented Xbox-specific ABI extensions remain `[UNKNOWN]`.

---

## ADR-016: Dedicated `ExecutionContext` (`FlsAlloc`) & Isolated Guest Dynamic TLS (Zero TEB Tampering)
- **Status:** Accepted (Milestone 3 — Implemented in `execution_context.{hpp,cpp}`)
- **Context:** Multi-threaded and reentrant (`Host -> Guest -> Host -> Guest`) execution needs deterministic per-thread frame tracking and thread-local storage without corrupting host Windows loader internals.
- **Decision:** Back `ExecutionContext` (`ScopedExecutionFrame` stack + `GetCurrentThreadStackLimits`) and `GuestTlsManager` with documented Win32 `FlsAlloc` (automatic thread-exit teardown via FLS callback). Strictly distinguish (1) Host TLS (`thread_local` / `Fls*`), (2) explicit Guest Dynamic TLS (`GuestTlsManager` via registered synthetic host imports, generation-tagged slots), and (3) PE Static TLS (`.tls` directory / `_tls_index` / `GS:[0x58]`). `PeParser` parses `IMAGE_DIRECTORY_ENTRY_TLS`, while **`ModuleLoader` deterministically rejects any module with non-empty static TLS or TLS callbacks (`UnsupportedFeature`)**.
- **Rejected Alternatives:**
  - *Patching `TEB.ThreadLocalStoragePointer` (`GS:[0x58]`) to emulate `_tls_index`:* Rejected because mutating undocumented OS loader-owned TEB arrays is fragile across Windows builds and risks corrupting host CRT/DLL TLS (`[VERIFIED]`).
- **Invariants:** Zero undocumented TEB field writes; deterministic FLS cleanup on thread exit; stale freed `GuestTlsSlot` handles rejected via generation bits.
- **Unresolved Questions:** Verified in Milestone 4 (`ADR-020`) that MSVC x64 `__declspec(thread)` emits direct `gs:[58h]` loads into `ntdll`-owned TEB arrays with no documented manual-mapping API; deterministic rejection is retained unless a future OS-sanctioned mechanism is identified (`[UNKNOWN]`).

---

## ADR-017: Unwind Lifecycle (`RtlAddFunctionTable`), Execution Pinning & Section 10 `pz_memory` Hardening
- **Status:** Accepted (Milestone 3 — Implemented in `unwind_registry`, `seh_guard`, `module_loader`, `pz_memory`)
- **Context:** Manually mapped x64 images have no OS-registered `.pdata` until registered via `RtlAddFunctionTable`, causing Windows stack walks and SEH unwinding to fail or terminate the process. Concurrently unloading a module or unmapping its VA while a thread is executing or unwinding inside it causes use-after-free crashes.
- **Decision:**
  1. Validate all `.pdata` / `UNWIND_INFO` structures (`version`, `SizeOfProlog`, `UNWIND_CODE` multi-slot bounds, sorted non-overlapping ranges, bounded chain depth) before registering via `RtlAddFunctionTable` at load and deregistering via `RtlDeleteFunctionTable` BEFORE unmapping at unload.
  2. Protect guest invocations with a RAII `ModuleExecutionLease` (`active_execution_count > 0` + `VaPinGuard` on the module's `VaHandle`), causing concurrent or reentrant `unload_module()` and unmap/protect calls to fail deterministically with `ErrorCategory::InvalidState`.
  3. Isolate Windows `__try / __except` inside a pure-POD helper (`seh_guard.cpp`) walking faulting `CONTEXT` via `RtlLookupFunctionEntry` + `RtlVirtualUnwind` (plus `RtlCaptureStackBackTrace`) so C++ exceptions never cross the guest ABI boundary.
  4. Extend the global lock hierarchy (`ADR-010`): `ModuleLoader` sits at **Level 1.5** (above Levels 2–3); `UnwindRegistry` sits at **Level 5.5** leaf (never calling back into `ModuleLoader` or `GuestVaManager`).
  5. **Justified Surgical Section 10 `pz_memory` Enhancements:**
     - *(a) `VaSegmentState::Poisoned`:* Fail closed if an OS rollback call itself fails under double fault injection, preventing silent metadata divergence.
     - *(b) `VaPinGuard`:* Enforces memory-layer pinning so no caller can unmap, release, split, merge, or reprotect live executable code while `pin_count > 0`.
     - *(c) `PhysicalBackingDesc::enforce_wx`:* Enforces `ADR-014` cross-alias `W^X` invariants at the physical backing layer.
     - *(d) `4 KiB` placeholder view granularity:* Allows PE sections (`.text`, `.rdata`, `.data`) to map at standard `4 KiB` PE section alignment inside a single `64 KiB`-aligned image reservation (`backing_offset == 0` per section).
     - *(e) `SECTION_MAP_EXECUTE` (`0x08`) Win32 section-ACL fix (`src/memory/os_memory_interface.cpp`):* `CreateFileMapping2` requires `SECTION_MAP_EXECUTE` (`0x08`) rather than only `FILE_MAP_EXECUTE` (`0x20` = `SECTION_MAP_EXECUTE_EXPLICIT`) on Windows 10.0.26300 so subsequent `MapViewOfFile3(..., PAGE_EXECUTE_READ)` mappings succeed without `ERROR_ACCESS_DENIED (5)` (`[VERIFIED]` empirically on host; approved surgical 1-line bugfix).
- **Rejected Alternatives:**
  - *Allowing `unload_module` to defer unmap silently while keeping `.pdata` stale:* Rejected in favor of explicit fail-fast `InvalidState` while active execution leases exist.
  - *Silently ignoring rollback OS failures in `GuestVaManager`:* Rejected because leaving half-rolled-back VA metadata open risks executing or accessing corrupted mappings.
- **Invariants:** `RtlDeleteFunctionTable` always runs before unmapping module VA; zero C++ destructors inside `__try` (`seh_guard.cpp`); zero M2 performance regression (verified via before/after `pz_memory_benchmarks`).
- **Unresolved Questions:** Support for dynamic JIT unwind tables (`RtlInstallFunctionTableCallback`) if future milestones require runtime code generation (`[UNKNOWN]`).

---

## ADR-018: Extended Global Lock Hierarchy (Levels 0.5–6.0) & Non-Blocking Lock Discipline
- **Status:** Accepted (Milestone 4 — Implemented across `pz_kernel`)
- **Context:** Kernel compatibility introduces multi-object waits, thread lifecycle management, handle tables, and asynchronous IOCP completion threads that interact with `pz_exec` and `pz_memory`. Holding any lock across a blocking OS wait or completion callback creates immediate deadlock hazards.
- **Decision:** Extend `ADR-010`/`ADR-017` with strict outer-to-inner acquisition levels **0.5 (`KernelRuntime`) -> 0.7 (`GuestThreadManager`) -> 0.8 (`AsyncIoEngine`) -> 0.9 (`GuestHandleTable` 32 shards) -> 0.95 (`WaitableObject` ascending `object_id`) -> 1.0–6.0** (detailed in [concurrency-model.md](concurrency-model.md)). **Mandatory Non-Blocking Rule:** No lock may ever be held across `WaitOnAddress`, `GetQueuedCompletionStatusEx`, `std::thread::join`, `KernelObjectRef` destructor drop, or user/guest completion callbacks.
- **Rejected Alternatives:**
  - *Global kernel mutex serializing handle/wait/I/O operations:* Rejected due to multi-core scaling collapse and cross-subsystem deadlock risk.
  - *Dropping `KernelObjectRef` inside `GuestHandleTable` shard locks:* Rejected because an object's destructor (`~SandboxedFile`, `~KernelTimer`, `~GuestThread`) could acquire lower locks or invoke OS cleanup while holding Level 0.9.
- **Invariants:** Multi-object waits lock targets strictly in ascending immutable `object_id` order; `AsyncIoEngine` pins `VaPinGuard` (Level 2) before acquiring Level 0.8 slot locks and invokes callbacks/events strictly outside locks.
- **Unresolved Questions:** None for Milestone 4.

---

## ADR-019: 32-Shard Non-Wrapping `GuestHandleTable` & Atomic Non-Destructive `wait_all`
- **Status:** Accepted (Milestone 4 — Implemented in `handle_table` & `sync_primitives`)
- **Context:** Exposing raw Win32 `HANDLE` values breaks handle-type safety and access-right subset enforcement, while wrapping generation counters eventually allows stale guest handles to alias newly allocated objects. Meanwhile, naive `wait_all` loops that consume one object before checking the next corrupt semaphore counts and lose auto-reset event signals.
- **Decision:**
  1. Pack opaque 64-bit `GuestHandle` values as `[shard: 5 bits | slot: 19 bits | generation: 40 bits]` across `32` `alignas(64)` shards. When a slot reaches `max_generations_per_slot` (configurable for exhaustion tests), **permanently retire** that slot so stale handles can **never** become valid via wraparound. Enforce access-right subset validation on `duplicate()` (`PermissionDenied` on escalation) and drop `KernelObjectRef` outside shard locks.
  2. Implement `WaitService::wait_multiple(..., wait_all = true)` via **atomic non-destructive two-phase commit**: reject duplicate `object_id`s (`InvalidArgument`), lock all $N$ targets in ascending `object_id` order, verify `can_satisfy_unlocked()` on ALL $N$ before calling `commit_satisfy_unlocked()` on ANY, and sleep outside all locks via dynamically resolved `WaitOnAddress` (`KernelBase.dll`). Auto-reset `KernelEvent::set()` preserves `signaled_ = true` until a waiter commits, re-notifying remaining waiters if a woken `wait_all` cannot yet satisfy its other targets.
- **Rejected Alternatives:**
  - *Wrapping 16-bit/32-bit generation counters:* Rejected due to ABA stale-handle aliasing risk.
  - *Polling sleep loop for `wait_all`:* Rejected due to CPU burn and wakeup latency jitter.
- **Invariants:** Raw Win32 `HANDLE`s never leave `pz_kernel`; zero lost wakeups on auto-reset events; zero partial mutations on unsatisfied `wait_all`.
- **Unresolved Questions:** Exact retail console handle-table quota constants (`[UNKNOWN]`; `max_handles` remains runtime-configurable).

---

## ADR-020: 1:1 Managed Guest Threading, Non-Cooperative `StrandedOnShutdown` Policy & PE Static TLS `gs:[58h]` Blocker
- **Status:** Accepted (Milestone 4 — Implemented in `guest_thread`)
- **Context:** Guest x86-64 code expects consistent Win32 thread identity, FLS `ExecutionContext`, recursive `KernelMutex` ownership, and SEH unwind safety. Furthermore, an unresponsive/infinite-looping guest thread cannot be safely killed inside a shared process via `TerminateThread` without risking held heap/loader locks and UAF crashes.
- **Decision:**
  1. Map each `GuestThread` 1:1 to a native OS `std::thread`. Acquire `ModuleExecutionLease` (`+ VaPinGuard`) *before* starting the OS thread and release it inside the **host C++ thread wrapper AFTER** `ExecutionEngine::invoke_seh_guarded` returns. On thread exit, abandon any still-held `KernelMutex`es (`WaitStatus::Abandoned`) and signal the `GuestThread` `WaitableObject`.
  2. **Non-Cooperative Shutdown (Leak-Over-UAF):** **NEVER call `TerminateThread`.** If `shutdown_and_drain(timeout)` expires while a non-cooperative thread is still running, transition it to `GuestThreadState::StrandedOnShutdown`, return `InvalidState`, and **intentionally retain its `ModuleExecutionLease` and `VaPinGuard` for the remainder of process lifetime** so running guest instructions can never execute unmapped memory. Process exit (e.g., disposable child-process termination) reclaims OS resources cleanly.
  3. **Section 7 PE Static TLS Follow-Up (`[VERIFIED]`):** MSVC x64 `__declspec(thread)` compiles to direct loads from `gs:[58h]` (`TEB->ThreadLocalStoragePointer[_tls_index]`), an array privately owned by `ntdll.dll` with no documented Win32 allocation API for manually mapped modules (empirically verified via `payload_tls_static_rejected.dll`). Mutating `gs:[58h]` remains strictly prohibited; deterministic rejection of static `.tls` / TLS callbacks in `ModuleLoader` (`ADR-016`) is retained.
- **Rejected Alternatives:**
  - *M:N userspace fibers:* Rejected because fibers violate per-thread Win32 mutex/FLS identity and break Windows SEH stack-limit assumptions (`[VERIFIED]`).
  - *Calling `TerminateThread` on shutdown timeout:* Rejected because it corrupts process-wide CRT/heap/loader locks and causes UAF if memory is subsequently unmapped (`[VERIFIED]` Win32 guidance).
- **Invariants:** Zero `TerminateThread` calls; zero undocumented TEB `gs:[58h]` writes; `ModuleExecutionLease` outlives every guest instruction.
- **Unresolved Questions:** Whether future Milestones 5+ will run guest workloads inside an isolated helper process or find a documented OS mechanism if static TLS is ever required (`[UNKNOWN]`).

---

## ADR-021: Per-Handle High-Resolution Timers & Contiguous-Watermark Out-of-Order CPU Timelines
- **Status:** Accepted (Milestone 4 — Implemented in `timer_and_timeline`)
- **Context:** Global `timeBeginPeriod(1)` mutates system-wide Windows timer interrupt frequency across all processes and harms power efficiency. Separately, parallel CPU workers complete work tickets out of order (`ticket 3` before `ticket 2`), which would cause premature `RetirementManager` reclamation if the `Cpu` domain advanced directly to `max(completed_ticket)`.
- **Decision:**
  1. Drive `KernelTimer` (`WaitableObject`) using `MonotonicClock` overflow-safe `Deadline`s and per-handle `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)` (falling back gracefully if unavailable; **zero** calls to `timeBeginPeriod`).
  2. Implement `MultiDomainTimelineHost` (`memory::ITimelineProvider`) and `CpuCompletionTimeline` tracking `contiguous_completed_watermark` ($W$) plus an `out_of_order_completed` set ($> W$). Completing ticket `3` before ticket `2` keeps $W = 1$ until ticket `2` completes, advancing ONLY the `Cpu` domain in `MultiDomainTimelineHost` and **never** advancing `GraphicsQueue`, `ComputeQueue`, or `CopyQueue` domains.
- **Rejected Alternatives:**
  - *Global `timeBeginPeriod(1)`:* Rejected due to process-external OS power/scheduler side effects (`[VERIFIED]` Microsoft Win32 guidance).
  - *Advancing `Cpu` epoch to `max(completed_ticket)`:* Rejected because out-of-order completion would prematurely reclaim still-in-flight earlier epochs in `RetirementManager`.
- **Invariants:** Zero `timeBeginPeriod` calls; `CpuCompletionTimeline` never advances GPU/Compute/Copy domains; `RetirementManager::poll()` is never invoked under timeline locks.
- **Unresolved Questions:** Optimal timer wheel batching granularity under 1,000+ simultaneous periodic timers (`[INFERRED]`).

---

## ADR-022: Sandboxed Overlapped + IOCP Storage Backend, 5-State Request Ownership & Future `DirectStorage` Seam
- **Status:** Accepted (Milestone 4 — Implemented in `filesystem` & `async_io`)
- **Context:** Asynchronous guest storage reads require strict directory containment against traversal/symlink escapes, pinned guest memory across kernel DMA, safe `CancelIoEx` handling without `OVERLAPPED` UAF, and a clean backend seam for future GPU-accelerated storage paths.
- **Decision:**
  1. **Post-Open Read-Only Containment (`SandboxedFileSystem`):** Lexically reject `..`, drive letters, UNC paths, NUL bytes, and ADS `:`, open with `GENERIC_READ | FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT` (plus optional `FILE_FLAG_NO_BUFFERING`), then verify **on the opened Win32 `HANDLE`** via `GetFileInformationByHandle` (rejecting `FILE_ATTRIBUTE_DIRECTORY` and `FILE_ATTRIBUTE_REPARSE_POINT`) and `GetFinalPathNameByHandleW` strict canonical-root prefix matching.
  2. **Replaceable `IAsyncIoBackend` + `Win32IocpBackend`:** Implement Win32 Overlapped `ReadFile` + `CreateIoCompletionPort` (`GetQueuedCompletionStatusEx` batch harvest) behind `IAsyncIoBackend`, documenting future `DirectStorage` integration seams (batch queueing, hardware decompression, direct VRAM upload) **without making any unmeasured performance claims** (`[UNKNOWN]` until Milestone 5+ benchmarking).
  3. **5-State `IoRequestSlot` Ownership Gate:** Bounded pre-allocated slot pool (`Free -> Submitted -> PendingOs -> CancelRequested -> TerminalCompleted -> Reclaimed/Free`) with monotonic non-reused `IoRequestId`s, `High`/`Normal`/`Low` priority dispatch, and backpressure. Hold `VaPinGuard`, `KernelObjectRef<SandboxedFile>`, and optional `ModuleExecutionLease` across the entire OS operation. Follow exact Win32 IOCP packet rules (`ReadFile` `TRUE` or `ERROR_IO_PENDING` -> wait for IOCP packet; `FALSE` with `err != ERROR_IO_PENDING` e.g. `ERROR_HANDLE_EOF` -> immediate terminal completion). `cancel_request` calls `CancelIoEx` and **never** reclaims `OVERLAPPED` or unpins memory before terminal IOCP delivery; callbacks and `KernelEvent::set()` run strictly outside internal locks.
- **Rejected Alternatives:**
  - *Lexical-only path validation without post-open `HANDLE` verification:* Rejected due to TOCTOU and symlink/junction traversal escapes (`[VERIFIED]`).
  - *Reclaiming `OVERLAPPED` immediately after `CancelIoEx` returns:* Rejected because the kernel still writes `IO_STATUS_BLOCK` / posts the cancelled IOCP packet asynchronously, causing stack/heap corruption (`[VERIFIED]` Win32 IOCP specification).
  - *Prematurely integrating `DirectStorage` before D3D12 exists:* Rejected because `DirectStorage` GPU-upload queues belong to Milestone 5+ alongside Subsystem 9 (`ADR-005`).
- **Invariants:** Zero `OVERLAPPED` or guest-buffer unpin before terminal IOCP completion; zero double-reclaim (`acknowledge_and_reclaim` rejects stale/reclaimed IDs with `InvalidState`); zero callbacks inside locks.
- **Unresolved Questions:** Measured `DirectStorage` vs. Win32 IOCP + D3D12 Copy queue trade-offs on host NVMe hardware (`[UNKNOWN]` until Milestone 5+).

---

## ADR-023: Extended Graphics Lock Hierarchy (`Levels 0.3–6.0`) & `UINT64_MAX` Device-Loss Fence Invariant
- **Status:** Accepted (Milestone 5 — Implemented across `pz_graphics`)
- **Context:** Direct3D 12 introduces three concurrent GPU queues (`Direct`, `Compute`, `Copy`), descriptor heaps, command allocator pools, GPU memory suballocators, and CPU/GPU coherency tracking that must coordinate safely with `RetirementManager` (Level 5) and `MultiDomainTimelineHost` without deadlocks or corrupting lifetimes on GPU TDR / device removal.
- **Decision:**
  1. Extend the global lock hierarchy (`ADR-010`/`ADR-017`/`ADR-018`) strictly outer-to-inner: **Level 0.3 (`GraphicsRuntime`/`D3d12DeviceContext`) -> Level 0.4 (`GpuCoherencyManager` 32 shards ascending `GpuResourceId`) -> Level 0.5 (`KernelRuntime`) -> Level 0.6 (`GpuQueueContext` strictly ordered `Direct(0) < Compute(1) < Copy(2)`) -> Level 0.65 (`DescriptorSystem`) -> Level 0.68 (`CommandContextPool`) -> Level 0.7 (`GuestThreadManager`) -> Level 0.72 (`GpuMemoryManager`) -> Levels 0.8–6.0**. Each `GpuQueueContext` pairs `ExecuteCommandLists` + `Signal(fence, next_epoch)` atomically under its Level 0.6 lock so signaled epochs are strictly monotonic in GPU submission order.
  2. **Mandatory `UINT64_MAX` Device-Loss Fence Guard (`[VERIFIED]` D3D12 specification):** Because `ID3D12Fence::GetCompletedValue()` returns `UINT64_MAX` when a D3D12 device is removed/TDR'd, `GpuQueueContext::poll_completed_epoch()` **must** check `val == UINT64_MAX`, invoke `D3d12DeviceContext::check_device_health()` (`GetDeviceRemovedReason()` + DRED `ID3D12DeviceRemovedExtendedDataSettings1`), transition the device to `DeviceLost`, return `ErrorCategory::InvalidState`, and **never** advance `MultiDomainTimelineHost` or `RetirementManager` to `UINT64_MAX`!
  3. **SDK `10.0.22621.0` Dynamic Probing (`[VERIFIED]`):** Probe `D3D12_FEATURE_D3D12_OPTIONS16` (`45`) and `D3D12_HEAP_TYPE_GPU_UPLOAD` (`5`) via `#ifndef`-guarded ABI-compatible constants at runtime, handling `E_INVALIDARG` / `FALSE` gracefully across all hardware vendors (AMD, NVIDIA, Intel).
- **Rejected Alternatives:**
  - *Advancing `MultiDomainTimelineHost` blindly with `GetCompletedValue()`:* Rejected because device removal (`UINT64_MAX`) would immediately trigger `RetirementManager` to destroy all in-flight GPU resources while hardware/driver recovery is active (`[VERIFIED]`).
  - *CPU spin-waiting on `GetCompletedValue()` for fence waits:* Rejected in favor of pooled Win32 events (`SetEventOnCompletion` + `WaitForSingleObject`) strictly outside queue locks.
- **Invariants:** Zero locks held across `WaitForSingleObject`; zero `UINT64_MAX` propagation to timelines; strictly vendor-neutral D3D12 interfaces.
- **Unresolved Questions:** Cross-process/swap-chain WDDM TDR recovery UX for future windowed presentation (`[UNKNOWN]`, Milestone 6).

---

## ADR-024: Resource-Class-Specific Production Closure of `ADR-012` & Remaining Open Boundary
- **Status:** Accepted (Milestone 5 — Implemented in `GpuCoherencyManager`)
- **Context:** Milestone 2 (`ADR-012`) established that an ownership state machine alone cannot detect raw CPU stores and that Win32 `MEM_WRITE_WATCH` fails with `ERROR_INVALID_PARAMETER` on `MapViewOfFile3` section views (`[VERIFIED]`). Production D3D12 coherency must therefore classify resources explicitly by hardware capability and synchronization contract.
- **Decision:** Implement per-resource tracking (`cpu_version`, `gpu_version`, `pending_transfers`, per-queue `visible_version[3]`, coalesced `dirty_ranges`, permissions) and **close `ADR-012` strictly for 6 verified production resource classes**:
  1. `ImmutableGpu`: One-time staged upload -> GPU read-only; CPU mutations rejected (`PermissionDenied`).
  2. `ExplicitStagedUploadReadback`: `stage_cpu_write()` copies immediately into an **immutable submission-scoped `UPLOAD` ring slice** (isolating in-flight GPU transfers from concurrent/subsequent CPU mutations); `read_cpu_data` is strictly gated on completed readback queue fence epoch.
  3. `PrivateWriteWatchCoherent`: Private `VirtualAlloc(..., MEM_WRITE_WATCH)` backing; harvests dirty `4 KiB` pages via `GetWriteWatch(WRITE_WATCH_FLAG_RESET)` under Level 0.4 coherency lock into immutable `UPLOAD` ring slices at submission sync.
  4. `SmallBufferShadowDiff` (`<= 64 KiB` cap): Supports private memory AND `MapViewOfFile3` CPU aliases; compares 256-bit AVX2 / 64-bit scalar blocks against shadow under Level 0.4 lock and copies dirty spans into immutable `UPLOAD` ring slices.
  5. `ScopedEpochPageTrap`: Supports `MapViewOfFile3` CPU aliases (`> 64 KiB` / general GPU-cached aliases); ASan-safe scoped `VEH` traps first write per `4 KiB` page / `64 KiB` tile per epoch (`<= 1` trap per touched tile per epoch, exact `VirtualProtect` count tracked), snapshotting dirty tiles into immutable `UPLOAD` ring slices at submission sync.
  6. `DirectGpuUploadHeap`: Capability-gated `D3D12_HEAP_TYPE_GPU_UPLOAD` / ReBAR custom L1 WC heap (`_mm_sfence()` / release fence prior to submit); non-aliased write-mostly only.
  - **Explicitly Unsupported / Open Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`):** Deterministically rejected with `ErrorCategory::UnsupportedFeature`. Discrete PCIe VRAM (`ID3D12Heap`) cannot back Win32 `CreateFileMapping2`/`MapViewOfFile3` CPU section views (`[VERIFIED]`), so unsynchronized concurrent CPU+GPU mutation or expecting GPU UAV writes directly inside CPU section aliases without an explicit readback copy remains hardware-bounded and **explicitly open**.
- **Rejected Alternatives:**
  - *Claiming blanket UMA emulation via per-write `VirtualProtect` storms or lockless shadow scanning:* Rejected due to data-race corruption on concurrent writes and unacceptable TLB shootdown cost.
- **Invariants:** Every CPU->GPU upload in Classes 1–5 copies dirty bytes into an immutable `UPLOAD` ring slice at submission preparation; `UnsynchronizedConcurrentCpuGpuAliased` always returns `UnsupportedFeature`.
- **Unresolved Questions:** Optimal tile size (`4 KiB` vs `64 KiB`) for `ScopedEpochPageTrap` under real title-scale streaming textures (`[INFERRED]`, Milestone 6+).

---

## ADR-025: 40-Bit Generation-Checked CPU Descriptors & Fence-Retired Shader-Visible Publication
- **Status:** Accepted (Milestone 5 — Implemented in `DescriptorSystem`)
- **Context:** Overwriting shader-visible descriptors while in-flight GPU work on Direct or Async Compute queues still references them causes silent rendering corruption or GPU page faults (TDRs) invisible to CPU ASan.
- **Decision:** Separate CPU staging pools (`CBV_SRV_UAV`, `RTV`, `DSV`, `SAMPLER`) backed by 40-bit generation-validated `CpuDescriptorHandle`s (`[heap_type:4 | shard:4 | slot:16 | generation:40]`) from shader-visible GPU heaps (`CBV_SRV_UAV` default `65,536` + `SAMPLER`). Partition shader-visible `CBV_SRV_UAV` into:
  - **Persistent Bindless Region:** Allocated ranges retired strictly via `RetirementManager` across all referencing queue epochs before reuse.
  - **Submission Transient Ring Region:** Contiguous tables published via `CopyDescriptorsSimple`, reclaiming tail ranges strictly after all dependent queue fence watermarks complete; returns `ErrorCategory::OutOfMemory` on exhaustion rather than overwriting in-flight GPU descriptors.
- **Rejected Alternatives:**
  - *Resetting the shader-visible descriptor ring once per frame without checking multi-queue fences:* Rejected because Async Compute or Copy work spanning frames could read overwritten descriptors.
- **Invariants:** Stale/freed `CpuDescriptorHandle`s rejected deterministically; zero overwrite of in-flight shader-visible slots; `OutOfMemory` returned cleanly on ring saturation.
- **Unresolved Questions:** Dynamic heap growth vs. fixed bindless table sizing for future raytracing SBT/bindless scenes (`[INFERRED]`, Milestone 6).

---

## ADR-026: Direct D3D12 Command Lowering With Replaceable `LinearCommandIrRecorder` Seam
- **Status:** Accepted (Milestone 5 — Implemented in `CommandContextPool`, `DirectD3d12CommandRecorder`, `LinearCommandIrRecorder`)
- **Context:** Milestone 1 (`ADR-005`) specified a dual-path graphics command architecture balancing zero-overhead 1:1 D3D12 lowering against future barrier/DXR/replay passes.
- **Decision:** Define `ICommandRecorder` with explicit subresource `Transition`, `UAV`, and `Aliasing` barrier batching (zero speculative barrier elision!) and fence-gated `CommandContextPool` (`ID3D12CommandAllocator::Reset` permitted strictly when `completed_epoch >= submission_epoch`). Provide `DirectD3d12CommandRecorder` as the default production path and an independently configurable `LinearCommandIrRecorder` (`enable_experimental_command_ir`) storing flat compact packets in a reusable linear buffer and lowering them into D3D12 on close/submit.
- **Rejected Alternatives:**
  - *Mandatory heap-allocated command IR for every draw/dispatch:* Rejected to avoid unnecessary per-command allocation/serialization overhead on simple workloads (`[INFERRED]`, measured directly in `pz_graphics_benchmarks`).
  - *Speculative automatic barrier elision without full subresource hazard graph:* Rejected because missing UAV or aliasing barriers cause GPU TDRs and silent data corruption (`[VERIFIED]`).
- **Invariants:** Zero `ID3D12CommandAllocator::Reset` prior to completed GPU fence; both `DirectD3d12CommandRecorder` and `LinearCommandIrRecorder` pass identical bit-exact compute/render validation under D3D12 Debug Layer + GBV.
- **Unresolved Questions:** Crossover workload complexity where IR barrier coalescing beats direct lowering (`[INFERRED]`, measured directly in Milestone 6 multi-pass scenes).

---

## ADR-027: Roadmap Reprioritization (Production DXR Deferred to Milestone 10) & 3-Layer Synthetic Guest Command Stream
- **Status:** Accepted (Milestone 6)
- **Context:** Milestone 5 established core D3D12 resource, descriptor, queue, and coherency foundations, but advancing directly to hardware raytracing (DXR) before establishing full rasterization/compute execution, PSO caching, `ExecuteIndirect`, async multi-mip asset streaming, windowed flip-model presentation, waitable frame pacing, and sustained endurance testing would invert engineering priorities and risk building DXR atop unvalidated presentation and streaming infrastructure.
- **Decision:**
  1. **Roadmap Reprioritization:** Reprioritize Milestone 6 to *Graphics Execution, Streaming, Presentation & Frame Pacing* and **explicitly defer Production DXR (BLAS/TLAS builds, scratch arenas, SBT, `DispatchRays`) to Milestone 10**. Preserve clean enum/interface extensibility seams in Milestone 6 (e.g., `PipelineKind::RaytracingUnsupportedInM6` returning `ErrorCategory::UnsupportedFeature`) without implementing DXR execution prematurely.
  2. **3-Layer Synthetic Guest Command Architecture:** Strictly separate:
     - **Layer 1 (`GuestCommandPacket`):** Compact POD packet stream in guest memory — **explicitly documented as an original Project Zero synthetic command vocabulary, NOT undocumented Xbox GPU packets** (`[VERIFIED]` clean-slate boundary).
     - **Layer 2 (`GuestCommandValidator` -> `ValidatedCommandStream`):** Resolves runtime handles, enforces buffer/subresource/stride/root-signature bounds, captures `RetirementManager` dependencies, and rejects malformed streams deterministically before D3D12 recording.
     - **Layer 3 (`ICommandRecorder` Lowering):** Lowers validated streams via `DirectD3d12CommandRecorder` (default correctness baseline) or opt-in `LinearCommandIrRecorder` supporting an independently configurable conservative redundant/adjacent barrier-coalescing pass (`enable_ir_barrier_coalescing`) verified bit-equivalent against Direct lowering.
- **Rejected Alternatives:**
  - *Implementing DXR in Milestone 6 ahead of swapchain presentation, frame pacing, and asset streaming:* Rejected because sustained multi-pass raster/compute execution and pacing stability are prerequisite foundations for any higher-level rendering feature.
  - *Speculatively fabricating undocumented Xbox PM4/command-buffer binary opcodes:* Rejected per `ADR-007` honesty discipline (`[UNKNOWN]` platform internals must never be fabricated).
- **Invariants:** Zero BLAS/TLAS/`DispatchRays` execution in Milestone 6; every guest command packet is validated prior to D3D12 recording; Direct and IR (with or without conservative coalescing) produce bit-exact equivalent output on identical scenes.
- **Unresolved Questions:** Future shader/command translation layer design in Milestones 7–9 (`[UNKNOWN]`).

---

## ADR-028: Deterministic `PipelineCache` (`ID3D12PipelineLibrary1` + Async Prep) & Validated `ExecuteIndirect`
- **Status:** Accepted (Milestone 6)
- **Context:** Uncached runtime PSO compilation causes multi-millisecond frame-time spikes, while unvalidated disk PSO caches corrupt rendering across driver/adapter updates. Similarly, `ExecuteIndirect` is essential for GPU-driven draw/dispatch workloads, but unvalidated indirect signatures, strides, or missing `UAV -> INDIRECT_ARGUMENT` barriers trigger silent corruption or GPU TDRs.
- **Decision:**
  1. **`PipelineCache`:** Key Graphics and Compute PSOs + Root Signatures by a canonical 128-bit `PipelineCacheKey` hashing shader DXIL bytes + full pipeline state + root signature layout. Serve concurrent reads via `ContentionSharedMutex` (Level 0.45), support non-blocking background compilation (`compile_graphics_async` running strictly outside all locks, enabling fallback material rendering until ready), and retire replaced/destroyed PSOs through `RetirementManager`.
  2. **Validated Disk Cache Envelope:** Serialize caches via `ID3D12PipelineLibrary1` (with validated PSO blob fallback) wrapped in a strict binary envelope containing `magic`, `runtime_version`, `vendor_id`, `device_id`, `driver_version`, `arch_bits`, and `fnv1a64_payload_crc`. **Any version/adapter/driver mismatch or CRC corruption deterministically invalidates/rejects the cache blob.**
  3. **Validated `ExecuteIndirect` (`IndirectExecutionManager`):** Support `Draw`, `DrawIndexed`, `Dispatch`, root constants, and VB/IB/CBV/SRV/UAV argument views. Strictly validate stride, 4-byte alignment, argument ordering (state-changing args before terminal draw/dispatch + matching `ID3D12RootSignature*`), `max_command_count` argument buffer bounds, optional `count_buffer` bounds/non-overlap, explicit `UAV -> INDIRECT_ARGUMENT` transitions, and `Copy -> Compute -> Direct` queue dependencies.
- **Rejected Alternatives:**
  - *Trusting raw driver cache blobs without an adapter/driver/CRC envelope:* Rejected because driver updates or partial writes can cause driver crashes or subtle visual corruption (`[VERIFIED]`).
  - *Synchronous main-thread PSO compilation only:* Rejected because cold shader/PSO creation causes severe frame-pacing hitches (`[VERIFIED]`).
- **Invariants:** Zero lock held during `CreateGraphicsPipelineState`/`CreateComputePipelineState` worker compilation; corrupted or mismatched cache envelopes are always rejected; invalid `ExecuteIndirect` descriptors/bounds fail closed before recording.
- **Unresolved Questions:** Cross-process shared PSO cache locking if multiple Project Zero instances run concurrently (`[INFERRED]`).

---

## ADR-029: Per-Subresource Hazard Tracker & 10-State Bounded Async `AssetStreamer`
- **Status:** Accepted (Milestone 6)
- **Context:** Streaming multi-mip textures and GPU buffers asynchronously from disk (`AsyncIoEngine`) onto the `Copy` queue while the `Direct` queue renders every frame introduces two classic failure modes: (1) per-mip subresource state drift / missing barriers, and (2) publishing a texture SRV or freeing staging memory before GPU upload and `Copy -> Direct` visibility complete.
- **Decision:**
  1. **`SubresourceStateTracker`:** Track D3D12 resource states per `(mip, slice, plane)` with an `ALL_SUBRESOURCES` uniform fast path that splits automatically on per-mip streaming transitions. Track RAW/WAR/WAW (`UAV` barriers), `Aliasing`, `INDIRECT_ARGUMENT`, and `Copy` queue `COMMON`-state decay rules. Legacy D3D12 barriers form the mandatory baseline; Enhanced Barriers remain independently capability-gated behind explicit configuration (`SDK 10.0.22621.0` boundary documented).
  2. **10-State Bounded `AssetStreamer`:** Connect `pz::kernel::AsyncIoEngine` -> bounded upload staging byte budget (backpressure + `Low/Normal/High` priority without blocking render threads) -> `Copy` queue multi-mip `GetCopyableFootprints` (`512 B` placement, `256 B` row pitch) uploads -> `Copy -> Direct` fence visibility -> `DescriptorSystem` publication across **10 explicit states**:
     `Requested -> Reading -> CpuDataAvailable -> UploadPending -> GpuTransferSubmitted -> GpuResourceAvailable -> DescriptorPublished -> Retiring -> Reclaimed` (plus `FailedOrCanceled`).
  3. **Fallback-Before-Published Invariant:** `get_descriptor_or_fallback()` **never** exposes an asset's shader-visible SRV prior to `DescriptorPublished` (which requires GPU transfer completion + visibility synchronization), deterministically returning a pre-published synthetic fallback checkerboard SRV beforehand. Eviction/cancellation always respects in-flight `AsyncIoEngine` completion and multi-queue `RetirementManager` epochs.
- **Rejected Alternatives:**
  - *Exposing partial or uploading texture SRVs while `Copy` queue transfers are still in flight:* Rejected because reading partially written VRAM causes visual corruption and D3D12 GBV errors (`[VERIFIED]`).
  - *Unbounded staging memory allocation during burst streaming:* Rejected because burst asset loads would cause unbounded RAM/VRAM spikes (`[VERIFIED]`).
- **Invariants:** Zero SRV publication prior to `DescriptorPublished`; zero render-thread blocking on disk I/O or staging backpressure; zero unbounded memory growth under sustained `>= 30-minute` streaming/eviction churn. `ADR-012`/`ADR-024` Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains explicitly unsupported (`UnsupportedFeature`).
- **Unresolved Questions:** `DirectStorage` hardware decompression integration in future storage/streaming milestones (`[UNKNOWN]`).

---

## ADR-030: Windowed Flip-Model DXGI Presentation & Waitable `FramePacer`
- **Status:** Accepted (Milestone 6)
- **Context:** Real-time graphics validation requires windowed DXGI presentation with deterministic frame pacing, clean resize/occlusion/shutdown handling, and honest frame-time statistics that never hide stutter or confuse CPU `Present()` timing with GPU completion or display refresh.
- **Decision:**
  1. **`SwapchainPresenter`:** Create a windowed `HWND` (`WS_OVERLAPPEDWINDOW`, `SW_SHOWNOACTIVATE`, never exclusive fullscreen, zero synthetic frame generation) paired with `DXGI_SWAP_EFFECT_FLIP_DISCARD` (`2` or `3` buffers), `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` (`SetMaximumFrameLatency(1..3)`), VSync on/off + capability-gated `DXGI_PRESENT_ALLOW_TEARING`, and minimized / `DXGI_STATUS_OCCLUDED` handling. `resize()` **must** drain swapchain epochs and release **all** back-buffer `ComPtr`s before invoking `IDXGISwapChain::ResizeBuffers`. Capture lossless PNG screenshots via native Windows Imaging Component (`windowscodecs.lib`).
  2. **Three Distinct Presentation Timing Measurements:** Separately record **(a) GPU Render Completion** (Direct queue fence/timestamp), **(b) CPU `Present()` Call Duration**, and **(c) Observed Display Refresh** (`IDXGISwapChain::GetFrameStatistics`).
  3. **Waitable `FramePacer`:** Support `1, 2, 3` frames-in-flight and `Uncapped / 30 / 60 / 120` FPS targets using the DXGI frame-latency waitable handle + per-handle `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` (**zero busy-spin loops, zero per-frame `wait_for_gpu_idle()`**). Partition statistics explicitly into `Loading`, `Warmup`, and `SteadyState` windows, **never drop/filter slow frames**, and report **both** percentile-based (`1000.0 / P99_ms`, `1000.0 / P99.9_ms`) AND mean-of-slowest-`1%`/`0.1%` low FPS.
- **Rejected Alternatives:**
  - *Exclusive fullscreen (`SetFullscreenState(TRUE)`) or per-frame `wait_for_gpu_idle()`:* Rejected due to modern Windows flip-model guidance and severe GPU pipeline bubbles (`[VERIFIED]`).
  - *Dropping outlier frames from steady-state FPS averages:* Rejected as statistically dishonest (`ADR-007`).
- **Invariants:** Zero live back-buffer references during `ResizeBuffers`; zero busy-spin pacing loops; zero locks held across `WaitForSingleObject` or `Present()`.
- **Unresolved Questions:** Multi-monitor variable-refresh-rate (VRR) dynamic cadence adaptation across mixed refresh rates (`[UNKNOWN]`).

---

## ADR-031: Unified 13-Stage Frame Telemetry & Section 14 GPU Allocation Benchmark Discipline
- **Status:** Accepted (Milestone 6)
- **Context:** End-to-end performance analysis requires low-overhead visibility across all CPU, I/O, streaming, submission, GPU, and presentation stages, as well as strict methodological precision when benchmarking D3D12 resource creation costs so suballocation metadata speedups are never conflated with full OS-resident resource creation and data initialization.
- **Decision:**
  1. **`FrameTelemetryCollector`:** Maintain a bounded lock-protected ring buffer recording all 13 runtime stages (frame total, pacing wait, guest command stream build/validate, command recording, descriptor publication, coherency sync, asset streamer pump, PSO cache ops, queue submit, GPU compute/direct timestamps, `Present()`, DXGI frame stats, memory/VRAM/handle counters). Support PIX CPU/GPU markers, Windows SDK `TraceLoggingProvider.h` ETW events, a documented zero-dependency compile-time Tracy C-API hook seam, JSON export, and an explicit enable/disable toggle with measured overhead.
  2. **Section 14 6-Part GPU Allocation Measurement Discipline:** Every GPU allocation benchmark and report (`milestone-5-graphics-benchmarks.md` clarification + `milestone-6-execution-benchmarks.md`) must explicitly distinguish and measure separately:
     1. **Heap metadata block suballocation** (CPU allocator bookkeeping only, no D3D12 call),
     2. **`ID3D12Device::CreatePlacedResource`** inside an already-resident persistent `ID3D12Heap`,
     3. **`ID3D12Device::CreateCommittedResource`** (implicit heap + OS `MakeResident`),
     4. **Resource creation + upload/clear data initialization**,
     5. **Explicit `ID3D12Device::MakeResident` / `Evict` residency cost**, and
     6. **Deferred `RetirementManager` reclamation**.
- **Rejected Alternatives:**
  - *Bundling unbounded per-frame heap allocations into telemetry collection:* Rejected because telemetry itself would induce GC/heap jitter and memory growth during 30-minute endurance runs.
  - *Presenting metadata-only or pre-resident placed suballocation times as if they included WDDM `MakeResident` + initial data upload:* Rejected per `ADR-007` evidence accuracy.
- **Invariants:** Bounded fixed-capacity telemetry ring (`O(1)` memory over arbitrary runtimes); zero telemetry allocations on hot frame paths; explicit 6-part allocation disclosure in M5 & M6 benchmark reports.
- **Unresolved Questions:** Live ETW/WPA trace ingestion automation in CI (`[INFERRED]`).


---

## ADR-032: OS-Sanctioned Host Donor Bank for Well-Formed PE32+ Static TLS (Zero `gs:[58h]` TEB Tampering)
- **Status:** Accepted (Milestone 7 — Specified in [milestone-7-scale-compatibility-spec.md](milestone-7-scale-compatibility-spec.md)). **Amended 2026-12-05 by `ADR-060`:** the "dedicated `.tls` section" condition of clause 2 no longer applies; the text below is kept as decided.
- **Context:** Milestones 3 and 4 (`ADR-016`, `ADR-020`) rejected PE static TLS because MSVC x64 `__declspec(thread)` emits direct `mov rax, gs:[58h]; mov rdx, [rax + rdx*8]` indexing into `ntdll`-owned `TEB->ThreadLocalStoragePointer`, with zero `.reloc` entries in `.text` for RIP-relative `_tls_index` loads and arbitrary `/O2` instruction scheduling (`[VERIFIED]` via `dumpbin` disassembly). Mutating `gs:[58h]` directly or heuristically patching `.text` instructions is unsound and prohibited.
- **Decision:**
  1. **Host Static-TLS Donor Bank (`StaticTlsSlotBank`):** Build `8` tiny (`~4 KiB`) host support DLLs (`pz_tls_donor_0` .. `pz_tls_donor_7`) compiled cleanly by `cl.exe` with standard `__declspec(thread) __declspec(align(64)) unsigned char g_pz_tls_slot_storage[65536]` (`64 KiB` capacity) and exporting `pz_donor_get_tls_index()` and `pz_donor_get_thread_block()`. Load and **pin** their `HMODULE`s for process lifetime via `LoadLibraryExW` (never calling `FreeLibrary` while threads execute). **Zero undocumented TEB/GS intrinsics exist anywhere in Project Zero.**
  2. **Strict Well-Formed `.tls` Validation:** `PeParser` and `ModuleLoader` accept PE32+ static TLS **iff** `StartAddressOfRawData` matches the exact start VA of a dedicated non-executable `.tls` section (so `IMAGE_REL_AMD64_SECREL` offsets match template offset `0`), `total_tls_bytes <= 64 KiB`, alignment `<= 64 B`, `AddressOfIndex` lies in a writable data section, and all `PIMAGE_TLS_CALLBACK` entries target executable sections. Malformed or mid-section merged `.tls` images (including M4's `payload_tls_static_rejected.dll`) remain **deterministically rejected with `ErrorCategory::UnsupportedFeature`**, preserving 100% of M1–M6 regression tests.
  3. **Generation-Tracked Per-Thread Initialization & Callbacks:** Write the leased donor's OS `_tls_index` into the guest module's `*AddressOfIndex` during Phase 1 staging; initialize each thread's donor block (`memcpy` template + `memset` zero-fill) via `FlsAlloc` `(slot, generation)` tracking on first entry; and execute `PIMAGE_TLS_CALLBACK` (`DLL_PROCESS_ATTACH`, `DLL_THREAD_ATTACH`, `DLL_THREAD_DETACH`, `DLL_PROCESS_DETACH`) under SEH guard strictly **outside** `ModuleLoader::mutex_` while holding `ModuleExecutionLease`.
- **Rejected Alternatives:**
  - *Direct `gs:[58h]` TEB array reallocation/mutation:* Rejected due to `ntdll` private ownership and cross-thread corruption (`ADR-016`, `ADR-020`).
  - *Heuristic `.text` x86-64 disassembly/patching:* Rejected because `/O2` interleaves and hoists `gs:[58h]` loads without `.reloc` metadata, risking silent corruption of embedded jump tables/constants (`[VERIFIED]`).
  - *Dynamic `FreeLibrary` on donor DLLs during `unload_module`:* Rejected in favor of process-pinned donors + monotonic `generation` re-initialization to eliminate OS loader TLS teardown races.
- **Invariants:** Zero `__readgsqword(0x58)` / `NtCurrentTeb` usage; zero `.text` rewriting; zero callbacks invoked under `ModuleLoader::mutex_`; malformed `.tls` images fail closed with `UnsupportedFeature`.
- **Unresolved Questions:** Scaling beyond `8` simultaneous static-TLS guest modules or `> 64 KiB` per-module `.tls` templates if required by future multi-DLL workloads (`[INFERRED]`, configurable at build time).

---

## ADR-033: Console Memory Pressure Profiles (`7.6 GB` Series S / `13.5 GB` Series X) & Fence-Gated `GpuResidencyManager`
- **Status:** Accepted (Milestone 7)
- **Context:** Real console workloads operate within strict title-accessible unified memory budgets (`~7.6 GB` decimal on Series S, `~13.5 GB` decimal on Series X) and oversubscribe resident GPU pools during scene transitions and streaming, requiring active residency eviction and paging without GPU use-after-evict faults.
- **Decision:**
  1. Define explicit `ConsoleMemoryProfile::SeriesS_7_6GB` (`7,600,000,000 B` = `7.078 GiB` title budget within `10 GiB` reference capacity) and `ConsoleMemoryProfile::SeriesX_13_5GB` (`13,500,000,000 B` = `12.573 GiB` title budget within `16 GiB` reference capacity) in `MemoryBudgetConfig`, preserving `ADR-011` `GB` (`10^9`) vs. `GiB` (`2^30`) precision.
  2. Upgrade `GpuMemoryManager` to allocate multi-heap placed `ID3D12Heap` slabs (`max_placed_heaps`) and introduce **`GpuResidencyManager` (Lock Level `0.71`)** tracking per-heap `ResidencyPriority` (`Low`, `Normal`, `High`, `CriticalPinned`), `last_touched_frame` LRU, and per-queue `last_queue_epoch[3]`.
  3. **Fence-Gated Eviction Invariant:** `trim_to_budget()` may invoke `ID3D12Device::Evict` **strictly** on non-`CriticalPinned` heaps unreferenced by the current frame whose `last_queue_epoch[q] <= completed_epoch(q)` across **all three** GPU queues (`Direct`, `Compute`, `Copy`). Required evicted heaps are paged back via `MakeResident` prior to command-list submission.
- **Rejected Alternatives:**
  - *Evicting D3D12 heaps without checking `Direct`/`Compute`/`Copy` completed fence epochs:* Rejected because evicting an in-flight heap causes immediate GPU page faults / `DXGI_ERROR_DEVICE_REMOVED` (`[VERIFIED]` D3D12 residency specification).
- **Invariants:** Zero eviction of in-flight or `CriticalPinned` heaps; separate telemetry accounting for `MakeResident` and `Evict` latency and byte counts.
- **Unresolved Questions:** Asynchronous `ID3D12Device3::EnqueueMakeResident` vs. worker-batched `MakeResident` trade-offs across GPU vendors (`[INFERRED]`).

---

## ADR-034: Thread-Affine Parallel Command Recording & GPU-Synchronized Mixed Direct/Async Compute
- **Status:** Accepted (Milestone 7)
- **Context:** Milestone 6 Section 5 proved empirically (`10,000` samples) that cold lazy `ID3D12CommandAllocator` creation caused `~707.5 µs` spikes and shared-pool mutex contention yielded `48.8 µs` 4T max latency vs. `7.1 µs` P99.9 (`20.4 µs` max) with pre-warmed thread-local contexts. Scaling to `2,048–4,096+` draws/resources alongside heavy Async Compute requires parallel recording and CPU-stall-free cross-queue sync.
- **Decision:**
  1. Add `CommandContextPool::prewarm_contexts()` and `submit_batch_and_recycle(std::span<CommandContextLease>, GpuQueueContext&, ...)` with sharded/thread-affine fast leasing so `N` worker threads validate/record command chunks in parallel and submit in deterministic chunk order via a single `ExecuteCommandLists(N, ...)` + fence `Signal`.
  2. Synchronize concurrent `ComputeQueue` simulation passes with `DirectQueue` culling/rendering exclusively via GPU-side `ID3D12CommandQueue::Wait(fence, epoch)` (`Direct < Compute < Copy` lock discipline) with **zero CPU blocking waits** between passes.
- **Rejected Alternatives:**
  - *Serial single-thread recording for multi-thousand-draw command streams:* Rejected as a CPU submission bottleneck (`[VERIFIED]`).
  - *CPU `wait_for_epoch` between Async Compute and Direct queues:* Rejected because it serializes CPU recording and introduces GPU bubbles.
- **Invariants:** Deterministic chunk submission order; zero premature allocator resets prior to completed multi-queue fence epochs.
- **Unresolved Questions:** Optimal draw-count threshold (`~512` vs `~1,024` draws) for auto-enabling multi-thread chunk splitting (`[INFERRED]`, measured in `pz_m7_benchmarks`).

---

## ADR-035: Asynchronous Compute/Graphics PSO Compilation Pressure & Fallback P99/P99.9 Protection
- **Status:** Accepted (Milestone 7)
- **Context:** Cold shader/PSO permutations arriving mid-gameplay cause multi-millisecond driver compilation stalls if compiled synchronously on the render thread.
- **Decision:** Extend `PipelineCache` (`ADR-028`) with `compile_compute_async()`, bounded compilation duration percentile tracking (`compile_p50_ns`, `compile_p95_ns`, `compile_p99_ns`, `compile_max_ns`), pending job gauges, and `fallback_substitutions` counters. During async compilation bursts (`64+` permutations), callers substitute a pre-warmed resident fallback PSO whenever `poll_async_compile()` returns `Pending`, promoting atomically on `Ready` without blocking the frame loop.
- **Rejected Alternatives:**
  - *Blocking the render thread until async PSO jobs finish before `Present()`:* Rejected because it defeats P99/P99.9 hitch prevention.
- **Invariants:** Zero lock held across `CreateGraphicsPipelineState` / `CreateComputePipelineState`; deterministic fallback rendering until `Ready`.
- **Unresolved Questions:** Priority scheduling between visible-object vs. prefetch async PSO jobs (`[INFERRED]`).

---

## ADR-036: Programmatic Compatibility Matrix & Non-Blocking Input/Audio Service Foundations (`pz_services`)
- **Status:** Accepted (Milestone 7)
- **Context:** Expanding beyond graphics-only microbenchmarks requires an auditable registry of supported vs. deterministically rejected runtime features and clean, non-blocking controller input and audio mixing subsystems per the Milestone 7–9 roadmap.
- **Decision:**
  1. Introduce `pz::core::CompatibilityMatrix` (`compatibility-gaps.md`) explicitly classifying all Execution, PE, Memory, Kernel, Storage, Graphics, and Service features — guaranteeing `UnsupportedFeature` rejection rather than silent approximation. `ADR-012`/`ADR-024` Class 7 coherency remains rejected and Production DXR remains deferred to Milestone 10 (`ADR-027`).
  2. Introduce `pz_services` (`Lock Level 5.60` leaf) containing `InputService` (4-port normalized `GamepadSnapshot` with `SyntheticScripted` and dynamically-probed `XInput1_4.dll` backends) and `AudioService` (`48 kHz` stereo `float32` 32-voice bounded lock-ordered mixer with `NullDeterministic` capture/headless mode and optional non-blocking host WASAPI shared-mode pull backend).
- **Rejected Alternatives:**
  - *Silent no-op stubs for unimplemented kernel/graphics APIs:* Rejected because silent stubs cause non-deterministic downstream corruption (`ADR-007`).
  - *Blocking guest or render threads on audio endpoint buffer drains:* Rejected because audio clock stalls would corrupt visual frame pacing.
- **Invariants:** Zero hot-path heap allocations in `InputService` or `AudioService`; clean headless execution when no controller or audio output device is present.
- **Unresolved Questions:** Spatial 7.1 / object-audio downmixing and hardware XMA2/Opus decoding in Milestones 8–9 (`[UNKNOWN]`).


---

## ADR-037: Clean-Room Guest Shader IR (`PZSH`), Reflection & Live In-Process DXIL Compilation (`dxil.dll` + `dxcompiler.dll`)
- **Status:** Accepted (Milestone 8 — Specified in [milestone-8-translation-compat-spec.md](milestone-8-translation-compat-spec.md))
- **Context:** Advancing beyond CMake-precompiled host shaders requires a runtime-validated shader intermediate representation, static reflection, root-signature/PSO reconstruction, and hardware-signed DXIL generation without proprietary console shader microcode or external subprocess overhead.
- **Decision:**
  1. Define a strongly typed, clean-room SSA/register **`GuestShaderIrModule` (`"PZSH"` binary envelope + `FNV-1a64` CRC)** supporting `Vertex`, `Pixel`, and `Compute` stages, typed semantic signatures, CBV/SRV/UAV/Sampler bindings, and ~35 validated arithmetic, comparison, sampling, buffer/atomic, discard, and barrier instructions. Unsupported stages (`Geometry`, `Hull`, `Domain`, `Mesh`, `Amplification`, `Raytracing`) and unsupported opcodes (`>= 0xFF00`) fail deterministically with `ErrorCategory::UnsupportedFeature` and emit a `CompatibilityDiagnostics` record.
  2. Implement `ShaderTranslator` (`Lock Level 0.46` cache, never held during compilation) lowering verified `GuestShaderIrModule`s to deterministic SM 6.0 HLSL and compiling in-process via dynamically loaded Windows SDK `dxil.dll` + `dxcompiler.dll` (`IDxcCompiler3`, `-WX -Ges -O3`), validating the resulting `"DXBC"` / `DXIL` container and caching by 128-bit IR hash.
  3. Implement `PipelineReconstructor` synthesizing canonical `RootSignatureDesc` and `GraphicsPipelineDesc` / `ComputePipelineDesc` from `ShaderReflectionInfo` + guest render state, failing closed on VS->PS signature or RTV mask mismatches.
- **Rejected Alternatives:**
  - *Fabricating undocumented console shader ISA binary formats:* Rejected per `ADR-007` clean-room and honesty rules.
  - *Spawning `dxc.exe` child processes per runtime shader translation:* Rejected due to multi-millisecond process-creation overhead when `dxil.dll` + `dxcompiler.dll` (`IDxcCompiler3`) are available in-process (`[VERIFIED]`).
- **Invariants:** Every translated shader passes structural IR verification + DXC `-WX -Ges` + DXIL container verification prior to D3D12 PSO creation; unsupported constructs never silently emit no-op instructions.
- **Unresolved Questions:** Direct LLVM bitcode / raw DXIL emission bypassing intermediate HLSL text if compilation throughput ever becomes a bottleneck (`[INFERRED]`, Milestone 9).

---

## ADR-038: Full Guest-Driven Multi-Pass Render State, Block-Compressed/Swizzled Formats, Strict PSO Policy & Differential D3D12 Validation
- **Status:** Accepted (Milestone 8)
- **Context:** Complex guest applications require Reversed-Z depth, front/back stencil masking, MRT G-buffers, independent blend equations, `BC1`–`BC7` block-compressed & channel-swizzled textures, typeless depth SRVs, and guest-recorded target binding/clears/copies. Furthermore, fallback PSOs used during async streaming must never masquerade as rendering correctness.
- **Decision:**
  1. Extend `GraphicsPipelineDesc` (hashing all fields into the 128-bit `PipelineCacheKey`) with full `CompareFunc` (including Reversed-Z `GreaterEqual`), front/back `StencilFaceDesc`, `RenderTargetBlendDesc[8]`, depth bias, and `front_counter_clockwise`. Introduce `PipelineFallbackPolicy` (`StrictExactOnly` vs. `DiagnosticLoadingFallback`): all correctness, differential, and first-frame gates enforce **`StrictExactOnly` (`fallback_substitutions == 0`)**.
  2. Extend `GuestCommandOpcode` (`17..24`) with `SetRenderTargets`, `ClearRenderTarget`, `ClearDepthStencil`, `SetBlendFactor`, `SetStencilRef`, `CopyBufferRegion`, `CopyTextureRegion`, and `AliasingBarrier`.
  3. Introduce `FormatCompatibility` (`BC1`/`BC3`/`BC4`/`BC5`/`BC6H`/`BC7`, sRGB, `RGBA16F`, `R10G10B10A2`, `R11G11B10F`, typeless depth `D32F`/`D24S8`, plus 4-channel `D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING` SRV swizzles), deterministically rejecting planar video or undocumented console-tiled layouts (`UnsupportedFeature` + diagnostic).
  4. Validate rendering accuracy via **`DifferentialRenderValidator`**, comparing Project Zero's full translated guest path (`Direct` and `Command IR`) pixel-by-pixel against an independent native D3D12 reference renderer (`<= 1 ULP` / `0` structural pixel mismatches).
- **Rejected Alternatives:**
  - *Counting frames rendered with a fallback PSO as passing correctness tests:* Explicitly prohibited.
- **Invariants:** `0` fallback substitutions under `StrictExactOnly`; `4x4` block alignment enforced on all BC texture footprints; differential render parity verified on RX 9070 XT hardware.
- **Unresolved Questions:** Hardware decompression (`BCPack` / `DirectStorage` GDeflate) remains `[UNKNOWN]` / out of scope for M8.

---

## ADR-039: PE32+ `.exe` + Cross-Module Guest `.dll` Linking, Opt-In Validated Ordinals & Unified `CompatibilityDiagnostics`
- **Status:** Accepted (Milestone 8)
- **Context:** Real guest software executes from a primary `.exe` importing companion guest `.dll`s (by name or explicit ordinal) and requires structured diagnostics whenever unsupported CPU instructions, imports, PE flags, shaders, or formats are encountered.
- **Decision:**
  1. Support PE32+ `.exe` (`!is_dll`) and `.dll` loading in `ModuleLoader`, cross-module guest export registration (`export_module_symbols_to_registry`), and dependency reference counting (`unload_module` returns `InvalidState` while dependent modules remain loaded), plus opt-in `ModuleLoadOptions::allow_ordinal_imports` resolving explicit ordinals via `HostImportRegistry::resolve_ordinal` while preserving 100% of M3 `PeParser` default expectations.
  2. Decode `EXCEPTION_ILLEGAL_INSTRUCTION` (`0xC000001D`) and `EXCEPTION_PRIV_INSTRUCTION` (`0xC0000096`) inside `seh_guard` / `ExecutionEngine`, capturing faulting RVA and instruction bytes into **`CompatibilityDiagnostics` (`Lock Level 5.80` leaf)** alongside shader, import, PE, format, command, and fallback diagnostic categories.
- **Rejected Alternatives:**
  - *Silently stubbing unresolved imports with dummy `ret 0` thunks:* Rejected because fake zero returns corrupt guest pointer/handle state and mask real compatibility gaps (`ADR-007`).
- **Invariants:** Dependent guest `.dll`s cannot be unmapped while importing `.exe`/`.dll` modules remain loaded; every deterministic rejection increments atomic category counters and logs a structured diagnostic record.
- **Unresolved Questions:** Dynamic runtime `GetProcAddress`-equivalent guest self-lookup across loaded guest modules (supported via exported host import helper).

---

## ADR-040: Sandboxed Quota-Enforced Transactional `SaveContainerService` & `SystemInfoService`
- **Status:** Accepted (Milestone 8)
- **Context:** Milestone 4's `SandboxedFileSystem` is strictly read-only for immutable title assets (`ADR-022`), whereas interactive applications require persistent, crash-safe read-write save storage isolated from the host filesystem.
- **Decision:** Introduce `SaveContainerService` (`Lock Level 5.60` leaf in `pz_services`) confined to a dedicated canonical `save_root` directory (post-open `GetFinalPathNameByHandleW` verified, rejecting `..`, symlinks/reparse points, UNC, and ADS `:`), enforcing per-container byte and blob-count quotas, and committing blobs via `<key>.tmp` + `"PZSV"` `FNV-1a64` CRC header + `FlushFileBuffers` + `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`. Pair with `SystemInfoService` exposing deterministic console profile, QPC clock, user UID, and UTF-8 locale queries.
- **Rejected Alternatives:**
  - *Allowing direct in-place overwrites of guest save files without CRC or atomic rename:* Rejected due to partial-write corruption on crash.
  - *Allowing guest writes inside the read-only asset `SandboxedFileSystem`:* Rejected to preserve immutable title package integrity.
- **Invariants:** Corrupted or truncated save blobs fail deterministically on read; read-only asset root and read-write save root remain strictly separated.
- **Unresolved Questions:** Encrypted cloud-sync container envelopes (`[UNKNOWN]`, Milestone 9+).

---

## ADR-041: Multi-Gigabyte Console Memory Validation & 5-Category Memory Telemetry (`Reserved / Committed / Resident / Mapped / ActivelyAccessed`)
- **Status:** Accepted (Milestone 8)
- **Context:** Milestone 7's endurance run validated high-frequency paging mechanics within a `~219 MiB` VRAM footprint, which is insufficient to prove console-scale memory behavior, suballocator fragmentation resistance, or multi-gigabyte streaming/eviction stability.
- **Decision:**
  1. Introduce multi-gigabyte hardware pressure workloads on the `31.19 GiB` RAM / `15,419 MiB` VRAM host: **Series S multi-GB tier (`~5.5–6.8 GiB` committed across D3D12 placed slabs + Guest physical RAM within the `7.6 GB` decimal title cap, `2.5–3.0 GiB` VRAM residency cap)** and **Series X multi-GB tier (`~9.0–10.5 GiB` committed within safe host OS margins toward the `13.5 GB` decimal cap, `4.0 GiB` VRAM residency cap)**.
  2. Report **`reserved_bytes`**, **`committed_bytes`**, **`resident_bytes`**, **`mapped_bytes`**, and **`actively_accessed_bytes`** (verified by CPU/GPU touch checksums) separately, alongside placed-heap external fragmentation metrics (`largest_free_contiguous_bytes`, `free_block_count`, `external_fragmentation_ratio`) under mixed `64 KiB`–`16 MiB` churn.
- **Rejected Alternatives:**
  - *Reserving multi-GB virtual ranges without committing, mapping, or actively touching pages/VRAM:* Rejected as synthetic accounting inflation (`ADR-007`).
  - *Silently shrinking memory footprints when residency caps tighten:* Prohibited; pressure must be resolved via genuine `GpuResidencyManager` `Evict`/`MakeResident` paging.
- **Invariants:** All 5 memory categories reported distinctly; `ADR-012`/`ADR-024` Class 7 coherency remains deterministically rejected.
- **Unresolved Questions:** Host swapfile thrash thresholds on `<= 16 GiB` RAM PCs (`[INFERRED]`).

---

## ADR-042: 6-Stage Progressive Guest Application Compatibility Gate & Retail Blocker Disclosure
- **Status:** Accepted (Milestone 8)
- **Context:** Preparing Project Zero for complex guest software requires validating the complete lifecycle of an untailored multi-module `.exe` + `.dll` guest application and explicitly separating clean-room compatibility milestones from future authorized retail testing requirements.
- **Decision:** Implement `GuestApplicationHarness` enforcing six ordered gates (`1. Executable Validation & Load` -> `2. Native Entry-Point Execution` -> `3. Import Resolution & Kernel/Service Init` -> `4. Guest-Driven Graphics/Shader-IR Init` -> `5. First Valid Rendered Frame [0 Fallbacks]` -> `6. Interactive Multi-Subsystem Loop`), exercised by `payload_m8_complex_app.exe` + `payload_m8_engine_lib.dll`, and publish an explicit engineering audit of all remaining blockers for future authorized retail testing in [retail-readiness-blockers.md](retail-readiness-blockers.md).
- **Rejected Alternatives:**
  - *Claiming retail Xbox game compatibility from clean-room synthetic `.exe` execution:* Strictly prohibited (`ADR-007`).
- **Invariants:** Every gate records pass/fail, duration, memory breakdown, and diagnostic counts; failure at Gate $N$ halts progression to Gate $N+1$ deterministically.
- **Unresolved Questions:** Authorized GDK/retail binary container & system-DLL ABI research boundaries (`[UNKNOWN]`, documented in `retail-readiness-blockers.md`).


---

## ADR-043: External Precompiled DXIL Ingestion (`IDxcValidator` + `PSV0`/`RDEF` Reflection) & Shader Model 6.6+ Bindless Resource Semantics
- **Status:** Accepted (Milestone 9 — Specified in [milestone-9-external-compat-spec.md](milestone-9-external-compat-spec.md))
- **Context:** External Windows/GDK applications supply precompiled DXIL containers (`vs_6_x`, `ps_6_x`, `cs_6_x`, often stripped of `RDEF` debug reflection) and rely on Shader Model 6.6+ direct descriptor heap indexing (`ResourceDescriptorHeap[]`, `SamplerDescriptorHeap[]`) and dynamic descriptor indexing (`NonUniformResourceIndex`).
- **Decision:**
  1. Introduce `ExternalDxilIngestor` (`Lock Level 0.46` cache) parsing documented `DXBC` containers, verifying structural/LLVM bitcode validity in-process via Windows SDK `dxil.dll` `IDxcValidator::Validate`, and extracting shader stage, SM `6.0`–`6.7` version, `PSV0` runtime flags (`UsesResourceDescriptorHeap`, `UsesSamplerDescriptorHeap`), `ISG1`/`OSG1` signatures, and `RDEF`/`ID3D12ShaderReflection` bindings (with full `PSV0`+`ISG1`+`OSG1` fallback when `-Qstrip_reflect` was used). Unsupported stages (`Geometry`, `Hull`, `Domain`, `Library`/`DXR`, `Mesh`, `Amplification`) fail deterministically (`UnsupportedFeature` + `CompatibilityDiagnostics`).
  2. Extend `RootSignatureDesc` with `cbv_srv_uav_heap_directly_indexed` (`0x400`), `sampler_heap_directly_indexed` (`0x800`), and volatile/unbounded descriptor table ranges, and expose generation/bounds-validated `DescriptorSystem::resolve_gpu_heap_index()` for safe SM 6.6 bindless root-constant indexing.
- **Rejected Alternatives:**
  - *Passing unvalidated external DXIL bytes directly to `Create*PipelineState`:* Rejected because malformed or unsupported-stage DXIL containers can trigger driver crashes rather than deterministic diagnostics (`ADR-007`).
- **Invariants:** Every external DXIL blob passes `IDxcValidator` prior to PSO creation; `PipelineFallbackPolicy::StrictExactOnly` (`0` fallbacks) remains mandatory across all compatibility and differential gates.
- **Unresolved Questions:** Console-proprietary shader binary formats / custom RDNA2 ISA microcode remain out of clean-room scope (`[UNKNOWN]`).

---

## ADR-044: Documented `64 KiB` Morton-Tiled Texture Detiling, Packed Format Conversion & Hardware D3D12 Reserved Tiled Resources
- **Status:** Accepted (Milestone 9)
- **Context:** Applications frequently store textures in `64 KiB` Morton (Z-order) tiled layouts or legacy 16-bit packed formats (`B5G6R5`, `B5G5R5A1`, `B4G4R4A4`) and bind virtual sparse `64 KiB` tiles onto persistent GPU heaps.
- **Decision:** Introduce `TiledTextureManager` supporting: (1) deterministic 2D Morton (`8×8` micro-tile within `64 KiB` standard tile) encoding and detiling to 256-byte row-pitch D3D12 linear upload footprints for `RGBA8`, `RGBA16F`, `BC1`, and `BC7`; (2) deterministic conversion of 16-bit packed formats to `RGBA8_UNORM`; and (3) capability-gated native D3D12 `CreateReservedResource` + queue-fenced `UpdateTileMappings` (`D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE`). Undocumented console-proprietary macro-tile modes (`ConsoleTiledUnsupported`) remain deterministically rejected with `CompatibilityDiagnostics`.
- **Rejected Alternatives:**
  - *Guessing undocumented vendor/console macro-tile equations:* Rejected per `ADR-007` clean-room discipline.
- **Invariants:** Tile mappings and detiled uploads obey multi-queue `RetirementManager` epochs; differential validation enforces `0` ULP on integer/lookup passes and documented `<= 1` ULP (`<= 1/255`) on float32 filtered/transcendental passes.
- **Unresolved Questions:** Hardware `DirectStorage` `GDeflate` GPU decompression (`[INFERRED]`, Milestone 10+).

---

## ADR-045: Eager W^X Delay-Load PE Imports, Bounded Forwarded Exports & Budgeted/Sandboxed Win32/UCRT Shim ABI
- **Status:** Accepted (Milestone 9)
- **Context:** Untailored external PE32+ executables and companion DLLs use `/DELAYLOAD` (`IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT`), forwarded DLL exports (`"DLL.Symbol"`), and standard documented Win32/UCRT imports (`KERNEL32.dll`, `KERNELBASE.dll`, `ucrtbase.dll`, `XInput1_4.dll`).
- **Decision:**
  1. Parse delay-load descriptors and export forwarder strings in `PeParser` (preserving M3 default `supported_for_execution` via `supported_with_extended_loader` + opt-in `ModuleLoadOptions::{allow_delay_imports, allow_forwarded_exports}`). Eagerly resolve and write delay-IAT slots during Phase 1 W^X staging (before sealing `.data`/`.rdata`) and resolve transitive export forwarders up to depth `8` (detecting cycles deterministically).
  2. Introduce `Win32ShimContext` (`Lock Level 1.80`) routing guest `HeapAlloc`/`VirtualAlloc`/`malloc` strictly into `GuestVaManager` + `PhysicalMemoryManager` (`MemoryBudgetTracker` charged), `CreateEventW`/`WaitForSingleObject`/`SRWLock`/`CriticalSection`/`Tls*` into `pz_kernel`/`GuestTlsManager`, `XInputGetState` into `InputService`, and `CreateFileW`/`ReadFile`/`WriteFile` strictly into `SandboxedFileSystem` (`assets\...`) and `SaveContainerService` (`saves\...`), rejecting any host path escape with `ERROR_ACCESS_DENIED` + `CompatibilityDiagnostics`.
- **Rejected Alternatives:**
  - *Forwarding guest `CreateFileW` or `VirtualAlloc` directly to raw unsandboxed host Win32 APIs:* Rejected because it bypasses guest path containment (`ADR-022`) and console memory budget accounting (`ADR-011`).
- **Invariants:** Zero writable IAT pages after W^X seal; zero unbudgeted host heap leaks; zero unsandboxed guest file access.
- **Unresolved Questions:** Undocumented Xbox-exclusive `kernelx.dll` / `xgameruntime.dll` monolithic vtables remain documented in `application-compatibility-readiness.md`.

---

## ADR-046: Multichannel (`5.1`/`7.1`) ITU-R BS.775 Downmixing, Clean-Room `IMA-ADPCM` Decoding & 3D Spatial Audio
- **Status:** Accepted (Milestone 9)
- **Context:** Roadmap Milestones 7–9 require multichannel surround, compressed audio decoding, and spatial audio foundations beyond M7's 2-channel PCM mixer.
- **Decision:** Extend `AudioService` (`Lock Level 5.60`) with `Mono`, `Stereo`, `Surround5_1` (`6ch`), and `Surround7_1` (`8ch`) voice pipelines, deterministic ITU-R BS.775 energy-preserving downmix matrices, clean-room `IMA-ADPCM` (`4:1` nibble block) decoding, and 3D `SpatialAudioListener`/`SpatialAudioEmitter` distance attenuation and multi-speaker panning, while deterministically rejecting proprietary `XMA2` hardware bitstreams (`UnsupportedFeature` + diagnostic).
- **Rejected Alternatives:**
  - *Bundling patent-encumbered or undocumented console hardware audio decoders:* Rejected per clean-room constraints.
- **Invariants:** Zero hot-path heap allocations during mixing; bounded `[-1.0f, +1.0f]` output clamping; `0` underruns on continuously fed voices.
- **Unresolved Questions:** Object-based HRTF / Dolby Atmos spatialization (`[UNKNOWN]`).

---

## ADR-047: Full-Budget Active Working-Set Memory Validation & Explicit Logical Residency vs. DXGI Overhead Accounting
- **Status:** Accepted (Milestone 9)
- **Context:** Validating console-scale memory behavior requires pushing **actively accessed** CPU+GPU working sets (not merely reserved or idle committed memory) close to the full Series S (`7.6 GB`) and Series X (`13.5 GB`) budgets and explaining any difference between runtime-tracked heap residency and OS/driver DXGI VRAM usage.
- **Decision:**
  1. Execute full-budget active CPU+GPU compute sweep workloads on the `31.19 GiB` RAM / `15.42 GiB` VRAM host approaching **Series S (`~6.95–7.03 GiB` / `7.46–7.55 GB` = `~98.5%` of `7.6 GB` cap)** and **Series X (`~12.00–12.25 GiB` / `12.88–13.15 GB` = `~96%–97.4%` of `13.5 GB` cap)** with multi-gigabyte `ActivelyAccessed` working sets verified by CPU and GPU compute checksums.
  2. Introduce `ResidencyOverheadBreakdown` reporting `logical_resident_placed_heap_bytes`, `non_placed_committed_gpu_bytes`, `actual_dxgi_local_usage_bytes`, `actual_dxgi_non_local_usage_bytes`, and `driver_and_metadata_overhead_bytes` separately.
- **Rejected Alternatives:**
  - *Counting untouched `VirtualAlloc` / `ID3D12Heap` allocations as active working set:* Prohibited (`ADR-007`, `ADR-041`).
- **Invariants:** Separate disclosure of logical residency vs. actual DXGI usage and fixed driver/WDDM metadata overhead; `0 B` leaked post-teardown.
- **Unresolved Questions:** Behavior on `8 GiB` VRAM PC GPUs where Series X (`13.5 GB`) requires heavy `NON_LOCAL` PCIe aperture spill (`[INFERRED]`).

---

## ADR-048: 8-Stage Untailored External Application Compatibility Gate & Readiness Disclosure
- **Status:** Accepted (Milestone 9)
- **Context:** Assessing whether Project Zero is ready for external software requires testing an untailored application compiled independently of Project Zero's internal headers and publishing an objective readiness assessment.
- **Decision:** Implement `ExternalAppCompatibilityHarness` measuring 8 ordered gates (`1. ExecutableLoading` -> `2. DependencyAndImportResolution` -> `3. EntryPointExecution` -> `4. SystemAndGraphicsInitialization` -> `5. ExternalShaderIngestion` -> `6. FirstValidRenderedFrame` -> `7. InteractiveApplicationLoop` -> `8. SustainedExecutionWithAudioInputStorage`) on `external_untailored_app.exe` + companion `/DELAYLOAD` & forwarder DLLs + standalone `.dxil` shaders, and publish [application-compatibility-readiness.md](application-compatibility-readiness.md) at milestone completion.
- **Rejected Alternatives:**
  - *Declaring blanket external or retail readiness from synthetic FPS or roadmap completion:* Strictly prohibited.
- **Invariants:** Zero `pz_*` header inclusions in `external_untailored_app`; `StrictExactOnly` (`0` fallbacks) enforced across Stages `5`–`8`.
- **Unresolved Questions:** Scope of Milestone 10 Production DXR, Mesh Shaders, and VRS (`ADR-027`).


---

## ADR-049: Production Hardware Raytracing (`RaytracingManager`, DXR 1.0 `DispatchRays` & DXR 1.1 Inline `RayQuery`)
- **Status:** Accepted (Milestone 10 — Closes `ADR-027` & Prevention Matrix #14; specified in [milestone-10-dxr-advanced-gpu-spec.md](milestone-10-dxr-advanced-gpu-spec.md))
- **Context:** Milestone 6 (`ADR-027`) deferred hardware raytracing until presentation, streaming, residency, shader translation, and SM 6.6 bindless foundations were locked. Production DXR requires strict acceleration-structure alignment, non-overlapping scratch lifetime management, fence-synchronized compaction readbacks, and validated Shader Binding Tables (`SBT`).
- **Decision:**
  1. Introduce `RaytracingManager` (`Lock Level 0.69`, never held during `CreateStateObject` or fence waits) probing `D3D12_FEATURE_D3D12_OPTIONS5::RaytracingTier` (`Tier_1_0` / `Tier_1_1`).
  2. Enforce `256 B` alignment and `D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE` on BLAS/TLAS buffers, allocate `256 B`-aligned non-aliasing UAV scratch slices retired strictly via `RetirementManager` after the build queue fence completes, and emit mandatory `UAV` barriers after every BLAS/TLAS build, `PERFORM_UPDATE` refit, and compaction copy.
  3. Implement **two-phase fence-gated BLAS compaction** (`EmitRaytracingAccelerationStructurePostbuildInfo` -> verified completed fence epoch -> `COPY_MODE_COMPACT` -> deferred source BLAS retirement) and **validated SBT construction** enforcing `64 B` table base alignment (`D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT`) and `32 B` record stride alignment (`D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT`). Support both DXR 1.0 `DispatchRays` (`lib_6_5`) and DXR 1.1 inline `RayQuery` (`cs_6_5`/`ps_6_5`).
- **Rejected Alternatives:**
  - *Reusing scratch buffers across back-to-back AS builds without UAV barriers or fence retirement:* Rejected due to silent BVH corruption and GPU TDRs (`[VERIFIED]` Prevention Matrix #14).
  - *Reading postbuild compaction size prior to completed GPU fence:* Rejected because CPU reads stale zero/garbage bytes from uncompleted `READBACK` memory.
- **Invariants:** Zero premature scratch or source-BLAS reclamation; `AlignmentViolation` returned deterministically on misaligned SBT bases/strides; separate telemetry for BLAS/TLAS/scratch/compaction bytes and build/trace latency.
- **Unresolved Questions:** Opacity Micromaps (`OMM`) and Shader Execution Reordering (`SER`) on future Shader Model 6.8+ SDKs (`[UNKNOWN]`, Post-M10).

---

## ADR-050: Mesh/Amplification Shaders (`DispatchMesh`), Variable Rate Shading, Capability-Gated Sampler Feedback & Native Enhanced Barriers
- **Status:** Accepted (Milestone 10)
- **Context:** Completing the original Milestone 10 graphics architecture requires Mesh/Amplification pipelines, Variable Rate Shading (`VRS`), Sampler Feedback, and D3D12 Enhanced Barriers (`ID3D12GraphicsCommandList7`, verified present in SDK `10.0.22621.0` and supported on RX 9070 XT).
- **Decision:**
  1. Introduce `AdvancedGraphicsManager` supporting stream-based `as_6_5`/`ms_6_5` PSO creation (`ID3D12Device2::CreatePipelineState`), `DispatchMesh`, Tier-1/Tier-2 VRS (`RSSetShadingRate` + `R8_UINT` `RSSetShadingRateImage`), and native `ID3D12GraphicsCommandList7::Barrier` (`Global`, `Texture`, `Buffer` barrier groups).
  2. Probe `SamplerFeedbackTier` honestly at runtime: execute native `ID3D12Device8::CreateSamplerFeedbackUnorderedAccessView` + `ResolveSubresourceRegion` when `Tier >= 0.9`, and deterministically return `ErrorCategory::UnsupportedFeature` + `CompatibilityDiagnostics` when `Tier == 0` (never silently disguising a software min-mip pass as hardware sampler feedback).
- **Rejected Alternatives:**
  - *Silently ignoring VRS/Mesh/SamplerFeedback calls on unsupported tiers:* Prohibited (`ADR-007`).
- **Invariants:** Capability-checked execution on every advanced command; bit-exact parity between Legacy and Enhanced Barrier transitions.
- **Unresolved Questions:** Work Graphs (`D3D12_WORK_GRAPHS_TIER`) in future SDKs (`[UNKNOWN]`, Post-M10).

---

## ADR-051: Integrated Multi-Subsystem DXR Flagship Validation & Justified Raytracing Differential Tolerances
- **Status:** Accepted (Milestone 10)
- **Context:** Validating advanced GPU features in isolation can miss cross-queue residency, scratch-retirement, or descriptor hazards that emerge only when rasterization, SM 6.6 bindless, `ExecuteIndirect`, Mesh Shaders, dynamic BLAS/TLAS DXR, Async Compute, multi-GB streaming, audio, input, and saves run concurrently.
- **Decision:** Build `pz_m10_flagship_runner` combining all M1–M10 subsystems simultaneously under multi-gigabyte active memory pressure, paired with `DifferentialRenderValidator::run_m10_dxr_and_advanced_suite` (`StrictExactOnly`, `0` fallbacks) requiring `0` ULP bit-exactness on inline `RayQuery` hard shadows, Mesh Shaders, VRS, and Enhanced Barriers, and documented `<= 1` ULP (`RGBA8_UNORM`) float32 intersection/barycentric tolerance on `DispatchRays` reflections (`0` structural mismatches).
- **Rejected Alternatives:**
  - *Allowing loose multi-percent image-average tolerances to mask missing barriers or SBT bugs:* Rejected.
- **Invariants:** `0` fallback PSOs; `0` unbounded BLAS/TLAS/scratch growth across thousands of dynamic rebuild/compaction cycles.
- **Unresolved Questions:** Denoiser temporal accumulation validation in future real-world titles (`[INFERRED]`, Post-M10).

---

## ADR-052: Zero-Modification Independent Windows D3D12 Binary Auditing & Execution Boundary
- **Status:** Accepted (Milestone 10)
- **Context:** Testing only Project Zero-authored binaries cannot reveal real-world compiler/linker/OS-import patterns emitted by external toolchains.
- **Decision:** Introduce `IndependentBinaryAuditor` performing: (1) read-only, zero-modification PE/import/LoadConfig/CFG auditing of legally installed Microsoft Windows/SDK binaries (`dxcapsviewer.exe` and `d3dconfig.exe`), recording exact unsupported GUI/COM/CRT imports in `CompatibilityDiagnostics`; and (2) unmodified execution inside `GuestVaManager` of a standalone standard Windows `<d3d12.h>`/`<dxgi1_6.h>` COM binary (`standalone_win32_d3d12_app.exe`, `0` `pz/` headers) via `d3d12.dll`/`dxgi.dll` `Win32ShimContext` bindings, while explicitly distinguishing Windows `d3d12.dll` COM execution from Xbox `kernelx.dll`/`d3d12_x.dll` compatibility.
- **Rejected Alternatives:**
  - *Patching external binaries or adding application-specific compatibility hacks:* Strictly prohibited.
- **Invariants:** Zero bytes modified in audited host binaries; complete structured diagnostic accounting.
- **Unresolved Questions:** Full `USER32`/`GDI32` desktop windowing shim vs. headless swapchain redirection for desktop D3D12 GUI tools (Post-M10).

---

## ADR-053: Completion of Original 10-Milestone Roadmap, LLVM `clang-tidy` Validation & Post-M10 Phase II Transition
- **Status:** Accepted (Milestone 10)
- **Context:** Milestone 10 concludes Project Zero's foundational architectural roadmap (`M1`–`M10`), requiring an honest readiness baseline, secondary LLVM frontend verification (given `clang-tidy.exe` is installed in VS 2022 `VC\Tools\Llvm\x64\bin` while `clang-cl.exe` is absent offline), and a concrete Phase II roadmap.
- **Decision:** Validate LLVM Clang C++23 AST compatibility via host `clang-tidy.exe` alongside full 4-config MSVC (`Debug`/`Release`/`RelWithDebInfo`/`ASan`) + GBV + Wave 2 multi-GB DXR endurance verification, and publish [post-m10-readiness-and-roadmap.md](post-m10-readiness-and-roadmap.md) defining **Phase II (`Milestones 11–14`)** focused on GDK/console DLL ABI shims, authorized unencrypted application boot bring-up, rendering/detiling accuracy, and multi-vendor hardware diversity.
- **Rejected Alternatives:**
  - *Equating M10 roadmap completion with commercial retail Xbox compatibility:* Explicitly prohibited (`ADR-007`).
- **Invariants:** `ADR-012`/`ADR-024` Class 7 coherency remains deterministically rejected; encrypted `XVC`/`MSIXVC` containers remain out of scope.
- **Unresolved Questions:** Tracked in Phase II (`Milestones 11–14`) of [post-m10-readiness-and-roadmap.md](post-m10-readiness-and-roadmap.md).

---

## ADR-054: Subsystem 12 — Modular ABI Providers, Three-Way Import Disposition & Import Ledger
- **Status:** Accepted (Milestone 11-A; specified in [milestone-11-guest-process-runtime-spec.md](milestone-11-guest-process-runtime-spec.md))
- **Context:** A stock MSVC `/MD` C++ D3D12 application imports ~140 symbols from 14 DLLs; the monolithic `Win32ShimContext` (`ADR-045`) resolves fewer than 15 and registers every symbol by hand. Phase II needs hundreds of entry points across independent ABI families (process, C/C++ runtime, windowing, DXGI, later GDK), each with its own state and owner.
- **Decision:** Introduce `pz::abi` (libraries `pz_abi`, `pz_abi_desktop`) as a twelfth subsystem layered above `pz_exec`/`pz_kernel`/`pz_services`. Each provider classifies every import as exactly one of `Interposed`, `HostForwarded` (bound to a Microsoft runtime DLL installed on the host, named in a fixed module allow-list and permitted by a per-DLL policy table, loaded from the system directory only) or `Rejected` (diagnostic, no binding). Unknown symbols default to `Rejected`. `HostImportRegistry` gains a module-level resolver hook, and every resolution is recorded in an `ImportLedger`. `Win32ShimContext` remains the single owner of the budgeted heap, sandboxed file handles and guest TLS.
- **Rejected Alternatives:**
  - *Forward-by-default for whole host DLLs:* Rejected; a path-taking or process-lifetime function would silently bypass `ADR-022` containment and `ADR-011` accounting.
  - *Growing `win32_shim_abi.cpp` further:* Rejected; one translation unit cannot be owned by several engineers or carry per-family state.
- **Invariants:** No binding without a ledger entry; one disposition per symbol; no guest-supplied DLL can satisfy a `HostForwarded` import; M9/M10 shim behaviour unchanged.
- **Unresolved Questions:** Lazy rejection (binding unsupported imports to per-symbol trap thunks that fail only when called) is deferred until real application evidence shows it is needed.

---

## ADR-055: Guest Process Model — Dedicated Main Thread, Per-Guest Runtime State & Non-Returning Exit
- **Status:** Accepted (Milestone 11-A)
- **Context:** Through M10 the embedder called exported guest functions on its own thread and `ExitProcess` returned to the caller. A real application runs CRT startup from its PE entry point, owns process-global runtime state (arguments, environment, atexit tables, handlers), and terminates through calls that never return.
- **Decision:** `pz::abi::GuestProcess` runs the guest entry point on a dedicated guest thread, exposes the guest EXE as the process module (`GetModuleHandleW(nullptr)`), presents a virtual guest package root mapped onto `SandboxedFileSystem`, and holds all process-global runtime state per guest. Process and thread exit calls end the calling guest thread through an explicit `[[noreturn]]` exit path that performs normal manager bookkeeping without unwinding guest frames; other threads are cancelled cooperatively and reported as stranded if they do not stop.
- **Rejected Alternatives:**
  - *Unwinding the guest stack with a private SEH exception on exit:* Rejected; it runs guest destructors and `__finally` blocks that real process termination does not run, and guest `__except` filters can swallow it.
  - *Sharing the host process's CRT atexit table and startup state:* Rejected; guest `exit` would run host teardown and terminate the host, and `_register_thread_local_exe_atexit_callback` terminates on a second registration.
- **Invariants:** No guest exit path returns to guest code or terminates the host; no `TerminateThread`; a second guest process in the same host process starts with clean state.
- **Unresolved Questions:** Multiple simultaneous guest processes in one host process (`[UNKNOWN]`, not required for console applications).

---

## ADR-056: Host-Forwarded Microsoft C/C++ Runtime With Interposed Heap, Lifetime, Thread, Path and Throw Families
- **Status:** Accepted (Milestone 11-A)
- **Context:** Applications link `ucrtbase`, `VCRUNTIME140(_1)` and `MSVCP140` dynamically. Guest code is native x86-64 running in a Windows process that already has these Microsoft runtime DLLs available.
- **Decision:** Bind guest runtime imports to the host's installed runtime DLLs under `ADR-054` policy tables, interposing: the heap family (budgeted guest heap; `free`/`realloc`/`_msize` dispatch on block ownership so host-allocated blocks returned by forwarded functions are released correctly); process startup/exit and handler state (`ADR-055`); thread creation and exit (guest threads); every path-taking stdio, file-system and environment entry point (sandboxed, read-only in M11-A); child-process creation (rejected); and `_CxxThrowException`, re-implemented from its documented exception-record contract so the throw carries the guest module's image base, which the OS image lookup cannot supply for guest-loaded modules.
- **Rejected Alternatives:**
  - *Loading app-local runtime DLLs as guest modules:* Rejected for M11-A; `ucrtbase.dll` alone imports hundreds of OS entry points that would each need a shim before any application code runs.
  - *Clean-room reimplementation of the C/C++ runtime:* Rejected; years of work with no compatibility benefit over the vendor's own binaries.
- **Invariants:** Guest `malloc`/`new` allocations are budgeted; no guest path reaches a host file API unsandboxed; no host CRT global state is written on behalf of a guest.
- **Unresolved Questions:** Allocations made internally by forwarded runtime code use the host heap and are not charged to the guest budget (to be measured and disclosed); `std::exception_ptr` transport for guest-thrown exceptions; debug-runtime (`/MDd`) guests.

---

## ADR-057: Window Provider — Real Hidden Host Windows With Faithful Paint Semantics
- **Status:** Accepted (Milestone 11-A; closes the `ADR-052` unresolved question)
- **Context:** DXGI swapchains require a real `HWND`, and applications commonly render from `WM_PAINT`, which a hidden window never receives.
- **Decision:** Guest windows are real host top-level windows tracked per guest process. In the default `Headless` mode they are never shown or focused, and the provider synthesizes `WM_PAINT` for windows the guest has shown and not validated, matching visible-window behaviour. `Visible` mode is opt-in. Windows and classes are destroyed at guest exit.
- **Rejected Alternatives:**
  - *A fully virtual window system with fake handles:* Rejected; DXGI rejects handles that are not real windows.
  - *Always showing guest windows on the desktop:* Rejected; tests and unattended runs must not disturb the user's desktop or depend on focus and occlusion.
- **Invariants:** Bounded window and class counts; no window outlives its guest process; message retrieval is cancellable.
- **Unresolved Questions:** Dialogs, menus, raw input and DPI awareness contexts (`[UNKNOWN]`, driven by application evidence).

---

## ADR-058: DXGI Factory/Swapchain Proxies, Presentation-Boundary Frame Capture & Sandboxed `D3DCompileFromFile`
- **Status:** Accepted (Milestone 11-A)
- **Context:** `ADR-052` hands host D3D12/DXGI COM objects straight to the guest, so the runtime cannot observe presentation or prove that a frame was rendered, and `D3DCompileFromFile` would read host paths directly.
- **Decision:** Proxy only the DXGI factory and swapchain. The swapchain proxy restricts targets to provider-owned windows, refuses exclusive fullscreen in headless mode, and copies selected back buffers to a readback buffer immediately before `Present`, on the application's own queue, without changing any result the application can observe. `D3DCompileFromFile` and its include handler read through `SandboxedFileSystem`; in-memory compiler entry points are forwarded. The embedder can enable the D3D12 debug layer and read the device's info queue.
- **Rejected Alternatives:**
  - *Patching host vtables or hooking `Present`:* Rejected; modifies host DLL memory (`ADR-014` spirit) and is fragile across OS updates.
  - *Proxying the whole D3D12 device and command-list surface:* Rejected for M11-A; hundreds of methods with no evidence yet that interception is needed for Windows D3D12 applications.
- **Invariants:** Capture is invisible to the application (HRESULTs, back-buffer index sequence, reference counts); proxies and capture resources are released with the guest process.
- **Unresolved Questions:** Composition swapchains, HDR colour spaces and variable refresh (`[UNKNOWN]`, Milestone 13).

---

## ADR-059: Progressive Application Gates G1–G10, Evidence Rules & Phase II Ordering
- **Status:** Accepted (Milestone 11-A; supersedes the stage lists of `ADR-042`/`ADR-048` for new work)
- **Context:** Phase II is judged by real application compatibility. Earlier gates were defined per harness and exercised only Project Zero-authored payloads.
- **Decision:** Adopt ten gates — G1 authorized executable validation, G2 module loading and dependency resolution, G3 entry-point execution and TLS, G4 system-service initialization, G5 graphics initialization, G6 shader and pipeline compatibility, G7 first valid rendered frame, G8 interactive rendering with input and audio, G9 sustained execution under memory pressure and streaming, G10 real-world correctness and performance characterization — each with a pass criterion, machine-readable evidence and structured failure diagnostics (`AppCompatGate`, `pz_app_gate_runner`). G1 requires an authorization manifest whose digest matches the image. Claims about external software may cite only external inputs. Phase II order: M11-A (process runtime, gates G1–G7 on unmodified Windows D3D12 applications), M11-B (public GDK user-mode runtime, G8), M11-C (static-TLS scaling), then M12 console-specific ABI work, which requires authorized unencrypted console builds from their rights holder and public information only.
- **Rejected Alternatives:**
  - *Starting with console system DLL ABIs:* Rejected; no console application can reach its first system call before the C/C++ runtime, process model and window exist, and no authorized console input is available yet.
  - *Passing gates on in-tree conformance guests:* Rejected as evidence about external software.
- **Invariants:** No gate passes on mocked or placeholder behaviour; later gates are `NotReached` after a failure.
- **Unresolved Questions:** Source of authorized console builds; reference images for external applications that cannot be captured natively.

---

## ADR-060: Static TLS Templates Inside Merged Sections (Supersedes Clause 2 of `ADR-032`)
- **Status:** Accepted (Milestone 11-A, 2026-12-05). Supersedes only the "dedicated `.tls` section" condition of `ADR-032` clause 2; the donor bank, the `64 KiB` and `64 B` limits, the callback rules and the ban on TEB access are unchanged.
- **Context:** `ADR-032` accepts PE32+ static TLS only when `StartAddressOfRawData` is the exact start of a dedicated non-executable section named `.tls`, on the stated ground that `SECREL` offsets are measured from the start of that section. Measured on the reference toolchain (`cl` 19.42.34436, `link` 14.42.34436, `/MD /O2`, default options):
  - The linker places the `.tls`, `.tls$` and `.tls$ZZZ` contributions **inside `.rdata`**. No section named `.tls` exists. For the probe, `.rdata` starts at RVA `0x2000` and the TLS directory reports `StartAddressOfRawData = 0x2770`, `EndAddressOfRawData = 0x27F8`.
  - Generated code addresses thread-local data **relative to `StartAddressOfRawData`**, not to the section start: `g_tls_counter` at RVA `0x2780` is accessed at block offset `0x10`, and the C++ runtime's `_Init_thread_epoch` at RVA `0x27F4` at offset `0x84`. This is the same block layout the Windows loader produces (it copies `[Start, End)` to offset 0).
  - A program with no `thread_local` of its own still has a TLS directory as soon as it uses one function-local static with a non-trivial constructor (thread-safe static initialization uses `_Init_thread_epoch`).
  The dedicated-section rule therefore rejects ordinary C++ executables built with the current stock toolchain, which is the input class Phase II exists to run. The Milestone 11-A conformance guests load only because they avoid `thread_local` and function-local statics.
- **Decision:**
  1. A static-TLS image is well formed when `[StartAddressOfRawData, EndAddressOfRawData)` lies entirely inside **one** section of the image that is not executable, at any offset and under any section name, with `End >= Start`; every other `ADR-032` condition still applies (`total <= 64 KiB`, alignment `<= 64 B`, `AddressOfIndex` in a writable data section, callbacks in executable sections, callback array terminated inside the image).
  2. The per-thread block is laid out exactly as on Windows: template bytes at offset 0, then `SizeOfZeroFill` zero bytes. In addition, **every byte of the donor slot beyond the module's block is zeroed** when a thread's block is initialized, so an image whose code addresses storage outside its own declared block cannot observe data left by an earlier module in the same slot.
  3. Images that fail condition 1 or any retained condition remain `DeterministicallyRejected` with `UnsupportedFeature` (template spanning two sections, template in an executable section, range outside the image, `End < Start`, oversize, over-aligned, index not writable, callback outside executable sections).
- **Consequence for existing tests (stated, not hidden):** the Milestone 4 payload `payload_tls_static_rejected.dll` has its 8-byte template in the middle of `.rdata` and was rejected under the old rule. Under this rule it is structurally well formed and loads. The expectations of its rejection in two existing tests change to expect acceptance - five expectations in all: in `tests/kernel/thread_tls_timeline_tests.cpp` the parser's `supported_for_execution` and the load result, in `tests/m7/m7_static_tls_and_compat_tests.cpp` the parser's `well_formed_for_static_tls` and `supported_for_execution` and the load result; rejection coverage is kept and widened by one new negative test per condition in item 3. That payload's own code addresses offset `0x100` of a 24-byte block — a defect of the payload that a loader cannot detect from a linked image; item 2 makes that access read zeros inside the donor slot.
- **Rejected Alternatives:**
  - *Keep the rule and require applications to be relinked with a separate `.tls` section:* Rejected; Phase II runs unmodified applications.
  - *Accept merged templates only when the section is named `.rdata`:* Rejected; the name carries no information the range check does not.
  - *Reconstruct `SECREL` targets to validate each access:* Rejected; a linked image has no relocation records for them (`ADR-032`, finding 2).
- **Invariants:** No TEB or `gs` access by the runtime; the donor bank stays the only static-TLS mechanism; a rejected image is never partially loaded.
- **Unresolved Questions:** More than eight simultaneously loaded static-TLS modules and blocks above `64 KiB` remain Milestone 11-C work.

---

## ADR-061: Guest-Owned C Runtime I/O Objects, Heap Provenance and Exit-Phase Semantics (Tightens `ADR-055`/`ADR-056`)
- **Status:** Accepted (Milestone 11-A, 2026-12-05). Issued in response to independent verification wave 1 of the Milestone 11-A runtime (findings F1–F11, reproduced with stock `/MD` probes).
- **Context:** `ADR-056` forwards "pure" C runtime functions to the host's Microsoft runtime and interposes the rest. A release host is itself linked `/MD`, so guest and host share **one** `ucrtbase` instance: its `FILE` table, descriptor table, standard streams and signal table are process-global. Verification showed the forwarded set was not pure in that sense:
  - `setvbuf(stdout, guest_buffer)` leaves the host's own `stdout` pointing into the guest image; after teardown the host crashes (`0xC0000005`).
  - `_setmode` on descriptor 1 changes the host's `stdout` mode; the host's next narrow `printf` fast-fails.
  - `_open_osfhandle` accepts any kernel handle value, so a guest could wrap and write a private file the embedding process had open; `_close` closes host descriptors.
  - `free` of a pointer the guest heap does not own is passed to the host heap.
  - A fault inside an `atexit` handler was reported as a clean exit; threads were cancelled before `atexit` handlers finished, deadlocking guest cleanup; thread stack sizes were ignored.
- **Decision:**
  1. **Definition of forwardable.** A runtime function is `HostForwarded` only if every piece of runtime state it reads or writes is either (a) per-thread, (b) reached solely through an object the guest owns and passed in, or (c) immutable. Anything that names a process-global runtime object — a standard stream, a descriptor number, the signal table, the global locale, the process environment, the invalid-parameter or termination handlers — is `Interposed` or `Rejected`.
  2. **Guest-owned standard streams.** `__acrt_iob_func` returns three `FILE` objects that belong to the guest process: opened by the runtime on duplicated standard handles, flushed and closed at teardown **before** the guest image is unmapped. Every runtime function that refers to a standard stream implicitly (`puts`, `putchar`, `getchar`, `perror`, `_putws`, `gets_s` and their wide and locked variants, plus any other found by audit) is interposed to use them. The host's own standard streams are never passed to or modified by a guest.
  3. **Guest descriptor table.** Every function that takes or returns a low-level descriptor is interposed against a per-guest table. Descriptors 0–2 map to the guest's standard streams. A descriptor not in the table fails with `EBADF`. `_open_osfhandle` admits only handles the runtime issued to this guest; `_get_osfhandle` returns only such handles. All guest descriptors are closed at teardown.
  4. **Heap provenance.** A pointer passed to `free`, `realloc`, `_msize`, `_expand` or the aligned family is acted on only if it is a live guest heap block or a block a forwarded runtime function is known to have allocated for the guest (tracked). Anything else is guest heap corruption: the guest is terminated with `STATUS_HEAP_CORRUPTION`, as natively; the host heap is not called with it.
  5. **Exit phase.** Guest threads are not cancelled until `atexit` handlers, static destructors and `thread_local` destructors of the exiting thread have finished. A fault during the exit phase replaces the recorded exit status with that fault. The exit event is signalled on every terminal path.
  6. **Thread stacks.** The main guest thread reserves `SizeOfStackReserve` of the image; `CreateThread`/`_beginthreadex` honour the caller's size with Windows semantics.
- **Rejected Alternatives:**
  - *Link the host statically so it has a private runtime:* Removes the host crash but not the handle reach-through, leaves state shared between successive guests, and changes the build of every Milestone 1–10 target.
  - *Give each guest a private copy of the runtime DLLs loaded through the project's own module loader:* The cleanest isolation, since all runtime-global state becomes guest-private at once. Deferred, not rejected: it moves the sandbox boundary to the Win32 layer and needs several hundred KERNEL32 imports of those DLLs classified first. Revisit in Milestone 11-B if audits keep finding shared state.
- **Invariants:** No guest pointer is ever stored in host runtime state that outlives the guest image. No guest can name a host descriptor or kernel handle it was not issued. A guest that crashes natively is never reported as having exited normally.
- **Unresolved Questions:** Whether forwarded C++ standard library locale and facet registration retains guest objects past teardown (hypothesis from verification, not yet tested).

## ADR-062: Guest-Private Instance of the Microsoft C/C++ Runtime (Replaces the Forwarding Rule of `ADR-056`; Keeps the Invariants of `ADR-061`)
- **Status:** Accepted (2026-12-05, on prototype evidence). Implemented as the **only** runtime mode on 2026-12-06: the forwarding path of `ADR-056` and the `pz_crt` provider are removed (item 8), and there is no mode switch. Whether the acceptance criteria of item 9 hold is judged by independent verification at that state and recorded in `docs/verification/milestone-11a-verification.md`; Milestone 11-A is not verified until that document says so.
- **Context:** Independent verification wave 2 found that the `ADR-061` rules do not close the class they address. A release host is linked `/MD`, so a guest that forwards any runtime function shares one `ucrtbase`/`msvcp140` instance with the embedding process, including that instance's **internal locks and lists**, which no forwarding rule can name:
  - A guest thread that faults or exits while it holds a stream lock, a locale lock or `_Lockit` leaves the lock held; the host then blocks forever in its own next runtime call or in teardown (W2A-1, five reproducers).
  - `_Cnd_register_at_thread_exit` stores guest pointers in a list of the shared `msvcp140` (W2A-2).
  - An invalid-parameter condition inside a forwarded function runs the host's handler or fast-fails the host; the guest's handler never runs (W2A-4).
  - `_Cnd_wait`/`_Mtx_lock` of the shared `msvcp140` are not cancellation points, so guest threads are stranded at exit (W2A-5).
  - `std::wcout` and `std::async` cannot be offered at all and are `Rejected` at load (W2A-11); `std::async` is common in real applications.
  Each of these could be patched, but every forwarded function with internal state is a further instance. `ADR-061` already named the structural alternative and deferred it.
- **Evidence (prototype, base `be6fb95`, `msvc-release` only, verifier probes run native / shared / private):** the runtime closure (nine DLLs, 804 static imports, none unresolved) loads, binds and initializes through the project loader. In private mode the four measured W2A-1 reproducers end with the native exit code and the host continues (shared mode: host hangs until killed); the three W2A-5 reproducers end with native codes, no stranded thread, in about 250 ms (shared: one stranded thread, about 4.2 s); `wcout` and three `std::async` reproducers produce output identical to native (shared: rejected at load); stock conformance guests keep their native exit codes. **Not yet measured:** the fifth W2A-1 reproducer, W2A-2, W2A-4, 27 of 80 verifier cases, a second guest after each case, repeated create/run/destroy cycles, any preset other than release, and the existing test suite in private mode. Known failures of the prototype: guest heap corruption reached the host heap and killed the host (a fix exists, not re-measured); `abort`/`terminate` report 3 instead of `0xC0000409`; `concrt140` `parallel_for` faults.
- **Decision:**
  1. **Runtime closure as guest modules.** `ucrtbase`, `vcruntime140`, `vcruntime140_1`, the `msvcp140` family and `concrt140` are loaded for each guest process by the project's `ModuleLoader`, as guest modules, from the application's own directory first and otherwise from the host system directory. The bytes are read at run time from the user's installation. They are never added to the repository, never redistributed, and never modified beyond the relocation and import binding the loader performs for any guest module.
  2. **Binding.** The guest executable's imports that name a runtime DLL or an `api-ms-win-crt-*` set bind to the private modules. No runtime function is forwarded to the host's runtime instance. *(One exception, added 2026-12-06: the executable's own imports of `_initterm` and `_initterm_e` are bound to two counting loops of the project that call the entries of the executable's initializer tables in order, with the documented semantics and no runtime state. They exist only to produce the initializer counts that gate `G3` requires as evidence, are recorded in the `ImportLedger` under the provider `pz_gate_g3_instrumentation` with that reason, and do not apply to imports of the same functions by the private runtime modules.)*
  3. **One import policy.** The private modules' own Win32 imports go through the same three-way disposition as any guest import (`ADR-054`): `Interposed`, `HostForwarded` or `Rejected`, each recorded in the `ImportLedger` with the importing module. There is no blanket forwarding for runtime modules; an import without a disposition fails the load with a diagnostic that names it.
  4. **Process-global state reached through Win32 is guest-owned.** The process heap handle names a per-guest heap; standard handles are guest-owned duplicates; module identity (`GetModuleHandle*`, `GetModuleFileName*`, `LoadLibrary*`, `GetProcAddress`) is answered from the guest's module list; console control handlers, the error mode and the current directory are per-guest; file-system writes outside what the package rules allow are refused explicitly and recorded.
  5. **Module lifecycle follows the guest thread rules of `ADR-055`.** `DLL_PROCESS_ATTACH` runs in dependency order on the guest main thread before the executable's TLS callbacks and entry point; `DLL_THREAD_ATTACH`/`DETACH` run on guest threads; `DLL_PROCESS_DETACH` runs on the exit owner. No module entry point runs after a fatal end, and none runs while threads are quarantined (`ADR-061` exit phases as tightened in Milestone 11-A).
  6. **Fast-fail.** A fast-fail interrupt cannot be intercepted inside a process. Guest modules are told that fast-fail is unavailable, so the runtime takes its documented fallback (report the fault, then terminate), which arrives at providers. The guest then ends with the status the fast-fail would have produced natively (`0xC0000409`), and the original condition is recorded.
  7. **Blocking lock acquisitions are cancellation points.** Critical sections, slim reader/writer locks and condition variables acquired by guest modules can be abandoned when the guest process exits, so no guest thread is stranded behind a lock another guest thread held when it ended.
  8. **No silent fallback.** If the runtime closure cannot be found or loaded, the guest load fails with a diagnostic. The forwarding path of `ADR-056` is removed once item 9 holds; it is not kept as an automatic alternative. *(Removed 2026-12-06 together with the test-only mode switch, ahead of the verifiers' final pass, which judges the state without it.)*
  9. **Acceptance criteria before private mode becomes the default.** (a) The existing suite passes in private mode on all four presets, with no test weakened. (b) Every verifier reproducer for W2A-1, W2A-2, W2A-4, W2A-5 and W2A-11 ends with the native status, the host continues, and a second guest then runs to completion in the same host process. (c) The full verifier matrix is recorded native / shared / private with every difference from native explained. (d) The endurance criteria hold over 1000 create/run/destroy cycles for the console and the windowed guest. (e) The import ledger of the runtime closure contains no undisposed import.
- **Rejected Alternatives:**
  - *Per-symptom containment (tracked stream and locale locks, a guest-owned at-thread-exit list, a per-thread invalid-parameter trampoline, a cancellable `_Cnd_wait`):* closes the reproducers found so far, not the class; each further forwarded function with internal state is a new host hang. Kept only as the fallback if item 9 cannot be met.
  - *Statically linked host runtime:* rejected in `ADR-061` for reasons that still hold; successive guests would also still share one instance.
  - *Guest in a separate operating-system process:* the only complete containment (it also covers fast-fail compiled into guest code and heap metadata overruns). Deferred, not rejected: the window provider and the DXGI bridge are in-process designs, and moving them is a milestone of its own. The gate runner may isolate a run in a child process of itself as a tool-level measure without changing the runtime.
- **Invariants:** No guest reaches a lock, list, table or handler of the host's runtime instance. The host never calls into a guest runtime module while a guest thread may hold one of its locks, except through a cancellable acquisition. Runtime DLL bytes are never stored in or shipped with the project. A guest that the private runtime cannot serve fails at load with a named cause. *(Clarified 2026-12-05 after verification wave 3, finding V3B-4: this covers the static import closure. A module or function a guest module asks for at run time (`LoadLibrary`, `GetProcAddress`) that is not served fails that call as it would for a missing module, and the refusal record names the module, the caller and the reason. Measured cases: ICU for `std::chrono::tzdb`, and `combase.dll` for the Concurrency Runtime scheduler of `concrt140` - `concrt140` calls `RoInitialize` on its scheduler threads, which would create process-wide COM apartment state in the host, so the scheduler is an explicit unsupported feature of this milestone.)*
- **Consequences:** Most of the `pz_crt` provider (the forwarding policy, guest-owned streams and descriptor table) becomes redundant because the guest's own runtime owns those objects; it was retired on 2026-12-06, and its tests were re-based on native comparison rather than deleted (the four tests whose subject was the deleted forwarding table itself were removed; the import-ledger inventory tests and the runtime conformance matrix cover the guest-visible property). The set of `KERNEL32` functions the project must serve grows (about 50 imports of the closure had no disposition in the prototype). Guests gain `std::wcout`, `std::async` and the thread pool work API.
- **Known Limits (to be stated wherever gate evidence is published):** in-process containment holds for non-adversarial guests only. Specifically:
  - A fast-fail instruction compiled directly into guest code, and a guest write that overruns operating-system heap metadata or overwrites host memory, can end the host process.
  - **Exception dispatch (ruled 2026-12-06 on the verifier's measurements, findings V3A-18 and V3A-19):** in-process hosting does not contain a guest whose exception dispatch on its own thread cannot reach the host's anchor frame or recurses to stack exhaustion (faulting filters or handlers, a stack overflow during dispatch, a corrupt stack or unwind data). The host process ends with the guest. Three measured cases need no memory function at all (an `__except` filter that always faults, a stack overflow whose filter recurses, `RtlRestoreContext` onto a misaligned stack); a native process dies in every one of them. Refusing further memory protections would close none of them and was rejected. A test group pins the limit exactly (the child host ends with `0xC0000005`, and a fresh host process then runs a guest), so any later change trips it.
  - A guest thread that never reaches a cancellation point (it spins in guest code) is stranded when the guest ends; the host is then quarantined and refuses further guests.
  - Host graphics objects of a windowed guest that ends abnormally are reported, not released.
  - **Remedy for all of the above:** hosting the guest in a separate operating-system process (see Rejected Alternatives; a design decision for a later milestone). A first-chance backstop on guest threads was sketched as a partial measure and is recorded as a candidate for the same decision; it is not built.
- **Unresolved Questions:** The cause of the `concrt140` `parallel_for` fault. Whether control-flow guard metadata of the private modules must be honoured. Whether the guest heap should be a project-owned allocator so that overruns cannot reach operating-system heap metadata. How thread pool work items map to guest threads without one thread per item. Whether guests move to a separate host process (and what the window provider and the DXGI bridge then become), or whether a first-chance exception backstop on guest threads is worth its cost as an in-process partial measure.
- **Rules fixed during verification (2026-12-05 to 2026-12-06; details in section 9.8 of the Milestone 11 specification and in the compatibility matrix):**
  - *Host time limit.* Once the host ends a guest (exit cause `Timeout`) every guest thread is cancelled, the thread that had claimed the exit included; no FLS callback, TLS detach callback or module entry point is started afterwards.
  - *The host's end never depends on the guest.* The host's own end of a guest must not wait without bound on anything a guest thread can hold or keep busy.
  - *Thread suspension.* A guest's `SuspendThread` leaves another guest thread suspended only where that thread holds nothing of the host's (in guest code, or inside a marked blocking wait of the runtime); every thread the guest suspended is resumed before the host ends the guest.
  - *Memory.* Executable protections are refused (no dynamic code); image code is immutable; heap pages stay `PAGE_READWRITE`; on a guest thread's stack only read-write and guard protections of the guest's own part are served; pages that hold unwind data never lose read access; the virtual-memory limit counts reserved address space in allocation granules.
  - *Devices and paths.* Of the DOS devices only `NUL` is opened; the others are refused.
  - *Fast-fail.* `PF_FASTFAIL_AVAILABLE` answers 0; the runtime's fallback and a hand-written copy of that fallback sequence end the guest with `0xC0000409` and a diagnostic.
  - *Unsupported at run time, refused with a record:* the Concurrency Runtime scheduler of `concrt140` (`combase`), loading further guest DLLs, vectored exception handlers, user-mode APCs, fibers and the state-changing memory functions outside the served set.

---

## ADR-063: Application-Driven Development Order for Phase II (Reorders `ADR-059`; Bounds Verification Scope)
- **Status:** Accepted (2026-12-06, direction of the project owner).
- **Context:** Milestone 11-A (guest process runtime, `ADR-054`-`ADR-062`) went through three independent verification waves and six fix rounds. The later rounds were dominated by findings about deliberately hostile guest behaviour and Windows edge cases that no application had exercised, while no console application had yet been loaded. The primary objective of Phase II is an authorized, unencrypted console application that initializes, renders its first valid frame and becomes interactive.
- **Decision:**
  1. **Order of work.** From this date work is driven by one authorized, unencrypted application at a time, in these stages: **C0 intake** (`pz_app_gate_runner --audit-only`: gate `G1` authorization and gate `G2` import ledger, nothing executed; its list of missing modules and symbols is the work list) -> **C1 initialization** (only the imports and loader features the application demonstrably needs, until its initializers and entry point run: `G3`, `G4`) -> **C2 first valid rendered frame** (`G5`-`G7`) -> **C3 interactive execution** (input, audio, sustained frame loop: `G8` and later) -> **C4 stability and performance**, from measurements of that workload.
  2. **Demand-driven inventory.** The items of Milestones 11-B, 11-C, 12 and 13 (public GDK user-mode runtime, static-TLS scaling, DXBC ingestion, tessellation stages, HDR presentation and the rest) remain the inventory of known work, but each is implemented when an intake report or a run shows that the application needs it, not ahead of it.
  3. **Verification scope.** A verification pass confirms the fixes for existing findings and gives a verdict; it does not open a new unrestricted attack round. A new finding about hostile guest behaviour or an edge case that no application has hit is recorded as a known limit (compatibility matrix, verification report) and is fixed when a workload hits it. A finding that corrupts or ends the host under ordinary application behaviour is still fixed at once.
  4. **Checkpoints.** A milestone whose verification cannot close immediately is kept as a development checkpoint and is named *unverified* wherever its status is stated. It is never reported as verified.
  5. **Branch.** Console integration is developed on branch `console-integration`, based on the Milestone 11-A checkpoint.
- **Unchanged:** the clean-room rules and `ADR-007` (no encrypted retail packages, no circumvention, no leaked or confidential material), `ADR-052` (no per-application hacks: a fix is a general ABI or architecture improvement with a regression test), `ADR-038` / `ADR-051` (no silent fallbacks, deterministic diagnostics), the existing regression suite (no test is weakened or removed to make progress) and honest reporting of what was and was not verified.
- **Consequences:** the hosting runtime carries known limits against hostile guests that an in-process design cannot close cheaply (see the Milestone 11-A verification report); they are accepted for authorized, non-adversarial applications. Gate evidence for a real application replaces synthetic test counts as the measure of progress. The first hard dependency is outside the code base: an authorized, unencrypted console build must be supplied by a rights holder, and console-only system libraries without public headers can be approached only from that build's observed imports and behaviour.

---

## ADR-064: Console Runtime Modules as Provider Modules; Reuse Policy for ReVIctory
- **Status:** Accepted (2026-12-06, direction of the project owner: study the public ReVIctory repository and reuse appropriately licensed work instead of re-deriving it).
- **Context:** A console title reaches the system through modules that exist on the console only (`xgameruntime.dll`, `d3d12_xs.dll` and others). Its linked runtime stub loads `xgameruntime.dll` by name and looks the entry points up with `GetProcAddress`; console graphics start at `D3D12XboxCreateDevice`, not at DXGI. Until now a guest could only bind and load modules behind which a host DLL stands.
- **Decision:**
  1. **Provider modules.** A console runtime module is a *provider module*: no host DLL is ever loaded for it; it exists when, and only when, an ABI provider registered imports under its name. `LoadLibrary` / `GetModuleHandle` answer with a runtime-owned handle, `GetProcAddress` resolves through the import registry, and every miss is a recorded refusal (the refusals of a run are the list of what the title still needs). The list of such modules (`is_provider_only_module`) grows only with what a provider serves.
  2. **Console runtime provider** (`pz.abi.console`, `include/pz/abi/console_runtime.hpp`): serves the entry points of those modules as far as an authorized workload demonstrably calls them. Nothing is substituted silently: an entry point or runtime area that is not implemented fails with an explicit status and is reported through gate `G4`. In particular no desktop D3D12 device is handed out in place of the console device.
  3. **Reuse of ReVIctory** (`https://github.com/ReTerryDavis/ReVIctory`, GPL-3.0-or-later, compatible with this project's licence; studied at commit `22c60db`). Its general parts - the model of the console modules, entry points, runtime areas and graphics objects - may be adapted to C++ or reused, with the source named in the adapted file. **Not taken:** its title-specific parts (load-time patches, recompiled title functions, cheats, per-title settings; `ADR-052`), its bundled third-party binaries, and any part whose stated source is a confidential console SDK header (`ADR-007`); such a part is left out and recorded as a gap.
  4. **Language.** Adapted code is C++ in the existing provider structure. Linking ReVIctory's Rust crates into the runtime is not done now: its service layer assumes it owns the process (its own loader, file and memory overrides), which conflicts with the guest process runtime of `ADR-054`-`ADR-062`. Re-evaluate for the shader translator (console shader bytecode to DXIL), which is self-contained.
- **Known Limit:** the console binary interfaces are known here only through ReVIctory's reading of them. Until an authorized console executable is available as a workload, the provider is exercised by the in-tree probe guest (`tests/exec/payloads/console`), which proves the mechanism, not agreement with a real title.
