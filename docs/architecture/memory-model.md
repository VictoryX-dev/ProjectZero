# Project Zero — Memory & Coherency Architecture

> **Authority:** Formalizes `ADR-002`, `ADR-003`, `ADR-008`, `ADR-009`, `ADR-011`, `ADR-012`, `ADR-013`, `ADR-014`, `ADR-017`, `ADR-024`, `ADR-029`, and `ADR-031` from [foundation-zero-spec.md](foundation-zero-spec.md), [milestone-2-memory-core-spec.md](milestone-2-memory-core-spec.md), [milestone-3-native-execution-spec.md](milestone-3-native-execution-spec.md), [milestone-5-graphics-spec.md](milestone-5-graphics-spec.md), and [milestone-6-graphics-execution-spec.md](milestone-6-graphics-execution-spec.md).
> **Evidence Discipline:** Hardware architectural facts and empirical measurements are tagged `[VERIFIED]`, design deductions and unprofiled root-cause hypotheses `[INFERRED]`, and undocumented Xbox OS internals `[UNKNOWN]`.

---

## 1. The Core Architectural Divide: Console UMA vs. Discrete PC Hardware

A fundamental mistake in console-to-PC compatibility runtimes is treating PC memory as if it were console unified memory. Project Zero strictly distinguishes binary **GiB** (`1,073,741,824 B`) from decimal **GB** (`1,000,000,000 B`) and separates total physical capacity from title-accessible memory (`ADR-011`):

| Dimension | Xbox Series X | Xbox Series S | Reference Discrete PC (`[VERIFIED]`) |
| :--- | :--- | :--- | :--- |
| **Memory Topology** | Unified GDDR6 pool shared by CPU & GPU (`[VERIFIED]`) | Unified GDDR6 pool shared by CPU & GPU (`[VERIFIED]`) | Split: System DDR5 RAM + Discrete GPU VRAM over PCIe |
| **Total Physical Capacity** | **16 GiB** unified (10 GiB high-BW + 6 GiB standard-BW) (`[VERIFIED]`) | **10 GiB** unified (8 GiB high-BW + 2 GiB standard-BW) (`[VERIFIED]`) | ~32 GiB DDR5 RAM + 16 GiB VRAM (varies by host GPU; 8–24+ GiB) |
| **Title-Accessible Partition** | Runtime-configurable; exact OS/hypervisor reserve `[UNKNOWN]` | Runtime-configurable; exact OS/hypervisor reserve `[UNKNOWN]` | Standard Windows 10/11 WDDM virtualized VRAM + host virtual memory |
| **CPU-to-GPU Visibility** | Direct shared physical pages with coherent/semi-coherent caches (`[VERIFIED]`) | Same (`[VERIFIED]`) | Explicit PCIe transfer (Upload/Readback heaps) or PCIe ReBAR aperture |
| **Aliasing & Tiling** | Hardware-native physical page aliasing across CPU/GPU views (`[INFERRED]`) | Same (`[INFERRED]`) | D3D12 placed/reserved resources in VRAM; host VA aliasing via `MapViewOfFile3` in RAM |

### Key Implication for Project Zero
Even when a host PC supports **PCIe Resizable BAR (ReBAR)**, CPU reads from VRAM over PCIe remain orders of magnitude slower than DDR5 cached reads (`[VERIFIED]` PCIe architecture property), and WDDM residency pressure can silently demote oversubscribed VRAM allocations to system RAM. Therefore, **Project Zero strictly decouples Guest Virtual Address (VA) management from host physical allocation and D3D12 heap placement.**

---

## 2. Two-Tier Virtual Memory Architecture (`ADR-003`, `ADR-008`, `ADR-009`)

### Tier 1: Host Virtual Memory Primitives (`pz::platform::vm` — Milestone 1)
`pz::platform::vm` provides deterministic, RAII-managed wrappers around Windows host virtual memory APIs (`VirtualAlloc2` resolved dynamically from `KernelBase.dll`, `VirtualAlloc`, `VirtualFree`, `VirtualProtect`, `VirtualQuery`):
- Enforces Windows `64 KiB` allocation granularity (`MEM_RESERVE`) vs. `4 KiB` page granularity (`MEM_COMMIT`/`MEM_DECOMMIT`/`VirtualProtect`) (`[VERIFIED]`).
- Supports bounded/aligned reservations via `MEM_ADDRESS_REQUIREMENTS` and idempotent `VirtualFree(base, 0, MEM_RELEASE)`.

