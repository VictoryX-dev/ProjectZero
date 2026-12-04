# Project Zero — Milestone 9 Independent Verification Report

> **Verdict:** **PASS — SIGNED OFF** (`Wave 1` + `Wave 2` 100% Verified)  
> **Verifier Role:** Independent Verification & Correctness Engineer (independent verification, `Systems Engineering`)  
> **Milestone Baseline:** Built on locked Milestone 8 (`v0.8.0-translation-compat`, `267d7ff937a7286f75c5d6aa8d3f868bedeb2ad7`)  
> **Binding Specification:** [milestone-9-external-compat-spec.md](../architecture/milestone-9-external-compat-spec.md), `ADR-043`–`ADR-048` in [decisions.md](../architecture/decisions.md)  
> **Honesty & Scope Statement (`ADR-007`, `ADR-048`):** All results below reflect authentic, independently compiled and executed tests, benchmarks, static binary inspections, visual screenshot audits, and a continuous `930 s` (`15.5 min`) multi-gigabyte endurance run on live Windows 10/11 discrete PC hardware. Project Zero remains a clean-room Windows x86-64 compatibility runtime: unmodified retail Xbox games, encrypted `XVC`/`MSIXVC` containers, undocumented console-proprietary macro-tile layouts, Class 7 coherency (`ADR-012`/`ADR-024`), and DXR/Mesh/VRS (deferred to Milestone 10 per `ADR-027`) remain explicitly out of scope or deterministically rejected. `clang-cl.exe` is **absent on this host** (`CLANG_CL_NOT_FOUND`); all four builds were verified with MSVC `19.42.34436.0` + Ninja (`/W4 /WX`).

---

## 1. Host Verification Environment (`[VERIFIED]`)

| Component | Independently Verified Host Configuration |
| :--- | :--- |
| **Operating System** | Windows `10.0` (Build `26300`) x64 |
| **CPU** | AMD Ryzen 9 9950X3D 16-Core Processor (`32` logical threads, `AVX2`, `AVX-512F`) |
| **Host Physical RAM** | `31.188 GiB` DDR5 |
| **QPC High-Res Timer** | `10,000,000 Hz` (`100 ns` granularity) |
| **GPU Adapter** | AMD Radeon RX 9070 XT (`VID=0x1002`, `DID=0x7550`) |
| **Dedicated VRAM / Live DXGI Budget** | `16,191.469 MiB` dedicated / `15,419.465 MiB` live DXGI local budget |
| **D3D12 Feature Capabilities** | Feature Level `12_2` (`0xc200`), Max Shader Model `6.7` (`0x67`), **`TiledResourcesTier = 4`**, `GPU_UPLOAD = yes`, `EnhancedBarriers = yes` |
| **Toolchain** | MSVC `19.42.34436.0`, MASM64 `14.42.34436.0`, Ninja, Windows SDK `10.0.22621.0` (`dxc.exe`, `dxil.dll`, `dxcompiler.dll`); **`clang-cl.exe`: NOT INSTALLED (`CLANG_CL_NOT_FOUND`)** |

---

## 2. Adversarial Code, Spec & Visual Audit (Defects Caught & Resolved)

Prior to Wave 1 clean builds, independent verification performed line-by-line code audits, static isolation scans, and visual inspection of both Milestone 9 screenshots. Every defect identified was routed directly to the owning engineer and independently re-verified:

| # | Owner | Defect Found During Audit | Resolution & Re-Verification |
| :-: | :--- | :--- | :--- |
| **1** | the performance & architecture baseline (review item → review item) | `src/graphics/dxil_ingestion.cpp:660-771`: `-Qstrip_reflect` shaders parsed `SFI0`/`ISG1`/`OSG1` only — missing `PSV0` chunk fallback (`ADR-043` §3.1.2), leaving `bound_resources` empty and `compute_threads == {0,0,0}`. | Added bounds-checked `parse_psv0_chunk` (`PSVRuntimeInfo0/1/2` CS `NumThreadsX/Y/Z` + `PSVResourceBindInfo0/1` including unbounded arrays). Verified live on stripped PS & CS `.dxil` binaries (`compute_threads == {8,8,1}`). |
| **2** | the performance & architecture baseline + the memory subsystem (internal review → internal review) | `src/graphics/differential_validator.cpp:682`: `tile_pool_heap` allocated via `create_tile_pool_heap` was never retired in `cleanup`, leaking an `ID3D12Heap` per invocation. | the memory subsystem added fence-deferred `GpuMemoryManager::retire_tile_pool_heap`; the performance & architecture baseline wired `cleanup` retirement. Verified `0 B` residual leak. |
| **3** | the performance & architecture baseline (review item → review item) | `src/graphics/tiled_textures.cpp:552-740`: `map_tiles_to_heap` / `unmap_tiles` lacked checked subresource bounds, `UINT16_MAX` checks, overflow-safe `tile_x + tile_count_x`, and heap tile-capacity validation. | Fail-closed pre-validation added across entire batch prior to `UpdateTileMappings`. Verified clean across all 4 configs & ASan. |
| **4** | the memory subsystem (review item → review item) | `src/exec/win32_shim_abi.cpp:1330`: `shim_SetFilePointerEx` computed `base + liDistanceToMove.QuadPart` without signed-overflow guard. | Guarded `delta > INT64_MAX - base` (`ERROR_INVALID_PARAMETER`) and `delta < -base` (`ERROR_NEGATIVE_SEEK`). Verified clean under ASan. |
| **5** | the build & test subsystem (review item → review item) | `tests/exec/payloads/external_app/external_render_bridge.c:49`: `ExtBridgeBuildMortonTexture` double-Morton-encoded macro-tiles (`morton2d_encode(tile_x, tile_y)`), scrambling `docs/screenshots/m9_external_untailored_app_1440p.png` into 3 vertical stripes. | Fixed row-major macro-tile index (`tile_idx = tile_y * 16u + tile_x;`) with crisp `8×8` multi-color checkerboard + RGB gradient + gold border; visually re-inspected regenerated 1440p PNG (`PASS`). |
| **6** | the build & test subsystem (review item → review item) | `src/app/external_app_harness.cpp`: (a) per-frame `record_active_cpu_access(16)` caused monotonic unbounded drift in `actively_accessed_bytes` over `1M+` frames; (b) missing initial `trim_to_budget(0)` and GPU active touch over `pressure_bufs` (`14.7 MiB` GPU active). | Added initial `trim_to_budget(0)`, full GPU slab sweep (`ensure_resident` → `copy_buffer_region` → readback checksum → `record_active_gpu_access`), rotating per-frame residency paging + GPU touch, and `ByteSize{0}` checksum-only per-frame update. Wave 2 confirmed flat `6.014 GiB` `ActivelyAccessed` across `17.53M` frames (`0 B` drift). |

---

## 3. Wave 1 — Static Isolation, Binary Inspection, 4-Config Builds & `5×` CTest Stress

### 3.1 Static Isolation, Regression & Binary Integrity (`[VERIFIED]`)

- **M1–M8 Test & Forbidden-Path Isolation (`git diff --name-status v0.8.0-translation-compat`):**
  - **`0`** modifications to any existing M1–M8 test file (`104/104` existing tests preserved verbatim).
- **Untailored External App Zero-Header Isolation:**
  - `git grep -n "pz/" -- tests/exec/payloads/external_app` returned **`0` matches** across all 7 files (`external_untailored_app.c`, `external_render_bridge.{c,def}`, `external_forwarder_api.{c,def}`, `xinput1_4_stub.{c,def}`).
- **Zero Undocumented TEB/GS Writes (`ADR-032`):**
  - `git grep -nE "gs:\[58h\]|NtCurrentTeb|__readgsqword" -- include/ src/` returned **`0` executable matches** (comments/notes only).
- **PE/COFF Structural Verification (`dumpbin /headers /imports /exports` on `msvc-release/payloads/`):**
  - `external_untailored_app.exe`: Valid `PE32+` (`IMAGE_FILE_EXECUTABLE_IMAGE`, `0x22`), `.text`, `.rdata`, `.data`, `.pdata` (`RVA 0x5000`, size `0x48`), `.tls` (`RVA 0x33A0`, size `0x28`), `.idata` (`KERNEL32.dll` 18 documented Win32 imports + `XInput1_4.dll` `XInputGetState`), and genuine **`.didat` Delay Import Directory (`DataDirectory[13]`, `RVA 0x7000`, size `0x40`)** delay-loading `external_forwarder_api.dll` (`ExtApiInit`, `ExtApiBuildMortonTexture`, `ExtApiEncodeImaAdpcm`, `ExtApiFnv1a64`, `ExtApiUpdateBindlessScene`).
  - `external_forwarder_api.dll`: Verified **5 genuine forwarded exports** (`ExtApi*` → `external_render_bridge.ExtBridge*`) plus 1 local export (`ExtForwarderLocalPing`).
