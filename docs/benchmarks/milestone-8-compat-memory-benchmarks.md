# Project Zero — Milestone 8 Shader Translation, Differential Validation & Multi-Gigabyte Memory Benchmark Report

> **Status:** `[VERIFIED]` authentic host hardware measurements from `pz_m8_benchmarks.exe` (`Release`, `/W4 /WX`, `DebugLayer=OFF`, `GBV=OFF`, `0` warnings).
> **Baseline Anchor:** Locked Milestone 7 (`v0.7.0-scale-compatibility`, commit `64c2e72e81542d18e35f420be8e025ddb525ba39`).
> **Scope & Honesty Notice (`ADR-007`, `ADR-011`, `ADR-024`, `ADR-027`, `ADR-037`–`ADR-041`):** All measurements execute 100% original Project Zero clean-room shader IR (`"PZSH"` v1), differential reference shaders (`m8_native_ref_multipass.hlsl`), and multi-gigabyte guest memory/residency workloads. **Clean-room compatibility and synthetic multi-GB benchmarks do NOT establish retail Xbox game compatibility or retail game FPS.** Production DXR remains deferred to Milestone 10 (`ADR-027`), `ADR-012`/`ADR-024` Class 7 coherency remains deterministically rejected, and fallback PSO substitutions are forbidden (`PipelineFallbackPolicy::StrictExactOnly`, `0` fallbacks) in all rendering correctness checks.

---

## 1. Host Hardware & Build Configuration (`[VERIFIED]`)

| Property | Detected Value |
| :--- | :--- |
| **CPU** | `AMD Ryzen 9 9950X3D 16-Core Processor` (`16` physical / `32` logical cores, `AVX2=yes`, `AVX-512F=yes`) |
| **Physical RAM & OS** | `31.19 GiB` physical DDR5 RAM, `Windows 10.0 (Build 26300)`, `QPC = 10,000,000 Hz` |
| **GPU Adapter** | `AMD Radeon RX 9070 XT` (`VID=0x1002`, `DID=0x7550`, `16,191.47 MiB` dedicated VRAM, `15,419.46 MiB` live DXGI local budget) |
| **In-Process Shader Compiler** | Windows SDK `10.0.22621.0` `dxil.dll` + `dxcompiler.dll` (`IDxcCompiler3`, `-WX -Ges -O3 -Qstrip_reflect`, SM `6.0`) |
| **Compiler & Build** | MSVC `19.42.34436.0`, Ninja, `Release`, `/W4 /WX`, `-Z7`, `DebugLayer=OFF`, `GBV=OFF` (`clang-cl` not installed on host `[VERIFIED]`) |
| **Source** | [benchmarks/m8_compat_memory_bench.cpp](../../benchmarks/m8_compat_memory_bench.cpp) |

---

## 2. Clean-Room `PZSH` Shader IR -> Live In-Process DXIL & Cache (`ADR-037`) (`[VERIFIED]`)

- **Workload:** `32` distinct `GuestShaderIrModule` Pixel shaders serialized to `"PZSH"` v1 binary envelopes (`FNV-1a64` CRC), deserialized, structurally verified, lowered to SM 6.0 HLSL, compiled **in-process** via `dxil.dll` + `dxcompiler.dll` (`IDxcCompiler3`), container-signature verified (`"DXBC"` + non-zero signed digest + `"DXIL"` chunk), and queried `1,000` times from `ShaderTranslator`'s Lock Level `0.46` 128-bit hash cache.

| Stage | Samples | P50 (µs) | P95 (µs) | P99 (µs) | Max (µs) | Notes |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `PZSH` Binary Serialize + Deserialize (`FNV-1a64` CRC) | 32 | **5.3** | 10.4 | 15.4 | 17.5 | Full bounds + CRC validation |
| Cold `PZSH` -> HLSL -> In-Process DXC SM 6.0 DXIL | 32 | **3,359.1** | 3,666.5 | 4,745.5 | 5,201.4 | `avg_dxil = 2,781 B`, hardware-signed DXIL |
| Warm `ShaderTranslator` 128-bit Cache Hit | 1,000 | **2.3** | 2.4 | 2.8 | 7.1 | **`1,460×` faster** than cold compile (`hits=1,000`, `misses=32`) |

