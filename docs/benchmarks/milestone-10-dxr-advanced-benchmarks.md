# Milestone 10 Production DXR (1.0/1.1), Mesh Shaders, VRS, Enhanced Barriers & Full-Budget Memory Benchmarks

**Status:** `[VERIFIED]` — Authentic live hardware execution in **Release** (`/O2 /Ob2 /W4 /WX`, D3D12 Debug Layer `OFF`, GPU-Based Validation `OFF`).  
**Executable:** `pz_m10_benchmarks.exe` (`benchmarks/m10_dxr_advanced_bench.cpp`)  
**Scope Honesty (`ADR-007`, `ADR-053`):** All measurements reflect Project Zero's clean-room Milestone 10 hardware raytracing (`RaytracingManager`), Mesh/Amplification shaders, Tier-2 VRS, native Enhanced Barriers (`AdvancedGraphicsManager`), differential validation parity, and full-budget Series S / Series X active memory parity on discrete PC hardware. Completing the original 10-milestone foundational roadmap does **not** claim commercial retail Xbox game compatibility.

---

## 1. Host Hardware & Probed Milestone 10 Capabilities (`[VERIFIED]`)

| Component / Capability | Detected Value |
| :--- | :--- |
| **CPU** | AMD Ryzen 9 9950X3D 16-Core Processor (`32` logical threads, AVX2 + AVX-512F) |
| **Host Physical RAM** | `31.188 GiB` DDR5 |
| **High-Resolution Timer (QPC)** | `10,000,000 Hz` (`100 ns` tick granularity) |
| **GPU Adapter** | AMD Radeon RX 9070 XT (`VID = 0x1002`, `DID = 0x7550`, `16,191.469 MiB` VRAM) |
| **Feature Level / Shader Model** | Feature Level `12_2` (`0xc200`), Max Shader Model `6.7` (`0x67`) |
| **DXR Hardware Tier (`OPTIONS5`)** | **`Tier 1.1` (`11`)** — full DXR 1.0 `DispatchRays` + DXR 1.1 inline `RayQuery` |
| **Mesh Shader Tier (`OPTIONS7`)** | **`Tier 1` (`10`)** — Amplification (`as_6_5`) + Mesh (`ms_6_5`) shaders (`DispatchMesh`) |
| **Variable Rate Shading (`OPTIONS6`)** | **`Tier 2` (`2`)**, Shading Rate Image tile size = **`8×8` texels** |
| **Sampler Feedback (`OPTIONS7`)** | **`Tier 1.0` (`100`)** (`ID3D12Device8` native `MIN_MIP_OPAQUE` + resolve supported) |
| **Tiled Resources (`OPTIONS`)** | **`Tier 4` (`4`)** |
| **Enhanced Barriers (`OPTIONS12`)** | **`yes`** (`ID3D12GraphicsCommandList7::Barrier`) |
| **Compiler & Build Flags** | MSVC `19.42.34436.0`, Ninja, `Release`, `-std:c++latest /O2 /Ob2 /W4 /WX /Z7` |

---

## 2. Benchmark 1 — 20,000-Triangle BLAS Build, Dynamic Update & Two-Phase Compaction (`ADR-049`)

Measures `RaytracingManager` on a `20,000`-triangle (`100×100` displaced procedural grid) indexed BLAS configured with `ALLOW_UPDATE | ALLOW_COMPACTION | PREFER_FAST_TRACE`, followed by `10` dynamic `PERFORM_UPDATE` rebuilds and fence-gated two-phase compaction (`record_blas_compaction_query` → fence → `compact_blas_after_fence`).

