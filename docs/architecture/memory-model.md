# Project Zero — Memory & Coherency Architecture

> **Authority:** Formalizes `ADR-002` and `ADR-003` from [foundation-zero-spec.md](foundation-zero-spec.md).
> **Evidence Discipline:** Hardware architectural facts are tagged `[VERIFIED]`, design extrapolations `[INFERRED]`, and undocumented Xbox OS internals `[UNKNOWN]`.

---

## 1. The Core Architectural Divide: Console UMA vs. Discrete PC Hardware

A fundamental mistake in console-to-PC compatibility runtimes is treating PC memory as if it were console unified memory. The two architectures differ sharply in physical topology, bandwidth, and coherency:

| Dimension | Xbox Series X (`[VERIFIED]`) | Xbox Series S (`[VERIFIED]`) | Reference Discrete PC (`[VERIFIED]`) |
| :--- | :--- | :--- | :--- |
| **Memory Topology** | Unified GDDR6 pool shared by CPU & GPU | Unified GDDR6 pool shared by CPU & GPU | Split: System DDR5 RAM + Discrete GPU VRAM over PCIe |
| **Total Capacity** | 16 GB unified (10 GB high-BW + 6 GB standard-BW) | 10 GB unified (8 GB high-BW + 2 GB standard-BW) | ~32 GB DDR5 RAM + 16 GB VRAM (varies by host GPU; 8–24+ GB) |
| **CPU-to-GPU Visibility** | Direct shared physical pages with coherent/semi-coherent caches | Direct shared physical pages with coherent/semi-coherent caches | Explicit PCIe transfer (Upload/Readback heaps) or PCIe ReBAR aperture |
| **Aliasing & Tiling** | Hardware-native physical page aliasing across CPU/GPU views (`[INFERRED]` from D3D12/console UMA model) | Same | D3D12 placed/reserved resources in VRAM; host VA aliasing via `MapViewOfFile3` in RAM |
| **Exact OS Partitioning / Title Reserve** | Undocumented hypervisor/OS private splits (`[UNKNOWN]`) | Undocumented hypervisor/OS private splits (`[UNKNOWN]`) | Standard Windows 10/11 WDDM virtualized VRAM + host virtual memory |

### Key Implication for Project Zero
Even when a host PC supports **PCIe Resizable BAR (ReBAR)** (allowing the CPU to map all device-local VRAM via write-combined BAR apertures), CPU reads from VRAM over PCIe remain orders of magnitude slower than DDR5 cached reads (`[VERIFIED]` PCIe architecture property), and WDDM residency pressure can silently demote oversubscribed VRAM allocations to system RAM. Therefore, **Project Zero strictly decouples Guest Virtual Address (VA) management from host physical allocation and D3D12 heap placement.**

---

## 2. Two-Tier Virtual Memory Architecture (`ADR-003`)

### Tier 1: Host Virtual Memory Primitives (`pz::platform::vm` — Implemented in Foundation Zero)
`pz::platform::vm` provides deterministic, RAII-managed wrappers around Windows host virtual memory APIs (`VirtualAlloc2` resolved dynamically from `KernelBase.dll`, `VirtualAlloc`, `VirtualFree`, `VirtualProtect`, `VirtualQuery`):

- **Strict Granularity Enforcement (`[VERIFIED]` Windows VM invariant):**
  - Windows `MEM_RESERVE` operates on **64 KiB allocation granularity** (`system_allocation_granularity()`).
  - Windows `MEM_COMMIT`, `MEM_DECOMMIT`, and `VirtualProtect` operate on **4 KiB page granularity** (`system_page_size()`).
  - `VirtualReservation::reserve()` explicitly validates `preferred_base`, `alignment`, and `use_placeholder` constraints up front rather than allowing Win32 to silently round down addresses.
- **Bounded & Aligned Reservations:** Supports `MEM_ADDRESS_REQUIREMENTS` via `VirtualAlloc2` (`min_address`, `max_address`, power-of-two `alignment >= 64 KiB`) so future guest address spaces can be carved out cleanly without colliding with host DLLs.
- **Deterministic Release:** `VirtualReservation::release()` and `~VirtualReservation()` always call `VirtualFree(base, 0, MEM_RELEASE)` (`dwSize == 0`), resetting internal state idempotently.

### Tier 2: Guest VA & Physical Aperture Manager (Milestone 2+)
Built *strictly atop* `pz::platform::vm`:
- Maintains a sharded guest VA reservation tree tracking guest address ranges (`GuestVirtAddr`), protection flags, and backing bindings.
- Uses Win32 placeholders (`MEM_RESERVE_PLACEHOLDER`, `VirtualFree(MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)`) and section views (`MapViewOfFile3`) when physical aliasing or sparse guest mappings are required, rather than tearing down and recreating whole reservations.
- Never couples a `GuestVirtAddr` directly to a `D3D12_HEAP_TYPE`. Instead, a guest range references an opaque backing descriptor managed by Subsystems 3 and 4.

---

## 3. Explicit Memory Domains (Subsystem 3)

Host physical storage is partitioned into four vendor-neutral domains:

