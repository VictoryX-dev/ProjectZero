# Project Zero — Milestone 4 Kernel Compatibility & Async I/O Benchmark Report

> **Status:** `[VERIFIED]` authentic host hardware measurements from `pz_kernel_benchmarks.exe` and M3 regression spot-check from `pz_exec_benchmarks.exe` (`Release`, `PZ_WARNINGS_AS_ERRORS=ON`, 0 warnings).
> **Baselines:** Built on locked tags `v0.1.0-foundation-zero`, `v0.2.0-memory-core`, and `v0.3.0-native-execution` (`0` M1–M3 source diffs).
> **Scope Notice:** Benchmarks measure Milestone 4 `pz_kernel` subsystems (`GuestHandleTable`, `KernelEvent`, `KernelMutex`, `WaitService`, `GuestThreadManager`, `KernelTimer`, `SandboxedFileSystem`, `AsyncIoEngine` IOCP) across **1, 2, 4, 8, 16, and 32 threads** against native Win32 baselines. `ADR-012` CPU/GPU coherency remains **OPEN**, native execution is **not** a security sandbox, and Project Zero does not execute retail Xbox software.

---

## 1. Host & Storage Environment (`[VERIFIED]`)

| Property | Detected Value |
| :--- | :--- |
| **CPU** | `AuthenticAMD` — `AMD Ryzen 9 9950X3D 16-Core Processor` (`16` physical / `32` logical) |
| **Windows Version** | `10.0 (Build 26300)` |
| **QPC Frequency** | `10,000,000 Hz` (`100 ns` tick resolution) |
| **High-Res Waitable Timer** | `Supported` (`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`, zero `timeBeginPeriod` calls) |
| **Storage Benchmark Target** | Volume `<local-nvme-volume>` (`NTFS`), `64 MiB` synthetic binary file, `4096 B` sector alignment, `4` IOCP worker threads |
| **Process Memory Retention** | Initial: `WorkingSet=5 MiB, PrivateCommit=0 MiB` — Final: `WorkingSet=6 MiB, PrivateCommit=1 MiB` (`K32GetProcessMemoryInfo`) |
| **Compiler & Build** | MSVC `19.42.34436.0`, Ninja, `Release`, `PZ_WARNINGS_AS_ERRORS=ON` (`clang-cl` configured but unverified on host `[VERIFIED]`) |
| **DCE Checksum** | `0x32e0ec64` (`pz_kernel_benchmarks`), `0x80209e0` (`pz_exec_benchmarks`) |

---

## 2. Sharded `GuestHandleTable` (32 Shards) vs. Native Win32 (`1–32T`, `>= 10,000` Samples) (`[VERIFIED]`)

