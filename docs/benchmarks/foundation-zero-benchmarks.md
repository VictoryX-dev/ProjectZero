# Project Zero — Foundation Zero Hardware Benchmark Report

> **Status:** `[VERIFIED]` authentic host hardware measurement from `pz_benchmarks.exe` (`Release` build).
> **Scope Notice:** These measurements establish the Foundation Zero baseline for `pz_core` and `pz_platform_vm` primitives on the host Windows x86-64 system. Project Zero does not yet execute Xbox software.

---

## 1. Host Environment & Detected Capabilities (`[VERIFIED]`)

All hardware and OS capabilities below were queried live at runtime by `pz::core::cpu_features()`, `pz::core::platform_capabilities()`, and `pz::core::MonotonicClock::frequency_hz()`:

| Property | Detected Value |
| :--- | :--- |
| **CPU Vendor** | `AuthenticAMD` |
| **CPU Brand** | `AMD Ryzen 9 9950X3D 16-Core Processor` |
| **Cache Line Size** | `64 bytes` |
| **ISA Support** | `SSE4.2=yes`, `AVX2=yes` (OSXSAVE verified), `AVX-512=yes` (OSXSAVE verified), `BMI2=yes`, `Invariant TSC=yes` |
| **CPU Topology** | `16` physical cores / `32` logical threads / `1` NUMA node |
| **Physical RAM** | `31.19 GiB` |
| **Windows Version** | `10.0 (Build 26300)` (Windows 11 x86-64) |
| **VM Granularity** | Page size: `4096 B` (`4 KiB`), Allocation granularity: `65536 B` (`64 KiB`), Large page min: `2097152 B` (`2 MiB`) |
| **`VirtualAlloc2`** | `Available` (dynamically resolved from `KernelBase.dll`) |
| **VBS State** | `Enabled` |
| **QPC Frequency** | `10,000,000 Hz` (`100 ns` tick resolution) |
| **Compiler & Build** | MSVC `19.42.34436.0` (VS 2022 Community), CMake + Ninja, `Release`, `PZ_WARNINGS_AS_ERRORS=ON` (`clang-cl.exe` is not installed on this host `[VERIFIED]`) |

---

## 2. Measurement Methodology

- **Source:** [benchmarks/foundation_bench.cpp](../../benchmarks/foundation_bench.cpp) built as `pz_benchmarks.exe` in isolated build directory `build/msvc-release`.
- **Timing Source:** `pz::core::MonotonicClock::now()` (overflow-free QPC nanosecond conversion).
- **Warmup & Sampling:** Every workload runs dedicated warmup iterations prior to timed sampling (`100–200` timed samples per workload). Sub-microsecond operations (`math/*`, `diag/*`) execute `2,048–16,384` operations per timed sample to eliminate 100 ns QPC quantization artifacts.
- **Dead-Code Elimination Prevention:** Every benchmark feeds data-dependent results into a volatile sink (`g_dce_sink`) / compiler barrier (`do_not_optimize`) and prints a final checksum (`0x5330e`).
- **Multi-Threaded Scaling:** Uses `std::jthread` workers synchronized at a `std::barrier` after per-thread warmup so all threads enter the timed allocation loop simultaneously.

---

## 3. Single-Threaded Microbenchmark Results (`[VERIFIED]`)

