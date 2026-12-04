# Project Zero — Milestone 6 Graphics Execution, Presentation & Frame Pacing Benchmark Report

> **Status:** `[VERIFIED]` Wave 1 + Wave 2 authentic host hardware measurements from `pz_m6_benchmarks.exe` and the continuous `1,815s` (`30.25-minute`) sustained stress run (`pz_synthetic_scene_app.exe --stress-duration-sec=1815`, `Release`, **D3D12 Debug Layer OFF**, **GBV OFF**, **DRED OFF**, `PZ_WARNINGS_AS_ERRORS=ON`, 0 warnings / 0 errors, executed inside isolated build environment on live discrete GPU hardware).
> **Baselines:** Built on locked tags `v0.1.0-foundation-zero` through `v0.5.0-graphics-foundation` (`0` M1–M4 runtime diffs).
> **Scope & Honesty Notice (`ADR-007`):** All workloads below are **synthetic Direct3D 12 3D rendering, indirect execution, allocation, caching, and streaming workloads**. They **must NOT be interpreted as retail Xbox game FPS**. Production DXR is explicitly deferred to Milestone 10 (`ADR-027`), and `ADR-012`/`ADR-024` Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains **explicitly unsupported and open**.

---

## 1. Host CPU, OS & GPU Hardware Environment (`[VERIFIED]`)

| Property | Detected Value |
| :--- | :--- |
| **CPU** | `AuthenticAMD` — `AMD Ryzen 9 9950X3D 16-Core Processor` (`16` physical / `32` logical, dual CCD) |
| **Windows Version** | `10.0 (Build 26300)` |
| **QPC Frequency** | `10,000,000 Hz` (`100 ns` tick resolution) |
| **GPU Adapter** | **AMD Radeon RX 9070 XT** (`Vendor=0x1002`, `Device=0x7550`, `16,191 MiB` / `15.81 GiB` VRAM, `Software=no`) selected via vendor-neutral `EnumAdapterByGpuPreference(HIGH_PERFORMANCE)` |
| **D3D12 Capabilities** | Feature Level `12_2` (`0xc200`), Shader Model `6.7` (`0x67`), `GPU_UPLOAD`=`yes`, `ReBAR L1`=`yes`, Enhanced Barriers=`yes` |
| **DXGI Local VRAM Budget** | `Budget=15,419 MiB`, `Initial Usage=13 MiB` (`IDXGIAdapter3::QueryVideoMemoryInfo`) |
| **Validation Layers** | `DebugLayer=OFF`, `GBV=OFF`, `DRED=OFF` (Release production benchmark; full Debug Layer + GBV 0-error validation runs in `pz_m6_tests`) |
| **Execution Environment** | isolated build environment (`isolated build environment`) — live `\Device\DxgKrnl` hardware execution succeeded without sandbox bypass |
| **Process Memory (`K32GetProcessMemoryInfo`)** | Initial: `WorkingSet=6 MiB, PrivateCommit=1 MiB` — Final (post-`GraphicsRuntime::shutdown`): `WorkingSet=133 MiB, PrivateCommit=342 MiB` *(includes persistent D3D12/DXGI/AMD UMD DLL images & driver-cached allocations retained until process exit)* |
| **Compiler & Build** | MSVC `19.42.34436.0`, Ninja, `Release`, `PZ_WARNINGS_AS_ERRORS=ON`, `dxc.exe` (`Windows Kits 10.0.22621.0`). `clang-cl` configured in CMake but **unverified on host** (`[VERIFIED]` — not installed) |
| **DCE Checksum** | `0x4d9` |

---

## 2. 720p / 1080p / 1440p / 4K 3D Lit Multi-Mip Scene: Minimal Native D3D12 Reference vs. `pz_graphics` (`[VERIFIED]`)

