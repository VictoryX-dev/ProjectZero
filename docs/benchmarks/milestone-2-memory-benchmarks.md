# Project Zero — Milestone 2 Memory Core Hardware Benchmark Report

> **Status:** `[VERIFIED]` authentic host hardware measurement from `pz_memory_benchmarks.exe` (`Release` build, `PZ_WARNINGS_AS_ERRORS=ON`, post-Stage-2 concurrency fix).
> **Baseline:** Built on Foundation Zero tag `v0.1.0-foundation-zero` (`99d8dcf77804ee3741d19d4b44fa2af03bfdd47e`).
> **Scope Notice:** Measures Milestone 2 `pz_memory` subsystems (`GuestVaManager`, `PhysicalMemoryManager`, `PersistentBackingArena`, `IOsMemoryProvider`, and synthetic host write-detection mechanisms) across **1, 2, 4, 8, 16, and 32 threads** on host hardware. Project Zero does not yet execute Xbox software.

---

## 1. Host Environment & Detected Capabilities (`[VERIFIED]`)

| Property | Detected Value |
| :--- | :--- |
| **CPU** | `AuthenticAMD` — `AMD Ryzen 9 9950X3D 16-Core Processor` |
| **Topology** | `16` physical cores / `32` logical threads / `1` NUMA node |
| **ISA Support** | `AVX2=yes`, `AVX-512=yes`, `Invariant TSC=yes` |
| **OS & Security** | Windows `10.0 (Build 26300)`, `VBS=Enabled` |
| **QPC Frequency** | `10,000,000 Hz` (`100 ns` tick resolution) |
| **Initial / Final Process Memory** | Initial: `WorkingSet=4 MiB, PrivateCommit=0 MiB` — Final: `WorkingSet=7 MiB, PrivateCommit=3 MiB` (`K32GetProcessMemoryInfo`) |
| **Write-Tracking Capability Probe** | `private_write_watch=yes`, `section_write_watch=no` (`os_err=87` / `ERROR_INVALID_PARAMETER`), `veh_section_trap=yes` |
| **Compiler & Build** | MSVC `19.42.34436.0`, Ninja, `Release`, `PZ_WARNINGS_AS_ERRORS=ON` (`clang-cl` configured in presets but unverified on host `[VERIFIED]`) |

---

## 2. Measurement Methodology & Limitations

- **Source:** [benchmarks/memory_core_bench.cpp](../../benchmarks/memory_core_bench.cpp) (`pz_memory_benchmarks.exe`, isolated build dir `build/msvc-release`).
- **Statistical Rigor for P99.9:** Every distribution collects **`>= 10,000` timed samples** (`10,000` for 1–16T, `10,016` for 32T so each thread contributes an equal sample count) after per-thread warmup and `std::barrier` synchronization.
- **QPC 100 ns Resolution Handling:** Sub-microsecond operations use documented fixed batching (`batch=32` for VA lookups, `batch=16` for warmed-up arena, `batch=64` for sustained burst churn, `batch=8` for VA reserve/release & AVX2 scan, `batch=4` for u64 scan) so each timed sample spans multiple QPC ticks; microsecond-scale OS operations use `batch=1`.
- **Metrics Reported:** `P50`, `P95`, `P99`, `P99.9` (ns/op), **Aggregate Throughput (`Agg ops/s`)**, **Mean Per-Thread Throughput (`Per-T ops/s`)**, exact **OS calls/op (`OsMemoryCallCounts`)**, **Lock Contention % (`LockContentionSnapshot`)**, process **Working Set & Private Commit (`K32GetProcessMemoryInfo`)**, and arena **Reserved / Committed / Fragmentation**.
- **Apples-to-Apples Rule:** `PersistentBackingArena` (4 KiB allocate + page touch + deallocate) is compared directly against equivalent Win32 `VirtualAlloc(64 KiB)` + `commit(4 KiB)` + page touch + `VirtualFree`. Metadata-only VA reserve/release (`Section 4`) is reported separately and **never** compared as equivalent to OS page-table operations.
- **Limitations:** Synthetic single-size (4 KiB / 64 KiB) microbenchmarks measure subsystem mechanics in isolation; real guest title allocation size distributions and ETW/PMU kernel lock/TLB attribution remain future work (`[INFERRED]` where root causes are hypothesized). DCE Checksum: `0x640001bacd6073`.

