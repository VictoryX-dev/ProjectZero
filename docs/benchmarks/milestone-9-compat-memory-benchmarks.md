# Milestone 9 Compatibility, SM 6.6 Bindless, Tiled Textures & Full-Budget Active Memory Benchmarks

**Status:** `[VERIFIED]` — Authentic live hardware execution in **Release** (`/O2 /Ob2 /W4 /WX`, D3D12 Debug Layer `OFF`, GPU-Based Validation `OFF`).  
**Executable:** `pz_m9_benchmarks.exe` (`benchmarks/m9_full_budget_compat_bench.cpp`)  
**Scope Honesty (`ADR-007`):** All measurements reflect Project Zero's clean-room external SM 6.6 DXIL ingestion, standard 64 KiB Morton detiling, native D3D12 Reserved (Virtual Tiled) textures, differential rendering parity, and full-budget Series S / Series X active CPU+GPU working-set sweeps on discrete PC hardware. Retail encrypted Xbox (`XVC`/`MSIXVC`) packages, undocumented console swizzles, and DXR/Mesh/VRS (deferred to Milestone 10 per `ADR-027`) are explicitly excluded.

---

## 1. Host Hardware & Runtime Environment (`[VERIFIED]`)

| Component | Detected Value |
| :--- | :--- |
| **CPU** | AMD Ryzen 9 9950X3D 16-Core Processor (`32` logical threads, AVX2 + AVX-512F) |
| **Host Physical RAM** | `31.188 GiB` DDR5 |
| **High-Resolution Timer (QPC)** | `10,000,000 Hz` (`100 ns` tick granularity) |
| **GPU Adapter** | AMD Radeon RX 9070 XT (`VID = 0x1002`, `DID = 0x7550`) |
| **Dedicated VRAM / Live DXGI Local Budget** | `16,191.469 MiB` dedicated / `15,419.465 MiB` live DXGI local budget |
| **D3D12 Capabilities** | Feature Level `12_2` (`0xc200`), Max Shader Model `6.7` (`0x67`), **`TiledResourcesTier = 4`**, `GPU_UPLOAD = yes`, `EnhancedBarriers = yes` |
| **Compiler & Build Flags** | MSVC `19.42.34436.0`, Ninja, `Release`, `-std:c++latest /O2 /Ob2 /W4 /WX /Z7` |
| **External Precompiled DXIL Assets** | Offline Windows SDK `dxc.exe` (`10.0.22621.0`) `-T vs_6_6 / ps_6_6 / cs_6_6 -WX -Ges -O3` (both full-reflection and `-Qstrip_reflect`) |

---

## 2. Benchmark 1 — External Precompiled SM 6.6 DXIL Ingestion & `IDxcValidator` (`ADR-043`)

Measures `ExternalDxilIngestor::ingest_dxil_bytes` invoking in-process Windows SDK `dxil.dll` (`IDxcValidator::Validate`) + `dxcompiler.dll` (`IDxcContainerReflection` / `ID3D12ShaderReflection` with `SFI0`/`ISG1`/`OSG1` chunk fallback for `-Qstrip_reflect` binaries), plus warm Lock Level `0.46` 128-bit hash cache lookups.

| Workload | Binary Size | Iterations | Mean | Median (p50) | p95 | Notes |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **Cold Full-Reflect SM 6.6 PS** (`m9_external_bindless_sm66_ps.dxil`) | `5,075 B` | `20` | `256.800 µs` | `220.700 µs` | `307.900 µs` | Full `IDxcValidator::Validate` + `ID3D12ShaderReflection` |
| **Cold `-Qstrip_reflect` SM 6.6 PS** (`m9_external_bindless_sm66_ps_stripped.dxil`) | `3,003 B` | `20` | `117.165 µs` | `114.300 µs` | `126.500 µs` | Full `IDxcValidator::Validate` + `SFI0`/`ISG1`/`OSG1` parser (detects `ResourceDescriptorHeap` & `SamplerDescriptorHeap`) |
| **Warm Lock-Level-`0.46` Cache Hit** | `5,075 B` | `5,000` | `6.579 µs` (`6,578.7 ns`) | `6.600 µs` (`6,600 ns`) | `6.700 µs` (`6,700 ns`) | Shared-lock 128-bit FNV/splitmix lookup + `IngestedDxilArtifact` copy (`~39×` faster than cold validation) |

---

## 3. Benchmark 2 — Standard 64 KiB Morton Detiling & Packed 16-bit Conversion (`ADR-044`)

Measures CPU throughput of `detile_morton_64kb_to_d3d12_linear` (exact 2D Morton `8×8` micro-tiles inside D3D12 `64 KiB` standard tiles, emitting 256-byte row-pitch aligned upload buffers) and `convert_packed_format_to_rgba8` on `1024×1024` textures (`20` iterations each).