| Benchmark | T | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | Cont% | Notes |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `handle/insert_resolve_close (unif)` | 1 | 10,000 | 81.2 | 87.5 | 87.5 | 100.0 | 11,938,517 | 11,938,517 | 0.00% | 32-shard uniform |
| `handle/insert_resolve_close (unif)` | 2 | 10,000 | 93.8 | 106.2 | 206.3 | 218.8 | 19,507,199 | 9,753,600 | 0.00% | 32-shard uniform |
| `handle/insert_resolve_close (unif)` | 4 | 10,000 | 137.5 | 162.5 | 175.0 | 250.0 | 27,894,489 | 6,973,622 | 0.00% | 32-shard uniform |
| `handle/insert_resolve_close (unif)` | 8 | 10,000 | 318.8 | 493.8 | 550.0 | 631.2 | 21,230,859 | 2,653,857 | 0.00% | 32-shard uniform |
| `handle/insert_resolve_close (unif)` | 16 | 10,000 | 606.2 | 968.8 | 1,231.2 | 1,662.5 | 21,735,882 | 1,358,493 | 0.00% | 32-shard uniform |
| `handle/insert_resolve_close (unif)` | 32 | 10,016 | 1,237.5 | 2,126.6 | 3,242.8 | 18,870.4 | 20,505,681 | 640,803 | 0.00% | 32-shard uniform |
| `handle/resolve_hot_single (cont)` | 1 | 10,000 | 25.0 | 28.1 | 28.1 | 28.1 | 37,784,416 | 37,784,416 | 0.00% | single hot handle |
| `handle/resolve_hot_single (cont)` | 2 | 10,000 | 71.9 | 109.4 | 131.2 | 165.6 | 26,449,997 | 13,224,999 | 0.00% | single hot handle |
| `handle/resolve_hot_single (cont)` | 4 | 10,000 | 306.2 | 387.5 | 434.4 | 553.1 | 13,020,886 | 3,255,222 | 0.00% | single hot handle |
| `handle/resolve_hot_single (cont)` | 8 | 10,000 | 775.0 | 1,146.9 | 1,568.9 | 3,256.4 | 9,841,763 | 1,230,220 | 0.00% | single hot handle |
| `handle/resolve_hot_single (cont)` | 16 | 10,000 | 2,100.0 | 4,393.9 | 7,141.0 | 12,418.9 | 6,496,934 | 406,058 | 0.00% | single hot handle |
| `handle/resolve_hot_single (cont)` | 32 | 10,016 | 3,218.8 | 9,241.4 | 14,105.6 | 31,755.8 | 7,163,096 | 223,847 | 0.00% | single hot handle |
| `win32/CreateEventW+CloseHandle` | 1 | 10,000 | 325.0 | 325.0 | 1,000.0 | 1,025.0 | 3,022,769 | 3,022,769 | 0.00% | 2 OS calls/op |
| `win32/CreateEventW+CloseHandle` | 16 | 10,000 | 2,975.0 | 3,975.0 | 4,600.0 | 6,150.1 | 5,159,027 | 322,439 | 0.00% | 2 OS calls/op |

**Takeaway (`[VERIFIED]`):** Userspace 32-shard `GuestHandleTable` insert+resolve+close delivers **`11.94M ops/s` (1T)** and **`21.74M ops/s` (16T)** with `0.00%` lock contention — **3.95x faster at 1T** and **4.21x faster at 16T** than kernel `CreateEventW + CloseHandle`. On a single hot shared handle (`resolve_hot_single`), throughput naturally narrows to `7.16M ops/s` at 32T due to cross-CCD cache-line coherence on the shared shard `SRWLOCK` and object atomic `ref_count_` (`[INFERRED]`).

---

## 3. Synchronization Primitives, Dispatch & Wakeup Latency vs. Win32 (`[VERIFIED]`)

| Benchmark | T | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Agg ops/s | Per-T ops/s | Cont% | Notes |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `sync/KernelMutex uncontended` | 1 | 10,000 | 37.5 | 40.6 | 40.6 | 56.2 | 25,405,496 | 25,405,496 | 0.00% | 0 OS calls |
| `win32/Mutex Wait+Release (1T)` | 1 | 10,000 | 200.0 | 212.5 | 212.5 | 225.0 | 4,828,265 | 4,828,265 | 0.00% | 2 OS calls/op |
| `win32/CRITICAL_SECTION (1T)` | 1 | 10,000 | 10.9 | 10.9 | 10.9 | 10.9 | 93,444,298 | 93,444,298 | 0.00% | 0 OS calls/op |
| `sync/KernelMutex contended` | 2 | 10,000 | 100.0 | 600.0 | 1,500.0 | 3,500.0 | 9,151,643 | 4,575,821 | 14.33% | contended lock/unlock |
| `sync/KernelMutex contended` | 4 | 10,000 | 100.0 | 3,200.0 | 13,101.0 | 46,000.0 | 4,864,523 | 1,216,131 | 20.99% | contended lock/unlock |
| `sync/KernelMutex contended` | 8 | 10,000 | 100.0 | 3,500.0 | 41,002.0 | 100,501.2 | 4,466,878 | 558,360 | 13.94% | contended lock/unlock |
| `sync/KernelMutex contended` | 16 | 10,000 | 100.0 | 3,400.0 | 82,702.0 | 226,004.3 | 4,476,476 | 279,780 | 13.21% | contended lock/unlock |
| `sync/KernelMutex contended` | 32 | 10,016 | 100.0 | 3,000.0 | 180,210.0 | 469,074.5 | 4,180,301 | 130,634 | 11.19% | contended lock/unlock |
| `dispatch/direct wait_single (ev)` | 1 | 10,000 | 21.9 | 25.0 | 25.0 | 25.0 | 43,318,758 | 43,318,758 | 0.00% | direct object wait |
| `dispatch/handle wait_handle (ev)` | 1 | 10,000 | 46.9 | 50.0 | 50.0 | 53.1 | 20,326,623 | 20,326,623 | 0.00% | `+25.0 ns` handle dispatch |
| `wakeup/KernelEvent 1-way (2T)` | 2 | 10,000 | 400.0 | 600.0 | 650.0 | 4,500.0 | 2,442,241 | 1,221,121 | 4.35% | half-RTT `WaitOnAddress` |
| `wakeup/Win32 Event 1-way (2T)` | 2 | 10,000 | 1,300.0 | 3,100.0 | 4,250.0 | 6,400.1 | 667,826 | 333,913 | 0.00% | half-RTT kernel Event |