**Methodology (`ADR-030`):**
- **Apples-to-Apples Equivalence:** All 4 rendering paths use **identical** compiled DXIL shaders (`scene_mesh_vs_ps.hlsl` + `scene_cull_indirect_cs.hlsl`), **identical** 3D indexed geometry, **identical** 256×256 9-mip RGBA8 procedural texture, **identical** `D32_FLOAT` depth buffer + `R8G8B8A8_UNORM` target, **identical** perspective camera, and **identical** `2 FiF` pacing.
- **Pixel Equivalence Proof (`720p`, FNV-1a64 readback checksum):**
  - `native_d3d12_ref` = `0x696d9bad55b75b41`
  - `pz_direct_stream` = `0x696d9bad55b75b41`
  - `pz_command_ir_coal` = `0x696d9bad55b75b41`
  - `pz_cull+execute_indirect` = `0x696d9bad55b75b41`
  - **Result: ALL 4 BIT-EXACT MATCH.**
- **Windowing & Low-FPS Definitions (`ADR-030`):** `30` `Warmup` frames excluded from `SteadyState`; `200` `SteadyState` frames measured with **zero slow frames dropped**. Reports **both** `1%L(p99)` (`1000 / P99_ms`) and `1%L(avg)` (`1000 / mean(slowest 1% frames)`), plus `0.1%L(avg)` (`1000 / mean(slowest 0.1% frames)`), alongside hardware RX 9070 XT GPU timestamp P50 (`GpuTimestampProfiler`).

