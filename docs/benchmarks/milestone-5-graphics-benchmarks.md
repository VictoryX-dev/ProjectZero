# Project Zero — Milestone 5 Direct3D 12 Graphics Foundation Benchmark Report

> **Status:** `[VERIFIED]` authentic host hardware measurements from `pz_graphics_benchmarks.exe` built against final patched `pz_graphics`.
> **Baselines:** Built on locked tags `v0.1.0-foundation-zero`, `v0.2.0-memory-core`, `v0.3.0-native-execution`, and `v0.4.0-kernel-compatibility` (`0` M1–M4 source diffs).
> **Scope & Honesty Notice (`ADR-007`):** All workloads below are **synthetic Direct3D 12 subsystem microbenchmarks and compute/transfer pipelines** comparing `pz_graphics` against a minimal raw native Direct3D 12 baseline. They **must NOT be interpreted as retail Xbox game FPS**. Project Zero Milestone 5 is a vendor-neutral D3D12 graphics foundation (`ADR-023`–`ADR-026`) and does **not** execute retail Xbox software, Xbox shader translation, or GDK presentation stacks. `ADR-012` / `ADR-024` Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains **explicitly unsupported and open** (verified deterministically rejected with `ErrorCategory::UnsupportedFeature` prior to the coherency suite).

---

## 1. Host CPU, OS & GPU Hardware Environment (`[VERIFIED]`)

| Property | Detected Value |
| :--- | :--- |
| **CPU** | `AuthenticAMD` — `AMD Ryzen 9 9950X3D 16-Core Processor` (`16` physical / `32` logical) |
| **Windows Version** | `10.0 (Build 26300)` |
| **QPC Frequency** | `10,000,000 Hz` (`100 ns` tick resolution) |
| **GPU Adapter** | **AMD Radeon RX 9070 XT** (`Vendor=0x1002`, `Device=0x7550`, `16,191 MiB` / `15.81 GiB` dedicated VRAM, `Software=no`) selected via vendor-neutral `IDXGIFactory6::EnumAdapterByGpuPreference(DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE)` |
| **D3D12 Capabilities** | Feature Level `12_2` (`0xc200`), Shader Model `6.7` (`0x67`), `GPU_UPLOAD` Heap=`yes`, `ReBAR L1` CPU-Visible=`yes`, Enhanced Barriers=`yes` |
| **DXGI Local VRAM Budget** | `Budget=15,419 MiB`, `Initial Usage=13 MiB` (`IDXGIAdapter3::QueryVideoMemoryInfo`) |
| **Debug / Validation Layers** | `DebugLayer=OFF`, `GPU-Based Validation=OFF`, `DRED=OFF` (authentic Release production measurement; Debug Layer + GBV + DRED verified separately in unit/integration tests) |
| **Execution Environment** | isolated build environment (`isolated build environment`) — live `\Device\DxgKrnl` hardware execution succeeded without sandbox bypass |
| **Process Memory (`K32GetProcessMemoryInfo`)** | Initial (pre-`GraphicsRuntime::create`): `WorkingSet=6 MiB, PrivateCommit=1 MiB` — Final (post-`GraphicsRuntime::shutdown`): `WorkingSet=145 MiB, PrivateCommit=222 MiB` *(includes persistent Windows D3D12/DXGI/AMD UMD DLL images & driver-cached allocations retained in process until exit; COM leak checks are enforced at 0 live objects under Debug Layer in `pz_graphics_tests`)* |
| **Compiler & Build** | MSVC `19.42.34436.0`, Ninja, `Release`, `PZ_WARNINGS_AS_ERRORS=ON`, `dxc.exe` (`Windows Kits 10.0.22621.0`). `clang-cl` is configured in CMake but **unverified on host** (`[VERIFIED]` — not installed on machine) |
| **DCE Checksum** | `0x49a0` |

---

## 2. Resource Creation vs. Placed Suballocation: Raw D3D12 vs. `pz_graphics` (`[VERIFIED]`)

Compares individual `CreateCommittedResource` calls (raw D3D12 vs. `pz::graphics::GpuMemoryManager` committed wrapper) against `pz::graphics::GpuMemoryManager` **placed resource suballocation** inside a persistent `64 MiB` `ID3D12Heap` (`64 KiB`-aligned, `ADR-023`).