### Tier 2: Guest VA & Physical Aperture Manager (`pz::memory` — Milestone 2)
Built atop `IOsMemoryProvider` (`Win32OsMemoryProvider` + `FaultInjectingOsMemoryProvider`) using dynamic `KernelBase.dll` resolution for `VirtualAlloc2`, `CreateFileMapping2`, `MapViewOfFile3`, and `UnmapViewOfFile2`:

#### 2.1 Explicit Guest-to-Host Addressing Mode (`ADR-008`, `ADR-013`)
Project Zero distinguishes **6 explicit address concepts** (`ADR-013`):
1. **Guest Logical Address (`core::GuestVirtAddr`)**
2. **Host-Accessible CPU Pointer (`core::HostVirtAddr`)**
3. **Image-Relative Virtual Address (`exec::Rva`)**
4. **Preferred Image Base (`uint64_t` in PE Optional Header)**
5. **Actual Mapped Image Base (`GuestVirtAddr` + `HostVirtAddr`)**
6. **Physical Backing Identity (`memory::PhysicalAllocationId`)**

`GuestVaManager` is configured **immutably at creation** with one of two explicit modes (silent mixing is forbidden):
- **`AddressingMode::DirectIdentity`:** `GuestVirtAddr::value() == HostVirtAddr::value()`. **Required for native x86-64 execution (`ModuleLoader`, `ADR-013`)**: if `preferred_base` is in-aperture and free, map there; otherwise relocate `IMAGE_REL_BASED_DIR64` entries to an available `64 KiB`-aligned `DirectIdentity` base.
- **`AddressingMode::ApertureRebased`:** `HostVirtAddr = host_aperture_base + (guest_va - guest_aperture_base)`. **Deterministically rejected for native x86-64 execution** (`UnsupportedFeature`): PE relocations do not solve `ApertureRebased` native pointers because relocating to guest logical addresses faults on the host MMU, whereas relocating to host addresses silently leaks host pointers into guest space.

`GuestVirtAddr` intentionally has **no `.as_ptr()` method**. Host pointers are obtained **exclusively** via `GuestVaManager::translate(guest_addr, size, required_access) -> Result<HostVirtAddr>`, eliminating silent `reinterpret_cast` bugs.

#### 2.1.1 Milestone 3 Section 10 Memory Hardening (`pz_memory`)
Four surgical, correctness-driven enhancements harden `pz_memory` for native execution:
- **Fail-Closed `VaSegmentState::Poisoned`:** Every rollback OS call in `map_physical`, `unmap_slices_transactional_unlocked`, and `protect_range` is checked; if a rollback OS call fails (e.g., double fault injection), affected segments and the allocation transition to `Poisoned`, failing closed on all future operations with `ErrorCategory::InvalidState`.
- **Allocation Pinning Lease (`VaPinGuard`):** RAII `pin_allocation()` increments `pin_count`; while `pin_count > 0`, `release()`, `unmap_range()`, `protect_range()`, `split_allocation()`, and `merge_allocations()` deterministically fail with `ErrorCategory::InvalidState`.
- **Cross-Alias `W^X` Enforcement (`PhysicalBackingDesc::enforce_wx`):** Rejects `ExecuteReadWrite` views outright and forbids simultaneous active writable (`ReadWrite`) and executable (`ExecuteRead`) views across all aliases of a physical backing (`PermissionDenied`).
- **`4 KiB` Placeholder View Granularity:** Supports `4 KiB` (`system_page_size()`) placeholder view `BaseAddress` and `ViewSize` (with `backing_offset == 0` for per-section backings) so PE sections (`.text`, `.rdata`, `.data`) map at `4 KiB` boundaries inside a single `64 KiB`-aligned image reservation.

#### 2.2 VMA Data Structure Selection (`ADR-009`)
Milestone 2 evaluates three VMA data structures:
1. *Single sorted flat range vector:* Simple, cache-friendly, but serializes all threads on a single `SRWLOCK`.
2. *Multi-level radix page table:* O(1) lookup, but high memory footprint for sparse 48-bit apertures and complex transactional rollback/coalescing.
3. **Cache-line-aligned partitioned sorted flat-range VMA (Adopted):** `K` partitions (`partition_count`, default `16`), each owning an `alignas(64)` `ContentionSharedMutex` and a sorted non-overlapping `std::vector<VaSegment>`. Avoids global `SRWLOCK` cache-line bouncing across multi-CCD CPUs (such as Ryzen 9 9950X3D), avoids premature lock-free/ABA hazards, supports exact page-granularity splitting/merging, and enables clean transactional rollback under OS fault injection.

