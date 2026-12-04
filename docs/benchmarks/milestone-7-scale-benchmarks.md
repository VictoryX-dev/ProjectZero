# Project Zero — Milestone 7 Scale, Residency, Async PSO & Contention Benchmark Report

> **Status:** `[VERIFIED]` authentic host hardware measurements from `pz_m7_benchmarks.exe` and `pz_exec_benchmarks.exe` (`Release`, `/W4 /WX`, `DebugLayer=OFF`, `GBV=OFF`, `0` warnings).
> **Baseline Anchor:** Locked Milestone 6 (`v0.6.0-graphics-execution`, commit `de7d8a4e6f2a6bde8c9b090f4dabf3c4f19e3af4`) and Milestone 3 (`v0.3.0-native-execution`, commit `172fdde`).
> **Scope & Honesty Notice (`ADR-007`, `ADR-011`, `ADR-024`, `ADR-027`):** All measurements execute 100% original Project Zero synthetic C++/HLSL workloads (`m7_async_particle_sim_cs.hlsl`, `m7_heavy_scene_vs_ps.hlsl`) and freestanding synthetic PE32+ payloads. **Synthetic workload FPS and P99/P99.9 figures must NEVER be interpreted as retail Xbox game performance.** Production DXR remains deferred to Milestone 10 (`ADR-027`), and `ADR-012`/`ADR-024` Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains deterministically rejected.

---

## 1. Host Environment & Build Configuration (`[VERIFIED]`)

| Property | Detected Value |
| :--- | :--- |
| **CPU** | `AMD Ryzen 9 9950X3D 16-Core Processor` (`16` physical / `32` logical cores, `AVX2=yes`, `AVX-512F=yes`) |
| **OS & Clock** | `Windows 10.0 (Build 26300)`, `QPC = 10,000,000 Hz` (`100 ns` tick) |
| **GPU Adapter** | `AMD Radeon RX 9070 XT` (`VID=0x1002`, `DID=0x7550`, `16,191 MiB` dedicated VRAM) |
| **GPU Features** | `GPU_UPLOAD` heap (`yes`), Enhanced Barriers (`yes`), hardware D3D12 adapter (`allow_software_warp_fallback=false`) |
| **D3D12 Validation** | `DebugLayer=OFF`, `GBV=OFF` (pure Release hardware measurement; Debug Layer + GBV verified separately in Wave 1 tests) |
| **Compiler & Build** | MSVC `19.42.34436.0` (VS 2022 Community), Ninja, DXC (`Windows Kits 10.0.22621.0`), `Release`, `/W4 /WX`, `-Z7` (`clang-cl` not installed on host `[VERIFIED]`) |
| **Sources** | [benchmarks/m7_scale_contention_bench.cpp](../../benchmarks/m7_scale_contention_bench.cpp), [benchmarks/native_exec_bench.cpp](../../benchmarks/native_exec_bench.cpp) |

---

## 2. M6 Parity & M3 Static-TLS Fast-Path Regression Checks (`[VERIFIED]`)

### 2.1 M6-Parity Synthetic Lit Scene (`1080p` & `1440p`, `256` Instanced Objects, Direct Queue)

| Workload (120 timed frames, 16 warmup) | Samples | P50 (µs) | P95 (µs) | P99 (µs) | P99.9 (µs) | Max (µs) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `1920x1080` CPU Record + Submit | 120 | 7.8 | 23.9 | 177.4 | 211.2 | 212.1 |
| `1920x1080` GPU Direct Execution | 117 | 11.4 | 11.8 | 185.3 | 225.1 | 226.0 |
| `1920x1080` Total Frame (uncapped synthetic) | 120 | 24.9 | 60.0 | 221.9 | 246.0 | 249.2 |
| `2560x1440` CPU Record + Submit | 120 | 7.9 | 30.6 | 36.8 | 42.6 | 43.2 |
| `2560x1440` GPU Direct Execution | 117 | 16.8 | 17.4 | 17.5 | 17.5 | 17.5 |
| `2560x1440` Total Frame (uncapped synthetic) | 120 | 30.4 | 65.8 | 122.0 | 140.5 | 142.3 |

### 2.2 M3 `pz_exec_benchmarks` Static-TLS Fast-Path Regression Check (`ADR-032`)