| Workload | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | Extra |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `raw_d3d12/committed_buf (64KiB)` | 1,000 | 487,900.0 | 582,740.0 | 688,519.0 | 743,918.3 | 2,022 | bare `CreateCommittedResource` |
| `pz/committed_buf (64KiB)` | 1,000 | 503,200.0 | 609,215.0 | 687,752.0 | 805,506.2 | 1,970 | `+3.1%` P50 vs raw |
| `pz/placed_suballoc (64KiB)` | 1,000 | **800.0** | **800.0** | **800.0** | **900.0** | **1,257,387** | `frag=0.000`, `heap=64MiB` |
| `raw_d3d12/committed_buf (1MiB)` | 1,000 | 504,000.0 | 610,405.0 | 664,406.0 | 762,677.6 | 1,946 | bare `CreateCommittedResource` |
| `pz/committed_buf (1MiB)` | 1,000 | 510,750.0 | 614,445.0 | 695,011.0 | 787,413.7 | 1,924 | `+1.3%` P50 vs raw |
| `pz/placed_suballoc (1MiB)` | 1,000 | **800.0** | **800.0** | **800.0** | **800.1** | **1,264,702** | `frag=0.000`, `heap=64MiB` |

**Takeaways (`[VERIFIED]`):**
- `pz_graphics` committed buffer wrapper adds minimal overhead (`+1.3%–3.1%` P50) over raw WDDM kernel/UMD `CreateCommittedResource` (`~488–511 µs` per call, `~2,000 ops/sec`).
- Persistent `64 MiB` placed-heap suballocation reduces P50 allocation latency to **`800 ns` (`1.26M ops/sec` at both `64 KiB` and `1 MiB`)** — a **610×–630× speedup** over `CreateCommittedResource` with `0.000` steady-state heap fragmentation, directly validating `ADR-023`.

> **Section 14 Methodology Clarification (`ADR-031`, added in Milestone 6):** The `pz/placed_suballoc` rows above measure **heap block suballocation + `ID3D12Device::CreatePlacedResource` inside an already-resident persistent `64 MiB` `ID3D12Heap`** (with zero per-allocation WDDM `MakeResident` syscall and zero GPU buffer data upload/clear). They **must NOT** be conflated with full OS-resident resource creation + initialization. Milestone 6 (`docs/benchmarks/milestone-6-execution-benchmarks.md`) explicitly separates and benchmarks all **6 distinct cost layers**: (1) heap metadata block suballocation only, (2) `ID3D12Device::CreatePlacedResource` in a pre-resident heap, (3) `ID3D12Device::CreateCommittedResource` (implicit heap + `MakeResident`), (4) resource creation + GPU upload/clear data initialization, (5) explicit `MakeResident`/`Evict` residency transitions, and (6) deferred `RetirementManager` reclamation.

---

## 3. Descriptor Staging Allocation & Shader-Visible Transient Publication (`[VERIFIED]`)

Measures 40-bit generation-validated CPU descriptor pool allocate + `CreateShaderResourceView` + free (`batch=16`) and contiguous shader-visible ring publication (`CopyDescriptorsSimple`, fence-gated tail reclamation, `ADR-025`).

| Workload | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | Notes |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `desc/cpu_alloc+srv+free (batch=16)` | 10,000 | **75.0** | 81.2 | 81.2 | 81.2 | **12,792,529** | per-op (`alloc` + `CreateSRV` + `free`) |
| `desc/publish_transient (1 descs)` | 10,000 | 212.5 | 225.0 | 225.0 | 425.0 | 4,512,483 | 1-descriptor table publish |
| `desc/publish_transient (4 descs)` | 10,000 | 262.5 | 262.5 | 275.0 | 562.5 | 3,753,542 | 4-descriptor table publish (`65.6 ns/desc`) |
| `desc/publish_transient (16 descs)` | 10,000 | 450.0 | 462.5 | 462.5 | 762.5 | 2,172,667 | 16-descriptor table publish (`28.1 ns/desc`) |