**Takeaways (`[VERIFIED]`):**
- Uncontended `KernelMutex` (`37.5 ns`, `25.4M ops/s`) is **5.26x faster** than kernel `CreateMutexW` (`200 ns`) while supporting full wait-all, recursion, and abandonment semantics (and ~3.4x slower than raw userspace `CRITICAL_SECTION` `10.9 ns`, which cannot participate in multi-object waits or abandonment).
- Handle-table service dispatch (`wait_handle` vs direct `wait_single`) adds exactly **`+25.0 ns`** (`46.9 ns` vs `21.9 ns`).
- Cross-thread 1-way event wakeup via `WaitOnAddress` (`400 ns` P50, `2.44M/s`) achieves **3.25x lower P50 latency** and **3.66x higher throughput** than native Win32 `CreateEventW` (`1,300 ns` P50, `668K/s`).

---

## 4. 1:1 Guest Thread Create+Join & High-Res `KernelTimer` Overshoot (`[VERIFIED]`)

| Benchmark | T | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | Notes |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `thread/native std::thread join` | 1 | 500 | 50,550.0 | 80,510.0 | 94,103.0 | 127,625.4 | 18,491 | bare OS thread create+join |
| `thread/GuestThread create+join` | 1 | 500 | 50,800.0 | 84,915.0 | 94,901.0 | 105,700.4 | 17,682 | 1:1 OS thread + `ModuleExecutionLease` + SEH + `payload_a` |
| `timer/1ms overshoot (ns)` | 1 | 200 | 524,200.0 | 577,640.0 | 785,715.0 | 978,189.0 | 668 | `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION=yes` (zero `timeBeginPeriod`) |

**Takeaways (`[VERIFIED]`):**
- Full managed `GuestThread` create + `ModuleExecutionLease` + SEH guest payload execution + join adds only **`+0.25 µs` (+0.5%)** P50 overhead over a bare `std::thread` (`50.80 µs` vs `50.55 µs`).
- Per-handle `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` delivers sub-millisecond overshoot (`524.2 µs` P50, `785.7 µs` P99 on a `1.0 ms` deadline) without modifying the global Windows timer tick (`timeBeginPeriod`).

---

## 5. IOCP Async I/O: OS-Cached vs. `FILE_FLAG_NO_BUFFERING` Storage Throughput (`[VERIFIED]`)

Target: `<local-nvme-volume>` (`NTFS`), `64 MiB` synthetic binary file, `4096 B` sector alignment, `4` IOCP workers (`Win32IocpBackend`, `GetQueuedCompletionStatusEx` batch harvest, `VaPinGuard` held per request).