| Workload (`1024×1024`) | Payload Size | Mean Latency | p95 Latency | Throughput |
| :--- | :---: | :---: | :---: | :---: |
| **Morton 64 KiB `RGBA8_UNORM` Detile** | `4.00 MiB` | `2.819 ms` | `2.938 ms` | **`1,419.08 MiB/s`** |
| **Morton 64 KiB `BC7_UNORM` Detile** (`256×256` 4×4 blocks) | `1.00 MiB` | `0.264 ms` | `0.292 ms` | **`3,788.31 MiB/s`** |
| **Packed `B5G6R5_UNORM` → `RGBA8_UNORM`** | `4.00 MiB` out | `1.667 ms` | `1.698 ms` | **`2,399.02 MiB/s`** |

---

## 4. Benchmark 3 — Milestone 9 Differential Rendering Parity (`StrictExactOnly`, `0` Fallbacks)

Executes `DifferentialRenderValidator::run_m9_bindless_and_tiled_suite` (`256×256` per pass, `Direct` AND `Command IR` lowering) cross-checking Project Zero's **external precompiled SM 6.6 bindless path** (`ResourceDescriptorHeap[]`, `SamplerDescriptorHeap[]`, `NonUniformResourceIndex`, Morton-detiled `RGBA8`/`BC7`, `B5G6R5`/`B4G4R4A4` conversion, native D3D12 Reserved Tiled Texture mapped via `UpdateTileMappings`, and placed `AliasingBarrier` + Graphics→Compute transitions) pixel-for-pixel against an independent **raw `ID3D12Device` traditional explicit-binding SM 6.0 reference renderer**.

- **Total Suite Elapsed:** `61.205 ms`
- **Overall Result:** **`8/8 PASS` (`100%` bit-exact across all passes and lowering paths)**
- **Total Pipeline Fallback Substitutions:** **`0`** (`PipelineFallbackPolicy::StrictExactOnly`)

| Differential Pass | Lowering Path | Max Channel Diff | Mean Abs Diff | Pixels > 1 ULP | Fallbacks | Result |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `1_SM66_Bindless_HeapIndex` | Direct | `0` | `0.000` | `0` | `0` | **PASS** |
| `1_SM66_Bindless_HeapIndex` | Command IR | `0` | `0.000` | `0` | `0` | **PASS** |
| `2_SM66_NonUniformResourceIndex` | Direct | `0` | `0.000` | `0` | `0` | **PASS** |
| `2_SM66_NonUniformResourceIndex` | Command IR | `0` | `0.000` | `0` | `0` | **PASS** |
| `3_MortonBC7_And_ReservedTiled` | Direct | `0` | `0.000` | `0` | `0` | **PASS** |
| `3_MortonBC7_And_ReservedTiled` | Command IR | `0` | `0.000` | `0` | `0` | **PASS** |
| `4_PlacedAlias_GfxToCompute_SM66` | Direct | `0` | `0.000` | `0` | `0` | **PASS** |
| `4_PlacedAlias_GfxToCompute_SM66` | Command IR | `0` | `0.000` | `0` | `0` | **PASS** |

---

## 5. Benchmarks 4 & 5 — Full-Budget Active Working-Set Sweeps (`ADR-047`)

Advances Milestone 8's partial-budget residency validation (`6.28 GiB` / `9.53 GiB`) to **full console title-accessible budget saturation** with **100% active GPU compute (`m9_active_vram_sweep_cs.hlsl`) + CPU 4 KiB page read/write sweeps** across every committed slab and transparent **`ResidencyOverheadBreakdown`** separating logical placed-heap residency from live DXGI/WDDM usage.

### 5.1 Series S vs. Series X Full-Budget Summary