| Operation | Measured Latency | Memory Footprint / Reduction |
| :--- | :---: | :--- |
| **Initial Cold BLAS Build** (incl. first-run driver BVH shader init + fence sync) | `812.583 ms` | Uncompacted BLAS: **`3,561.000 KiB`** \| Scratch: `2,559.750 KiB` |
| **Dynamic `update_blas` (`PERFORM_UPDATE`, `10` runs)** | **`p50 = 0.524 ms`**, **`p95 = 0.583 ms`** (mean `23.607 ms` incl. first-run cold init) | Zero in-flight scratch aliasing; retired strictly via `RetirementManager` |
| **Two-Phase Fence-Gated Compaction (`COPY_MODE_COMPACT`)** | `54.334 ms` | Compacted BLAS: **`1,798.250 KiB`** — **Saved `1,762.750 KiB` (`49.502%` reduction)** |

---

## 3. Benchmark 2 — 1,024-Instance Dynamic TLAS Build & Per-Frame Update (`ADR-049`)

Measures `RaytracingManager::build_tlas` and `update_tlas` (`PERFORM_UPDATE`, `16 B`-aligned instance upload, mandatory post-update `UAV` barrier) over `1,024` animated instances referencing the compacted `20,000`-triangle hero BLAS (`20.48M` instanced triangles).

| Operation | Measured Latency | TLAS Memory |
| :--- | :---: | :---: |
| **Initial `build_tlas` (`1,024` instances, cold init)** | `418.623 ms` | **`275.500 KiB`** |
| **Dynamic `update_tlas` (`20` frames, `1,024` moving instances)** | **`p50 = 0.750 ms`**, **`p95 = 0.904 ms`** (mean `10.307 ms` incl. first-run init) | `275.500 KiB` (in-place update, `0 B` heap growth) |

---

## 4. Benchmark 3 — DXR 1.0 `DispatchRays` vs. DXR 1.1 Inline `RayQuery` (`1024×1024`)

Executes `20` synchronized iterations each at `1024×1024` (`1,048,576` primary rays per frame plus secondary reflection / hard-shadow rays) against the `1,024`-instance (`20.48M`-triangle) TLAS.

| Raytracing Path (`1024×1024`, `20` runs) | Mean | Median (p50) | p95 | Primary Ray Throughput |
| :--- | :---: | :---: | :---: | :---: |
| **DXR 1.0 `DispatchRays`** (`m10_dxr_reflections_lib.dxil`, `lib_6_5`, depth `2` reflections) | `0.276 ms` | `0.218 ms` | `0.292 ms` | **`3,799.67 MPrimaryRays/s`** |
| **DXR 1.1 Inline `RayQuery` CS** (`m10_rayquery_shadows_cs.dxil`, `cs_6_5`, primary + shadow rays) | **`0.166 ms`** | **`0.155 ms`** | **`0.226 ms`** | **`6,309.69 MPrimaryRays/s`** (`1.66×` faster) |

---

## 5. Benchmark 4 — Mesh Shaders, Tier-1/Tier-2 VRS & Legacy vs. Enhanced Barriers (`ADR-050`)

### 5.1 Amplification + Mesh Shader Throughput (`2560×1440`)
- **`m10_meshlet_cull_as_ms_ps.hlsl` (`as_6_5` + `ms_6_5` + `ps_6_5`, `DispatchMesh(16, 1, 1)` = `528` candidate meshlets, `30` runs):**
  - **Mean:** `0.216 ms` | **Median (p50):** **`0.116 ms`** | **p95:** `0.214 ms`

### 5.2 Variable Rate Shading `1×1` vs. `2×2` Fragment Speedup (`2560×1440`)
Heavy procedural fragment shader (`8` fullscreen draws × `96` trig loop iterations per pixel @ `2560×1440`, `20` frames):

| Shading Rate | Mean Frame Time | Median (p50) | Measured Speedup |
| :--- | :---: | :---: | :---: |
| **VRS `1×1` (`D3D12_SHADING_RATE_1X1`)** | `7.245 ms` | `7.078 ms` | `1.000×` baseline |
| **VRS `2×2` (`D3D12_SHADING_RATE_2X2`)** | **`1.639 ms`** | **`1.628 ms`** | **`4.421×`** |

### 5.3 Legacy `ResourceBarrier` vs. Native CL7 Enhanced Barrier CPU Recording Overhead
`1,000` texture barriers per batch × `40` iterations on `DirectD3d12CommandRecorder`:

| Barrier API | Mean CPU Record Cost | Median (p50) | Delta |
| :--- | :---: | :---: | :---: |
| **Legacy `ID3D12GraphicsCommandList::ResourceBarrier`** | `136.125 ns/barrier` | `135.000 ns/barrier` | Baseline |
| **Native `ID3D12GraphicsCommandList7::Barrier` (Enhanced)** | **`122.675 ns/barrier`** | **`113.000 ns/barrier`** | **`-9.9%` mean / `-16.3%` p50** |

---

## 6. Benchmark 5 — Milestone 10 Differential Rendering Parity (`StrictExactOnly`, `0` Fallbacks)

Executes `DifferentialRenderValidator::run_m10_dxr_and_advanced_suite` (`256×256` per pass, `853.794 ms` total) comparing Project Zero's `RaytracingManager` + `AdvancedGraphicsManager` + `ICommandRecorder` (`Direct` & `Command IR`) pixel-for-pixel against independent standalone raw `ID3D12Device5` / `ID3D12Device2` / `ID3D12GraphicsCommandList{4,5,6,7}` reference renderers.

- **Overall Result:** **`7/7 PASS` (`100%` bit-exact across every DXR, Mesh, VRS & Enhanced Barrier pass)**
- **Total Pipeline Fallback Substitutions:** **`0`** (`PipelineFallbackPolicy::StrictExactOnly`)

| Differential Pass | Lowering Path | Max Channel Diff | Mean Abs Diff | Pixels > 1 ULP | Result |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `1_DXR_1_0_DispatchRays_Reflections` (compacted BLAS + SBT) | Direct | `0` | `0.000` | `0` | **PASS** |
| `2_DXR_1_1_Inline_RayQuery_DynamicTlas` (post-`update_tlas`) | Direct | `0` | `0.000` | `0` | **PASS** |
| `2_DXR_1_1_Inline_RayQuery_DynamicTlas` (post-`update_tlas`) | Command IR | `0` | `0.000` | `0` | **PASS** |
| `3_Mesh_And_Amplification_Meshlets` (`as_6_5`+`ms_6_5`+`ps_6_5`) | Direct | `0` | `0.000` | `0` | **PASS** |
| `3_Mesh_And_Amplification_Meshlets` (`as_6_5`+`ms_6_5`+`ps_6_5`) | Command IR | `0` | `0.000` | `0` | **PASS** |
| `4_VRS_Tier2_And_EnhancedBarriers` (`8×8` foveated VRS + CL7) | Direct | `0` | `0.000` | `0` | **PASS** |
| `4_VRS_Tier2_And_EnhancedBarriers` (`8×8` foveated VRS + CL7) | Command IR | `0` | `0.000` | `0` | **PASS** |

---

## 7. Benchmark 6 — Full-Budget Active Working-Set Memory Parity (Preserved from M9)

Confirms zero regression in Milestone 9's full-budget active memory saturation (`ADR-047`) and transparent `ResidencyOverheadBreakdown`:

| Profile | Committed (`%` of Cap) | Actively Accessed (GPU + CPU) | Logical Resident Placed vs. DXGI Local | Driver/Meta Overhead | Post-Teardown Leak | Result |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Series S (`7.6 GB` cap)** | `7.008 GiB` (`7.525 GB` = **`99.009%`**) | `7.000 GiB` (`4.50` GPU + `2.50` CPU) | `3,072.00 MiB` vs. `3,086.12 MiB` | `13.992 MiB` (`0.46%`) | **`0 B`** | **PASS** |
| **Series X (`13.5 GB` cap)** | `12.258 GiB` (`13.162 GB` = **`97.495%`**) | `12.250 GiB` (`8.00` GPU + `4.25` CPU) | `5,120.00 MiB` vs. `5,134.12 MiB` | `13.992 MiB` (`0.27%`) | **`0 B`** | **PASS** |