**Takeaway (`[VERIFIED]`):** Generation-validated CPU staging descriptor allocation + SRV creation + free executes in **`75.0 ns` P50 (`12.79M ops/sec`)**. Transient shader-visible descriptor table publication scales cleanly from `212.5 ns` (1 descriptor) to `450.0 ns` (16 descriptors, `28.1 ns/desc` amortized) with deterministic FIFO fence-gated ring safety (`ADR-025`).

---

## 4. Command Recording: Raw D3D12 vs. `DirectD3d12CommandRecorder` vs. `LinearCommandIrRecorder` (`[VERIFIED]`)

Each sample records `N` mixed compute commands (root 32-bit constants, resource state transitions, UAV barriers, compute dispatches) including `Reset` and `Close` (`ADR-026`). Multi-threaded (`4T`) tests run 4 independent threads recording simultaneously onto separate `CommandContextPool` leases with zero shared lock contention on the recording path.

| Workload | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Lists/sec (Agg) | vs. Raw D3D12 P50 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `rec/raw_d3d12 (64 cmds, 1T)` | 1,000 | 8,100.0 | 8,200.0 | 8,300.0 | 12,718.5 | 122,594 | baseline (`1.00×`) |
| `rec/pz_direct (64 cmds, 1T)` | 1,000 | 8,900.0 | 9,000.0 | 9,100.0 | 41,579.1 | 109,930 | `+9.9%` (`1.10×`) |
| `rec/pz_command_ir (64 cmds, 1T)` | 1,000 | 9,900.0 | 9,900.0 | 10,000.0 | 16,629.9 | 100,526 | `+22.2%` (`1.22×`) |
| `rec/raw_d3d12 (256 cmds, 1T)` | 1,000 | 30,300.0 | 30,700.0 | 33,503.0 | 38,000.8 | 32,798 | baseline (`1.00×`) |
| `rec/pz_direct (256 cmds, 1T)` | 1,000 | 32,700.0 | 33,000.0 | 34,900.0 | 35,800.0 | 30,487 | `+7.9%` (`1.08×`) |
| `rec/pz_command_ir (256 cmds, 1T)` | 1,000 | 36,500.0 | 36,700.0 | 38,800.0 | 39,800.2 | 27,337 | `+20.5%` (`1.20×`) |
| `rec/raw_d3d12 (1024 cmds, 1T)` | 1,000 | 118,200.0 | 120,400.0 | 121,401.0 | 124,229.5 | 8,445 | baseline (`1.00×`) |
| `rec/pz_direct (1024 cmds, 1T)` | 1,000 | 127,900.0 | 129,900.0 | 131,001.0 | 167,803.5 | 7,798 | `+8.2%` (`1.08×`) |
| `rec/pz_command_ir (1024 cmds, 1T)` | 1,000 | 143,100.0 | 145,705.0 | 216,000.0 | 217,906.3 | 6,893 | `+21.1%` (`1.21×`) |
| `rec/pz_direct (256 cmds, 4T)` | 1,000 | 32,400.0 | 34,000.0 | 65,301.0 | 480,512.1 | **111,821** | **3.67×** vs 1T (`32.4 µs` per-T P50) |
| `rec/pz_command_ir (256 cmds, 4T)` | 1,000 | 36,500.0 | 37,100.0 | 42,403.0 | 111,504.7 | **107,753** | **3.94×** vs 1T (`36.5 µs` per-T P50) |

**Takeaways (`[VERIFIED]`):**
- **`DirectD3d12CommandRecorder` stays within `+7.9%–9.9%` P50 of raw native `ID3D12GraphicsCommandList`** across 64–1,024 commands (`~125 ns/cmd` at 1,024 commands), paying only virtual dispatch plus conservative explicit barrier batching.
- **`LinearCommandIrRecorder` adds `+11.2%–11.9%` over `DirectD3d12CommandRecorder` (`+20.5%–22.2%` vs. raw D3D12)** due to contiguous byte-stream packet serialization + replay. This empirically validates `ADR-026`: **Direct D3D12 lowering remains the default**, while `LinearCommandIrRecorder` stays strictly opt-in (`enable_experimental_command_ir`) for replay/diagnostics.
- **4-thread parallel recording scales almost linearly (`3.67×` Direct, `3.94×` IR)** with virtually identical per-thread P50 latency (`32.4 µs` vs. `32.7 µs` 1T Direct; `36.5 µs` vs. `36.5 µs` 1T IR), confirming zero hot-path recording contention.