---

## 3. Guest VA Lookup Scaling: `partition_count = 1` vs `16` vs `32` (`[VERIFIED]`)

Workload: 1,024 pre-populated 64 KiB reservations; concurrent `GuestVaManager::lookup()` (`batch=32` ops/sample, `>= 10,000` samples).

| Workload | Threads | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | OS/op | Cont% |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `va/lookup (parts=1)` | 1 | 10,000 | 25.0 | 28.1 | 28.1 | 34.4 | 36,590,665 | 36,590,665 | 0.000 | 0.00% |
| `va/lookup (parts=1)` | 2 | 10,000 | 68.8 | 96.9 | 109.4 | 143.8 | 27,659,409 | 13,829,704 | 0.000 | 0.00% |
| `va/lookup (parts=1)` | 4 | 10,000 | 143.8 | 237.5 | 318.8 | 490.6 | 24,877,556 | 6,219,389 | 0.000 | 0.00% |
| `va/lookup (parts=1)` | 8 | 10,000 | 296.9 | 478.1 | 518.8 | 643.8 | 22,421,996 | 2,802,749 | 0.000 | 0.00% |
| `va/lookup (parts=1)` | 16 | 10,000 | 629.7 | 956.4 | 2,669.0 | 9,459.7 | 21,308,332 | 1,331,771 | 0.000 | 0.00% |
| `va/lookup (parts=1)` | 32 | 10,016 | 821.9 | 4,725.0 | 12,164.8 | 31,888.9 | 18,976,998 | 593,031 | 0.000 | 0.00% |
| `va/lookup (parts=16)` | 1 | 10,000 | 25.0 | 28.1 | 28.1 | 28.1 | 38,102,949 | 38,102,949 | 0.000 | 0.00% |
| `va/lookup (parts=16)` | 2 | 10,000 | 28.1 | 31.2 | 40.6 | 50.0 | 70,724,484 | 35,362,242 | 0.000 | 0.00% |
| `va/lookup (parts=16)` | 4 | 10,000 | 34.4 | 59.4 | 75.0 | 106.2 | 102,044,070 | 25,511,018 | 0.000 | 0.00% |
| `va/lookup (parts=16)` | 8 | 10,000 | 81.2 | 137.5 | 168.8 | 221.9 | 88,412,444 | 11,051,556 | 0.000 | 0.00% |
| `va/lookup (parts=16)` | 16 | 10,000 | 175.0 | 306.2 | 412.5 | 543.8 | 81,166,772 | 5,072,923 | 0.000 | 0.00% |
| `va/lookup (parts=16)` | 32 | 10,016 | 212.5 | 346.9 | 481.2 | 1,948.6 | 127,638,087 | 3,988,690 | 0.000 | 0.00% |
| `va/lookup (parts=32)` | 1 | 10,000 | 25.0 | 28.1 | 28.1 | 31.3 | 37,799,591 | 37,799,591 | 0.000 | 0.00% |
| `va/lookup (parts=32)` | 2 | 10,000 | 28.1 | 43.8 | 71.9 | 106.2 | 61,942,278 | 30,971,139 | 0.000 | 0.00% |
| `va/lookup (parts=32)` | 4 | 10,000 | 28.1 | 53.1 | 78.1 | 115.6 | 115,423,460 | 28,855,865 | 0.000 | 0.00% |
| `va/lookup (parts=32)` | 8 | 10,000 | 71.9 | 115.6 | 156.2 | 337.5 | 101,400,596 | 12,675,074 | 0.000 | 0.00% |
| `va/lookup (parts=32)` | 16 | 10,000 | 112.5 | 231.2 | 340.6 | 503.1 | 119,760,479 | 7,485,030 | 0.000 | 0.00% |
| `va/lookup (parts=32)` | 32 | 10,016 | 143.8 | 221.9 | 268.8 | 371.9 | 165,323,155 | 5,166,349 | 0.000 | 0.00% |

**Finding (`[VERIFIED]`):** Partitioning directly validates `ADR-009`. At 32 threads, `parts=32` delivers **8.7x higher aggregate throughput** (`165.3M` vs `19.0M ops/s`) and **85.7x lower P99.9 latency** (`371.9 ns` vs `31,888.9 ns`) than `parts=1`, even though reader-only `Cont%` is `0.00%` (because `SRWLOCK` shared-reader atomic increments bounce a single cache line across CCDs when `parts=1` `[INFERRED]`).