Re-running `pz_exec_benchmarks.exe` after integrating `StaticTlsSlotBank` and `ModuleLoader::ensure_current_thread_tls()` into every `ExecutionEngine` entry confirms **zero measurable fast-path regression** when executing non-TLS modules (`payload_a_minimal.dll`, `payload_f_imports.dll`):

| Benchmark (`10,000` samples) | M3 Baseline (`v0.3.0`) Mean / P50 / Ops/s | M7 Post-Static-TLS Mean / P50 / Ops/s | Delta / Verdict |
| :--- | :--- | :--- | :--- |
| `batch/ExecutionEngine::invoke` (`b=128`) | `117.2 ns` / `116.4 ns` / `8.52M ops/s` | `116.4 ns` / `115.6 ns` / `8.58M ops/s` | `-0.7%` (**No regression**) |
| `batch/invoke_abi_verified (ml64)` (`b=128`) | `126.7 ns` / `126.6 ns` / `7.88M ops/s` | `127.0 ns` / `125.8 ns` / `7.86M ops/s` | `+0.2%` (**No regression**) |
| `batch/guest_to_host_callbacks (3x)` (`b=128`) | `119.1 ns` / `118.8 ns` / `8.38M ops/s` | `118.2 ns` / `118.0 ns` / `8.44M ops/s` | `-0.8%` (**No regression**) |
| `batch/reentrant H->G->H->G (d=1)` (`b=64`) | `238.6 ns` / `235.9 ns` / `4.18M ops/s` | `236.6 ns` / `235.9 ns` / `4.22M ops/s` | `-0.8%` (**No regression**) |
| `loader/load_module (payload_a)` (`b=1`) | `25.7 µs` / `24.8 µs` (`20.0 OS/op`) | `26.1 µs` / `25.2 µs` (`20.0 OS/op`) | `+1.6%` (within OS jitter; identical `20 OS/op`) |
| Post-run leak check | `va=0 B, phys=0 B, backings=0, unwind=0` | `va=0 B, phys=0 B, backings=0, unwind=0` | **0 leaks** |

---

## 3. High-Scale Execution: `4,096` Resources / `8,192` Descriptors / `4,096` Draws (`1T` vs `4T`) (`[VERIFIED]`)

- **Scale Setup:**
  - `4,096` active placed `64 KiB` GPU buffers allocated across **`4` persistent `64 MiB` `ID3D12Heap` slabs (`256 MiB` total)** in **`13.68 ms`** (proving multi-heap placed slab growth beyond slab `0`).
  - `8,192` active shader-visible descriptors (`4,096` SRVs + `4,096` CBVs) populated into the persistent bindless heap region in **`2.20 ms`**.
  - Validated `GuestCommandStream` of `8,192` packets (`4,096` `SetRootConstants` + `4,096` `DrawIndexedInstanced`) validated once in `1,339.3 µs`, then lowered across `100` timed frames (`12` warmup) at `1920x1080` with pre-warmed `CommandContextPool` (`16` contexts).

### 3.1 Measured `1T` vs `4T` Recording & Batch Submission (`Direct` vs `Command IR`)

| Mode (`4,096` draws/frame, `100` timed frames) | Stage | P50 (µs) | P95 (µs) | P99 (µs) | P99.9 (µs) | Max (µs) | Notes |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **Direct `1T`** | CPU Record | **144.6** | 212.2 | 296.2 | 297.8 | 298.0 | Baseline (`1.00×`) |
| **Direct `1T`** | Close + Submit | 9.4 | 15.9 | 30.5 | 46.8 | 48.6 | 1 list `ExecuteCommandLists` |
| **Direct `1T`** | GPU Direct (`97` samples) | 428.7 | 446.5 | 567.9 | 582.0 | 583.5 | Hardware `1080p` `4,096` draws |
| **Direct `4T`** | CPU Record | **51.8** | 90.7 | 102.4 | 105.6 | 105.9 | **`2.79×` speedup** vs `1T` |
| **Direct `4T`** | Close + Submit | 12.9 | 17.2 | 31.1 | 34.1 | 34.4 | Single `ExecuteCommandLists(4)` |
| **Direct `4T`** | GPU Direct (`97` samples) | 428.6 | 518.2 | 553.2 | 565.3 | 566.6 | Identical GPU P50 (`428.6 µs`) |
| **Command IR `1T`** | CPU Record | **49.1** | 72.2 | 94.7 | 95.0 | 95.0 | Linear IR capture only |
| **Command IR `1T`** | Close (IR Replay) + Submit | 154.4 | 204.2 | 335.2 | 343.9 | 344.9 | Replays IR onto `ID3D12GraphicsCommandList` |
| **Command IR `4T`** | CPU Record | **21.9** | 53.3 | 72.6 | 87.4 | 89.0 | **`2.24×` speedup** vs IR `1T` |
| **Command IR `4T`** | Close (IR Replay) + Submit | 164.8 | 181.9 | 291.1 | 337.5 | 342.6 | Replay runs serially unless closed on workers |