---

## 5. Queue Submission, Cross-Queue GPU Wait & RX 9070 XT Compute Timestamps (`[VERIFIED]`)

Compares raw `ExecuteCommandLists + Signal` (2-frame-in-flight ring) against `CommandContextPool::submit_and_recycle` (atomic `ExecuteCommandLists + Signal` under Level 0.6 lock, `UINT64_MAX` device-loss guard, `MultiDomainTimelineHost` tracking, and fence-gated allocator recycling), plus a full **Copy Queue -> GPU-side `ID3D12CommandQueue::Wait` -> Async Compute Queue (`buffer_hash_cs` DXIL CS_6_0 over `64 KiB`) -> `GpuTimestampProfiler` hardware timestamp resolve** pipeline.

| Workload | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | Hardware GPU Timestamp / Extra |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `queue/raw_d3d12 submit+signal (2FiF)` | 1,000 | 800.0 | 800.0 | 1,401.0 | 6,902.1 | 1,200,480 | bare `ExecuteCommandLists` + `Signal` |
| `queue/pz_submit_and_recycle (2FiF)` | 1,000 | 1,000.0 | 1,100.0 | 2,902.0 | 5,920.4 | 441,462 | `+200 ns` P50 (lock + guard + timeline + recycle) |
| `xqueue/Copy->Compute(64K hash)+TS` | 200 | 176,400.0 | 217,410.0 | 341,258.0 | 565,448.0 | 5,566 | **RX 9070 XT GPU Compute P50 = `2,440 ns` (`2.44 µs`), P99 = `3,041 ns`** |

**Takeaway (`[VERIFIED]`):** `pz_graphics` queue submission adds just **`+200 ns` P50** over bare `ExecuteCommandLists + Signal`. On the live cross-queue Copy -> Compute pipeline, full CPU-to-GPU-to-CPU round-trip latency is `176.4 µs` P50 (dominated by WDDM submission & CPU event wakeup), while the actual RX 9070 XT hardware compute kernel execution measured via `ID3D12QueryHeap(TIMESTAMP)` + `GetTimestampFrequency` completes in **`2.44 µs` P50 (`3.04 µs` P99)**.

---

## 6. PCIe Upload & Readback Bandwidth via Dedicated Copy Queue (`[VERIFIED]`)

Measures end-to-end synchronous Copy Queue transfers (`64 KiB`, `1 MiB`, `16 MiB`).
- **`upload_ring->VRAM`**: Includes CPU `std::memcpy` into the write-combined persistent `UPLOAD` ring slice + Copy Queue DMA to `DEFAULT` VRAM + `seal_upload_slice` + CPU fence wait + reclaim.
- **`VRAM->readback`**: Includes Copy Queue DMA from `DEFAULT` VRAM to `READBACK` heap + CPU fence wait + reclaim + 2-byte checksum spot read (anti-DCE).

| Workload | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | Effective Throughput |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `bw/upload_ring->VRAM (64KiB)` | 300 | 87,500.0 | 125,510.0 | 142,880.0 | 272,168.6 | 10,922 | `0.67 GiB/s` *(latency-bound)* |
| `bw/VRAM->readback (64KiB)` | 300 | 78,350.0 | 110,565.0 | 209,626.0 | 274,069.0 | 11,860 | `0.72 GiB/s` *(latency-bound)* |
| `bw/upload_ring->VRAM (1MiB)` | 300 | 133,250.0 | 166,740.0 | 199,363.0 | 329,224.7 | 7,158 | `6.99 GiB/s` |
| `bw/VRAM->readback (1MiB)` | 300 | 95,800.0 | 129,015.0 | 165,954.0 | 230,226.7 | 9,842 | `9.61 GiB/s` |
| `bw/upload_ring->VRAM (16MiB)` | 100 | 1,019,100.0 | 1,115,610.0 | 1,309,646.0 | 1,367,204.6 | 966 | **`15.09 GiB/s`** *(CPU `memcpy` + DMA)* |
| `bw/VRAM->readback (16MiB)` | 100 | 425,200.0 | 454,045.0 | 469,198.0 | 477,929.8 | 2,346 | **`36.65 GiB/s`** *(PCIe DMA)* |