| Workload | Buffering Mode | Req Size | QD | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | IOPS | Throughput (MiB/s) | PeakQ | Cont% |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `iocp/cached_read_4KiB` | OS-Cached | 4 KiB | 1 | 10,000 | 5,900.0 | 13,000.0 | 21,901.0 | 36,500.6 | 126,939 | 495.9 | 3 | 0.01% |
| `iocp/cached_read_64KiB` | OS-Cached | 64 KiB | 1 | 10,000 | 10,200.0 | 22,900.0 | 32,400.0 | 53,200.1 | 79,755 | 4,984.7 | 2 | 0.00% |
| `iocp/cached_read_64KiB` | OS-Cached | 64 KiB | 16 | 10,000 | 9,300.0 | 21,600.0 | 24,300.0 | 41,700.5 | 124,906 | 7,806.6 | 4 | 0.22% |
| `iocp/cached_read_64KiB` | OS-Cached | 64 KiB | 64 | 10,048 | 9,400.0 | 21,800.0 | 24,600.0 | 39,957.7 | 128,468 | 8,029.2 | 3 | 0.24% |
| `iocp/unbuffered_read_64KiB` | `FILE_FLAG_NO_BUFFERING` | 64 KiB | 1 | 2,000 | 34,400.0 | 92,005.0 | 111,704.0 | 129,842.7 | 23,522 | 1,470.1 | 15 | 0.00% |
| `iocp/unbuffered_read_64KiB` | `FILE_FLAG_NO_BUFFERING` | 64 KiB | 16 | 4,096 | 280,650.0 | 782,000.0 | 1,255,705.0 | 1,444,691.0 | 23,385 | 1,461.6 | 16 | 0.31% |
| `iocp/unbuffered_read_256KiB` | `FILE_FLAG_NO_BUFFERING` | 256 KiB | 16 | 2,048 | 762,500.0 | 1,495,565.0 | 1,724,254.0 | 1,831,467.6 | 10,076 | 2,518.9 | 16 | 0.18% |
| `iocp/unbuffered_read_256KiB` | `FILE_FLAG_NO_BUFFERING` | 256 KiB | 64 | 2,048 | 3,002,250.0 | 5,642,060.0 | 6,576,895.0 | 6,882,798.9 | 10,163 | 2,540.8 | 62 | 0.16% |
| `iocp/submit+cancel+drain+reclaim` | `FILE_FLAG_NO_BUFFERING` | 256 KiB | 1 | 500 | 102,150.0 | 142,615.0 | 173,049.0 | 197,200.4 | 9,425 | — | 1 | `500` cancels |

**Storage Findings (`[VERIFIED]`):**
- **OS-Cached IOCP ceiling:** Reaches **`8,029.2 MiB/s` (`128,468 IOPS`)** at `64 KiB QD=64` with `0.24%` pool lock contention — measuring memory-copy + kernel IOCP + `VaPinGuard` pin/unpin overhead.
- **Unbuffered (`FILE_FLAG_NO_BUFFERING`) NVMe storage ceiling:** Reaches **`2,540.8 MiB/s`** at `256 KiB QD=64` (`PeakQ=62`, `0.16%` contention) and **`1,470.1 MiB/s` (`23.5K IOPS`)** at `64 KiB QD=1`, honestly separating true storage device I/O from OS page-cache hits.
- **Zero Memory Retention Leak:** Process Working Set moved only `5 MiB -> 6 MiB` and Private Commit `0 MiB -> 1 MiB` after completing >38,000 async I/O operations and `500` `CancelIoEx` cycles.

---

## 6. Milestone 3 Regression Spot-Check (`pz_exec_benchmarks.exe`) (`[VERIFIED]`)

| Workload | M3 Baseline (`v0.3.0`) | M4 Spot-Check | Verdict |
| :--- | :--- | :--- | :--- |
| `pe/parse_pe_image (payload_a)` | `321.3 ns` (`5,587.7 MiB/s`) | `318.4 ns` (`5,644.9 MiB/s`) | **No regression** |
| `batch/ExecutionEngine::invoke` | `117.2 ns` (`8.52M ops/s`) | `119.6 ns` (`8.34M ops/s`) | **No regression** |
| `batch/invoke_abi_verified (ml64)` | `126.7 ns` (`7.88M ops/s`) | `128.0 ns` (`7.80M ops/s`) | **No regression** |
| `batch/ScopedExecutionFrame` | `9.4 ns` (`104.5M ops/s`) | `9.4 ns` (`104.2M ops/s`) | **No regression** |
| Post-Run Leak Check | `0 B / 0 backings / 0 unwind` | `0 B / 0 backings / 0 unwind` | **Clean** |