### 3.2 Empirical Optimization Proof: Persistent RAII Worker Pool vs. Per-Frame `std::thread`

Initial hardware profiling of `GuestCommandValidator::lower_stream_parallel` exposed a classic real-world threading pitfall: spawning `3` fresh `std::thread`s (`CreateThread` + join) per frame added `~105 µs` of OS overhead, causing `4T` Direct recording to regress to `154.4 µs` (`0.86×` vs `1T`). Replacing per-frame thread creation with a lazily-initialized, RAII-owned `ParallelPool` (`std::atomic::wait`/`notify_all` backed by Windows `WaitOnAddress` with 64-iteration `_mm_pause` spin) eliminated per-frame thread creation completely:

- **Direct `4T` CPU Record:** `154.4 µs` (`0.86×`) -> **`51.8 µs` (`2.79×` speedup over `1T`)**; P99 cut from `222.2 µs` -> **`102.4 µs`** (`2.17×` tighter tail).
- **Command IR `4T` CPU Record:** `133.9 µs` (`0.34×`) -> **`21.9 µs` (`2.24×` speedup over `1T`)**.
- **Architectural Takeaway (`ADR-026`):** For `4,096`-draw workloads, **Direct `4T` lowering (`51.8 + 12.9 = 64.7 µs` total CPU)** outperforms **Command IR `4T` (`21.9 + 164.8 = 186.7 µs` total CPU)** by **`2.89×`** when IR replay executes on the submit thread, validating Project Zero's default Direct-lowering architecture.

---

## 4. Console Memory Pressure Profiles & `GpuResidencyManager` Active Paging (`[VERIFIED]`)

### 4.1 Exact Series S & Series X Guest Memory Budget Enforcement (`ADR-011`, `ADR-033`)

Decimal gigabytes (`GB = 10^9 B`) and binary gibibytes (`GiB = 2^30 B`) are enforced and reported distinctly:

| Console Profile | Guest Physical Capacity | Title-Accessible Budget (Exact Decimal) | Title Budget (Binary GiB) | Overflow Verification |
| :--- | :--- | :--- | :--- | :--- |
| **`SeriesS_7_6GB`** | `10 GiB` (`10,737,418,240 B`) | **`7.6 GB` (`7,600,000,000 B`)** | `7.078 GiB` | `76 × 100 MB` accepted; `+1 B` -> `OutOfMemory` (`YES`) |
| **`SeriesX_13_5GB`** | `16 GiB` (`17,179,869,184 B`) | **`13.5 GB` (`13,500,000,000 B`)** | `12.573 GiB` | `135 × 100 MB` accepted; `+1 B` -> `OutOfMemory` (`YES`) |

### 4.2 Multi-Heap `GpuResidencyManager` Paging Latency (`2×` Soft-Budget Overcommit)

- **Setup:** `16` persistent placed `ID3D12Heap` slabs × `32 MiB` = **`512 MiB`** committed VRAM managed under an explicit **`256 MiB` soft residency cap** (`8` heaps max resident; Heap `0` = `CriticalPinned`, Heaps `1..3` = `High`, Heaps `4..15` = `Normal`/`Low`). Each of `80` timed frames (`8` warmup) activates a rotating `6`-heap working set (`192 MiB`), executes real Copy-queue writes into all `6` resident heaps, records queue fence epochs, and trims LRU idle heaps.
- **Steady-State Residency & Safety Counters:**
  - Steady-state: **`256 MiB` resident (`8` heaps)**, **`256 MiB` evicted (`8` heaps)**, DXGI local usage **`269 MiB`**.
  - Total paging activity: **`253` `MakeResident` ops (`8,096 MiB`)**, **`261` `Evict` ops (`8,352 MiB`)**.
  - Fence safety: **`900` in-flight eviction skips**, **`device_lost = NO`**, `0` GPU page faults / TDRs.

