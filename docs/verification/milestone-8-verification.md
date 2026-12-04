# Milestone 8 Independent Verification & Sign-Off Report

- **Milestone:** Milestone 8 — Shader/Pipeline Translation, Expanded Compatibility, Multi-GB Memory & 6-Stage Guest Application Gate (`v0.8.0-translation-compat`)
- **Verifier Role:** Independent Verification & Correctness Engineer (independent verification, read-only across all implementation, test, benchmark, and architecture files)
- **Verification Date:** 2026-12-04
- **Baseline Tag Audited Against:** `v0.7.0-scale-compatibility` (`64c2e72e81542d18e35f420be8e025ddb525ba39`)
- **Binding Specification & ADRs:**
  - [milestone-8-translation-compat-spec.md](../architecture/milestone-8-translation-compat-spec.md)
  - [decisions.md](../architecture/decisions.md) (`ADR-037` through `ADR-042`)
  - [compatibility-gaps.md](../architecture/compatibility-gaps.md)
  - [retail-readiness-blockers.md](../architecture/retail-readiness-blockers.md)
  - [milestone-8-compat-memory-benchmarks.md](../benchmarks/milestone-8-compat-memory-benchmarks.md)
- **Overall Verdict:** **PASS — SIGNED OFF (Wave 1 Fast Gate + Wave 2 15.5-Minute Multi-GB Application Endurance Gate)**

---

## 1. Host Verification Environment & Tooling (`[VERIFIED]`)

| Component | Verified Host Value |
| :--- | :--- |
| **OS** | Windows `10.0` (Build `26300`), x64 |
| **CPU & Physical RAM** | AMD Ryzen 9 9950X3D (16C / 32T, `AVX2=yes`, `AVX-512F=yes`), `31.19 GiB` physical DDR5 RAM |
| **GPU Adapter** | AMD Radeon RX 9070 XT 16 GB (`VID=0x1002`, `DID=0x7550`, `16,191.47 MiB` dedicated VRAM, `15,419.46 MiB` live DXGI local budget) |
| **Primary Compiler & Assembler** | MSVC `19.42.34436.0` (x64, Ninja, `PZ_WARNINGS_AS_ERRORS=ON`), MASM64 `14.42.34436.0` |
| **In-Process Shader Compiler** | Windows SDK `10.0.22621.0` `dxil.dll` + `dxcompiler.dll` (`IDxcCompiler3`, `-WX -Ges -O3 -Qstrip_reflect`, SM `6.0`) |
| **LLVM `clang-cl.exe`** | **Not installed on host (`CLANG_CL_NOT_FOUND`)** — stated explicitly per `ADR-007` honesty rules; clean MSVC 4-config verification (`Debug`, `Release`, `RelWithDebInfo`, `ASan`) executed. |

### Scope & Honesty Boundary Verification (`ADR-007`, `ADR-024`, `ADR-027`, `ADR-037`–`ADR-042`)

- `[VERIFIED]` **Clean-Room Scope Only:** All Milestone 8 binaries (`payload_m8_engine_lib.dll`, `payload_m8_complex_app.exe`, `payload_m8_illegal_insn.dll`, `pz_m8_complex_app_runner.exe`, `pz_m8_benchmarks.exe`, `m8_native_ref_multipass.hlsl`) are 100% independently authored clean-room workloads. Zero claims of retail Xbox game compatibility or retail FPS exist anywhere in code, docs, or benchmarks; remaining blockers are fully disclosed in [retail-readiness-blockers.md](../architecture/retail-readiness-blockers.md).
- `[VERIFIED]` **Strict Fallback Policy (`ADR-038`):** `PipelineFallbackPolicy::StrictExactOnly` (`fallback_substitutions == 0`) is enforced across all differential validation passes (`14/14`) and all Stage-4/5/6 guest application gates (`0` fallback substitutions).
- `[VERIFIED]` **Deferred & Rejected Boundaries:** Production `DXR` remains deferred to Milestone 10 (`ADR-027`); `ADR-012`/`ADR-024` Class 7 coherency (`UnsynchronizedConcurrentCpuGpuAliased`) remains deterministically rejected (`UnsupportedFeature`).

---

## 2. Independent Code, Spec, PE & Visual Audit