- **Visual Inspection of Milestone 9 Screenshots:**
  - [m9_external_sm66_bindless_diff.png](../screenshots/m9_external_sm66_bindless_diff.png): Visually inspected — crisp 3-panel triptych (SM 6.6 Bindless Guest 2×2 grid | Independent SM 6.0 Native Reference | Solid dark-green zero-diff heatmap confirming `0` ULP error across Morton RGBA8, 4-quadrant `NonUniformResourceIndex`, BC7 + Reserved Tiled, and Placed-Alias Compute).
  - [m9_external_untailored_app_1440p.png](../screenshots/m9_external_untailored_app_1440p.png): Visually inspected post-fix — clean `2560×1440` render showing crisp `8×8` multi-color checkerboard, smooth diagonal RGB gradient, and gold border (proving accurate `64 KiB` Morton detiling + SM 6.6 direct descriptor heap indexing + compute post-process).

### 3.2 Clean Isolated 4-Config Builds & `5×` Deterministic CTest Matrix (`[VERIFIED]`)

All four builds were configured from scratch inside isolated independent verification-owned directories with `-DPZ_WARNINGS_AS_ERRORS=ON` (`/W4 /WX`) and stress-tested via `ctest --output-on-failure --repeat until-fail:5 -j 4`:

| Isolated Build Directory | Configuration | Targets Built | Warnings / Errors | `5×` CTest Result | Elapsed Time | ASan / Leak Findings |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: |
| `msvc-release` | `Release` (`/O2 /W4 /WX`) | `368/368` | `0 / 0` | **`109/109 × 5 = 545/545 PASS`** | `16.12 s` | N/A |
| `msvc-debug` | `Debug` (`/Od /W4 /WX`) | `368/368` | `0 / 0` | **`109/109 × 5 = 545/545 PASS`** | `13.26 s` | N/A |
| `msvc-relwithdebinfo` | `RelWithDebInfo` (`/O2 /W4 /WX`) | `368/368` | `0 / 0` | **`109/109 × 5 = 545/545 PASS`** | `12.80 s` | N/A |
| `msvc-asan` | `RelWithDebInfo` + `PZ_ENABLE_ASAN=ON` | `368/368` | `0 / 0` | **`109/109 × 5 = 545/545 PASS`** | `20.65 s` | **`0` ASan / memory errors** |
| **TOTAL** | **4 Isolated Verifier Builds** | **`1,472/1,472`** | **`0 / 0`** | **`2,180 / 2,180 PASS (0 flakes)`** | `62.83 s` | **Clean** |

### 3.3 Independent Release Benchmark Cross-Check (`[VERIFIED]`)

Executed `msvc-release/pz_m9_benchmarks.exe` (`EXIT=0`) on uncontended RX 9070 XT + 9950X3D hardware and cross-checked against [milestone-9-compat-memory-benchmarks.md](../benchmarks/milestone-9-compat-memory-benchmarks.md):

| Benchmark | Published (the performance & architecture baseline) | Independent Verifier Reproduction | Parity Status |
| :--- | :--- | :--- | :---: |
| **External SM 6.6 DXIL Cold Full (`5,075 B`)** | Mean `256.80 µs`, p50 `220.70 µs` | Mean `263.23 µs`, p50 `225.30 µs` | **Verified** |
| **External SM 6.6 DXIL Cold `-Qstrip_reflect` (`3,003 B`)** | Mean `117.17 µs`, p50 `114.30 µs` | Mean `120.14 µs`, p50 `117.70 µs` | **Verified** |
| **Warm Level-`0.46` Cache Hit (`5,000` runs)** | Mean `6,578.7 ns`, p50 `6,600 ns` | Mean `6,565.7 ns`, p50 `6,500 ns` | **Verified** |
| **Morton 64 KiB `RGBA8` / `BC7` / `B5G6R5` (`1024²`)** | `1,419` / `3,788` / `2,399 MiB/s` | `1,408.7` / `3,701.2` / `2,400.6 MiB/s` | **Verified** |
| **M9 Differential Suite (`Direct` + `CmdIR`)** | `8/8 PASS`, `max_diff=0`, `0` fallbacks (`61.21 ms`) | **`8/8 PASS`, `max_diff=0`, `0` fallbacks (`59.35 ms`)** | **Bit-Exact** |
| **Series S Full-Budget (`7.6 GB` cap, `3.0 GiB` VRAM cap)** | `7.008 GiB` (`99.01%`), Active `7.000 GiB`, DXGI `3,086.12 MiB` (`+13.93 MiB` ovh), `0 B` leak | **`7.008 GiB` (`99.01%`), Active `7.000 GiB`**, identical GPU `0xff6ca033a516bec5` & CPU `0xdc0745ed44db2325`, DXGI `3,086.12 MiB` (`+13.93 MiB` ovh), `427.3 ms`, **`0 B` leak** | **Bit-Exact** |
| **Series X Full-Budget (`13.5 GB` cap, `5.0 GiB` VRAM cap)** | `12.258 GiB` (`97.50%`), Active `12.250 GiB`, DXGI `5,134.12 MiB` (`+13.93 MiB` ovh), `0 B` leak | **`12.258 GiB` (`97.50%`), Active `12.250 GiB`**, identical GPU `0x31a51e0f69dfed25` & CPU `0xacd48228cbcbe325`, DXGI `5,134.12 MiB` (`+13.93 MiB` ovh), `851.4 ms`, **`0 B` leak** | **Bit-Exact** |

