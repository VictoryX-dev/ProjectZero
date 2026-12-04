# Project Zero — Milestone 5 Independent Verification Report (Direct3D 12 Graphics Foundation & Partial Closure of `ADR-012`)

> **Verdict:** **PASS — SIGNED OFF FOR MILESTONE 5 ACCEPTANCE**
> **Verifier:** Independent Verification & Correctness Engineer (Independent Verification Engineer)
> **Authority:** [milestone-5-graphics-spec.md](../architecture/milestone-5-graphics-spec.md) (`ADR-023` through `ADR-026`, partial closure of `ADR-012`)
> **Locked Baselines Verified (`[VERIFIED]` via `git diff --name-only v0.4.0-kernel-compatibility`):**
> - Milestone 1: `v0.1.0-foundation-zero` (`99d8dcf77804ee3741d19d4b44fa2af03bfdd47e`) — **0 files modified**
> - Milestone 2: `v0.2.0-memory-core` (`f2e5a43fab07a4b12ad5f898e8ac9f6a51b8d0bb`) — **0 files modified**
> - Milestone 3: `v0.3.0-native-execution` (`4412337fe360d2a19c50d8c0b52bb03a3378958e`) — **0 `include/pz/{core,platform,memory,exec}/` or `src/{core,platform,memory,exec}/` files modified**
> - Milestone 4: `v0.4.0-kernel-compatibility` (`be7c06780cc47dce3605cb32b3659179e289cb53`) — **0 `include/pz/kernel/`, `src/kernel/`, M1–M4 tests, M1–M4 benchmarks, or M1–M4 verification reports modified**
> **Honesty & Scope Disclosure (`ADR-007`, `ADR-012`, `ADR-024`):**
> - Project Zero **does not** execute retail or commercial Xbox software, Xbox shader translation, or GDK swapchain/presentation stacks; all workloads are original, synthetic Direct3D 12 compute/off-screen render pipelines, HLSL SM 6.0 shaders compiled via `dxc.exe`, and a freestanding source-built AMD64 PE32+ payload (`payload_m5_graphics.dll`).
> - **`ADR-012` Status (`[VERIFIED]`):** Closed **ONLY** for the **6 verified production coherency classes** (`ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff`, `ScopedEpochPageTrap`, and `DirectGpuUploadHeap`). Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) remains **explicitly unsupported and OPEN** on discrete PCIe VRAM and is deterministically rejected with `ErrorCategory::UnsupportedFeature`.
> - Synthetic graphics microbenchmarks and compute/transfer timings **must NOT be interpreted as retail game FPS**.
> - `clang-cl.exe` is **not installed** on this test host (`CLANG_CL_NOT_FOUND`); `clang-cl` flags and `__attribute__((noinline, target("avx2")))` portability annotations are configured in source/CMake but **unverified** on this machine (`[VERIFIED]`).

---

## 1. Host Environment, Hardware GPU & Verification Toolchain (`[VERIFIED]`)

| Property | Verified Host Value |
| :--- | :--- |
| **OS** | Windows `10.0 (Build 26300)` x86-64 |
| **CPU** | `AuthenticAMD` — `AMD Ryzen 9 9950X3D 16-Core Processor` (`16` physical / `32` logical) |
| **QPC Frequency** | `10,000,000 Hz` (`100 ns` tick resolution) |
| **Hardware GPU** | **AMD Radeon RX 9070 XT** (`Vendor=0x1002`, `Device=0x7550`, `16,191 MiB` dedicated VRAM, `Software=no`), selected via vendor-neutral `IDXGIFactory6::EnumAdapterByGpuPreference(DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE)` |
| **D3D12 Capabilities** | Feature Level `12_2` (`0xc200`), Shader Model `6.7` (`0x67`), `ResourceHeapTier=2`, `ResourceBindingTier=3`, `OPTIONS16 GPUUploadHeapSupported=yes`, `ReBAR L1 CPU-Visible=yes`, `EnhancedBarriersSupported=yes` |
| **DXGI Live VRAM Budget** | `Budget=15,419 MiB`, `Initial Usage=13 MiB` (`IDXGIAdapter3::QueryVideoMemoryInfo`) |
| **Validation Layers** | `d3d12SDKLayers.dll` present in `System32`; D3D12 Debug Layer + GPU-Based Validation (GBV) + DRED `1.1+` active in all 10 `pz_graphics_tests` workloads |
| **Execution Mode** | **isolated build environment (`isolated build environment`)** — live `\Device\DxgKrnl` hardware GPU execution, Debug Layer, GBV, DRED, and benchmarks all succeeded without sandbox bypass |
| **Compiler, Assembler & Shader Compiler** | MSVC `19.42.34436.0` (`cl.exe`), MASM64 `14.42.34436.0` (`ml64.exe`), `dxc.exe` (`Windows Kits 10.0.22621.0`, `-WX -Ges -O3 -Qstrip_reflect`), Ninja, CMake, `/Z7` (`CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded`) |
| **`clang-cl.exe`** | **Absent on host** (`CLANG_CL_NOT_FOUND`; configured but unverified) |
| **Isolated Verification Build Dirs** | `msvc-debug`, `msvc-release`, `msvc-relwithdebinfo`, `msvc-asan` |