Audited every Milestone 8 module across the memory subsystem, the performance & architecture baseline (review item, review item), and the build & test subsystem (review item, review item, review item) line-by-line:

1. **Zero Unauthorized TEB/GS Mutation (`ADR-032`):**
   - Full-tree scan across `include/pz/**/*.hpp`, `src/**/*.cpp`, and `src/**/*.c` for `__readgsqword`, `__writegsqword`, `NtCurrentTeb`, and `gs:[58` confirmed **zero executable occurrences** (only 2 doc/comment assertions).
2. **PE32+ `.exe` + Guest-to-Guest `.dll` Linking & `dumpbin` Proof (`ADR-039`):**
   - `dumpbin /headers msvc-release/payloads/payload_m8_complex_app.exe` confirmed `File Type: EXECUTABLE IMAGE` (`characteristics = 0x0022` Executable, `DLL characteristics = 0x8160` `HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT | TERMINAL_SERVER_AWARE`), dedicated `.tls` (`1000`), `.pdata` (`1000`), and `.reloc` (`1000`) sections.
   - `dumpbin /imports` confirmed explicit ordinal imports (`Ordinal 1..6`) from companion guest DLL `payload_m8_engine_lib.dll` alongside named host imports (`pz_guest_poll_gamepad`, `pz_guest_submit_audio_frames`, `pz_k_report_checksum`) from `pz_guest_imports.dll`.
   - `ModuleLoader` dependency ref-counting blocks `unload_module(provider)` with `InvalidState` while dependent modules remain loaded, preserves 100% of M3 `PeParserTest` default expectations via `supported_with_extended_loader` + opt-in `allow_ordinal_imports`, and `seh_guard.cpp` / `execution_engine.cpp` capture `EXCEPTION_ILLEGAL_INSTRUCTION` (`0xC000001D`) and `EXCEPTION_PRIV_INSTRUCTION` (`0xC0000096`) RVAs + instruction bytes into Lock Level `5.80` `CompatibilityDiagnostics`.
3. **Shader IR (`PZSH`) -> Live In-Process DXIL & Differential Validator (`ADR-037`, `ADR-038`):**
   - `ShaderTranslator` (Lock Level `0.46`, cache lock never held during compilation) validates `"PZSH"` v1 binary headers + `FNV-1a64` CRC, rejects unsupported stages (`Geometry`/`Hull`/`Domain`/`Amplification`/`Mesh`/`Raytracing`) and opcodes (`>= 0xFF00`) with `CompatibilityDiagnostics`, loads Windows SDK `dxil.dll` before `dxcompiler.dll` (process-pinned), compiles SM 6.0 HLSL via `IDxcCompiler3` (`-WX -Ges -O3 -Qstrip_reflect`), and verifies signed `"DXBC"`/`"DXIL"` containers.
   - `FormatCompatibility` validates `RGBA8`/`BGRA8`/`SRGB`/`RGBA16F`/`R10G10B10A2`/`R11G11B10F`, `BC1`–`BC7` (`4×4` blocks + 256-B pitch), typeless depth views, and 4-channel `ShaderChannelSwizzle`, deterministically rejecting `NV12`/`P010`/`ASTC`/`ETC2`/`ConsoleTiledUnsupported`.
   - `GuestCommandStream` opcodes `17..24` (`SetRenderTargets`, `ClearRenderTarget`, `ClearDepthStencil`, `SetBlendFactor`, `SetStencilRef`, `CopyBufferRegion`, `CopyTextureRegion`, `AliasingBarrier`) validate descriptor heap kinds, bounds, non-overlap, format compatibility, and placed-footprint buffer sizes across both `Direct` and `Command IR` recorders.
4. **`SaveContainerService` & `SystemInfoService` (`ADR-040`):**
   - Verified post-open `GetFinalPathNameByHandleW` containment, rejection of `..`/symlinks/reparse points/UNC/ADS `:`, container byte & blob-count quotas, atomic `<key>.pzsv.tmp` + `"PZSV"` `FNV-1a64` CRC + `FlushFileBuffers` + `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`, and deterministic `CorruptedSaveBlob` detection on bit-rot/truncation.