### 3.4 D3D12 Debug Layer + GPU-Based Validation (GBV) Smoke Gate (`[VERIFIED]`)

Executed `msvc-release/pz_m9_external_app_runner.exe --profile series_x --width 1280 --height 720 --memory-target-mib 6144 --residency-cap-mib 2560 --headless-frames 15 --debug-layer 1`:
- **Exit Code:** **`0`** | **8-Stage Gate:** **`8/8 PASS`** | **`bridge_magic`:** `0x45585439` (`"EXT9"`)
- **D3D12 InfoQueue + GBV Errors:** **`0`** | **Fallback PSOs:** **`0`** | **Compatibility Diagnostics:** **`0`** | **Audio Underruns:** **`0`**
- **Memory & Residency:** Committed `6.041 GiB` (`6,486,175,744 B`), Actively Accessed `6.003 GiB` (`6,446,137,344 B`), Logical Resident Placed Heaps `2.500 GiB` (`2,684,354,560 B`), Actual DXGI Local `2.533 GiB` (`2,719,678,464 B`, `+26.06 MiB` driver/GBV metadata), `87` evictions / `63` make-residents.

---

## 4. Wave 2 — Continuous 15.5-Minute (`930 s`) Multi-GB External App Endurance Run (`[VERIFIED]`)

Executed `msvc-release/pz_m9_external_app_runner.exe --profile series_x --width 2560 --height 1440 --memory-target-mib 6144 --residency-cap-mib 2560 --stress-seconds 930 --telemetry-json "docs/benchmarks/milestone-9-external-app-endurance.json"` (`WAVE2_EXIT=0`). Full per-minute telemetry exported to [milestone-9-external-app-endurance.json](../benchmarks/milestone-9-external-app-endurance.json).

### 4.1 8-Stage External Application Gate Summary (`ADR-048`)

| Stage | Name | Status | Duration |
| :---: | :--- | :---: | :---: |
| **1** | `ExecutableLoading` | **PASS** | `0.333 ms` |
| **2** | `DependencyAndImportResolution` (`/DELAYLOAD` + Forwarded + `Win32Shim`) | **PASS** | `5.731 ms` |
| **3** | `EntryPointExecution` (`.tls` + `ext_app_exe_entry` + `HeapAlloc`/`VirtualAlloc`/`SRWLock`) | **PASS** | `0.089 ms` |
| **4** | `SystemAndGraphicsInitialization` (D3D12 SM 6.6 Bindless + Multi-GB RAM/VRAM + Residency) | **PASS** | `295.217 ms` |
| **5** | `ExternalShaderIngestion` (Win32 `CreateFileW`/`ReadFile` → `IDxcValidator` → `StrictExactOnly` PSOs) | **PASS** | `12.327 ms` |
| **6** | `FirstValidRenderedFrame` (`3,686,400 / 3,686,400` non-black `1440p` pixels, `0` fallbacks) | **PASS** | `21.585 ms` |
| **7** | `InteractiveApplicationLoop` (`XInputGetState` + dynamic bindless loop) | **PASS** | `930,000 ms` |
| **8** | `SustainedExecutionWithAudioInputStorage` (`5.1` Spatial + `IMA-ADPCM` + Win32 atomic saves + paging) | **PASS** | `930,000 ms` |

### 4.2 Aggregate Endurance & `ResidencyOverheadBreakdown` Metrics