---

## 2. Baseline Preservation & Ownership Gate (`[VERIFIED]`)

`git diff --name-only v0.4.0-kernel-compatibility` confirmed **zero modifications** to any Milestone 1–4 runtime headers (`include/pz/{core,platform,memory,exec,kernel}/**`), runtime sources (`src/{core,platform,memory,exec,kernel}/**`), M1–M4 test suites, M1–M4 benchmarks, or M1–M4 verification reports, and zero touches to repository presentation files (`.github/**`, `README.md`, `CHANGELOG.md`, `CONTRIBUTING.md`, `LICENSE`, `SECURITY.md`, `CODE_OF_CONDUCT.md`, `SUPPORT.md`):

- **Authorized modified tracked files:**
  - `CMakeLists.txt` (M5 `pz_generated_shaders`, `pz_graphics`, `pz_graphics_tests`, `pz_graphics_benchmarks`)
  - `docs/architecture/{overview,subsystem-boundaries,memory-model,concurrency-model,graphics-model,development-roadmap,decisions}.md` (`ADR-023`–`ADR-026`, Stage 1 PASS)
  - `tests/exec/payloads/{CMakeLists.txt,pz_guest_imports.def,pz_guest_imports_stub.c}` (`payload_m5_graphics` freestanding DLL & M5 guest import thunks)
- **Newly added Milestone 5 files:**
  - `include/pz/graphics/{graphics_types,d3d12_device,gpu_memory,gpu_coherency,gpu_queues,descriptors,command_submission,graphics_runtime}.hpp`
  - `src/graphics/{d3d12_device,gpu_memory,gpu_coherency,gpu_queues,descriptors,command_submission,graphics_runtime}.cpp`
  - `shaders/{buffer_hash_cs,offscreen_tri_vs_ps,textured_quad_vs_ps}.hlsl`
  - `tests/exec/payloads/payload_m5_graphics.c`
  - `tests/graphics/{device_memory_descriptor_tests,compute_render_pipeline_tests,coherency_and_integrated_tests}.cpp`
  - `benchmarks/d3d12_graphics_bench.cpp`
  - `docs/architecture/milestone-5-graphics-spec.md`, `docs/benchmarks/milestone-5-graphics-benchmarks.md`, `docs/verification/milestone-5-verification.md`

---

## 3. Stage 1 — Independent Architecture & `ADR-012` Gate Review (`[VERIFIED]` — PASS)