**Takeaway (`[VERIFIED]`):** Small `64 KiB` synchronous transfers are dominated by `~78–88 µs` WDDM submission + fence wakeup round-trip latency, underscoring why batching/pipelining transfers is essential on discrete PC GPUs. At `16 MiB`, pure Copy-Queue VRAM-to-RAM DMA reaches **`36.65 GiB/s`** (`425.2 µs` P50), while end-to-end CPU-`memcpy`-into-`UPLOAD`-ring + DMA reaches **`15.09 GiB/s`** (`1.02 ms` P50) because it also pays full `16 MiB` CPU-to-write-combined-RAM copy latency on the critical path (`[INFERRED]`).

---

## 7. `ADR-012` / `ADR-024` Coherency Classes & Multi-Domain Retirement (`[VERIFIED]`)

- **Class 7 Negative Verification (`[VERIFIED]`):** `GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased` was explicitly passed to `GpuCoherencyManager::register_resource` and deterministically rejected with `ErrorCategory::UnsupportedFeature` prior to running the benchmark suite.
- **Coherency Cadence Note:** Each coherency benchmark runs `500` iterations (`4 KiB` CPU write -> `prepare_gpu_access` -> Direct Queue submit), performing a synchronous `wait_for_epoch_cpu` + `poll_and_reclaim` drain every 8th iteration (`(i & 7) == 7`, i.e., `12.5%` of iterations). Accordingly, **P50 reflects the pipelined per-iteration submission cost**, while **P95/P99 reflect the periodic CPU fence drain**.
- **`up=` Accounting Note:** Iteration 0 performs the initial full-buffer synchronization for tracked coherency classes (`64 KiB`, `1 MiB`, or `4 KiB`), while iterations `1..499` upload only detected dirty ranges/chunks.

| Workload | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | Telemetry (`up` / `VP` / `faults`) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `retire/multi_domain retire+poll` | 10,000 | **93.8** | 162.5 | 175.0 | 481.3 | **9,451,349** | 3-domain (`Direct+Compute+Copy`) `batch=16` |
| `coh/ExplicitStaged (64KiB, 4K dirty)` | 500 | 4,950.0 | 191,350.0 | 230,177.0 | 397,923.5 | 33,315 | `up=2,000 KiB`, `VP=0`, `faults=0` |
| `coh/PrivateWriteWatch (64KiB, 4K dirty)` | 500 | 6,100.0 | 183,325.0 | 197,227.0 | 263,283.3 | 38,129 | `up=2,120 KiB`, `VP=0`, `faults=0` |
| `coh/ShadowDiff AVX2 (4KiB section)` | 500 | 5,900.0 | 180,515.0 | 208,428.0 | 295,139.4 | 37,730 | `up=19 KiB`, `VP=0`, `faults=0`, **`AVX2`** |
| `coh/ShadowDiff AVX2 (64KiB section)` | 500 | 6,300.0 | 133,060.0 | 197,527.0 | 286,635.1 | 39,802 | `up=79 KiB`, `VP=0`, `faults=0`, **`AVX2`** |
| `coh/ScopedPageTrap (64KiB section, 4K)` | 500 | 8,450.0 | 171,300.0 | 190,603.0 | 234,672.7 | 35,574 | `up=2,060 KiB`, `VP=1,001`, `faults=500` |
| `coh/ScopedPageTrap (1MiB section, 4K)` | 500 | 8,400.0 | 173,010.0 | 237,237.0 | 480,284.5 | 32,918 | `up=3,020 KiB`, `VP=1,001`, `faults=500` |
| `coh/DirectGpuUpload (64KiB, 4K write)` | 500 | **2,000.0** | **2,905.0** | **5,035.0** | **33,660.9** | **419,780** | **`up=0 KiB`, `VP=0`, `faults=0`** *(ReBAR `GPU_UPLOAD`)* |