5. **Visual Inspection of Both M8 PNG Screenshots (`ADR-038`, `ADR-042`):**
   - Visually inspected [m8_differential_guest_vs_native.png](../screenshots/m8_differential_guest_vs_native.png): crisp 3-panel triptych showing **Project Zero `PZSH` translated path** (left 3×2 grid: Reversed-Z green-over-red quads, Stencil portal-clipped cyan-gold box, MRT UV-normal gradient, Alpha + BlendFactor additive overlap, BC1 BGR1-swizzled checkerboard, Compute Reinhard tone-map), **Independent Native D3D12 Reference** (center 3×2 grid — visually identical), and **Diff Heatmap** (right 3×2 grid — uniform solid dark green confirming **`0` pixel channel diff across all 6 passes**).
   - Visually inspected [m8_complex_app_multigb_series_x.png](../screenshots/m8_complex_app_multigb_series_x.png): crisp `2560×1440` non-black rendered frame driven by guest-built `PZSH` shaders and guest-generated `BC1` checkerboard asset under `StrictExactOnly` (`0` fallbacks).

---

## 3. Defects Found by Independent Verifier & Confirmed Resolved

Every defect caught during independent verification code and endurance audits was reported peer-to-peer, patched by the owning engineer, audited, and re-verified across all 4 isolated builds:

| # | Board Ref | Owning Engineer & File | Defect Summary | Verified Resolution |
| :--- | :--- | :--- | :--- | :--- |
| 1 | internal review | the performance & architecture baseline (`src/graphics/guest_command_stream.cpp`) | `CopyTextureRegion` placed-footprint validation did not validate `src_footprint_format` or check `src_footprint_offset + required_bytes <= src_info->size_bytes`. | Added `query_format_compatibility_by_dxgi`, BC `4×4` check, `row_pitch >= row_bytes`, and overflow-checked (`checked_mul`/`checked_add`) buffer bounds validation. |
| 2 | internal review | the performance & architecture baseline (`src/graphics/differential_validator.cpp`) | Unchecked `operator*` inside `noexcept` `run_full_suite` and resource/descriptor/PSO leaks on early error return. | Replaced with `PZ_TRY_ASSIGN` `.has_value()` checks and `core::make_scope_exit` RAII cleanup + `pso_cache.shutdown()`. |
| 3 | internal review | the build & test subsystem (`src/app/guest_app_harness.cpp`) | Stencil enable & `D3D12_CLEAR_FLAG_STENCIL` issued against `DXGI_FORMAT_D32_FLOAT` (`40u`), which lacks a stencil plane. | Switched `st_revz.dsv_format` and `scene_dsv_tex.dxgi_format` to `45u` (`DXGI_FORMAT_D24_UNORM_S8_UINT`); verified `0` GBV/InfoQueue errors. |
| 4 | internal review | the build & test subsystem (`src/app/guest_app_harness.cpp`) | Multi-GB pool under-allocated (`~1.34 GiB` GPU `< 2.0 GiB` cap -> `0` evictions, `2 MiB` RAM) and `summary.memory_footprint` omitted `rt->gpu_memory()`'s `committed_bytes`. | Allocated `ram_target_mib` in `64 MiB` mapped/touched guest RAM chunks + `gpu_target_mib` across full `64 MiB` D3D12 placed slabs (`5.02 GiB` committed under `2.0 GiB` residency cap) and combined `cpu_fp` + `gpu_fp`. |
| 5 | internal review | the build & test subsystem (`guest_app_harness.{hpp,cpp}`, `m8_complex_app_runner.cpp`) | Missing Stage-6 periodic static-TLS `GuestThread` ticks, `minute_series` endurance telemetry, and `heap_fragmentation` JSON export; duplicate triptych capture calls. | Added 1 Hz Stage-6 static-TLS `GuestThread` ticks, Minute `0..15` `minute_series` + `heap_fragmentation` JSON export, and deduplicated triptych capture. |
| 6 | internal review | the build & test subsystem (`tests/exec/payloads/payload_m8_engine_lib.c`) | **Caught on initial 15.5-min Wave 2 run:** `pz_sin_approx`'s `while (x > kPi) x -= kTwoPi;` loop ran `O(sample_offset)` iterations per sample, linearly degrading frame time from `7.27 ms` P99 (Min 1) to `27.83 ms` P99 (Min 15). | Replaced with `O(1)` `kInvTwoPi` range reduction + `sample_offset %= 48000u`. Clean Wave 2 re-run held flat **`8,596 FPS` / `0.225 ms` P99** across `7,994,576` frames! |
| 7 | internal review | the build & test subsystem (`src/app/guest_app_harness.cpp`) | `active_gpu_touch_checksum` read from `gpu_fp` instead of `cpu_fp` (`0`), and XORing a constant per-frame CPU checksum across an even frame count cancelled `active_cpu_touch_checksum` to `0`. | Mixed `frame_idx` into per-frame CPU touch checksum and combined `cpu_fp`/`gpu_fp` GPU touch checksums; verified non-zero CPU + GPU checksums in Wave 2 JSON. |