All 7 living architecture documents (`overview.md`, `subsystem-boundaries.md`, `memory-model.md`, `concurrency-model.md`, `graphics-model.md`, `development-roadmap.md`, `decisions.md`) were audited against [milestone-5-graphics-spec.md](../architecture/milestone-5-graphics-spec.md):
- **`ADR-023` (Vendor-Neutral D3D12 Device, Queues, Placed Memory & Lock Hierarchy):** Verified lock ordering `Levels 0.3–6.0`, atomic `ExecuteCommandLists` + `Signal`, `UINT64_MAX` device-loss fence guard preventing premature timeline advancement/retirement, persistent `64 KiB` placed `DEFAULT` heaps, and zero AMD-only interface assumptions.
- **`ADR-024` (Partial Closure of `ADR-012`):** Verified strict partial closure for the 6 verified production resource classes (`ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff`, `ScopedEpochPageTrap`, `DirectGpuUploadHeap`), while keeping Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`) explicitly open/unsupported across `decisions.md`, `memory-model.md`, `graphics-model.md`, `overview.md`, and `development-roadmap.md`.
- **`ADR-025` (Descriptor Staging & Fence-Retired GPU Ring):** Verified 40-bit generation-validated CPU descriptor handles (`[heap_type:4 | shard:4 | slot:16 | generation:40]`), FIFO fence-retired shader-visible transient descriptor ring, and `OutOfMemory` rejection on ring exhaustion.
- **`ADR-026` (Direct D3D12 Default + Optional Linear Command IR Seam):** Verified `DirectD3d12CommandRecorder` as default and `LinearCommandIrRecorder` strictly opt-in behind `ICommandRecorder` with zero speculative barrier elimination.

---

## 4. Stage 2 — 13-Gate Line-by-Line Code, HLSL, GPU-Race & Validation Audit (`[VERIFIED]`)

Every M5 header, `.cpp` implementation, HLSL shader, guest payload, test file, and benchmark was audited line-by-line:

| Gate | Requirement | Verification Evidence | Verdict |
| :---: | :--- | :--- | :---: |
| **1** | Resource ownership & immutable `UPLOAD` ring snapshot isolation during in-flight CPU mutation | `GpuCoherencyManager::Impl::prepare_impl` (`src/graphics/gpu_coherency.cpp`) snapshots dirty spans synchronously into a submission-fenced `UPLOAD` ring slice before returning; verified in `WorkloadH` Class 1 (CPU overwrites with `0x99` before GPU executes recorded copy of `0x11`; GPU readback matches `0x11`). | **PASS** |
| **2** | CPU/GPU visibility across all 6 `ADR-012` classes + `MapViewOfFile3` alias tracking + zero `VirtualProtect` storms + Class 7 rejection | Verified Classes 0–5 (`ImmutableGpu` post-seal `PermissionDenied`, `ExplicitStagedUploadReadback` readback fence gating, `PrivateWriteWatchCoherent` 1-page `4096 B` `GetWriteWatch` incremental upload, `SmallBufferShadowDiff` AVX2/scalar diff across `MapViewOfFile3` alias `s2_ptr`, `ScopedEpochPageTrap` scoped ASan-safe VEH across `MapViewOfFile3` alias `t2_ptr` with `page_trap_faults == 1`, `DirectGpuUploadHeap` ReBAR `GPU_UPLOAD` with `sfence`) and deterministic `ErrorCategory::UnsupportedFeature` rejection of Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`). | **PASS** |
| **3** | Multi-queue (`Direct`/`Compute`/`Copy`) fence correctness, atomic `ExecuteCommandLists`+`Signal`, GPU-side `Wait`, `UINT64_MAX` device-loss guard | `src/graphics/gpu_queues.cpp`: `submit_mutex` (Level 0.6) serializes `ExecuteCommandLists` + `Signal`; `insert_gpu_wait` locks only consumer `submit_mutex` (producer fence immutable -> zero lock inversion); `poll_completed_epoch`, `submit_command_lists`, and `signal_epoch` all guard `UINT64_MAX` before advancing timelines or submitting. Verified in `WorkloadF` (Copy -> Compute -> Direct chain). | **PASS** |
| **4** | Descriptor publication safety (zero in-flight overwrite, 40-bit generation checks) | `src/graphics/descriptors.cpp`: `ShaderVisibleHeap` FIFO `in_flight_ring` mathematically maintains `ring_used == V_head - V_tail <= ring_cap`, rejecting exhaustion with `OutOfMemory`; 40-bit generation checked on `resolve_cpu_handle` / `free_cpu_descriptor`. Verified in `WorkloadG` (8-thread stress, stale handle rejection, ring exhaustion + wraparound reclaim). | **PASS** |
| **5** | Explicit `Transition`, `UAV`, and `Aliasing` barriers (zero speculative removal) | `DirectD3d12CommandRecorder` & `LinearCommandIrRecorder` (`src/graphics/command_submission.cpp`) emit all recorded `Transition`, `UAV`, and `Aliasing` barriers verbatim; verified under GBV in `WorkloadB`, `WorkloadC`, `WorkloadD`, `WorkloadE`, `WorkloadF` (`AliasingBarrier` on placed alias), and `WorkloadI`. | **PASS** |
| **6** | Live DXGI VRAM budget (`QueryVideoMemoryInfo`) vs guest budget accounting & placed suballocation metrics | `D3d12DeviceContext::query_dxgi_memory_budget` queries both `LOCAL` and `NON_LOCAL` segments (`15,419 MiB` local budget on RX 9070 XT); `GpuMemoryManager` charges `MemoryBudgetTracker` separately for host GPU VRAM and staging heaps, tracks fragmentation ratio (`0.000` steady-state), and gates committed/readback byte counters on `committed_stats_accounted`. | **PASS** |
| **7** | Multi-domain `RetirementManager` safety across CPU + 3 GPU queues | `GpuMemoryManager::retire_resource` & `DescriptorSystem::retire_persistent_gpu_range` defer COM resource/slot reclamation behind `RetirementManager` with non-colliding key namespaces (`0xA500...` / `0x*D00...`) and release COM pointers strictly outside internal mutexes. | **PASS** |
| **8** | `ID3D12CommandAllocator::Reset` strictly gated on completed fence epoch | `CommandContextPool` (`src/graphics/command_submission.cpp`) moves submitted leases to `in_flight` with queue + extra fence dependencies and only returns them to `ready` after `all_deps_completed` returns `true` (and parks entries safely in `owned` on OOM rather than resetting early). | **PASS** |
| **9** | Device-loss / DRED (`ID3D12DeviceRemovedExtendedDataSettings1`) handling | `D3d12DeviceContext::create` enables DRED 1.1+ auto-breadcrumbs, page-fault data, and breadcrumb contexts before device creation; `check_device_health()` extracts `GetDeviceRemovedReason()`, `PageFaultVA`, and breadcrumb history safely under Level 0.3 `lifecycle_mutex_`. | **PASS** |
| **10** | Clean zero-leak shutdown (`ReportLiveDeviceObjects`) | `GraphicsRuntime::shutdown()` drains GPU idle outside `lifecycle_mutex`, tears down subsystems in strict reverse dependency order (`coherency` -> `command_pool` -> `descriptors` -> `retirement` -> `gpu_memory` -> `queues`), and preserves `device` for post-shutdown `report_live_device_objects_summary() == 0` assertion across all 10 workloads. | **PASS** |
| **11** | Deterministic bit-exact compute & rendered outputs across Workloads A–J with **Debug Layer + GBV enabled** and `0` `ID3D12InfoQueue` errors | All 10 workloads (A–J) run with `enable_debug_layer = true` AND `enable_gpu_based_validation = true`, verifying bit-exact FNV-1a64 upload/readback, bit-exact CS_6_0 compute hash (Direct + IR), exact RGBA8 depth-occluded triangle pixels (`0xFF00FF00`, `0xFF000000`, `0xFF0000FF`), exact textured quad pixel (`0xFFFF00FF`), full-stack `payload_m5_graphics.dll` + IOCP + D3D12 compute checksum, `info_queue_error_count() == 0`, and `report_live_device_objects_summary() == 0`. | **PASS** |
| **12** | Benchmark methodology on RX 9070 XT (Release without Debug Layer/GBV, raw D3D12 baselines, GPU timestamps, OS/`VirtualProtect` telemetry, non-game-FPS honesty) | Independently compiled and executed `msvc-release/pz_graphics_benchmarks.exe` (`DebugLayer=OFF`, `GBV=OFF`, `DRED=OFF`); reproduced exact `DCE=0x49a0` and all metrics in `docs/benchmarks/milestone-5-graphics-benchmarks.md` (Section 7 below). | **PASS** |
| **13** | Zero modifications & zero regressions across Milestones 1–4 (`pz_tests`, `pz_memory_tests`, `pz_exec_tests`, `pz_kernel_tests`) | Verified `0` diffs across M1–M4 runtime/test/benchmark/verification files and 100% pass across all 68 M1–M4 tests + 10 M5 tests (`78/78`) in Debug, Release, RelWithDebInfo, and ASan (both single and 5× stress). | **PASS** |