**Takeaways (`[VERIFIED]`):**
- **Multi-domain `RetirementManager` (`Direct + Compute + Copy`)** retires and polls resources in **`93.8 ns` P50 (`9.45M ops/sec`)**, confirming that timeline-fenced deferred lifetime safety adds negligible overhead.
- **Zero-`VirtualProtect` classes dominate:**
  - `DirectGpuUploadHeap` (`D3D12_HEAP_TYPE_GPU_UPLOAD` on ReBAR RX 9070 XT) achieves **`2.00 µs` P50 (`419.8K ops/sec`)**, `0 KiB` staging traffic, `0` `VirtualProtect` calls, and `0` faults — **2.48× faster** than `ExplicitStaged` and **4.20× faster** than `ScopedEpochPageTrap`.
  - `ExplicitStagedUploadReadback` (`4.95 µs` P50) and `PrivateWriteWatchCoherent` (`6.10 µs` P50) deliver low pipelined latency with **zero `VirtualProtect` calls and zero page faults**.
  - `SmallBufferShadowDiff` with **AVX2** compares `MapViewOfFile3` section aliases with zero `VirtualProtect` calls and compresses upload bandwidth dramatically (`19 KiB` total across 500 runs on `4 KiB`, `79 KiB` total on `64 KiB` — a **96% upload reduction** vs. page-granularity uploads when only sub-page ranges mutate).
- **`ScopedEpochPageTrap` (Class 5, explicit opt-in only)** correctly tracks dirty pages across `MapViewOfFile3` section aliases (`1,001` `VirtualProtect` calls = 1 initial arm + `500 × 2` unprotect/rearm transitions; `500` faults; exact `4 KiB` per-epoch upload after initial sync) and maintains **O(dirty tiles)** scaling (`8.45 µs` on `64 KiB` vs. `8.40 µs` on `1 MiB`) because only harvested dirty tiles are re-protected before snapshot `memcpy`. Even so, it adds **`+3.5 µs` P50** over `ExplicitStaged` and incurs `2` `VirtualProtect` calls per dirty epoch, quantitatively validating `ADR-024`: `ScopedEpochPageTrap` must remain a tightly scoped opt-in fallback rather than a default global mechanism, preventing historical `VirtualProtect` TLB shootdown storms.

---

## 8. Architectural Verification Summary

| Architectural Decision | Empirical Benchmark Validation (`[VERIFIED]`) |
| :--- | :--- |
| **`ADR-023` (Persistent Placed Heaps & Vendor-Neutral D3D12)** | Vendor-neutral `EnumAdapterByGpuPreference` selected RX 9070 XT (`FL 12_2`, `SM 6.7`, `ReBAR=yes`); `64 MiB` placed suballocation (`800 ns`, `frag=0.000`) is **610×–630× faster** than `CreateCommittedResource` (`~488–511 µs`). |
| **`ADR-024` / Partial `ADR-012` (Tiered Coherency; Class 7 Open)** | All 6 production classes verified on live GPU; Class 7 deterministically rejected with `UnsupportedFeature`. `DirectGpuUpload` (`2.00 µs`, `0` VP), `ExplicitStaged`/`PrivateWriteWatch` (`4.95–6.10 µs`, `0` VP), and `ShadowDiff AVX2` (`5.90–6.30 µs`, `0` VP, `96%` lower upload volume) outperform `ScopedEpochPageTrap` (`8.40–8.45 µs`, `1,001` VP). |
| **`ADR-025` (Generation-Validated CPU Pools + Fence-Gated GPU Ring)** | `75.0 ns` CPU alloc+SRV+free (`12.79M ops/s`), `212.5–450.0 ns` transient shader-visible table publication (`2.17–4.51M ops/s`), `93.8 ns` multi-domain retirement (`9.45M ops/s`). |
| **`ADR-026` (Direct D3D12 Default + Optional Linear Command IR)** | `DirectD3d12CommandRecorder` is within `+7.9%–9.9%` P50 of raw D3D12 and **11.2%–11.9% faster** than `LinearCommandIrRecorder`; both scale `3.67×–3.94×` across 4 recording threads. |