- **Unsupported Construct Diagnostics:** `GuestShaderStage::Mesh` and `IrOpcode::WaveMatrixMultiplyUnsupported` (`0xFF00`) were deterministically rejected (`ErrorCategory::UnsupportedFeature`) and logged to `CompatibilityDiagnostics` (`UnsupportedShaderConstruct` delta = `2`).

---

## 3. Differential D3D12 Rendering Validation (`ADR-038`, `StrictExactOnly`) (`[VERIFIED]`)

- **Methodology:** Every pass renders `256×256` offscreen targets through **Path A** (serialized `"PZSH"` -> `ShaderTranslator` -> `PipelineReconstructor` -> `PipelineCache` under `PipelineFallbackPolicy::StrictExactOnly` -> `GuestCommandStream` opcodes `17..24` -> **both `Direct` AND `Command IR`** lowering) and compares pixel-by-pixel against **Path B** (an independent raw `ID3D12Device` / `ID3D12GraphicsCommandList` native reference executing `m8_native_ref_multipass.hlsl`).
- **Suite Elapsed Time:** `97.37 ms` total across all `14` pass checks (`all_passed = YES`, **`total_fallback_substitutions = 0`**).

| Differential Pass (`256×256`, `65,536` pixels/pass) | Lowering | Status | Max Channel Diff | Mismatched (`> 1 ULP`) | Mean Abs Diff | Fallbacks |
| :--- | :--- | :---: | ---: | ---: | ---: | ---: |
| `1_ReversedZ_Depth` (`GreaterEqual`, clear `0.0f`) | Direct | **PASS** | `0` | `0` | `0.0000` | `0` |
| `1_ReversedZ_Depth` (`GreaterEqual`, clear `0.0f`) | Command IR | **PASS** | `0` | `0` | `0.0000` | `0` |
| `2_Stencil_Portal` (`D24S8`, `Replace` -> `Equal` ref=`1`) | Direct | **PASS** | `0` | `0` | `0.0000` | `0` |
| `2_Stencil_Portal` (`D24S8`, `Replace` -> `Equal` ref=`1`) | Command IR | **PASS** | `0` | `0` | `0.0000` | `0` |
| `3a_MRT_RT0` (2-RT G-Buffer Albedo) | Direct | **PASS** | `0` | `0` | `0.0000` | `0` |
| `3b_MRT_RT1` (2-RT G-Buffer Normal/UV) | Direct | **PASS** | `0` | `0` | `0.0000` | `0` |
| `3a_MRT_RT0` (2-RT G-Buffer Albedo) | Command IR | **PASS** | `0` | `0` | `0.0000` | `0` |
| `3b_MRT_RT1` (2-RT G-Buffer Normal/UV) | Command IR | **PASS** | `0` | `0` | `0.0000` | `0` |
| `4_AlphaAndAdditiveBlend` (`SrcAlpha` + `SetBlendFactor`) | Direct | **PASS** | `0` | `0` | `0.0000` | `0` |
| `4_AlphaAndAdditiveBlend` (`SrcAlpha` + `SetBlendFactor`) | Command IR | **PASS** | `0` | `0` | `0.0000` | `0` |
| `5_BC1_SwizzleBGR1` (`BC1_UNORM` `4×4` + `BGR1` SRV) | Direct | **PASS** | `0` | `0` | `0.0000` | `0` |
| `5_BC1_SwizzleBGR1` (`BC1_UNORM` `4×4` + `BGR1` SRV) | Command IR | **PASS** | `0` | `0` | `0.0000` | `0` |
| `6_Compute_ToneMap` (`PZSH` CS Reinhard + `CopyBufferRegion`) | Direct | **PASS** | `0` | `0` | `0.0000` | `0` |
| `6_Compute_ToneMap` (`PZSH` CS Reinhard + `CopyBufferRegion`) | Command IR | **PASS** | `0` | `0` | `0.0000` | `0` |

**Result:** **14/14 bit-exact (`max_diff = 0`, `0` pixels differing by even 1 ULP, `0` fallback PSO substitutions)** across both Direct and Command IR lowering.

---

## 4. Placed-Heap Suballocator External Fragmentation Under Mixed `64 KiB`–`16 MiB` Churn (`ADR-041`) (`[VERIFIED]`)

- **Workload:** `5` waves of mixed `{64 KiB, 256 KiB, 1 MiB, 4 MiB, 16 MiB}` placed D3D12 allocations across `64 MiB` `ID3D12Heap` slabs, retiring `50%` odd-indexed allocations per wave (checkerboard hole creation) and refilling mixed sizes, followed by full retirement & coalescing.