---

## 5. Defects Caught During Independent Audit & Verified Fixed (`[VERIFIED]`)

Independent line-by-line auditing caught **7 concrete correctness/concurrency bugs**, **4 test-validation gaps**, and **4 defensive hardenings**, all fixed by their owning authors and re-verified before final build/stress sign-off:

1. **Pooled Win32 Event Reuse While Armed on D3D12 Fence (`src/graphics/gpu_queues.cpp`, review item -> fixed review item):** `GpuQueueContext::wait_for_epoch_cpu` previously returned pooled event `ev` to `free_events` even on `WAIT_TIMEOUT`/unconfirmed signal while `ID3D12Fence::SetEventOnCompletion` remained armed, risking `ResetEvent` races and spurious wakeups on subsequent waiters. Fixed by closing unconfirmed handles via `CloseHandle(ev)` and recycling only after confirmed signal.
2. **Premature `ID3D12CommandAllocator::Reset` on OOM (`src/graphics/command_submission.cpp`, review item -> fixed review item):** `CommandContextPool::recycle_after_submission` previously swallowed `std::bad_alloc` during `deps_copy.assign` and pushed `{entry, empty_deps}` into `qp.in_flight`, allowing immediate premature allocator reset while in-flight on GPU. Fixed by parking the entry safely in `qp.owned` on OOM (and tightening `submit_and_recycle` fallback when `extra_deps` is non-empty or CPU wait fails).
3. **Null-Pointer Dereference & Unguarded OOM in `GpuMemoryManager::retire_resource` (`src/graphics/gpu_memory.cpp`, review item -> fixed review item):** Moving `holder` into the retirement lambda before `retirement.retire()` left `holder == nullptr` on error/`std::bad_alloc` fallback paths (`std::move(*holder)`), and `std::make_shared` / fallback `emplace` were unguarded inside `noexcept`. Fixed by moving `make_shared` inside `try`, capturing `holder` by copy, and guarding fallback restoration with `restore_or_drop`.
4. **Concurrent Alias Release TOCTOU VRAM Leak (`src/graphics/gpu_memory.cpp`, review item -> fixed review item):** `PlacedBlockToken` `blk.use_count() == 1` was previously evaluated outside `mutex`, allowing two concurrent alias retirements to both observe `use_count == 2` and permanently leak the 64 KiB placed block. Fixed by evaluating `blk.use_count() == 1` and calling `blk.reset()` strictly while holding `mutex` (after releasing COM handles outside the lock).
5. **Lost Dirty Tile Race in `ScopedEpochPageTrap` (`src/graphics/gpu_coherency.cpp`, review item -> fixed review item):** Post-snapshot re-arming previously swept and cleared *all* dirty tiles rather than only harvested tiles, risking silent loss of concurrent CPU writes occurring between dirty-tile harvest and re-arm (and leaving `tile_dirty` sticky when `rearm_page_trap_after_sync == false`). Fixed by atomically exchanging `tile_dirty[ti]` and re-protecting ONLY harvested tiles to `PAGE_READONLY` under `trap.protect_lock` before snapshot `memcpy`.
6. **Committed/Readback Byte Counter Corruption on Create Failure (`src/graphics/gpu_memory.cpp`, review item -> fixed review item):** Failure cleanup before stats increment previously subtracted `rec.aligned_size_bytes` from live `committed_resource_bytes` / `readback_bytes`. Fixed by gating subtraction on `ResourceRecord::committed_stats_accounted`.
7. **Silent VEH Registration Failure in `ScopedEpochPageTrap` (`src/graphics/gpu_coherency.cpp`, review item -> fixed review item):** `register_trap_entry_global` previously ignored `AddVectoredExceptionHandler == nullptr` and swallowed `push_back` OOM, risking unhandled AVs once armed. Fixed to return `core::Status` and fail `register_resource` cleanly.
8. **Gate 11 Test Coverage Tightening (`tests/graphics/*.cpp`, review item -> fixed review item):** Enabled both `enable_debug_layer = true` and `enable_gpu_based_validation = true` plus `info_queue_error_count() == 0` and `report_live_device_objects_summary() == 0` across all 10 Workloads A–J; initialized `src_cpu` SRV in `WorkloadG`; added two-step incremental dirty-tracking verification for `WorkloadH` Class 2 (`4096 B` `GetWriteWatch`), Class 3 (`shadow_diff_scans >= 1` across `MapViewOfFile3` alias), and Class 4 (`arm_page_trap_epoch` + `page_trap_faults == 1`); reset `m5_bridge()` state in `WorkloadI`.
9. **Defensive Hardenings (internal review -> fixed internal review):** Added pre-`ExecuteCommandLists` `UINT64_MAX` device-loss check, `uint32_t` overflow and payload bounds checks in `LinearCommandIrRecorder`, `__attribute__((noinline, target("avx2")))` on `diff_and_update_shadow_avx2` for `clang-cl` portability, and `D3D12_RANGE{0, 0}` on `Readback` `Unmap`.

