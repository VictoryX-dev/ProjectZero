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
- **Status:** Accepted (Foundation Zero Baseline)
- **Context:** Xbox Series X (16 GB unified GDDR6) and Series S (10 GB unified GDDR6) share physical memory between CPU and GPU (`[VERIFIED]`). Standard PCs separate system DDR5 RAM from discrete PCIe/ReBAR GPU VRAM (`[VERIFIED]`).
- **Decision:** Strictly decouple Guest VA reservations from host physical domains (`HostRam`, `TransferStaging`, `GpuLocal`, optional `GpuUploadReBar`). Track cross-domain coherency through an explicit ownership state machine (`CpuAuthoritative`, `GpuAuthoritative`, `SharedUploadOrReBar`, `ImmutableShared`) rather than blanket `VirtualProtect` page-fault trapping.
- **Rejected Alternatives:**
  - *`VirtualProtect` + VEH write-watch UMA emulation:* Rejected because multi-core TLB shootdowns and page-fault traps collapse frame-time scaling on 16–32 thread CPUs (`[VERIFIED]` OS/x86-64 behavior).
  - *Assuming PCIe ReBAR makes VRAM behave like UMA:* Rejected because CPU reads over PCIe BAR remain far slower than DDR5 cached reads and WDDM can demote oversubscribed VRAM (`[VERIFIED]`).
  - *AMD-only unified/HSA memory shortcuts:* Rejected to preserve strict vendor neutrality across AMD, NVIDIA, and Intel PC GPUs.
- **Invariants:** Guest VA ranges never implicitly encode `D3D12_HEAP_TYPE`; coherency transitions are explicit; memory budgeting tracks both console profile limits and live host VRAM availability.
- **Unresolved Questions:** Exact undocumented Xbox OS hypervisor memory reservation boundaries (`[UNKNOWN]`).

---

## ADR-003: Two-Tier Virtual Memory Architecture (Host Primitives vs. Guest VA Manager)
- **Status:** Accepted (Foundation Zero Baseline — Tier 1 Implemented)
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