1. **Host Cached RAM (`HostRam`):** Standard Windows virtual memory (DDR5). Optimal for CPU execution, guest stacks, OS structures, and CPU-authoritative data.
2. **PCIe Upload / Readback Staging (`TransferStaging`):** Ring-buffered `D3D12_HEAP_TYPE_UPLOAD` (write-combined) and `D3D12_HEAP_TYPE_READBACK` (cached) arenas for asynchronous DMA transfers on the Copy or Direct queue.
3. **Device-Local VRAM (`GpuLocal`):** `D3D12_HEAP_TYPE_DEFAULT` heaps for render targets, depth-stencil buffers, textures, static vertex/index buffers, UAVs, and future DXR acceleration structures.
4. **ReBAR Direct-Write Pool (`GpuUploadReBar`, Optional Capability-Gated):** When the host D3D12 adapter exposes `D3D12_HEAP_TYPE_GPU_UPLOAD` / ReBAR support, small-to-medium dynamic write-only buffers (constant buffers, dynamic geometry, instance buffers) may be placed in CPU-writable device-local memory to avoid staging copies—subject to strict VRAM budget caps and **never** used for CPU-heavy readback.

### Residency & Budget Policy
- Project Zero tracks logical guest allocations against the configured console profile (`SeriesX` 16 GB or `SeriesS` 10 GB) AND against real host `DXGI_QUERY_VIDEO_MEMORY_INFO` budgets (`[INFERRED]` WDDM residency best practice).
- On hosts with less VRAM than the guest profile (e.g., an 8 GB or 12 GB GPU running a Series X workload), Subsystem 3 applies explicit LRU/priority-based demotion of cold resources to `HostRam` rather than letting WDDM thrash active render targets across PCIe.

---

## 4. Memory Coherency & Ownership State Machine (Subsystem 4)

To eliminate both stale-data hazards and `VirtualProtect` page-fault storms, every tracked memory region participating in CPU/GPU sharing carries an explicit **Ownership State**:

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
| **`CpuAuthoritative`** | `HostRam` | Direct R/W (full cache speed) | None until promoted | Guest heap, stacks, CPU-prepared staging data |
| **`GpuAuthoritative`** | `GpuLocal` (VRAM) | None until explicit readback | Direct R/W (full VRAM bandwidth) | Render targets, depth buffers, UAVs, compute outputs, DXR BLAS/TLAS |
| **`SharedUploadOrReBar`** | `TransferStaging` or `GpuUploadReBar` | Write-combined (or ring-staged write) | Read-only (via DMA or direct BAR read) | Per-frame constant buffers, dynamic vertex streams, upload rings |
| **`ImmutableShared`** | Both `HostRam` (optional) and `GpuLocal` | Read-only | Read-only | Static meshes, immutable textures, compiled bytecode |
| **`Invalidated`** *(transitional)* | None (stale/discarded) | Must write/commit to enter `CpuAuthoritative` | Must render/UAV-write to enter `GpuAuthoritative` | Post-alias overwrite or explicit discard prior to reuse |

### Why Project Zero Bans `VirtualProtect` Storms & High-Frequency Remapping
1. **TLB Shootdown Cost (`[VERIFIED]` OS/x86-64 behavior):** Calling `VirtualProtect` on a multi-threaded process triggers inter-processor interrupts (IPIs) to flush TLBs across all active cores. Doing this per-write or hundreds of times per frame destroys scaling on 16–32 thread CPUs.
2. **Page-Fault Trap Latency (`[VERIFIED]`):** Routing normal CPU writes through Vectored Exception Handlers (VEH) adds microseconds of kernel transition overhead per page and serializes threads on the OS address-space lock.
3. **Remapping Thrash (`[VERIFIED]`):** Calling `VirtualFree` / `MapViewOfFile3` on every frame to emulate memory aliasing forces kernel VAD-tree lock contention.

**Project Zero's Strategy:**
- Coherency transitions are driven by **explicit API/command semantics** (guest map/unmap, upload/copy commands, resource state transitions, explicit fence waits) rather than speculative page traps.
- Sparse/aliased memory is backed by **pre-reserved placeholder ranges** and **placed D3D12 resources** inside persistent heaps, avoiding per-frame OS virtual memory churn.
- If a narrow edge case ever requires coarse dirty-page tracking for an untagged CPU buffer, it must be strictly bounded, opt-in per region, and coalesced at coarse granularity—never a global runtime default.

---

## 5. Aliasing & Lifetime Safety

- **Aliasing Hazards:** When two guest resources alias the same physical memory range (common in console transient render-target pools), Subsystem 4 records an aliasing epoch and instructs Subsystem 10 to emit a `D3D12_RESOURCE_BARRIER_TYPE_ALIASING` barrier and invalidate stale views before the new alias is written.
- **Lifetime Decoupling:** Releasing a guest VA mapping does not immediately destroy its underlying `GpuLocal` allocation if an in-flight GPU command list still references it. Instead, the GPU backing is retired into Subsystem 5 keyed by the last submitted timeline fence epoch.