#### 2.3 Placeholder Splitting, Physical Aliasing, & Partial Unmapping
- The persistent host aperture is reserved via `VirtualAlloc2(..., MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS)`.
- Before `MapViewOfFile3(..., MEM_REPLACE_PLACEHOLDER)`, enclosing free placeholders are split deterministically with `VirtualFree(..., MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)` to exact view boundaries.
- Full unmapping uses `UnmapViewOfFile2(..., MEM_PRESERVE_PLACEHOLDER)` followed by adjacent free-placeholder coalescing (`MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS`).
- Partial unmapping inside an active view unmaps the view, splits the restored placeholder into surviving left/right sub-ranges, remaps the survivors, and rolls back transactionally if any OS step fails.
- Multiple guest VA ranges may alias the same `PhysicalAllocationId` simultaneously with independent view permissions (e.g., one `ReadWrite` view and one `ReadOnly` view sharing a `PAGE_READWRITE` section handle).

---

## 3. 8-Category Memory Budget Accounting (`ADR-011`)

`MemoryBudgetTracker` enforces strict separation between total physical capacity, configurable title-accessible budgets, virtual reservations, physical commitments, host RAM/GPU usage, staging, and aliases across **8 explicit accounting categories**:

1. `guest_physical_capacity_bytes` — Total console physical pool (e.g., `16 GiB` Series X, `10 GiB` Series S).
2. `title_accessible_budget_bytes` — Configurable title-accessible ceiling (console OS/hypervisor reserve `[UNKNOWN]`).
3. `guest_va_reserved_bytes` (+ peak) — Total reserved guest virtual address space (never consumes physical RAM alone).
4. `committed_physical_backing_bytes` (+ peak) — Unique committed physical backing allocations (`PhysicalAllocationId`).
5. `host_ram_consumption_bytes` (+ peak) — Actual host system RAM committed (`HostRamSection`, `PersistentBackingArena`).
6. `host_gpu_consumption_bytes` (+ peak) — Simulated/future host VRAM consumption (`HostGpuSimulated` / `GpuLocal`).
7. `temporary_staging_bytes` (+ peak) — Transient PCIe upload/readback staging arenas (`TemporaryStaging`).
8. `aliased_mapping_bytes` (+ peak & `active_alias_view_count`) — Concurrent secondary views of existing physical backings.

> **Anti-Double-Charging Invariant:** When a `PhysicalAllocationId` already has `active_mapping_count >= 1`, mapping additional alias views records `record_alias_mapping(view_size)` and **never** charges `committed_physical_backing_bytes` a second time.

---

## 4. Persistent Backing Arena & M1 Benchmark Correction

Foundation Zero multi-threaded benchmarks (`docs/benchmarks/foundation-zero-benchmarks.md`) empirically demonstrated poor scaling of frequent native Windows `VirtualAlloc` + touch + `VirtualFree` operations (`[VERIFIED]`: `1.00x` at 1T down to `0.39x` at 16T). While **VBS overhead, kernel VAD-tree lock contention, and inter-processor TLB shootdowns remain `[INFERRED]` hypotheses** pending ETW/PMU kernel profiling, the empirical cost of frequent OS allocation calls is verified.

To eliminate hot-path OS allocation churn, Milestone 2 introduces **`PersistentBackingArena`**:
- Pre-reserves a large contiguous host VA span and lazily commits fixed-size chunks (e.g., `2 MiB`).
- Sub-allocates via segregated size classes across `shard_count` central shards paired with **hard-capped thread-local caches** (`max_thread_cache_bytes`, deterministic `flush_current_thread_cache()` + thread-exit reclamation).
- Tracks reserved vs. committed bytes, internal/external fragmentation, exact `OsMemoryCallCounts`, and `LockContentionSnapshot`, and supports explicit `reclaim_idle_chunks()`.

---

## 5. Memory Coherency & Ownership State Machine (Subsystem 4)