---

## 4. Wave 1 — Isolated 4-Config Build, `5×` CTest Stress & GBV Verification

All four isolated verifier build trees were configured and compiled from scratch (`324/324` targets) with `PZ_WARNINGS_AS_ERRORS=ON` (`-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded`), followed by `5×` deterministic repeat stress (`ctest --output-on-failure --repeat until-fail:5 -j 4`) across all `104` M1–M8 CTest suites (`2,080` total test executions), plus post-review item 4-config rebuild and `5×` M8 CTest re-verification:

| Isolated Build Directory | Configuration | Warnings / Errors | Full CTest (`104/104`) × `5×` Stress (`520/520`) | post-fix Rebuild + M8 `5×` (`45/45`) |
| :--- | :--- | :---: | :---: | :---: |
| `msvc-debug` | MSVC Debug (`/W4 /WX`) | `0 / 0` | **520 / 520 PASS** (`11.69s`) | **PASS** (`0 / 0`) |
| `msvc-release` | MSVC Release (`/W4 /WX /O2`) | `0 / 0` | **520 / 520 PASS** (`10.15s`) | **PASS** (`0 / 0`) |
| `msvc-relwithdebinfo` | MSVC RelWithDebInfo (`/W4 /WX`) | `0 / 0` | **520 / 520 PASS** (`10.19s`) | **PASS** (`0 / 0`) |
| `msvc-asan` | MSVC AddressSanitizer (`/W4 /WX`) | `0 / 0` | **520 / 520 PASS** (`17.66s`, `0` ASan errors) | **PASS** (`2.77s`, `0` ASan errors) |
| **Total CTest Executions** | **All 4 Configs** | **0 / 0** | **2,080 / 2,080 PASS** (`100%`, `0` flakes) | **180 / 180 PASS** |

### Pre-Endurance 5 GiB D3D12 Debug Layer + GBV Smoke Gate (`msvc-release`)

- **Command:** `pz_m8_complex_app_runner.exe --profile series_x --memory-target-mib 5120 --residency-cap-mib 2048 --headless-frames 250 --debug-layer 1 --telemetry-json msvc-release/m8_gbv_smoke.json`
- **Result:** **`EXIT=0`**, `all_six_gates_passed = true`, `committed = 5.019 GiB` (`53 × 64 MiB` GPU slabs + `1.625 GiB` Guest RAM), `resident_heap = 2.000 GiB` exact (`25` `Evict` / `4` `MakeResident`), **`0` D3D12 InfoQueue / GBV errors**, **`0` fallback PSOs**, **`0` compatibility diagnostics**, **`0` audio underruns**, `1,268,908` non-black first-frame pixels.

---

## 5. Wave 1 — Independent Release Benchmark Reproduction (RX 9070 XT)

Executed `msvc-release/pz_m8_benchmarks.exe` (`BENCH_EXIT=0`) independently and cross-checked every section against [milestone-8-compat-memory-benchmarks.md](../benchmarks/milestone-8-compat-memory-benchmarks.md):