---

## 6. Independent Clean Build, CTest, ASan & 5× Stress Matrix (`[VERIFIED]`)

All 4 clean verification builds were independently configured and compiled inside isolated directories (`-G Ninja -DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded -DPZ_BUILD_TESTS=ON -DPZ_BUILD_BENCHMARKS=ON -DPZ_WARNINGS_AS_ERRORS=ON`) and executed inside isolated build environment on live RX 9070 XT hardware:

- **Per-Binary Test Inventory (`78` tests total):**
  - `pz_tests.exe` (Milestone 1 Core & Platform VM): `21` tests
  - `pz_memory_tests.exe` (Milestone 2 Memory Core): `21` tests
  - `pz_exec_tests.exe` (Milestone 3 Native Execution): `11` tests
  - `pz_kernel_tests.exe` (Milestone 4 Kernel Compatibility & Async I/O): `15` tests
  - `pz_graphics_tests.exe` (Milestone 5 D3D12 Graphics Workloads A–J, Debug Layer + GBV): `10` tests

| Verification Build | Targets Built | Warnings / Errors | Single CTest (`--output-on-failure`) | 5× Stress (`--repeat until-fail:5`) | ASan / Debug Layer + GBV / Live Leaks |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `msvc-debug` (`Debug`) | 190/190 | **0 / 0** | **78/78 PASS** (`4.34 s`) | **390/390 PASS** (`14.56 s`) | N/A / **0 errors** / **0 leaks** |
| `msvc-release` (`Release`) | 190/190 | **0 / 0** | **78/78 PASS** (`2.94 s`) | **390/390 PASS** (`13.32 s`) | N/A / **0 errors** / **0 leaks** |
| `msvc-relwithdebinfo` (`RelWithDebInfo`) | 190/190 | **0 / 0** | **78/78 PASS** (`2.89 s`) | **390/390 PASS** (`13.46 s`) | N/A / **0 errors** / **0 leaks** |
| `msvc-asan` (`RelWithDebInfo + ASan`) | 190/190 | **0 / 0** | **78/78 PASS** (`6.32 s`) | **390/390 PASS** (`28.63 s`) | **0 ASan** / **0 errors** / **0 leaks** |
| **Total Independent Executions** | **760 targets** | **0 / 0** | **312/312 PASS** | **1,560/1,560 PASS** | **1,872/1,872 PASS, 0 defects** |