| Churn Phase | Placed Heaps (`64 MiB`) | In-Use (MiB) | Free (MiB) | Largest Free Contiguous (MiB) | Free Blocks | External Frag Ratio |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| Wave 1 (initial mixed fill) | 12 | 767.2 | 0.8 | 0.8 | 1 | `0.0000` |
| Wave 2 (after 50% odd retire) | 12 | 383.6 | 384.4 | 16.8 | 81 | `0.9564` |
| Wave 2 (after mixed refill) | 12 | 724.6 | 43.4 | 16.8 | 29 | `0.6138` |
| Wave 3 (after 50% odd retire) | 12 | 362.3 | 405.7 | 25.0 | 60 | `0.9384` |
| Wave 3 (after mixed refill) | 12 | 703.3 | 64.7 | 21.8 | 19 | `0.6638` |
| Wave 4 (after 50% odd retire) | 12 | 345.3 | 422.7 | 37.0 | 52 | `0.9125` |
| Wave 4 (after mixed refill) | 12 | 686.3 | 81.7 | 37.0 | 17 | `0.5471` |
| Wave 5 (after 50% odd retire) | 12 | 341.3 | 426.7 | 42.0 | 58 | `0.9016` |
| Wave 5 (after mixed refill) | 12 | 682.3 | 85.7 | 26.0 | 25 | `0.6966` |
| **Final (all retired & coalesced)** | **12** | **0.0** | **768.0** | **64.0** | **12** | `0.9167` *(12 full 64 MiB slabs)* |

- **Observation:** Zero additional slabs were needed beyond the initial `12` (`768 MiB`) across all 4 checkerboard retire/refill waves (`total_in_use = 0.0 MiB` after teardown, every slab cleanly coalesced back to a full `64.0 MiB` contiguous free block). *(Note: global `1 - largest_free / total_free` across `12` disjoint `64 MiB` slabs mathematically floors at `1 - 1/12 = 0.9167` when empty because D3D12 allocations cannot span across separate `ID3D12Heap` objects.)*

---

## 5. Realistic Multi-Gigabyte Console Memory Validation (`ADR-011`, `ADR-041`) (`[VERIFIED]`)

Both tiers execute on live host RAM (`31.19 GiB`) and live RX 9070 XT VRAM (`15.42 GiB` DXGI budget), touching every `4 KiB` page of every mapped Guest RAM section on CPU (`FNV-1a64` verified `cpu_touch_checksum`) and cycling rotating multi-GB working sets across `64 MiB` placed VRAM slabs via `GpuResidencyManager::ensure_resident` + live Copy-queue GPU writes + readback checksum verification (`gpu_touch_checksum`).

### 5.1 5-Category Multi-GB Memory Breakdown (`Reserved / Committed / Resident / Mapped / ActivelyAccessed`)

| Memory Category (`ADR-041`) | Series S Multi-GB Tier (`7.6 GB` = `7.078 GiB` cap) | Series X Multi-GB Tier (`13.5 GB` = `12.573 GiB` cap) |
| :--- | :--- | :--- |
| **1. `Reserved`** (Active Guest VA + GPU Heaps) | **`7.750 GiB`** (`8.321 GB`) *(8 GiB VA aperture)* | **`11.000 GiB`** (`11.811 GB`) *(16 GiB VA aperture)* |
| **2. `Committed`** (Guest RAM + Placed VRAM + Upload) | **`6.281 GiB`** (`6.745 GB` = `88.8%` of `7.6 GB` cap)<br>`RAM = 2.250 GiB`, `GPU = 4.000 GiB` (`64×64 MiB`) | **`9.531 GiB`** (`10.234 GB` = `75.8%` of `13.5 GB` cap)<br>`RAM = 3.500 GiB`, `GPU = 6.000 GiB` (`96×64 MiB`) |
| **3. `Resident`** (Live Resident GPU Heaps + Proc WS) | **`4.841 GiB`**<br>`GPU_Heaps = 2.500 GiB` (cap), **`DXGI_VRAM = 2.514 GiB`**, `Proc_WS = 2.341 GiB` | **`7.587 GiB`**<br>`GPU_Heaps = 4.000 GiB` (cap), **`DXGI_VRAM = 4.014 GiB`**, `Proc_WS = 3.587 GiB` |
| **4. `Mapped`** (Mapped Guest VA + CPU-Mapped GPU) | **`2.281 GiB`** (`Win32_Private = 4.189 GiB`) | **`3.531 GiB`** (`Win32_Private = 6.257 GiB`) |
| **5. `ActivelyAccessed`** (Verified CPU + GPU Touches) | **`2.297 GiB`** (`CPU = 2.250 GiB`, `GPU = 48.004 MiB`)<br>`cpu_chk = 0xf81b6cfcfd239024`, `gpu_chk = 0xe7ccdef2f124e000` | **`3.570 GiB`** (`CPU = 3.500 GiB`, `GPU = 72.004 MiB`)<br>`cpu_chk = 0x7f8dd8eb408ac278`, `gpu_chk = 0x50ab18c4ce96e05c` |
| **Setup Timings** | `RAM commit+touch = 372.12 ms`, `VRAM alloc = 169.87 ms` | `RAM commit+touch = 585.50 ms`, `VRAM alloc = 255.23 ms` |
| **Post-Teardown Leak Check** | `va_reserved = 0 B`, `phys_committed = 0 B`, `backings = 0`, `device_lost = NO` | `va_reserved = 0 B`, `phys_committed = 0 B`, `backings = 0`, `device_lost = NO` |