| Benchmark | Mean (ns/op) | Median (ns/op) | P95 (ns/op) | P99 (ns/op) | Throughput (ops/sec) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `vm/alloc_commit_touch_release (64 KiB)` | 13,928.00 | 11,650.00 | 22,000.00 | 27,309.00 | 71,797.8 |
| `vm/alloc_commit_touch_release (1 MiB)` | 100,228.00 | 94,950.00 | 128,305.00 | 128,749.00 | 9,977.3 |
| `vm/reserve_release (64 KiB)` | 842.69 | 837.50 | 987.50 | 1,000.00 | 1,186,679.5 |
| `vm/reserve_release (1 MiB)` | 3,117.69 | 3,050.00 | 3,250.00 | 3,350.37 | 320,750.6 |
| `vm/reserve_release (16 MiB)` | 3,091.06 | 3,075.00 | 3,225.00 | 3,326.37 | 323,513.4 |
| `vm/commit_decommit no-touch (4 KiB)` | 602.12 | 600.00 | 625.00 | 625.00 | 1,660,784.7 |
| `vm/commit_decommit no-touch (64 KiB)` | 686.88 | 675.00 | 700.00 | 700.00 | 1,455,869.0 |
| `vm/commit_touch_decommit (4 KiB)` | 1,531.50 | 1,500.00 | 1,575.00 | 1,676.75 | 652,954.6 |
| `vm/commit_touch_decommit (64 KiB)` | 12,965.75 | 11,600.00 | 21,882.50 | 26,880.25 | 77,126.3 |
| `math/checked_add (u64)` | 0.25 | 0.26 | 0.26 | 0.26 | 3,929,487,948.2 |
| `math/align_up (64 KiB)` | 0.73 | 0.73 | 0.73 | 0.74 | 1,363,628,797.3 |
| `math/validate_subrange` | 0.55 | 0.55 | 0.56 | 0.56 | 1,810,486,767.2 |
| `diag/log filtered-out (fast path)` | 1.84 | 1.84 | 1.86 | 1.99 | 543,470,328.7 |
| `diag/log active (MemoryRingLogSink)` | 56.08 | 55.96 | 57.13 | 59.58 | 17,830,867.9 |

---

## 4. Multi-Threaded Independent Allocation Scaling (`[VERIFIED]`)

Workload: Concurrent `std::jthread` workers each performing independent `64 KiB` `VirtualReservation::reserve` + `4 KiB` `commit` + first-touch write + `release` cycles.

| Threads | Per-Op Mean (ns) | Per-Op Median (ns) | Per-Op P95 (ns) | Per-Op P99 (ns) | Aggregate Ops/sec | Scaling vs. 1T |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 thread | 2,192.97 | 2,200.00 | 2,365.00 | 2,473.00 | 450,228.6 | 1.00x |
| 2 threads | 5,888.67 | 5,800.00 | 6,725.00 | 8,770.00 | 335,341.9 | 0.74x |
| 4 threads | 14,853.52 | 12,500.00 | 29,435.00 | 59,992.00 | 262,968.7 | 0.58x |
| 8 threads | 46,874.02 | 35,800.00 | 123,870.00 | 235,160.00 | 164,948.5 | 0.37x |
| 16 threads | 86,651.22 | 60,400.00 | 244,455.00 | 431,507.00 | 174,963.5 | 0.39x |

---

## 5. Key Empirical Takeaways & Architectural Validation

1. **OS Virtual Memory Contention Validates `ADR-002` & `ADR-003`:**
   - Concurrent `VirtualAlloc` + first-touch + `VirtualFree` exhibits **negative throughput scaling** on Windows (`0.37x–0.39x` aggregate throughput at 8–16 threads, with P99 latency inflating ~174x from `2.47 µs` to `431.5 µs`) due to kernel address-space (VAD) locking and inter-processor TLB shootdowns on page decommit/release (amplified further with VBS `Enabled`).
   - **Actionable Consequence:** Milestones 2+ *must* pre-reserve large persistent VA arenas via `pz::platform::vm` and sub-allocate from thread-local / sharded arenas rather than invoking OS reserve/release or `VirtualProtect` on hot per-frame paths.
2. **Demand-Zero First-Touch Dominates Commit Cost:**
   - `commit` + `decommit` without touching pages takes `~602–687 ns` nearly independent of size (`4 KiB` vs. `64 KiB`), whereas touching all 16 pages of a `64 KiB` commit raises mean latency to `12.97 µs` (`~767 ns` per faulted page) and `1 MiB` (256 pages) to `100.2 µs`.
   - **Actionable Consequence:** Pooling committed pages in persistent arenas and reusing them across epochs eliminates repeated demand-zero page faults.
3. **Overflow-Safe Math Has Near-Zero Overhead:**
   - `checked_add` (`0.25 ns`), `validate_subrange` (`0.55 ns`), and `align_up` (`0.73 ns`) execute in ~1–3 CPU cycles, proving that strict overflow and alignment checking imposes negligible runtime cost.
4. **Lock-Free Fast-Path Diagnostics Confirmed (`ADR-004`):**
   - Filtered-out `DiagnosticsSystem::log()` takes `1.84 ns/op` (`543M ops/sec`) with zero locks and zero allocations—**~30x faster** than active ring-sink logging (`56.08 ns/op`), allowing rich trace/debug instrumentation to remain compiled into release builds safely.