---

## 4. Guest VA Metadata Reserve/Release (`parts=16`, Metadata-Only) (`[VERIFIED]`)

Workload: Concurrent 64 KiB `GuestVaManager::reserve()` + `release()` (`batch=8`, zero OS page-table calls).

| Workload | Threads | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | OS/op | Cont% |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `va/metadata_reserve_release` | 1 | 10,000 | 187.5 | 187.5 | 200.0 | 212.5 | 5,302,719 | 5,302,719 | 0.000 | 0.00% |
| `va/metadata_reserve_release` | 2 | 10,000 | 275.0 | 337.5 | 362.5 | 612.5 | 7,191,399 | 3,595,700 | 0.000 | 0.00% |
| `va/metadata_reserve_release` | 4 | 10,000 | 350.0 | 412.5 | 450.0 | 875.0 | 11,132,758 | 2,783,190 | 0.000 | 0.01% |
| `va/metadata_reserve_release` | 8 | 10,000 | 625.0 | 1,375.0 | 1,962.5 | 6,225.1 | 10,209,160 | 1,276,145 | 0.000 | 2.53% |
| `va/metadata_reserve_release` | 16 | 10,000 | 1,012.5 | 12,663.1 | 21,850.1 | 36,488.2 | 5,082,883 | 317,680 | 0.000 | 2.91% |
| `va/metadata_reserve_release` | 32 | 10,016 | 1,012.5 | 32,553.1 | 57,967.5 | 96,131.5 | 4,349,629 | 135,926 | 0.000 | 2.95% |

---

## 5. Apples-to-Apples: `PersistentBackingArena` vs Direct Win32 `VirtualAlloc` (`[VERIFIED]`)

All four workloads allocate a usable `4 KiB` block, write-touch its memory, and deallocate (except Cold-Start, which holds fresh commits until the end of the timed window to force OS chunk commits + demand-zero first-touch).

### 5A. Direct Win32 Baseline (`VirtualAlloc(64K) + Commit(4K) + Touch + VirtualFree`, `batch=1`)

| Workload | Threads | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | OS/op | Cont% |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `direct_win32/alloc_touch_free_4K` | 1 | 10,000 | 2,000.0 | 3,500.0 | 3,800.0 | 5,900.0 | 461,436 | 461,436 | 3.000 | 0.00% |
| `direct_win32/alloc_touch_free_4K` | 2 | 10,000 | 4,700.0 | 7,100.0 | 8,500.0 | 16,400.4 | 396,019 | 198,010 | 3.000 | 0.00% |
| `direct_win32/alloc_touch_free_4K` | 4 | 10,000 | 9,800.0 | 26,800.0 | 47,001.0 | 140,603.5 | 317,545 | 79,386 | 3.000 | 0.00% |
| `direct_win32/alloc_touch_free_4K` | 8 | 10,000 | 33,600.0 | 108,305.0 | 204,700.0 | 407,916.1 | 181,000 | 22,625 | 3.000 | 0.00% |
| `direct_win32/alloc_touch_free_4K` | 16 | 10,000 | 77,000.0 | 311,505.0 | 518,633.0 | 885,831.8 | 144,769 | 9,048 | 3.000 | 0.00% |
| `direct_win32/alloc_touch_free_4K` | 32 | 10,016 | 141,300.0 | 700,475.0 | 1,126,380.0 | 1,702,466.5 | 137,177 | 4,287 | 3.000 | 0.00% |

### 5B. `PersistentBackingArena` Warmed-Up (`4 KiB + touch + free`, `batch=16`)

| Workload | Threads | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | OS/op | Cont% |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `arena/warm_alloc_touch_free_4K` | 1 | 10,000 | 56.2 | 56.2 | 62.5 | 81.3 | 17,759,229 | 17,759,229 | 0.000 | 0.00% |
| `arena/warm_alloc_touch_free_4K` | 2 | 10,000 | 193.8 | 343.8 | 437.5 | 512.5 | 9,792,461 | 4,896,231 | 0.000 | 0.00% |
| `arena/warm_alloc_touch_free_4K` | 4 | 10,000 | 487.5 | 812.5 | 887.5 | 1,043.8 | 7,186,586 | 1,796,647 | 0.000 | 0.00% |
| `arena/warm_alloc_touch_free_4K` | 8 | 10,000 | 593.8 | 1,162.5 | 1,506.3 | 1,981.3 | 11,946,718 | 1,493,340 | 0.000 | 0.00% |
| `arena/warm_alloc_touch_free_4K` | 16 | 10,000 | 2,362.5 | 3,287.5 | 3,718.8 | 6,369.1 | 6,522,040 | 407,628 | 0.000 | 0.00% |
| `arena/warm_alloc_touch_free_4K` | 32 | 10,016 | 3,200.0 | 4,593.8 | 9,166.3 | 183,861.3 | 6,481,773 | 202,555 | 0.000 | 0.00% |