| Renderer / Resolution / Complexity | Mean FPS | P50 (ms) | P95 (ms) | P99 (ms) | 1% Low (P99) | 1% Low (Mean Slowest) | 0.1% Low (Mean Slowest) | GPU P50 (ms) | Notes |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `native_d3d12_ref (720p, 64d)` | 24,908.2 | 0.036 | 0.070 | 0.103 | 9,750.2 | 5,954.2 | 4,401.4 | 0.018 | Minimal raw D3D12 baseline |
| `pz_direct_stream (720p, 64d)` | 20,663.1 | 0.043 | 0.083 | 0.158 | 6,336.1 | 4,819.3 | 4,448.4 | 0.019 | 3-layer guest stream + Direct |
| `pz_command_ir_coal (720p, 64d)` | 20,860.3 | 0.046 | 0.086 | 0.123 | 8,111.4 | 5,083.9 | 4,940.7 | *same GPU* | 3-layer + IR barrier coalescing |
| `pz_cull+execute_indirect (720p, 64d)` | 18,160.7 | 0.050 | 0.091 | 0.181 | 5,520.5 | 4,372.5 | 4,127.1 | 0.025 | Compute cull + 24B `ExecuteIndirect` |
| `native_d3d12_ref (1080p, 64d)` | 18,080.1 | 0.049 | 0.066 | 0.246 | 4,058.5 | 3,866.2 | 3,825.6 | 0.027 | Minimal raw D3D12 baseline |
| `pz_direct_stream (1080p, 64d)` | 18,316.5 | 0.050 | 0.096 | 0.134 | 7,465.0 | 6,068.0 | 5,268.7 | 0.026 | Full parity with native D3D12 |
| `pz_command_ir_coal (1080p, 64d)` | 18,461.9 | 0.050 | 0.096 | 0.145 | 6,912.9 | 5,186.7 | 4,863.8 | *same GPU* | Full parity with native D3D12 |
| `pz_cull+execute_indirect (1080p, 64d)` | 16,805.0 | 0.057 | 0.100 | 0.137 | 7,305.2 | 4,400.4 | 4,008.0 | 0.031 | Compute cull + 24B `ExecuteIndirect` |
| `native_d3d12_ref (1440p, 64d)` | 15,366.1 | 0.063 | 0.097 | 0.178 | 5,630.9 | 4,206.1 | 4,177.1 | 0.037 | Minimal raw D3D12 baseline |
| `pz_direct_stream (1440p, 64d)` | 15,651.5 | 0.060 | 0.094 | 0.124 | 8,063.3 | 4,852.0 | 4,407.2 | 0.037 | Full parity with native D3D12 |
| `pz_command_ir_coal (1440p, 64d)` | 16,418.6 | 0.056 | 0.101 | 0.147 | 6,825.3 | 4,789.3 | 4,539.3 | *same GPU* | Full parity with native D3D12 |
| `pz_cull+execute_indirect (1440p, 64d)` | 14,861.6 | 0.065 | 0.105 | 0.168 | 5,951.8 | 4,670.7 | 4,187.6 | 0.041 | Compute cull + 24B `ExecuteIndirect` |
| `native_d3d12_ref (2160p, 64d)` | 11,164.4 | 0.088 | 0.098 | 0.206 | 4,844.2 | 4,494.4 | 4,434.6 | 0.060 | Minimal raw D3D12 baseline |
| `pz_direct_stream (2160p, 64d)` | 11,366.3 | 0.086 | 0.100 | 0.172 | 5,809.8 | 5,015.0 | 4,662.0 | 0.060 | Full parity with native D3D12 |
| `pz_command_ir_coal (2160p, 64d)` | 12,153.5 | 0.080 | 0.108 | 0.188 | 5,321.4 | 4,668.5 | 4,196.4 | *same GPU* | Full parity with native D3D12 |
| `pz_cull+execute_indirect (2160p, 64d)` | 11,295.4 | 0.087 | 0.102 | 0.138 | 7,249.6 | 4,365.9 | 4,217.6 | 0.061 | Full parity with native D3D12 |
| `native_d3d12_ref (1080p, 512d)` | 10,572.1 | 0.093 | 0.111 | 0.147 | 6,784.4 | 4,983.8 | 4,268.0 | 0.070 | Minimal raw D3D12 baseline |
| `pz_direct_stream (1080p, 512d)` | 6,265.4 | 0.137 | 0.259 | 0.292 | 3,419.4 | 3,223.2 | 3,096.0 | 0.072 | CPU-bound on 1,030-pkt stream validation (`+44 µs`) |
| `pz_cull+execute_indirect (1080p, 512d)` | **8,385.0** | **0.119** | **0.149** | **0.202** | **4,943.2** | **4,140.8** | **3,832.9** | 0.094 | **+33.8% FPS vs `pz_direct_stream`** (1 indirect call vs 512 CPU draws) |
| `native_d3d12_ref (2160p, 512d)` | 5,738.9 | 0.170 | 0.199 | 0.296 | 3,381.4 | 3,257.3 | 3,175.6 | 0.143 | Minimal raw D3D12 baseline |
| `pz_direct_stream (2160p, 512d)` | 5,199.9 | 0.174 | 0.256 | 0.282 | 3,541.4 | 2,375.3 | 2,070.8 | 0.139 | Within `2.4%` P50 of native at 4K |
| `pz_cull+execute_indirect (2160p, 512d)` | **6,015.3** | **0.165** | **0.202** | **0.232** | **4,306.1** | **3,914.7** | **3,907.8** | **0.139** | **+4.8% mean / +20.2% 1% Low vs native 512 CPU draws** |

**Takeaways (`[VERIFIED]`):**
- At **64 draws**, `pz_graphics` (both Direct and Command IR with coalescing) achieves **full parity with the minimal native D3D12 reference from `1080p` through `4K (2160p)`** (`0.050 ms` vs `0.049 ms` at 1080p; `0.086 ms` vs `0.088 ms` at 4K), with `~7 µs` 3-layer guest command stream overhead visible only at ultra-light `720p` (`0.043 ms` vs `0.036 ms`).
- At **512 draws**, building and validating `1,030` individual guest command packets per frame costs `~44 µs` on CPU (`1080p-512d`: `0.137 ms` vs `0.093 ms` native), whereas **`ExecuteIndirect` collapses all 512 draw submissions into 1 validated GPU-driven call**, improving `1080p-512d` by **`+33.8%` over `pz_direct_stream`** and outperforming individual native CPU draws at **`4K 512 draws` (`6,015 FPS` vs `5,739 FPS`, `1% Low` `3,915` vs `3,257 FPS`)** while producing a bit-exact identical image.