| Benchmark Section | Independent Verifier Reproduction (RX 9070 XT + 9950X3D) | Cross-Check Status |
| :--- | :--- | :---: |
| **A. `PZSH` -> Live In-Process DXIL (`ADR-037`)** | `In-Process DXC Loaded = YES`; serialize+deserialize `5.7 µs` P50; cold `PZSH`->DXIL **`3,428.6 µs` P50** (`avg_dxil = 2,781 B`); warm 128-bit cache hit **`2.4 µs` P50** (`1,428×` speedup, `1,000` hits / `32` misses); `2` unsupported rejections logged (`diag_count = 2`). | **PASS** |
| **B. Differential D3D12 Validator (`ADR-038`, `StrictExactOnly`)** | **`14 / 14 PASS`** (`101.93 ms`) across all 6 multi-pass features (`Reversed-Z`, `Stencil Portal`, `MRT RT0/RT1`, `Alpha+BlendFactor`, `BC1+BGR1`, `Compute ToneMap`) in BOTH `Direct` and `Command IR` modes: **`max_diff = 0`**, **`0` pixels > 1 ULP**, **`0` fallback substitutions**. | **PASS (Bit-Exact)** |
| **C. Placed-Heap Fragmentation (`ADR-041`)** | 5 mixed `64 KiB`–`16 MiB` checkerboard churn waves stayed within `12` `64 MiB` slabs (`768 MiB`), coalescing cleanly to **`0.0 MiB` in-use** / `12` full `64.0 MiB` contiguous free blocks. | **PASS** |
| **D1. Series S Multi-GB (`7.6 GB` Cap)** | `Reserved = 7.750 GiB`, **`Committed = 6.281 GiB` (`6.745 GB` = `88.8%` of cap)** (`RAM = 2.250 GiB`, `GPU = 4.000 GiB`), `Resident = 4.833 GiB` (`GPU_Heaps = 2.500 GiB` exact / **`DXGI_VRAM = 2.514 GiB`**, `Proc_WS = 2.333 GiB`), `Mapped = 2.281 GiB`, `ActivelyAccessed = 2.297 GiB` (`cpu_chk = 0xf81b6cfcfd239024`, `gpu_chk = 0xe7ccdef2f124e000`), `158` `MakeResident` (`47.3 µs` P50) / `182` `Evict` (`8.3 µs` P50), `804` in-flight skips, `device_lost = NO`, `0 B` post-teardown. | **PASS** |
| **D2. Series X Multi-GB (`13.5 GB` Cap)** | `Reserved = 11.000 GiB`, **`Committed = 9.531 GiB` (`10.234 GB` = `75.8%` of cap)** (`RAM = 3.500 GiB`, `GPU = 6.000 GiB`), `Resident = 7.582 GiB` (`GPU_Heaps = 4.000 GiB` exact / **`DXGI_VRAM = 4.014 GiB`**, `Proc_WS = 3.582 GiB`), `Mapped = 3.531 GiB`, `ActivelyAccessed = 3.570 GiB` (`cpu_chk = 0x7f8dd8eb408ac278`, `gpu_chk = 0x50ab18c4ce96e05c`), `158` `MakeResident` (`62.2 µs` P50) / `190` `Evict` (`8.7 µs` P50), `756` in-flight skips, `device_lost = NO`, `0 B` post-teardown. | **PASS** |

---

## 6. Wave 2 — Continuous 15.5-Minute Multi-Gigabyte Application Endurance Verification

- **Command Executed:**
  `.\build\msvc-release\pz_m8_complex_app_runner.exe --profile series_x --memory-target-mib 5120 --residency-cap-mib 2048 --stress-seconds 930 --telemetry-json "docs/benchmarks/milestone-8-multigb-endurance.json"`
- **Telemetry Artifact:** [milestone-8-multigb-endurance.json](../benchmarks/milestone-8-multigb-endurance.json)
- **Exit Code & Wall-Clock Duration:** **`EXIT=0`**, `wall_clock_elapsed_sec = 930.0 s` (**15.50 minutes** continuous execution; `>= 900s` Wave 2 requirement satisfied).

### Aggregate Wave 2 Endurance Summary (`payload_m8_complex_app.exe` + `payload_m8_engine_lib.dll`, `5.02 GiB` Committed, `2.00 GiB` Residency Cap)