Every tracked resource participating in CPU/GPU sharing carries a deterministic 9-dimension coherency state in `CoherencyTracker` (`backing_id`, `total_size`, `cpu_version`, `gpu_version`, `cpu_dirty_ranges`, `gpu_dirty_ranges`, `pending_transfers`, `cpu_permissions`, `gpu_writable`, `ownership`, `visibility_mask`, `active_dependencies`):

```mermaid
stateDiagram-v2
    [*] --> CpuAuthoritative
    CpuAuthoritative --> SharedUploadOrReBar : Dynamic streaming / ring upload
    CpuAuthoritative --> GpuAuthoritative : Explicit upload + timeline barrier
    CpuAuthoritative --> ImmutableShared : Upload + freeze (static assets)
    SharedUploadOrReBar --> GpuAuthoritative : Copy / promote to VRAM
    GpuAuthoritative --> CpuAuthoritative : Explicit readback + fence wait
    GpuAuthoritative --> Invalidated : Alias overwrite / discard
    Invalidated --> CpuAuthoritative : CPU write / commit
    Invalidated --> GpuAuthoritative : GPU render / UAV write
```

### Ownership States
| State | Authoritative Copy | CPU Access | GPU Access | Typical Usage |
| :--- | :--- | :--- | :--- | :--- |
| **`CpuAuthoritative`** (`CpuExclusive`) | `HostRam` | Direct R/W (full cache speed) | None until promoted | Guest heap, stacks, CPU-prepared staging data |
| **`GpuAuthoritative`** (`GpuExclusive`) | `GpuLocal` (VRAM) | None until explicit readback | Direct R/W (full VRAM bandwidth) | Render targets, depth buffers, UAVs, compute outputs, DXR BLAS/TLAS |
| **`SharedUploadOrReBar`** (`SharedExplicit`) | `TransferStaging` or `GpuUploadReBar` | Write-combined (or ring-staged write) | Read-only (via DMA or direct BAR read) | Per-frame constant buffers, dynamic vertex streams, upload rings |
| **`ImmutableShared`** | Both `HostRam` (optional) and `GpuLocal` | Read-only | Read-only | Static meshes, immutable textures, compiled bytecode |
| **`Invalidated`** (`Unowned`, *transitional*) | None (stale/discarded) | Must write/commit to enter `CpuAuthoritative` | Must render/UAV-write to enter `GpuAuthoritative` | Post-alias overwrite or explicit discard prior to reuse |

---

## 6. Section 7 CPU/GPU Coherency Correctness Gate (`ADR-012`)

> **Critical Correctness Fact (`[VERIFIED]`):** An ownership state machine alone **cannot** detect unannounced native x86-64 CPU stores (`mov [reg], val`) to mapped guest memory. Without a hardware/OS write-detection or explicit-invalidation mechanism, CPU writes to a GPU-cached aliased resource would silently produce stale GPU reads.

Milestone 2 empirically evaluates four documented Windows x86-64 mechanisms via `probe_host_write_tracking_capabilities()` and `pz_memory_benchmarks`:

| Mechanism | Compatibility | Empirical Characteristics | Evidence Tag |
| :--- | :--- | :--- | :--- |
| **`MEM_WRITE_WATCH`** (`GetWriteWatch` / `ResetWriteWatch`) | Private `VirtualAlloc` memory **only**; **fails with `ERROR_INVALID_PARAMETER` on `CreateFileMapping2` / `MapViewOfFile3` section views** | Low-fault kernel PTE dirty-bit harvest on private buffers; unusable for section-backed physical aliases | `[VERIFIED]` |
| **One-shot `VirtualProtect(PAGE_READONLY -> PAGE_READWRITE)` + scoped `VEH`** | Works on **both** private memory and `MapViewOfFile3` aliased section views | Catches first native CPU store per epoch cleanly (ASan-safe when handler strictly filters exact target address range); incurs kernel exception + PTE/TLB cost per re-arm | `[VERIFIED]` |
| **Word / AVX2 Dirty-Page Scan** | Any readable CPU-mapped buffer (private or section view) | Zero OS calls and zero faults for small hot buffers; memory-bandwidth-bound for large resources | `[VERIFIED]` |
| **PCIe Resizable BAR (`D3D12_HEAP_TYPE_GPU_UPLOAD`)** | Future D3D12 adapters exposing ReBAR | Eliminates upload staging copies for CPU-write-only buffers; unsuitable for CPU-readback regions due to uncached/WC PCIe read penalty | `[INFERRED]` |