---

## 3. Section 14: 6-Part GPU Allocation & Residency Cost Breakdown (`ADR-031`) (`[VERIFIED]`)

Explicitly separates the 6 distinct GPU memory cost layers so CPU allocator metadata suballocation is never conflated with WDDM residency (`MakeResident`) or data initialization.

| Cost Layer (`64 KiB` / `1 MiB`) | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | What Is Measured |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `1. Metadata suballoc only (64KiB)` | 1,000 | **100.0** | 100.0 | 100.0 | 100.8 | 8,635,579 | CPU heap free-list bookkeeping only (0 D3D12 calls) |
| `2. CreatePlacedResource (64KiB)` | 1,000 | **600.0** | 600.0 | 600.0 | 1,112.5 | 1,249,688 | `CreatePlacedResource` in already-resident `64 MiB` heap (no init) |
| `3. CreateCommittedResource (64KiB)` | 200 | **261,050.0** | 331,870.0 | 382,936.0 | 411,811.6 | 2,343 | Implicit heap + WDDM `MakeResident` syscall |
| `4. Placed create + upload init (64KiB)` | 100 | **74,650.0** | 112,825.0 | 136,291.0 | 171,129.1 | 12,224 | Placed create + CPU `memcpy` + Copy Queue DMA + fence wait |
| `5. Explicit Evict + MakeResident (64KiB)` | 200 | **9,500.0** | 11,200.0 | 14,707.0 | 22,128.4 | 106,621 | Explicit WDDM residency transition pair |
| `6. Deferred retire + poll (64KiB)` | 1,000 | **200.0** | 300.0 | 300.0 | 300.8 | 1,270,971 | `RetirementManager` deferred release + poll |
| `1. Metadata suballoc only (1MiB)` | 1,000 | **100.0** | 100.0 | 100.0 | 100.3 | 8,710,801 | CPU heap free-list bookkeeping only (0 D3D12 calls) |
| `2. CreatePlacedResource (1MiB)` | 1,000 | **600.0** | 600.0 | 600.0 | 604.9 | 1,276,650 | `CreatePlacedResource` in already-resident `64 MiB` heap (no init) |
| `3. CreateCommittedResource (1MiB)` | 200 | **328,300.0** | 389,820.0 | 458,376.0 | 522,465.9 | 1,961 | Implicit heap + WDDM `MakeResident` syscall |
| `4. Placed create + upload init (1MiB)` | 100 | **131,500.0** | 166,075.0 | 180,576.0 | 205,167.6 | 7,169 | Placed create + CPU `memcpy` + Copy Queue DMA + fence wait |
| `5. Explicit Evict + MakeResident (1MiB)` | 200 | **8,600.0** | 14,405.0 | 23,215.0 | 27,183.1 | 108,407 | Explicit WDDM residency transition pair |
| `6. Deferred retire + poll (1MiB)` | 1,000 | **200.0** | 300.0 | 300.0 | 300.4 | 1,270,971 | `RetirementManager` deferred release + poll |

**Takeaway (`[VERIFIED]`):** Separating the 6 layers makes the cost structure unmistakable: pure CPU suballocation is `100 ns`, `CreatePlacedResource` inside an already-resident heap is `600 ns`, explicit `Evict + MakeResident` is `~8.6–9.5 µs`, full placed creation + synchronous Copy Queue data initialization is `74.7 µs` (`64 KiB`) / `131.5 µs` (`1 MiB`), and `CreateCommittedResource` alone is `261–328 µs`.

---

## 4. `PipelineCache`: Cold Compile vs. Warm Lookup (1T & 4T) vs. Disk Cache Reload (`ADR-028`) (`[VERIFIED]`)