| Metric | Verified Result | Status |
| :--- | :--- | :---: |
| **6-Stage Progressive Application Gate** | **6 / 6 PASS** (`Stage 1: 5.73 ms`, `Stage 2: 0.009 ms`, `Stage 3: 8.88 ms`, `Stage 4: 288.08 ms`, `Stage 5: 5.88 ms`, `Stage 6: 929,994 ms`) | **PASS** |
| **Total Frames Rendered / First Frame Check** | **`7,994,576` frames** (`1,268,908` non-black first-frame pixels, `first_frame_checksum = 0x4e88725a5d4f772d`) | **PASS** |
| **Throughput & Tail Latency (Flat 15.5-Min)** | **`8,596.37 FPS` mean** (`P95 = 0.165 ms`, **`P99 = 0.235 ms`**, `P99.9 = 0.315 ms`) | **PASS (Flat)** |
| **Fallback PSOs / Diagnostics / InfoQueue / Device Loss** | **`0` fallbacks / `0` diagnostics / `0` InfoQueue errors / `0` device loss** | **PASS** |
| **AudioService / SaveContainerService / Static-TLS Threads** | `7,994,575` quanta mixed (**`0` underruns**); **`93 / 93`** atomic save commits + CRC verifications; **`930`** static-TLS `GuestThread` cycles | **PASS** |
| **1. `Reserved` (`ADR-041`)** | Exact **`5,303,767,040 B` (`4.940 GiB`)** constant Minutes `0..15` | **PASS (Flat)** |
| **2. `Committed` (`ADR-041`, `>= 4.0 GiB` Gate)** | Exact **`5,388,963,840 B` (`5.019 GiB` / `5.389 GB`)** constant Minutes `0..15` (`53 × 64 MiB` D3D12 slabs + `1.625 GiB` Guest RAM) | **PASS (Flat)** |
| **3. `Resident` (`ADR-041`)** | **`2.210 GiB`** (`resident_heap = 2.000 GiB` exact cap every minute; **`DXGI_VRAM = 2.105 GiB` (`2,259,947,520 B`) bit-exact Min 1–15 = `0 B` VRAM drift**; `WorkingSet = 215.73 -> 214.80 MiB` = **`-0.93 MiB` drift**) | **PASS (Flat)** |
| **4. `Mapped` (`ADR-041`)** | Exact **`1,780,547,584 B` (`1.658 GiB`)** constant Minutes `0..15` | **PASS (Flat)** |
| **5. `ActivelyAccessed` (`ADR-041`)** | **`1,471,853,768 B` (`1.371 GiB` cumulative)** — verified non-zero checksums (`cpu_chk = 0x2eb817557a936220`, `gpu_chk = 0x4e88725a5d4f772d`) | **PASS** |
| **Multi-GB Live Residency Paging (`64 MiB` Slabs)** | **`133,263` `Evict` + `133,242` `MakeResident`** (**`> 8.3 TiB`** total VRAM residency turnover over 15.5 minutes) | **PASS** |
| **Active GPU Resources (Min 0 -> Min 15)** | Exact **`113`** constant at every minute `0..15` (`0` resource handle leaks) | **PASS (Flat)** |

### Minute-by-Minute Wave 2 Multi-GB Endurance Time-Series (`Minute 0` – `Minute 15`)