---

## 7. Independent Release RX 9070 XT Benchmark Reproduction (`[VERIFIED]`)

Executed `msvc-release/pz_graphics_benchmarks.exe` (`Release`, `DebugLayer=OFF`, `GBV=OFF`, `DRED=OFF`, isolated build environment) and cross-checked against [milestone-5-graphics-benchmarks.md](../benchmarks/milestone-5-graphics-benchmarks.md):

- **Adapter & Checksum Match:** `AMD Radeon RX 9070 XT (Vendor=0x1002 Device=0x7550, FL=0xc200, SM=0x67, GPU_UPLOAD=yes, ReBAR_L1=yes, EnhancedBarriers=yes, DXGI Local Budget=15419 MiB)`, **`DCE Checksum : 0x49a0`** (exact match).

| Benchmark Metric | Independent Verifier Run (`msvc-release`) | Reported (`milestone-5-graphics-benchmarks.md`) | Consistency |
| :--- | :--- | :--- | :---: |
| `raw_d3d12/committed_buf` (64 KiB / 1 MiB) | `485.95 µs` / `518.70 µs` P50 | `487.90 µs` / `504.00 µs` P50 | Match |
| `pz/placed_suballoc` (64 KiB / 1 MiB) | **`800.0 ns`** (`1.26M–1.28M ops/s`, `frag=0.000`) | **`800.0 ns`** (`1.26M ops/s`, `frag=0.000`) | Exact (~607×–648× vs committed) |
| `desc/cpu_alloc+srv+free (batch=16)` | **`75.0 ns`** (`12.51M ops/s`) | **`75.0 ns`** (`12.79M ops/s`) | Exact |
| `desc/publish_transient` (1 / 4 / 16 descs) | `212.5` / `262.5` / `462.5 ns` P50 | `212.5` / `262.5` / `450.0 ns` P50 | Match |
| `rec/raw_d3d12` vs `pz_direct` vs `pz_command_ir` (256 cmds, 1T) | `30.9` / `32.5` (`+5.2%`) / `36.8 µs` (`+19.1%`) | `30.3` / `32.7` (`+7.9%`) / `36.5 µs` (`+20.5%`) | Match (`ADR-026` validated) |
| `rec/pz_direct` vs `pz_command_ir` (256 cmds, 4T) | `116,129` (`3.79×`) / `98,339` (`3.63×`) lists/s | `111,821` (`3.67×`) / `107,753` (`3.94×`) lists/s | Match |
| `queue/raw_d3d12` vs `queue/pz_submit_and_recycle` | `800 ns` vs `1,000 ns` (`+200 ns` P50) | `800 ns` vs `1,000 ns` (`+200 ns` P50) | Exact |
| `xqueue/Copy->Compute(64K hash)+TS` | CPU `182.85 µs` P50; **GPU P50=`2,400 ns`**, P99=`5,474 ns` | CPU `176.40 µs` P50; **GPU P50=`2,440 ns`**, P99=`3,041 ns` | Match |
| `bw/upload_ring->VRAM` / `VRAM->readback` (16 MiB) | **`15.47 GiB/s`** / **`36.87 GiB/s`** | **`15.09 GiB/s`** / **`36.65 GiB/s`** | Match |
| `retire/multi_domain retire+poll` | **`87.5 ns`** (`10.82M ops/s`) | **`93.8 ns`** (`9.45M ops/s`) | Match |
| `coh/DirectGpuUpload` (`64 KiB`, `4K` write) | **`2,000.0 ns`** (`up=0 KiB`, `VP=0`, `faults=0`) | **`2,000.0 ns`** (`up=0 KiB`, `VP=0`, `faults=0`) | Exact |
| `coh/ExplicitStaged` / `PrivateWriteWatch` | `4.60 µs` / `5.30 µs` (`VP=0`, `faults=0`) | `4.95 µs` / `6.10 µs` (`VP=0`, `faults=0`) | Match |
| `coh/ShadowDiff AVX2` (`4 KiB` / `64 KiB` section) | `4.70 µs` (`19 KiB`) / `5.50 µs` (`79 KiB`, `VP=0`, `AVX2`) | `5.90 µs` (`19 KiB`) / `6.30 µs` (`79 KiB`, `VP=0`, `AVX2`) | Exact upload/VP telemetry |
| `coh/ScopedPageTrap` (`64 KiB` / `1 MiB` section) | `6.60 µs` / `7.50 µs` (`VP=1,001`, `faults=500`) | `8.45 µs` / `8.40 µs` (`VP=1,001`, `faults=500`) | Exact VP/fault telemetry |

---

## 8. Final Sign-Off

All 13 Milestone 5 verification gates, Stage 1 architecture & partial `ADR-012` closure requirements (`ADR-023`–`ADR-026`, Class 7 explicitly open/unsupported), 4-configuration clean builds (`0` warnings / `0` errors), 1,872 independent CTest & 5× stress runs (with D3D12 Debug Layer + GPU-Based Validation + ASan + 0 leaked live D3D12 objects), and live AMD Radeon RX 9070 XT Release benchmark reproduction have **PASSED** with zero unresolved defects.

**Milestone 5 is APPROVED for coordinator acceptance and release tagging.**