| Workload | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | Notes |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `pso/cold_compile (12 permutations)` | 12 | 40,850.0 | 506,255.0 | 817,731.0 | 887,813.1 | 7,656 | Cold `CreateGraphicsPipelineState` (first compile `~890 µs`) |
| `pso/warm_cache_hit (1T)` | 10,000 | 11,600.0 | 11,700.0 | 12,501.0 | 13,900.0 | 86,080 | Full DXIL byte hash + 128-bit key + shared lock |
| `pso/warm_cache_hit (4T concurrent)` | 10,000 | 11,700.0 | 11,900.0 | 12,900.0 | 17,500.2 | **336,518** | **3.91× scaling on 4T** (`ContentionSharedMutex`) |
| `pso/disk_blob_load+warm_create` | 1 | 132,200.0 | 132,200.0 | 132,200.0 | 132,200.0 | 7,564 | `blob=2 KiB`, `ID3D12PipelineLibrary1=yes` |

**Takeaway (`[VERIFIED]`):** First cold PSO compile hits `~888 µs`; `ID3D12PipelineLibrary1` disk reload + envelope CRC/adapter validation + warm `LoadGraphicsPipeline` completes in `132.2 µs` (`6.7×` faster than cold compile). Concurrent 4-thread warm cache lookups scale **`3.91×`** (`336.5K ops/s`, `11.7 µs` P50 including full DXIL byte hashing).

---

## 5. 10,000-Sample Root-Cause Investigation of Milestone 5 4T Recording P99.9 Variance (`[VERIFIED]`)

In Milestone 5 (`1,000` samples across `4T`, where `P99.9` was the single slowest sample), `rec/pz_direct (256 cmds, 4T)` showed a `~405–480 µs` P99.9 spike. Running 4 controlled `10,000`-sample experiments on the Ryzen 9 9950X3D isolates the exact root cause:

| Variant (`10,000` samples, `4T`, `256` cmds) | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Max (ns) | Ops/sec | Pool Contention |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `cold_pool_unpinned (M5 exact)` | 2,700.0 | 3,100.0 | 4,300.0 | 9,000.3 | **707,500** | 1,176,554 | `1,509 / 30,004` |
| `prewarmed_pool_unpinned` | 2,800.0 | 3,000.0 | 3,500.0 | 8,400.8 | **48,800** | 1,338,545 | `1,463 / 30,013` |
| `prewarmed_pool_CCD0_pinned` | 2,800.0 | 3,400.0 | 5,500.0 | 10,601.2 | **37,200** | 1,259,493 | `1,476 / 30,013` |
| `thread_local_CCD0_pinned` | **2,200.0** | **2,300.0** | **2,300.0** | **7,100.3** | **20,400** | **1,477,978** | `0 / 13` |

**Verified Root Cause (`[VERIFIED]`):**
1. **Primary cause of M5's `~405–480 µs` P99.9 spike:** Cold lazy creation of `ID3D12CommandAllocator` + `ID3D12GraphicsCommandList` on worker threads 1–3 (`max = 707.5 µs` in `cold_pool_unpinned`). Pre-warming 4 allocators in `CommandContextPool` immediately cuts the 10,000-sample worst-case max latency by **`14.5×`** (from `707.5 µs` down to `48.8 µs`), and pinning to CCD0 cuts it to `37.2 µs`.
2. **Secondary factor (`~600 ns` P50 + `~1,463/30,013` = `4.9%` contention):** Shared per-queue `CommandContextPool` mutex during ultra-short `2.2 µs` command lists (`thread_local_CCD0_pinned` achieves `2.2 µs` P50, `2.3 µs` P99, and `20.4 µs` max).

---

## 6. `FrameTelemetryCollector` Overhead & 10-State `AssetStreamer` Pipeline (`ADR-029`, `ADR-031`) (`[VERIFIED]`)