### 5.2 Multi-GB `GpuResidencyManager` Paging Latency (`64 MiB` Slabs, `24` Rotating Frames)

| Tier & Residency Operation | Ops / Volume | P50 (µs) | P95 (µs) | P99 (µs) | Max (µs) | Safety Counters |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- |
| **Series S** `ensure_resident()` / frame (`2.5 GiB` cap) | `24` frames | **50.0** | 153.8 | 198.3 | 211.0 | `in_flight_skips = 804`, `device_lost = NO` |
| **Series S** `MakeResident` (`64 MiB` slabs) | `158` ops (`9.875 GiB`) | **41.1** | 140.2 | 157.6 | 162.2 | Exact `2.500 GiB` resident / `2.514 GiB` DXGI |
| **Series S** `Evict` (`64 MiB` slabs) | `182` ops (`11.375 GiB`) | **6.4** | 10.2 | 30.6 | 36.7 | Zero premature in-flight evictions |
| **Series X** `ensure_resident()` / frame (`4.0 GiB` cap) | `24` frames | **59.3** | 158.1 | 271.3 | 304.5 | `in_flight_skips = 756`, `device_lost = NO` |
| **Series X** `MakeResident` (`64 MiB` slabs) | `158` ops (`9.875 GiB`) | **45.8** | 143.9 | 211.9 | 230.8 | Exact `4.000 GiB` resident / `4.014 GiB` DXGI |
| **Series X** `Evict` (`64 MiB` slabs) | `190` ops (`11.875 GiB`) | **8.2** | 12.3 | 47.7 | 57.7 | Zero premature in-flight evictions |

---

## 6. Key Milestone 8 Engineering Takeaways (`[VERIFIED]`)

1. **In-Process DXIL Compilation Works Cleanly Without Subprocess Overhead:** Dynamically loading `dxil.dll` + `dxcompiler.dll` compiles verified `"PZSH"` IR to hardware-signed SM 6.0 DXIL in **`3.36 ms` P50** cold and **`2.3 µs` P50** warm (`1,460×` cache speedup).
2. **Bit-Exact Multi-Pass Compatibility:** Across all 6 expanded M8 render features (`Reversed-Z`, `Stencil Portal`, `2-RT MRT`, `Alpha + BlendFactor Additive`, `BC1 + BGR1 Swizzle`, `Compute ToneMap`) in both `Direct` and `Command IR` lowering under `StrictExactOnly`, Project Zero matched independent raw native D3D12 with **`0` pixel channel difference (`max_diff = 0`) and `0` fallback substitutions**.
3. **Genuine Multi-GB Memory & Residency Enforcement:** Live hardware DXGI VRAM (`2.514 GiB` under `2.500 GiB` cap on Series S; `4.014 GiB` under `4.000 GiB` cap on Series X) and Windows Working Set (`2.341 GiB` / `3.587 GiB`) independently confirm that **`6.28 GiB` (`6.75 GB`)** and **`9.53 GiB` (`10.23 GB`)** of real committed RAM+VRAM are actively paged, verified with non-zero CPU/GPU checksums, and cleanly reclaimed to `0 B` with zero device loss.