| Metric | Verified `930 s` Wave 2 Value | Target / Gate |
| :--- | :--- | :---: |
| **Continuous Wall-Clock Duration** | **`930.0 s` (`15.50 minutes`)** | `>= 900 s` (**PASS**) |
| **Total Rendered Frames (`2560×1440`)** | **`17,529,418` frames** (`bridge_magic = 0x45585439`) | Sustained (**PASS**) |
| **Sustained Throughput & Frame Pacing** | **Mean `18,848.8 FPS`** (`p95 = 0.095 ms`, `p99 = 0.135 ms`, `p99.9 = 0.215 ms`) | Flat, no drift (**PASS**) |
| **1. Reserved / 2. Committed / 4. Mapped** | `6.002 GiB` / **`6.063 GiB`** (`6,509,768,704 B`) / `2.033 GiB` | `>= 6.0 GiB` (**PASS**) |
| **5. Actively Accessed Working Set** | **`6.014 GiB` (`6,457,196,544 B`)** (CPU `0xb9f79c3f41a25b7a` / GPU `0xf7f1c3787a1a6575`) | Multi-GB verified (**PASS**) |
| **`logical_resident_placed_heap_bytes`** | **`2,560.000 MiB` (`2.500 GiB` exact, flat Min 1 → Min 15)** | `<= 2.50 GiB` (**PASS**) |
| **`non_placed_committed_gpu_bytes`** | `30.125 MiB` (`31,588,352 B`) | Bounded (**PASS**) |
| **`actual_dxgi_local_usage_bytes`** | **`2,648.500 MiB` (`2.586 GiB`, `0 B` drift Min 1 → Min 15)** | Flat (**PASS**) |
| **`actual_dxgi_non_local_usage_bytes`** | `35.445 MiB` (`37,167,104 B`) | Bounded (**PASS**) |
| **`driver_and_metadata_overhead_bytes`** | **`58.371 MiB` (`61,206,528 B`, `0 B` drift Min 1 → Min 15)** | Transparent (**PASS**) |
| **Active Residency Paging Operations** | **`143,883` `Evict`** & **`143,859` `MakeResident`** (`~155 ops/s`) | Active paging (**PASS**) |
| **Host Process Working Set (`Min 1` → `Min 15`)** | `231.55 MiB` → `230.23 MiB` (`-1.32 MiB`, `0` host leak) | Flat (**PASS**) |
| **Live GPU Resource Count (`Min 1` → `Min 15`)** | **`132` → `132` (`0` resource leaks)** | Flat (**PASS**) |
| **Spatial `5.1` + `IMA-ADPCM` Audio** | **`17,529,417` quanta mixed**, **`0` underruns** | `0` underruns (**PASS**) |
| **Win32-Shimmed Atomic Saves (`saves\ext_state.sav`)** | **`93` commits / `93` byte-exact verifications** | `100%` verified (**PASS**) |
| **Fallbacks / Diagnostics / InfoQueue / Device Loss** | **`0` / `0` / `0` / `0`** | All `0` (**PASS**) |

### 4.3 Minute-by-Minute Stability Sampling (`Min 1` → `Min 15`)

| Min | Frames | FPS | p99 (ms) | Working Set (MiB) | DXGI Local (MiB) | Logical Resident (MiB) | Driver Ovh (MiB) | Actively Accessed (GiB) | Evicts / MakeRes | Res | Saves | Underruns / Fallbacks |
| :-: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :-: | :-: | :-: |
| **1** | `1,099,981` | `18,333.0` | `0.155` | `231.55` | `2,648.50` | `2,560.00` | `58.37` | `6.014` | `9,110 / 9,086` | `132` | `6` | `0 / 0` |
| **5** | `5,638,508` | `18,795.0` | `0.145` | `231.72` | `2,648.50` | `2,560.00` | `58.37` | `6.014` | `46,340 / 46,316` | `132` | `30` | `0 / 0` |
| **10** | `11,293,622` | `18,822.7` | `0.135` | `231.19` | `2,648.50` | `2,560.00` | `58.37` | `6.014` | `92,730 / 92,706` | `132` | `60` | `0 / 0` |
| **15** | `16,964,297` | `18,849.2` | `0.135` | `230.23` | `2,648.50` | `2,560.00` | `58.37` | `6.014` | `139,248 / 139,224` | `132` | `90` | `0 / 0` |

---

## 5. Final Sign-Off

Every Milestone 9 acceptance criterion (`ADR-043` through `ADR-048`, Wave 1 fast verification gates, and Wave 2 continuous `>= 15-minute` multi-gigabyte 8-stage external application endurance) is independently verified and satisfied with zero open defects. **Milestone 9 is SIGNED OFF for Lead Architect final approval.**