### Documented Milestone 5 Coherency Gate — Resource-Class-Specific Closure (`ADR-024`)
> **Gate Status:** **PARTIALLY CLOSED in Milestone 5 (`ADR-024`).**
> - **CLOSED (6 Verified Production Classes in `GpuCoherencyManager`):**
>   1. `ImmutableGpu`: One-time staged upload -> read-only GPU state; CPU writes rejected (`PermissionDenied`).
>   2. `ExplicitStagedUploadReadback`: `stage_cpu_write()` copies immediately into an **immutable submission-scoped `UPLOAD` ring slice** (so subsequent CPU writes during pending GPU transfers never corrupt in-flight snapshots); readback gates `read_cpu_data` on completed queue fence epoch.
>   3. `PrivateWriteWatchCoherent`: Non-aliased private `MEM_WRITE_WATCH` CPU backing harvested via `GetWriteWatch(WRITE_WATCH_FLAG_RESET)` under Level 0.4 coherency lock -> immutable `UPLOAD` ring snapshot slices.
>   4. `SmallBufferShadowDiff` (`<= 64 KiB`): Supports both private memory and **`MapViewOfFile3` aliased section views**; AVX2 / 64-bit scalar diff against shadow buffer under Level 0.4 coherency lock -> immutable `UPLOAD` ring snapshot slices.
>   5. `ScopedEpochPageTrap`: Supports **`MapViewOfFile3` aliased section views** (`> 64 KiB` or general GPU-cached aliases); ASan-safe scoped `VEH` traps first write per `4 KiB` page / `64 KiB` tile per epoch (`<= 1` trap per touched tile per epoch, exact `VirtualProtect` counter tracked) -> immutable `UPLOAD` ring snapshot slices at submit.
>   6. `DirectGpuUploadHeap`: Capability-gated `D3D12_HEAP_TYPE_GPU_UPLOAD` (`= 5`, probed via `D3D12_FEATURE_D3D12_OPTIONS16 = 45`) / CPU-visible L1 custom WC heap; write-mostly non-aliased with `_mm_sfence()` / release barrier prior to submission.
> - **EXPLICITLY OPEN / HARDWARE-BOUNDED UNSUPPORTED CLASS (Class 7):**
>   7. **`UnsynchronizedConcurrentCpuGpuAliased`:** Fine-grained simultaneous CPU+GPU mutation without submission boundaries, or expecting GPU UAV writes to appear directly inside Win32 `MapViewOfFile3` CPU section aliases without an explicit GPU->CPU readback copy. **Deterministically rejected with `ErrorCategory::UnsupportedFeature`** because discrete PCIe VRAM (`ID3D12Heap`) cannot back Win32 `CreateFileMapping2` CPU section views (`[VERIFIED]`).

---

## 7. Milestone 6 Bounded Streaming Staging & 6-Part GPU Allocation Cost Model (`ADR-029`, `ADR-031`)

1. **Bounded Async Streaming Staging Pool (`AssetStreamer`, `ADR-029`):** Asynchronous disk-to-VRAM texture and buffer streaming enforces a strict configurable staging byte budget (`max_staging_bytes`) with `Low`/`Normal`/`High` priority scheduling. When staging capacity is saturated, pending loads apply backpressure cleanly inside `UploadPending` without blocking render threads, returning the pre-published fallback checkerboard SRV until `DescriptorPublished` (after Copy queue upload completion and `Copy -> Direct` visibility synchronization).
2. **6-Part GPU Allocation & Residency Cost Separation (`ADR-031`, Section 14):** To prevent conflating CPU allocator bookkeeping with OS/WDDM residency and data initialization, Project Zero strictly separates and benchmarks:
   1. **Heap metadata block suballocation** (CPU allocator bookkeeping only),
   2. **`ID3D12Device::CreatePlacedResource`** in an already-resident persistent `ID3D12Heap`,
   3. **`ID3D12Device::CreateCommittedResource`** (implicit heap + OS `MakeResident`),
   4. **Resource creation + upload/clear data initialization**,
   5. **Explicit `ID3D12Device::MakeResident` / `Evict` residency transitions**, and
   6. **Deferred `RetirementManager` reclamation**.