*Arena Telemetry (@16T & @32T):* `reserved=256 MiB`, `committed=32 MiB`, `internal_fragmentation=0 B`, `external_fragmentation_ratio=0.9999` (post-run idle free chunks), `proc_WS=9 MiB`, `proc_Commit=37 MiB`.

### 5C. `PersistentBackingArena` Cold-Start (Fresh `4 KiB` Commits + Touch, `batch=1`)

| Workload | Threads | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | OS/op | Cont% |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `arena/cold_alloc_touch_4K` | 1 | 10,000 | 200.0 | 1,900.0 | 2,100.0 | 4,800.1 | 2,872,738 | 2,872,738 | 0.002 | 0.00% |
| `arena/cold_alloc_touch_4K` | 2 | 10,000 | 200.0 | 2,400.0 | 4,400.0 | 10,500.8 | 3,404,603 | 1,702,302 | 0.002 | 3.83% |
| `arena/cold_alloc_touch_4K` | 4 | 10,000 | 300.0 | 2,700.0 | 3,600.0 | 8,100.4 | 6,146,281 | 1,536,570 | 0.002 | 0.00% |
| `arena/cold_alloc_touch_4K` | 8 | 10,000 | 300.0 | 3,100.0 | 4,700.0 | 19,800.3 | 9,697,440 | 1,212,180 | 0.002 | 0.00% |
| `arena/cold_alloc_touch_4K` | 16 | 10,000 | 500.0 | 4,100.0 | 6,602.0 | 125,708.2 | 10,276,436 | 642,277 | 0.003 | 0.00% |
| `arena/cold_alloc_touch_4K` | 32 | 10,016 | 600.0 | 6,400.0 | 17,300.0 | 217,811.0 | 7,624,848 | 238,276 | 0.003 | 9.91% |

### 5D. `PersistentBackingArena` Sustained Churn (`burst=64×4K=256K > 128K TLC`, `batch=64`)

Workload: Each thread allocates a burst of `64 × 4 KiB` (`256 KiB` > `128 KiB` TLC cap), touches every block, then frees the full burst — forcing central shard spill and refill on every sample.

| Workload | Threads | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | OS/op | Cont% |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `arena/sustained_churn_4K` | 1 | 10,000 | 67.2 | 81.2 | 90.6 | 160.9 | 14,045,776 | 14,045,776 | 0.000 | 0.00% |
| `arena/sustained_churn_4K` | 2 | 10,000 | 128.1 | 176.6 | 278.1 | 359.4 | 14,517,212 | 7,258,606 | 0.000 | 0.00% |
| `arena/sustained_churn_4K` | 4 | 10,000 | 479.7 | 743.8 | 820.3 | 923.5 | 7,968,703 | 1,992,176 | 0.000 | 0.00% |
| `arena/sustained_churn_4K` | 8 | 10,000 | 667.2 | 1,035.9 | 1,776.6 | 3,223.5 | 11,251,026 | 1,406,378 | 0.000 | 0.00% |
| `arena/sustained_churn_4K` | 16 | 10,000 | 1,431.2 | 2,803.2 | 3,143.8 | 3,564.1 | 9,295,611 | 580,976 | 0.000 | 0.00% |
| `arena/sustained_churn_4K` | 32 | 10,016 | 2,642.2 | 4,888.3 | 21,029.8 | 111,940.8 | 8,196,735 | 256,148 | 0.000 | 2.94% |