| Min | Elapsed (s) | Frames | Mean FPS | P99 (ms) | Working Set (MiB) | DXGI VRAM (GiB) | Committed (GiB) | Res Heap (GiB) | Evictions | MakeResidents | Active Res | Saves | TLS Ticks | Underruns | Fallbacks |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 0.0 | 1 | 0.0 | 0.000 | 224.40 | 2.104 | 5.019 | 2.000 | 21 | 0 | 113 | 1 | 1 | 0 | 0 |
| 1 | 60.0 | 516,614 | 8,610.0 | 0.225 | 215.73 | 2.105 | 5.019 | 2.000 | 8,631 | 8,610 | 113 | 7 | 60 | 0 | 0 |
| 2 | 120.0 | 1,035,318 | 8,627.5 | 0.225 | 215.73 | 2.105 | 5.019 | 2.000 | 17,276 | 17,255 | 113 | 13 | 120 | 0 | 0 |
| 3 | 180.0 | 1,552,081 | 8,622.6 | 0.225 | 214.30 | 2.105 | 5.019 | 2.000 | 25,889 | 25,868 | 113 | 19 | 180 | 0 | 0 |
| 4 | 240.0 | 2,069,908 | 8,624.5 | 0.225 | 214.30 | 2.105 | 5.019 | 2.000 | 34,519 | 34,498 | 113 | 25 | 240 | 0 | 0 |
| 5 | 300.0 | 2,586,665 | 8,622.1 | 0.225 | 214.90 | 2.105 | 5.019 | 2.000 | 43,132 | 43,111 | 113 | 31 | 300 | 0 | 0 |
| 6 | 360.0 | 3,104,564 | 8,623.7 | 0.225 | 215.34 | 2.105 | 5.019 | 2.000 | 51,763 | 51,742 | 113 | 37 | 360 | 0 | 0 |
| 7 | 420.0 | 3,621,996 | 8,623.7 | 0.225 | 214.36 | 2.105 | 5.019 | 2.000 | 60,387 | 60,366 | 113 | 43 | 420 | 0 | 0 |
| 8 | 480.0 | 4,139,446 | 8,623.8 | 0.225 | 214.36 | 2.105 | 5.019 | 2.000 | 69,011 | 68,990 | 113 | 49 | 480 | 0 | 0 |
| 9 | 540.0 | 4,658,465 | 8,626.7 | 0.225 | 214.36 | 2.105 | 5.019 | 2.000 | 77,662 | 77,641 | 113 | 55 | 540 | 0 | 0 |
| 10 | 600.0 | 5,177,000 | 8,628.3 | 0.225 | 214.84 | 2.105 | 5.019 | 2.000 | 86,304 | 86,283 | 113 | 61 | 600 | 0 | 0 |
| 11 | 660.0 | 5,695,522 | 8,629.5 | 0.225 | 215.33 | 2.105 | 5.019 | 2.000 | 94,946 | 94,925 | 113 | 67 | 660 | 0 | 0 |
| 12 | 720.0 | 6,212,156 | 8,627.9 | 0.225 | 214.80 | 2.105 | 5.019 | 2.000 | 103,556 | 103,535 | 113 | 73 | 720 | 0 | 0 |
| 13 | 780.0 | 6,730,640 | 8,629.0 | 0.225 | 214.80 | 2.105 | 5.019 | 2.000 | 112,198 | 112,177 | 113 | 79 | 780 | 0 | 0 |
| 14 | 840.0 | 7,241,853 | 8,621.2 | 0.225 | 214.80 | 2.105 | 5.019 | 2.000 | 120,718 | 120,697 | 113 | 85 | 840 | 0 | 0 |
| 15 | 900.0 | 7,745,446 | 8,606.0 | 0.225 | 214.80 | 2.105 | 5.019 | 2.000 | 129,111 | 129,090 | 113 | 91 | 900 | 0 | 0 |

---

## 7. Regression & Ownership Isolation Audit (`git diff v0.7.0-scale-compatibility`)

- `[VERIFIED]` **Zero M1–M7 Test Weakening:** `git diff --name-status v0.7.0-scale-compatibility` confirmed **0 modifications** to any M1–M7 test source file (`tests/core/`, `tests/memory/`, `tests/exec/*.cpp`, `tests/kernel/`, `tests/graphics/`, `tests/m7/`).
- `[VERIFIED]` **Verifier Read-Only Discipline:** independent verification authored exclusively [milestone-8-verification.md](../verification/milestone-8-verification.md), [milestone-8-multigb-endurance.json](../benchmarks/milestone-8-multigb-endurance.json), and isolated `build/msvc-*` build directories.

---

## 8. Final Sign-Off

All Milestone 8 Wave 1 (code/ADR audit, `dumpbin` PE32+ `.exe` + ordinal + `.tls` verification, zero TEB mutation, visual inspection of both PNGs, clean 4-config builds with `0` warnings, `2,080/2,080` 5× CTest stress passes across M1–M8 including ASan, 5 GiB D3D12 GBV validation, and independent RX 9070 XT `pz_m8_benchmarks` reproduction with `14/14` bit-exact `max_diff = 0` and Series S `6.28 GiB` / Series X `9.53 GiB` multi-GB validation) and Wave 2 (`15.5-minute` / `7,994,576`-frame / `5.02 GiB`-committed multi-GB application endurance with flat FPS/P99/RAM/VRAM/resources, `>8.3 TiB` live residency paging, `93/93` atomic saves, `930` static-TLS guest ticks, `0` fallbacks, `0` underruns, `0` errors) acceptance gates are **VERIFIED AND PASSED**.

**Signed off by:** independent verification (Independent Verification & Correctness Engineer) — **Ready for Lead Architect Milestone 8 Approval (`v0.8.0-translation-compat`).**