| Residency Metric (`80` timed frames) | Active Frames | P50 (µs) | P95 (µs) | P99 (µs) | P99.9 (µs) | Max (µs) | Per-Heap Average |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `ensure_resident()` total per frame | 80 | 25.4 | 34.2 | 37.9 | 41.5 | 41.9 | Includes `MakeResident` + LRU `trim_to_budget` |
| `ID3D12Device::MakeResident` per frame | 80 | 20.9 | 28.7 | 31.3 | 31.5 | 31.5 | **`8.5 µs` / `32 MiB` heap** (`233` ops measured) |
| `ID3D12Device::Evict` per frame | 80 | 3.7 | 5.5 | 8.9 | 9.9 | 10.0 | **`1.5 µs` / `32 MiB` heap** (`234` ops measured) |

---

## 5. `64-PSO` Cold-Miss Storm: Synchronous Hitch vs. Async `PipelineCache` + Fallback (`[VERIFIED]`)

- **Setup:** `64` distinct, hardware-valid `GraphicsPipelineDesc` permutations of `m7_heavy_scene_vs_ps.hlsl` (`cull_mode`, `wireframe`, `blend_enable`, `depth_enable`, `depth_write`, `dsv_format`) arriving at `1` cold miss per frame across frames `0..63`, rendering `64` draws (`256` instances) at `1280x720` per frame.

| Storm Strategy | Frames | P50 (µs) | P95 (µs) | P99 (µs) | P99.9 (µs) | Max (µs) | PipelineCache Counters |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| **Baseline: Sync Main-Thread Misses** | 64 | 54.6 | 438.8 | **1,087.8** | 1,377.5 | **1,409.7** | `misses=64`, `compile_P50=28.9 µs`, `compile_P99=857.8 µs`, `compile_Max=1,360.8 µs` |
| **Mitigated: Async + Fallback PSO** | 67 | **12.2** | **38.6** | **71.5** | **90.7** | **92.8** | `async_done=64`, `fallback_subs=64`, full drain `1.99 ms` (`67` frames, `2` workers) |

- **Tail-Latency Impact:** Offloading cold PSO compilation to `PipelineCache::compile_graphics_async` with pre-warmed fallback substitution reduced main-thread **P99 frame time by `15.22×`** (`1,087.8 µs` -> `71.5 µs`) and **Max hitch by `15.19×`** (`1,409.7 µs` -> `92.8 µs`), completing all `64` pipelines in `1.99 ms` wall time.

---

## 6. Full-Loop Mixed Workload Under Multi-Queue & CPU Contention (`[VERIFIED]`)

- **Workload Composition (`300` timed frames after `30` warmup, `1920x1080` `RGBA8` + `D32_FLOAT`):**
  - **Async Compute Queue:** `m7_async_particle_sim_cs.hlsl` simulating `4,096` 3D instances (`32 × 128` threads) into triple-buffered UAV/SRV buffers, synchronized to Direct via **GPU-side `direct_queue.wait_for_queue(compute_queue, epoch)`** (`0` CPU stall between queues).
  - **Direct Queue (`4T` Parallel):** `lower_stream_parallel` across `4` threads (`ParallelPool`) + single `submit_batch_and_recycle(4)` issuing `2,048` draws (`2` instances/draw = `4,096` simulated objects) with streamed multi-mip textures.
  - **Copy Queue (`AssetStreamer`):** Live `128×128` 4-mip procedural RGBA8 texture stream-in & fence-safe eviction every `15` frames (`22/22` published, `2,019 KiB` uploaded).
  - **Extended Services (`pz_services`):** `InputService` polling `4` ports + procedural camera curve (`1,320` polls) and `AudioService` mixing `32` stereo `float32` voices (`48 kHz`, `480`-frame `10 ms` quanta) every frame (`330` quanta, `158,400` frames, **`0` underruns**, **`0` overruns**, `peak=0.0182`).
  - **CPU Contention:** `2` background worker threads running continuous floating-point compute loops (`6,679` batches completed concurrently).

### 6.1 Separated Latency Breakdown (`300` Timed Frames)