**Apples-to-Apples Comparison & M1 Cross-Check:**
- Direct Win32 scaling reproduces Foundation Zero's negative scaling curve (`[VERIFIED]`): `461.4K ops/s` (1T) down to `144.8K` (16T) and `137.2K` (32T), with P99.9 exploding to **`1.70 ms`** at 32T (`3.000` OS calls/op).
- `PersistentBackingArena` reduces OS calls/op from `3.000` to **`0.000`** (warmed-up / sustained churn) and **`0.002–0.003`** (cold-start 2 MiB chunk commits), delivering:
  - **38.5x faster** at 1T (`17.76M` vs `461K ops/s`) and **47.3x faster** at 32T (`6.48M` vs `137K ops/s`) on warmed-up alloc+touch+free, with **9.3x lower P99.9** (`183.9 µs` vs `1,702.5 µs`) and **122.9x lower P99** (`9.2 µs` vs `1,126.4 µs`).
  - **55.6x faster** at 32T even on pure **cold-start** fresh commits (`7.62M` vs `137K ops/s`).
  - **59.8x faster** at 32T under **sustained burst churn** exceeding the 128 KiB TLC cap (`8.20M` vs `137K ops/s`, `2.94%` central shard contention, `15.2x` lower P99.9).
- **Honest Optimization Opportunity (`[INFERRED]`):** Despite `0.00%` lock contention on warmed-up TLC hits, per-thread throughput declines from 1T (`17.8M`) to 16T (`6.5M` agg), likely due to shared atomic metric counters (`in_use_bytes` / `thread_cache_bytes` / `MemoryBudgetTracker`) bouncing across cores on every TLC hit. Sharding or lazily flushing telemetry counters is a clear future optimization if arena TLC throughput ever becomes a bottleneck.

---

## 6. Physical `MapViewOfFile3` Map/Unmap & Alias Creation (`64 KiB`, `batch=1`) (`[VERIFIED]`)

| Workload | Threads | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | OS/op | Cont% |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `phys/map_unmap_64K` | 1 | 10,000 | 3,500.0 | 4,900.0 | 5,700.0 | 18,100.0 | 262,528 | 262,528 | 4.013 | 0.00% |
| `phys/alias_create_unmap_64K` | 1 | 10,000 | 3,700.0 | 4,100.0 | 5,900.0 | 11,100.0 | 258,092 | 258,092 | 4.013 | 0.00% |

*Note:* Each map+unmap cycle executes 4 OS primitives (`split_placeholder` + `map_section_view` + `unmap_section_view_preserve_placeholder` + `coalesce_placeholders`). Keeping aliases persistent across frames rather than remapping per draw avoids ~3.7 µs/op of kernel overhead.

---

## 7. Synthetic Host Write-Detection Overhead (`64 KiB` = 16 Pages, `10,000` Samples) (`[VERIFIED]`)

| Workload | Threads | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | OS/op | Section-View Compatible? |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `detect/GetWriteWatch (1 dirty pg)` | 1 | 10,000 | 600.0 | 600.0 | 700.0 | 1,000.0 | 1,621,008 | 1.000 | **No** (`ERROR_INVALID_PARAMETER` = 87 `[VERIFIED]`) |
| `detect/VEH_oneshot (1 dirty pg)` | 1 | 10,000 | 1,900.0 | 1,900.0 | 2,000.0 | 4,500.0 | 519,278 | 2.000 | **Yes** (verified on `MapViewOfFile3` view `[VERIFIED]`) |
| `detect/dirty_scan_u64 (64 KiB)` | 1 | 10,000 | 825.0 | 875.0 | 925.3 | 1,525.1 | 1,199,321 | 0.000 | **Yes** |
| `detect/dirty_scan_avx2 (64 KiB)` | 1 | 10,000 | 650.0 | 675.0 | 775.0 | 1,025.0 | 1,527,248 | 0.000 | **Yes** |

**Section 7 Coherency Gate Conclusion (`ADR-012`):**
1. `GetWriteWatch` is fast (`600 ns`) on private memory but **cannot** be used on `MapViewOfFile3` aliased section views (`os_err=87`).
2. One-shot `VEH` + `VirtualProtect` works reliably on section views (`1,900 ns` P50, `4,500 ns` P99.9 — **3.2x slower than `GetWriteWatch`** per trapped page), confirming it is suitable only for coarse per-epoch trapping, never per-write trapping.
3. AVX2 dirty-page scanning across a `64 KiB` buffer takes **`650 ns` P50** with **zero OS calls and zero faults**, making it competitive with `GetWriteWatch` for small hot aliased buffers (`<= 64 KiB`) while scaling linearly with buffer size for larger resources.