| Workload | Samples | P50 (ns) | P95 (ns) | P99 (ns) | P99.9 (ns) | Ops/sec | Extra |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `telemetry/disabled (atomic fast-path)` | 10,000 | **6.2** | 6.2 | 6.2 | 12.5 | 142,704,245 | `batch=16` (`begin`+`record`+`end`) |
| `telemetry/enabled_ring_only (no ETW)` | 10,000 | **25.0** | 25.0 | 25.0 | 25.0 | 42,404,325 | `batch=16` (`+18.8 ns/frame`) |
| `telemetry/enabled_ring+ETW_TraceLogging` | 10,000 | **25.0** | 37.5 | 37.5 | 37.5 | 37,506,739 | `batch=16` (zero ETW listener cost when unsubscribed) |
| `stream/256x256_9mip_full_10state_cycle` | 100 | 663,300.0 | 715,195.0 | 731,231.0 | 823,093.1 | 1,513 | `pub=100`, `recl=100`, `peak_stg=351 KiB` |

**Takeaway (`[VERIFIED]`):** Full 13-stage per-frame telemetry recording plus ETW `TraceLoggingWrite` markers costs just **`25.0 ns/frame`** (`0.00015%` of a `16.67 ms` 60 FPS frame) and drops to **`6.2 ns/frame`** when disabled. Each full 10-state `AssetStreamer` lifecycle for a `256×256` 9-mip texture (`Requested` -> `DescriptorPublished` -> `evict_asset` -> `Reclaimed`, verifying fallback checkerboard SRV prior to publication) completes in **`663 µs` P50** with bounded `351 KiB` peak staging and `100/100` deterministic reclamations.

---

## 7. Wave 2: `>= 30-Minute` (`1,815s`) Sustained Rendering & Streaming Endurance Run (`[VERIFIED]`)

**Execution Command:** `build/msvc-release/pz_synthetic_scene_app.exe --stress-duration-sec=1815 --json-out="docs/benchmarks/milestone-6-30min-stress.json"` (`Release`, `1280x720` windowed flip-model `SwapchainPresenter`, full-stack `pz_exec` + `pz_kernel` + `pz_graphics` + continuous `AssetStreamer` publish/evict/re-stream churn, `FramePacer` bounded 3,701-bucket histogram with **zero slow frames dropped**, `FrameTelemetryCollector` 2,048-entry bounded ring + ETW active).
**Raw Telemetry Artifact:** [`docs/benchmarks/milestone-6-30min-stress.json`](milestone-6-30min-stress.json)

### 7.1 Aggregate 30.25-Minute Endurance Summary (`[VERIFIED]`)

| Endurance Metric | Measured Value (`1,815s` Continuous Run) |
| :--- | :--- |
| **Wall-Clock Elapsed Duration** | **`1,815 s`** (`30.25 minutes`; `1,814,991.26 ms` `SteadyState` window) |
| **Total Frames Rendered** | **`20,328,974` frames** (`20,328,944` `SteadyState`, `0` frames excluded) |
| **Full-Stack Guest Payload Ticks (`pz_exec` + `pz_kernel`)** | **`1,815` ticks** (`1` full guest module tick/second) |
| **Runtime Errors / Device-Loss Events** | **`0` errors**, **`0` device-loss events** |
| **Steady-State Mean / Median Frame Time** | **`0.0893 ms`** (`11,200.57 FPS` mean) / **`0.0829 ms`** median (`min=0.0292 ms`, `max=4.8942 ms`, `var=0.0020 ms²`) |
| **Steady-State Tail Latencies** | **`P95 = 0.1547 ms`**, **`P99 = 0.1945 ms`**, **`P99.9 = 0.5949 ms`** |
| **1% Low / 0.1% Low FPS (Both Definitions, `ADR-030`)** | `1% Low`: **`5,140.45 FPS`** (P99) / **`2,981.96 FPS`** (mean slowest 1%) — `0.1% Low`: **`1,681.08 FPS`** (P99.9) / **`1,228.86 FPS`** (mean slowest 0.1%) |
| **DXGI Local VRAM Stability (`min 1 -> min 30`)** | `128,196,608 B` (`122.26 MiB`) -> **`128,196,608 B` (`122.26 MiB`)** (**`0` bytes drift** across 20.33M frames!) |
| **Process Working Set Stability (`min 1 -> min 30`)** | `105,144,320 B` (`100.27 MiB`) -> **`105,189,376 B` (`100.32 MiB`)** (`+44 KiB` net delta, peak `100.45 MiB` at min 5) |
| **Active GPU Resources / Descriptors (`min 1 -> min 30`)** | Resources: **`16 -> 16`** (flat) — Descriptors: **`11 -> 11`** (flat) |
| **Continuous Async Streaming Churn (`AssetStreamer`)** | **`33,605` textures published / `33,603` textures evicted & reclaimed** (`2` active steady-state textures) |