| Separated Component | Samples | P50 (µs) | P95 (µs) | P99 (µs) | P99.9 (µs) | Max (µs) | Share / Observation |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| **CPU Record + Submit (`4T` Direct + Compute)** | 300 | **60.6** | 101.0 | 123.9 | 143.4 | 145.0 | Persistent pool + batch submit |
| **Services (`Input` 4p + `Audio` 32v mix)** | 300 | **62.5** | 63.8 | 72.1 | 94.6 | 103.5 | Zero allocations, `0` underruns |
| **CPU Sync Stall (frame ring `N-3` wait)** | 300 | **112.1** | 192.5 | 210.2 | 236.2 | 236.4 | Waiting for GPU Direct (`226 µs`) |
| **GPU Direct Execution (`2,048` draws / `4,096` obj)** | 297 | **226.0** | 233.7 | 235.8 | 236.8 | 236.8 | Tight hardware variance (`+4.3%` P99/P50) |
| **GPU Async Compute (`4,096` particle sim)** | 297 | **2.3** | 3.1 | 4.0 | 6.4 | 6.7 | Overlaps with Direct; GPU-side fence wait |
| **Total Frame-to-Frame Time** | 300 | **242.1** | **644.8** | **708.6** | **763.3** | **778.3** | `0.242 ms` P50 / `0.709 ms` P99 / `0.763 ms` P99.9 |

### 6.2 Frame-Time Tail Distribution & Memory Envelope

| Metric | Measured Value (`300` timed frames) |
| :--- | :--- |
| **Frame Time (`P50` / `P95` / `P99` / `P99.9` / `Max`)** | `0.242 ms` / `0.645 ms` / `0.709 ms` / `0.763 ms` / `0.778 ms` |
| **Uncapped Synthetic Frame Rate (`Median`)** | `4,131.4` synthetic frames/s *(synthetic workload — NOT retail Xbox game FPS)* |
| **Synthetic `1%` Low (`P99`-derived / slowest-`1%` mean)** | `1,411.2` / `1,346.4` synthetic frames/s |
| **Synthetic `0.1%` Low (`P99.9`-derived / slowest-`0.1%` mean)** | `1,310.2` / `1,284.9` synthetic frames/s |
| **Host Memory & VRAM** | `WorkingSet = 187 MiB`, `PrivateCommit = 358 MiB`, `DXGI Local VRAM = 99 MiB` |
| **Audio / Input / Streaming Stability** | `0` audio underruns, `0` overruns, `22/22` streamed textures published, `0` device loss |

---

## 7. Summary of Milestone 7 Performance Conclusions (`[VERIFIED]`)

1. **Zero Fast-Path Regressions:** M3 native execution (`ExecutionEngine::invoke` at `116.4 ns` mean, `0` OS calls) and M6 Direct-queue rendering preserve baseline performance with `StaticTlsSlotBank` and M7 telemetry active.
2. **Genuine Multi-Threaded Scaling Requires Worker Reuse:** Eliminating per-frame OS thread creation in `GuestCommandValidator::lower_stream_parallel` turned a `0.86×` slowdown into a **`2.79×` Direct `4T` recording speedup** (`144.6 µs` -> `51.8 µs`) for `4,096` draws across `4,096` placed resources and `8,192` descriptors.
3. **Residency Paging Is Predictable & Fence-Safe:** Under `2×` soft VRAM overcommit (`512 MiB` committed, `256 MiB` soft cap), `GpuResidencyManager` sustains exact `256 MiB` steady-state residency with `8.5 µs` average `MakeResident` and `1.5 µs` average `Evict` per `32 MiB` heap while preventing `900` unsafe in-flight evictions (`device_lost=NO`).
4. **Async PSO Compilation Protects Tail Latency:** Background PSO compilation with fallback substitution cut main-thread **P99 hitch latency by `15.22×`** during a `64-PSO` cold-miss storm.
5. **Multi-Queue + Services Headroom:** Running `4T` Direct (`4,096` simulated objects) + Async Compute + live Copy texture streaming + `32`-voice `48 kHz` audio + `4`-port input + `2` CPU contention threads sustains **`0.242 ms` P50 / `0.709 ms` P99 / `0.763 ms` P99.9** (`< 5%` of a `16.67 ms` 60 Hz budget) with `0` audio underruns and flat memory/VRAM usage.