| Metric | Series S Full-Budget (`7.6 GB` Cap) | Series X Full-Budget (`13.5 GB` Cap) |
| :--- | :---: | :---: |
| **Title-Accessible Budget Cap** | `7.600 GB` (`7.078 GiB`) | `13.500 GB` (`12.573 GiB`) |
| **Soft VRAM Residency Cap (`GpuResidencyManager`)** | `3.000 GiB` (`3,072.000 MiB`) | `5.000 GiB` (`5,120.000 MiB`) |
| **VRAM Placed Slabs (`64 MiB` each)** | `72` slabs = `4.500 GiB` | `128` slabs = `8.000 GiB` |
| **Guest RAM Sections (`64 MiB` each)** | `40` sections = `2.500 GiB` | `68` sections = `4.250 GiB` |
| **1. Reserved (Guest VA + GPU Heaps)** | `8.000 GiB` | `13.250 GiB` |
| **2. Committed (Physical Backing)** | **`7.008 GiB` (`7.525 GB` = `99.010%` of cap)** | **`12.258 GiB` (`13.162 GB` = `97.496%` of cap)** |
| **3. Resident (Logical GPU + Host Working Set)** | `5.583 GiB` | `9.308 GiB` |
| **4. Mapped (Guest VA Mapped Views)** | `2.500 GiB` | `4.250 GiB` |
| **5. Actively Accessed (Verified CPU + GPU Sweep)** | **`7.000 GiB`** (`4.500 GiB` GPU + `2.500 GiB` CPU) | **`12.250 GiB`** (`8.000 GiB` GPU + `4.250 GiB` CPU) |
| **Verified Active Checksums (FNV-1a64)** | GPU `0xff6ca033a516bec5` / CPU `0xdc0745ed44db2325` | GPU `0x31a51e0f69dfed25` / CPU `0xacd48228cbcbe325` |
| **Host OS Working Set / Private Commit** | `2.583 GiB` / `4.666 GiB` | `4.308 GiB` / `8.263 GiB` |
| **GPU Active Sweep Time (`4 KiB` stride all slabs)** | `3.429 ms` (`72/72` slabs non-zero) | `6.331 ms` (`128/128` slabs non-zero) |
| **CPU Active Sweep Time (`4 KiB` stride all RAM)** | `440.252 ms` (`40/40` chunks) | `737.730 ms` (`68/68` chunks) |
| **Total Full-Budget Sweep Time** | `443.682 ms` | `744.062 ms` |
| **`MakeResident` Paging Operations** | `48` ops (`0.446 ms` total) | `96` ops (`1.121 ms` total) |
| **`Evict` Paging Operations** | `72` ops (`0.130 ms` total) | `144` ops (`0.272 ms` total) |
| **Placed-Heap External Fragmentation Ratio** | `0.000` | `0.000` |
| **Post-Teardown Residual Committed Backing** | **`0 B`** | **`0 B`** |
| **Result** | **PASS** | **PASS** |

### 5.2 Transparent `ResidencyOverheadBreakdown` (`ADR-047`)

Both full-budget profiles reconcile `GpuResidencyManager`'s logical placed-heap residency against live DXGI `QueryVideoMemoryInfo` usage with sub-`0.5%` WDDM/driver metadata overhead and zero unexplained residency drift:

| `ResidencyOverheadBreakdown` Field | Series S (`3.000 GiB` VRAM Cap) | Series X (`5.000 GiB` VRAM Cap) |
| :--- | :---: | :---: |
| **`logical_resident_placed_heap_bytes`** | `3,072.000 MiB` (`3.000 GiB` exact) | `5,120.000 MiB` (`5.000 GiB` exact) |
| **`non_placed_committed_gpu_bytes`** | `0.188 MiB` (`192 KiB` checksum/readback buffers) | `0.188 MiB` (`192 KiB` checksum/readback buffers) |
| **`actual_dxgi_local_usage_bytes`** | `3,086.117 MiB` | `5,134.117 MiB` |
| **`actual_dxgi_non_local_usage_bytes`** | `9.570 MiB` (`8 MiB` upload ring + staging) | `9.570 MiB` (`8 MiB` upload ring + staging) |
| **`driver_and_metadata_overhead_bytes`** | **`13.930 MiB`** (`0.45%` of logical cap) | **`13.930 MiB`** (`0.27%` of logical cap) |

---

## 6. Key Engineering Takeaways

1. **Zero-Overhead SM 6.6 Bindless Parity:** External precompiled SM 6.6 shaders (`ResourceDescriptorHeap[]`, `SamplerDescriptorHeap[]`, `NonUniformResourceIndex`) match the independent explicit-binding SM 6.0 reference renderer with **`0` channel error** across all 8 Direct and Command IR passes while executing with **`0` fallback PSO substitutions**.
2. **Real-Hardware RDNA 4 Tiled Resources Tier 4:** `TiledTextureManager` probed `D3D12_TILED_RESOURCES_TIER_4` on the RX 9070 XT, cleanly mapped `64 KiB` tiles from `GpuMemoryManager::create_tile_pool_heap` onto a `256×256` `CreateReservedResource` via `ID3D12CommandQueue::UpdateTileMappings`, and sampled bit-identically alongside Morton-detiled `BC7_UNORM` textures.
3. **Full-Budget Active Access Under Bounded Residency:** Both `99.01%` Series S (`7.525 GB / 7.600 GB`) and `97.50%` Series X (`13.162 GB / 13.500 GB`) committed budgets were actively swept across every `4 KiB` page on both GPU and CPU while `GpuResidencyManager` held live DXGI local VRAM strictly bounded at `3.014 GiB` (`3.000 GiB` cap + `13.93 MiB` driver metadata) and `5.014 GiB` (`5.000 GiB` cap + `13.93 MiB` driver metadata) with **`0 B`** post-teardown leak.