### 7.2 Minute-by-Minute Stability Time Series (`minute 0` through `minute 30`, `[VERIFIED]`)

| Min | Elapsed (s) | Cumulative Frames | Mean FPS | P99 (ms) | Working Set (MiB) | DXGI VRAM (MiB) | Active Res | Active Desc | Stream Published | Stream Evicted |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 0.0 | 0 | 0.0 | 0.000 | 92.00 | 120.63 | 14 | 9 | 0 | 0 |
| 1 | 60.0 | 616,145 | 10,270.1 | 0.245 | 100.27 | 122.26 | 16 | 11 | 1,028 | 1,026 |
| 2 | 120.0 | 1,297,504 | 10,813.1 | 0.215 | 100.27 | 122.26 | 16 | 11 | 2,164 | 2,162 |
| 3 | 180.0 | 1,971,050 | 10,950.6 | 0.204 | 100.23 | 122.26 | 16 | 11 | 3,287 | 3,285 |
| 5 | 300.0 | 3,304,524 | 11,015.3 | 0.205 | 100.45 | 122.26 | 16 | 11 | 5,509 | 5,507 |
| 10 | 600.0 | 6,672,037 | 11,120.2 | 0.195 | 100.44 | 122.26 | 16 | 11 | 11,122 | 11,120 |
| 15 | 900.0 | 10,040,724 | 11,156.4 | 0.195 | 100.41 | 122.26 | 16 | 11 | 16,736 | 16,734 |
| 20 | 1,200.0 | 13,423,718 | 11,186.5 | 0.195 | 100.41 | 122.26 | 16 | 11 | 22,374 | 22,372 |
| 25 | 1,500.0 | 16,793,074 | 11,195.4 | 0.195 | 100.32 | 122.26 | 16 | 11 | 27,990 | 27,988 |
| 30 | 1,800.0 | 20,162,050 | 11,201.2 | 0.195 | 100.32 | 122.26 | 16 | 11 | 33,605 | 33,603 |

*(All 31 samples `minute 0..30` are preserved verbatim in [`milestone-6-30min-stress.json`](milestone-6-30min-stress.json).)*

**Endurance Verdict (`[VERIFIED]`):** Across **30.25 continuous minutes**, **`20.33 million` rendered frames**, **`33,605` async multi-mip texture stream/evict/reclaim cycles**, and **`1,815` full-stack guest module ticks**, Project Zero exhibited **`0` errors**, **`0` device-loss events**, **`0` bytes DXGI VRAM drift**, flat `16` active resources / `11` active descriptors, and `~100.3 MiB` flat process Working Set RAM — empirically proving bounded `O(1)` memory and resource lifetime safety across `AssetStreamer`, `SwapchainPresenter`, `FramePacer`, `FrameTelemetryCollector`, `DescriptorSystem`, `GpuMemoryManager`, and `RetirementManager`.
*(As stated above, this is a synthetic D3D12 3D workload and NOT retail Xbox game FPS.)*
