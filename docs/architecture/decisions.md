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
- **Unresolved Questions:** Whether Milestone 3 native x86-64 execution will require `DirectIdentity` for specific guest image bases or support full relocation inside `ApertureRebased` (`[UNKNOWN]`).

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
- **Status:** Accepted (Milestone 2 Gate — Informs Milestone 5 Blocker)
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
- **Unresolved Questions / Milestone 5 Blocker:** Because section-backed CPU aliases (`MapViewOfFile3`) cannot use `MEM_WRITE_WATCH`, Milestone 5 must select per-resource coherency policies (scoped one-shot `VEH` per GPU-cached epoch vs. explicit command-stream invalidation vs. SIMD dirty scan for small buffers) based on real D3D12 workload profiles (`[UNKNOWN]` until Milestone 5).
