# Project Zero — Milestone 3 Independent Verification Report (Native Execution & ABI Foundation)

> **Verdict:** **PASS — SIGNED OFF FOR MILESTONE 3 ACCEPTANCE**
> **Verifier:** Independent Verification & Correctness Engineer (Independent Verification Engineer)
> **Authority:** [milestone-3-native-execution-spec.md](../architecture/milestone-3-native-execution-spec.md) (`ADR-013` through `ADR-017`)
> **Locked Baselines Verified:**
> - Milestone 1: `v0.1.0-foundation-zero` (`99d8dcf77804ee3741d19d4b44fa2af03bfdd47e`) — **100% untouched** (`[VERIFIED]`)
> - Milestone 2: `v0.2.0-memory-core` (`f2e5a43fab07a4b12ad5f898e8ac9f6a51b8d0bb`) — only authorized Section 10 `pz_memory` hardening + coordinator-approved 1-line `SECTION_MAP_EXECUTE` fix modified (`[VERIFIED]`)
> **Honesty & Scope Disclosure (`ADR-007`, `ADR-012`, `ADR-014`):**
> - Project Zero **does not** execute retail or commercial Xbox software; all verified binaries are original, freestanding, source-built synthetic AMD64 PE32+ payloads (`payload_a_minimal` through `payload_h_unwind_seh` plus `payload_bad_abi`).
> - Native in-process x86-64 execution is **NOT a security sandbox**.
> - The Milestone 2 **CPU/GPU Coherency Gate (`ADR-012`) remains explicitly OPEN** across all architecture docs.
> - `clang-cl.exe` is **not installed** on this test host (`where clang-cl` returned `CLANG_CL_NOT_FOUND`); `clang-cl` flags remain configured in `cmake/CompilerWarnings.cmake` but are **unverified** on this machine (`[VERIFIED]`).

---

## 1. Host Environment & Verification Toolchain (`[VERIFIED]`)

| Property | Verified Host Value |
| :--- | :--- |
| **OS** | Windows `10.0 (Build 26300)` x86-64 |
| **CPU** | `AuthenticAMD` — `AMD Ryzen 9 9950X3D 16-Core Processor` (`16` physical / `32` logical, AVX2 + AVX-512 + Invariant TSC) |
| **QPC Frequency** | `10,000,000 Hz` (`100 ns` tick resolution) |
| **Process Mitigations** (`query_process_mitigations()`) | `ACG=Disabled`, `CFG=Disabled`, `CET=Disabled`, `MicrosoftSignedOnly=Disabled`, `VBS=Enabled` |
| **Compiler & Assembler** | MSVC `19.42.34436.0` (`cl.exe`), MASM64 `14.42.34436.0` (`ml64.exe`), Ninja, CMake, `/Z7` (`CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded`) |
| **`clang-cl.exe`** | **Absent on host** (`CLANG_CL_NOT_FOUND`; configured but unverified) |
| **Isolated Verification Build Dirs** | `build/msvc-debug`, `build/msvc-release`, `build/msvc-relwithdebinfo`, `build/msvc-asan` |

---

## 2. Baseline Preservation & Ownership Gate (`[VERIFIED]`)

Verified via `git diff --name-only v0.2.0-memory-core`:
- **Milestone 1 (`pz_core`, `pz_platform_vm`, `tests/{checked_math,core_runtime,virtual_memory}_tests.cpp`, `benchmarks/foundation_bench.cpp`, `docs/benchmarks/foundation-zero-benchmarks.md`, `docs/verification/foundation-zero-verification.md`):** **0 files modified.**
- **Milestone 2 (`benchmarks/memory_core_bench.cpp`, `docs/benchmarks/milestone-2-memory-benchmarks.md`, `docs/verification/milestone-2-verification.md`, `memory_budget`, `persistent_arena`, `retirement_manager`, `coherency_model`):** **0 files modified.**
- **Authorized Section 10 `pz_memory` modifications only:**
  - `include/pz/memory/physical_memory.hpp`, `src/memory/physical_memory.cpp` (`enforce_wx` cross-alias W^X enforcement + per-view `writable_bytes`/`executable_bytes` accounting)
  - `include/pz/memory/guest_va_manager.hpp`, `src/memory/guest_va_manager.cpp` (`VaSegmentState::Poisoned`, `VaPinGuard`, `4 KiB` placeholder views, W^X `protect_range` pre-reservation)
  - `src/memory/os_memory_interface.cpp` (coordinator-approved 1-line `SECTION_MAP_EXECUTE` (`0x08`) section-ACL fix review item, documented in `ADR-017`)
  - `tests/memory/guest_va_and_alias_tests.cpp` (4 dedicated Section 10 regression tests)

---

## 3. Defects Discovered & Independently Verified Fixed During Audit

Every defect identified during Stage 1 and Stage 2 review was reported directly to the owning worker, fixed, and re-verified line-by-line before final build sign-off:

| Stage / Ref | Owner | Defect Found During Independent Audit | Resolution & Re-Verification |
| :--- | :--- | :--- | :--- |
| **Stage 1** | performance & architecture | 3 minor architectural doc nits: stale `ADR-008` open question in `decisions.md`, missing `ADR-013/014/017` in `memory-model.md` Authority header, and `TLS/TEB shims` wording in `development-roadmap.md` Row 10. | All 3 patched and re-read line-by-line; Stage 1 PASS. |
| **Stage 2** | performance & architecture | (1) `ExecutionEngine::invoke_seh_guarded(...) noexcept` called non-`noexcept` `ModuleLoader::query_module` without `try/catch` (`std::terminate` hazard on OOM); (2) `UnwindRegistry::register_table` catch block called `RtlDeleteFunctionTable(rec.table_storage.get())` after `std::move(rec)` into `tables_.emplace(...)` (risk of null/dangling leak on rehash throw); (3) `UWOP_ALLOC_LARGE` accepted `info > 1u`. | All 3 fixed: `try/catch` returning `OutOfMemory`, `raw_table` saved before `std::move`, and `info > 1u` rejected with `InvalidArgument`. Re-verified line-by-line. |
| **Stage 2** | build & test | Under `/O2`, `payload_d_reloc.c` `static const` pointers could be constant-folded (eliminating `.reloc` `DIR64` entries), and `payload_h_unwind_seh.c` `nested_fault_frame` could be inlined/loop-transformed. | Fixed: `volatile` global pointers + `__declspec(noinline)` + `EXPECT_GE(d_parsed->relocations.size(), 3U)` in `payload_d_reloc.c`; `__declspec(noinline)` + `volatile uint64_t frame_tag` in `payload_h_unwind_seh.c`. Re-verified. |
| **Stage 2** | memory subsystem / performance & architecture | `Win32OsMemoryProvider::create_section()` passed `FILE_MAP_EXECUTE` (`0x20`) without `SECTION_MAP_EXECUTE` (`0x08`), causing `MapViewOfFile3(..., PAGE_EXECUTE_READ)` to fail with `ERROR_ACCESS_DENIED (5)` on Windows 10.0.26300. | Approved by the architecture lead, fixed in `os_memory_interface.cpp:387`, documented in `decisions.md` (`ADR-017` item 5e), and covered by `EnforceWxForbidsRwxAndSimultaneousRwRxAliases` + `FourKibPlaceholderViewGranularity`. |
| **Stage 2** | memory subsystem | (1) Cross-alias W^X bypass via `GuestVaManager::protect_range`: `RO -> RW` on View 1 never updated `PhysicalMemoryManager` counters, allowing a subsequent `RX` View 2 alias on the same `enforce_wx` backing; (2) `ModuleLoader::load_module` passed `mapped_span` to `validate_unwind_metadata` without rejecting unmapped gaps or `NoAccess` sections (AV crash hazard on malformed `.pdata`); (3) `unmap_slices_transactional_unlocked` ignored `restore_sub_protections` failures on survivor slices and skipped placeholder sync/lease release on failed rollback. | All 3 fixed: exact per-view `writable_bytes`/`executable_bytes` pre-reserved via `apply_protect_transition`/`revert_protect_transition` + `SurvivorSpec`, contiguous non-`NoAccess` coverage check before `validate_unwind_metadata`, and checked survivor protection + exact per-view rollback state sync & lease release. Regression-tested in `EnforceWxForbidsRwxAndSimultaneousRwRxAliases` and re-verified line-by-line. |

**Unresolved Critical Defects:** `0`.

---

## 4. Mandatory 13-Gate Milestone 3 Verification Matrix (`[VERIFIED]`)

| Gate | Requirement | Audit & Test Evidence | Status |
| :-: | :--- | :--- | :-: |
| **1** | **`PeParser` Bounds Safety & 10,000-Seed Non-Executing Fuzzer** | Audited `src/exec/pe_parser.cpp` (`read_pod`, `rva_to_file_offset`, `read_rva_cstr`, checked math, caps on sections/exports/imports/relocs/runtime functions, unsupported feature matrix). Verified `PeParserTest.TenThousandSeedDeterministicMutationFuzzerNeverCrashes` runs 10,000 deterministic mutations purely through `parse_pe_image` (never executing) across all 4 configs including ASan. | **PASS** |
| **2** | **Addressing Mode Correctness (`DirectIdentity` vs `ApertureRebased`)** | `ModuleLoader::load_module` rejects `AddressingMode::ApertureRebased` with `UnsupportedFeature` (`ModuleLoaderTest.RejectsApertureRebasedAddressingMode`), enforces `actual_guest_base == actual_host_base`, prefers `preferred_image_base` when available, and relocates cleanly inside `DirectIdentity` when occupied/out-of-aperture. | **PASS** |
| **3** | **`DIR64` Relocation Correctness** | `payload_d_reloc.dll` (`/BASE:0x180000000`, `volatile` function/data pointers + `__declspec(noinline)`) confirmed to emit `>= 3` `IMAGE_REL_BASED_DIR64` entries (`PeParserTest.ParsesAllSyntheticPayloadsCleanly`), verified `was_relocated == true`, and matches host `pz_ref_d_reloc_eval(100)` (`DifferentialPayloadsAToEInChildProcess`). | **PASS** |
| **4** | **Section `W^X` Protection (Zero `RWX`, Zero Simultaneous `RW+RX`)** | `PeParser` & `ModuleLoader` reject `W+X` sections; `PhysicalBackingDesc::enforce_wx = true` forbids `ExecuteReadWrite` views/protections and forbids simultaneous writable + executable views across aliases (including via `protect_range`). `ModuleLoader` stages via temporary `RW` views, unmaps all non-`RW` staging views before mapping final `RO`/`RX`, and calls `FlushInstructionCache`. Verified in `EnforceWxForbidsRwxAndSimultaneousRwRxAliases` and `WxSeparationPinningLeaseAndRepeatedLoadUnloadStress`. | **PASS** |
| **5** | **Win64 Calling Convention Differential Equivalence (Payloads A–I)** | Verified Payloads A (u64/i64), B (10 integer args, 8 SIMD f64, 1/2/4/8/24-byte structs), C (`.rdata`/`.data`/`.bss`), D (`DIR64` relocation), E (nested non-leaf recursion), F (`.idata` imports + reentrant `H->G->H->G`), G (8-thread concurrent TLS), H (`.pdata` unwind + SEH AV fault), and I (10× load/lease/unload stress) match `pz_payload_reference` and invariants across all 4 build configs. | **PASS** |
| **6** | **Nonvolatile GPR (`RBX..R15`) & `XMM6..XMM15` Verification (MASM64)** | Audited `src/exec/win64_abi_verify.asm` (`pz_abi_checked_call`, `.PROC FRAME`/`.ENDPROLOG`, `static_assert` packet layout in `win64_abi.cpp`). Verified positive clean pass on Payloads A & B AND negative violation detection (`kAbiClobberedR13` + `kAbiClobberedXmm`) on `payload_bad_abi.dll` (`UnwindLookupAndBadAbiDetectionInChildProcess`). | **PASS** |
| **7** | **16-Byte Stack Alignment & 32-Byte Shadow Space** | Verified exact MASM64 prolog math in `win64_abi_verify.asm`: 8 pushes (`0x40`) + return address (`0x08`) + `sub rsp, 138h` = `0x180` (`16`-byte aligned before `call`), `0x20` home space + 6 stack argument slots `[rsp+0x20..0x48]`, `OFF_SAVE_XMM6 = 0x80` (`16`-byte aligned), and `STACK_SENTINEL` recovery for `RSP` mismatch detection. | **PASS** |
| **8** | **Explicit TLS Limitations (Zero TEB Tampering, FLS Cleanup)** | `PeParser` parses `IMAGE_DIRECTORY_ENTRY_TLS` while `ModuleLoader` rejects static TLS & TLS callbacks (`UnsupportedFeature`, tested in `UnsupportedFeatureMatrixDetection`). `ExecutionContext` & `GuestTlsManager` use Win32 `FlsAlloc` with deterministic `on_thread_fls_destroy` teardown and generation-tagged slots; zero undocumented TEB writes. Verified across 8 concurrent threads in `ImportsReentrancyAndMultiThreadTlsInChildProcess`. | **PASS** |
| **9** | **`.pdata`/`UNWIND_INFO`, `RtlAddFunctionTable`, Stack Walk & SEH Guard** | `validate_unwind_metadata` validates sorted non-overlapping `RUNTIME_FUNCTION` bounds, `UNWIND_CODE` multi-slot opcodes (including `UWOP_ALLOC_LARGE` `info <= 1`), bounded `CHAININFO`, and contiguous non-`NoAccess` image coverage. `UnwindRegistry` registers via `RtlAddFunctionTable` and deregisters via `RtlDeleteFunctionTable` *before* unmap. Pure-POD `seh_guard.cpp` isolates `__try/__except` (zero C++ destructors inside `__try`) and walks faulting `CONTEXT` via `RtlVirtualUnwind`. Verified in `UnwindLookupAndBadAbiDetectionInChildProcess` (`0xC0000005`, `guest_frame_observed_in_walk == true`, `verify_os_lookup == true`). | **PASS** |
| **10** | **Multi-Threaded Module Lifetime Safety Beyond ASan** | `ModuleExecutionLease` holds `VaPinGuard` + `active_execution_count` with strict Level 1.5 -> Level 2 acquire order and `va_pin_.release()` before `active_execution_count--`. Verified blocking concurrent `unload_module` (`InvalidState`) and direct VA `unmap_range`/`protect_range`/`split_allocation`/`release` (`VaPinGuardBlocksUnmapProtectSplitAndRelease`). Double-fault rollback verified fail-closed `VaSegmentState::Poisoned` (`DoubleFaultRollbackTransitionsToFailClosedPoisoned`). | **PASS** |
| **11** | **Process Mitigation Probing & Disposable Child-Process Isolation** | `query_process_mitigations()` dynamically probes `GetProcessMitigationPolicy` without weakening/disabling any mitigation (`ACG/CFG/CET/MSOnly/VBS` reported honestly via tri-state `CapabilityState`). All native execution & fault tests execute inside disposable `CreateProcessW` child instances (`child_process_harness.cpp`) with `SEM_FAILCRITICALERRORS \| SEM_NOGPFAULTERRORBOX \| SEM_NOOPENFILEERRORBOX`, pipe capture, and `5,000 ms` timeout. | **PASS** |
| **12** | **Benchmark Methodology & Zero M2 Regression** | Individual (`batch=1`) vs batched (`batch=64/128`) invocation latency cleanly separated with QPC `100 ns` caveat, direct host C comparison (`pz_ref_a_add_u64`), OS call tracking, DCE checksums, and post-run zero-leak check. Independently reproduced `pz_exec_benchmarks.exe` and `pz_memory_benchmarks.exe` in Section 6 below with zero M2 regression. | **PASS** |
| **13** | **Zero Regressions Across Milestone 1 & Milestone 2** | All `21/21` `pz_tests` (M1), `21/21` `pz_memory_tests` (M2 + 4 Section 10 tests), and `11/11` `pz_exec_tests` (M3) = **53/53 CTest tests** pass across `Debug`, `Release`, `RelWithDebInfo`, and `ASan` (single pass + 5× stress pass). | **PASS** |

---

## 5. Independent Build, CTest, ASan & Stress Results (`[VERIFIED]`)

All four isolated verification directories were configured cleanly from scratch with:
`-G Ninja -DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded -DPZ_BUILD_TESTS=ON -DPZ_BUILD_BENCHMARKS=ON -DPZ_WARNINGS_AS_ERRORS=ON`

| Build Directory | Config / Flags | Ninja Steps | Warnings / Errors | `ctest --output-on-failure` | `ctest --repeat until-fail:5` |
| :--- | :--- | :---: | :---: | :---: | :---: |
| `build/msvc-debug` | `Debug` | `119/119` | `0 / 0` | **53/53 PASS** (`0.68 s`) | **265/265 PASS** (`2.45 s`) |
| `build/msvc-release` | `Release` | `119/119` | `0 / 0` | **53/53 PASS** (`0.54 s`) | **265/265 PASS** (`1.84 s`) |
| `build/msvc-relwithdebinfo` | `RelWithDebInfo` | `119/119` | `0 / 0` | **53/53 PASS** (`0.55 s`) | **265/265 PASS** (`1.86 s`) |
| `build/msvc-asan` | `RelWithDebInfo` + `PZ_ENABLE_ASAN=ON` | `119/119` | `0 / 0` | **53/53 PASS** (`1.47 s`) | **265/265 PASS** (`6.49 s`) |

- **Total Independent Test Executions:** **1,272 / 1,272 PASS** (`0` failures, `0` timeouts, `0` ASan reports, `0` warnings).
- **Test Suite Breakdown (53 CTest cases):** `21` `pz_tests` (Milestone 1) + `21` `pz_memory_tests` (Milestone 2 + 4 Section 10 hardening tests) + `11` `pz_exec_tests` (Milestone 3).
- **Freestanding Payload ASan Isolation Verified:** All 9 synthetic payload DLLs + `pz_guest_imports.dll` linked cleanly with `/NODEFAULTLIB /NOENTRY` and zero `__asan_*` runtime imports in `build/msvc-asan`.

---

## 6. Independent Benchmark Cross-Check & M2 Zero-Regression Verification (`[VERIFIED]`)

Independently executed `build/msvc-release/pz_exec_benchmarks.exe` and `build/msvc-release/pz_memory_benchmarks.exe` on the final post-fix codebase and cross-checked against [milestone-3-execution-benchmarks.md](../benchmarks/milestone-3-execution-benchmarks.md) and [milestone-2-memory-benchmarks.md](../benchmarks/milestone-2-memory-benchmarks.md).

### 6.1 `pz_exec_benchmarks.exe` Independent Reproduction (`DCE Checksum = 0x80209e0`)

| Benchmark | Batch | the performance & architecture baseline Report (Mean / P50) | Independent Verifier Run (Mean / P50 / Ops/s) | OS/op | Match |
| :--- | ---: | :--- | :--- | ---: | :-: |
| `pe/parse_pe_image (payload_a)` | 1 | `321.3 ns` / `300.0 ns` (`5,587.7 MiB/s`) | `325.9 ns` / `300.0 ns` (`2.82M ops/s`, `5,513.4 MiB/s`) | `0.000` | Authentic |
| `pe/parse_pe_image (payload_f)` | 1 | `813.5 ns` / `800.0 ns` (`4,067.0 MiB/s`) | `837.6 ns` / `800.0 ns` (`1.15M ops/s`, `3,945.9 MiB/s`) | `0.000` | Authentic |
| `loader/load_module (payload_a)` | 1 | `25,699.7 ns` / `24,800.0 ns` | `25,818.8 ns` / `24,900.0 ns` (`38,732 ops/s`) | `20.000` | Authentic |
| `loader/unload_module (payload_a)` | 1 | `7,747.4 ns` / `7,700.0 ns` | `7,698.4 ns` / `7,700.0 ns` (`129,897 ops/s`) | `7.000` | Authentic |
| `loader/load_exec_unload cycle` | 1 | `34,661.6 ns` / `33,700.0 ns` | `34,716.7 ns` / `33,800.0 ns` (`28,779 ops/s`) | `27.000` | Authentic |
| `call_1x/direct_host_c_fn` | 1 | `21.5 ns` / `0.0 ns` | `21.6 ns` / `0.0 ns` (`20.72M ops/s`) | `0.000` | Authentic |
| `call_1x/ExecutionEngine::invoke` | 1 | `143.0 ns` / `100.0 ns` | `140.1 ns` / `100.0 ns` (`5.93M ops/s`) | `0.000` | Authentic |
| `call_1x/invoke_abi_verified (ml64)` | 1 | `157.1 ns` / `200.0 ns` | `149.9 ns` / `100.0 ns` (`5.66M ops/s`) | `0.000` | Authentic |
| `batch/direct_host_c_fn` | 128 | `1.1 ns` / `0.8 ns` | `1.1 ns` / `0.8 ns` (`766.88M ops/s`) | `0.000` | Authentic |
| `batch/ExecutionEngine::invoke` | 128 | `117.2 ns` / `116.4 ns` | `116.9 ns` / `116.4 ns` (`8.54M ops/s`) | `0.000` | Authentic |
| `batch/invoke_abi_verified (ml64)` | 128 | `126.7 ns` / `126.6 ns` | `127.8 ns` / `127.3 ns` (`7.81M ops/s`) | `0.000` | Authentic |
| `batch/guest_to_host_callbacks (3x)` | 128 | `119.1 ns` / `118.8 ns` | `118.0 ns` / `118.0 ns` (`8.46M ops/s`) | `0.000` | Authentic |
| `batch/reentrant H->G->H->G (d=1)` | 64 | `238.6 ns` / `235.9 ns` | `236.4 ns` / `235.9 ns` (`4.22M ops/s`) | `0.000` | Authentic |
| `batch/HostImportRegistry::resolve` | 128 | `45.3 ns` / `45.3 ns` | `44.3 ns` / `43.8 ns` (`22.49M ops/s`) | `0.000` | Authentic |
| `batch/ScopedExecutionFrame push+pop` | 128 | `9.4 ns` / `9.4 ns` | `9.6 ns` / `9.4 ns` (`101.65M ops/s`) | `0.000` | Authentic |

- **Post-Run Resource Leak Check (`[VERIFIED]`):** `va_reserved=0 B`, `phys_committed=0 B`, `active_backings=0`, `active_unwind_tables=0`.

### 6.2 `pz_memory_benchmarks.exe` Independent M2 Zero-Regression Verification (`DCE Checksum = 0x64000d8709635f`)

| Workload | M2 Baseline (`v0.2.0`) P50 / Agg ops/s | Independent M3 Post-Fix P50 / Agg ops/s | Verdict |
| :--- | :--- | :--- | :--- |
| `va/lookup (parts=16, 1T)` | `25.0 ns` / `38.10M ops/s` | `25.0 ns` / `38.52M ops/s` | **No regression (`+1.1%`)** |
| `va/lookup (parts=32, 32T)` | `143.8 ns` / `165.32M ops/s` | `143.8 ns` / `160.59M ops/s` | **No regression (identical P50)** |
| `va/metadata_reserve_release (1T)` | `187.5 ns` / `5.30M ops/s` | `187.5 ns` / `5.25M ops/s` | **No regression (identical P50)** |
| `arena/warm_alloc_touch_free_4K (1T)` | `56.2 ns` / `17.76M ops/s` | `50.0 ns` / `18.38M ops/s` | **No regression (`+3.5%`)** |
| `arena/sustained_churn_4K (1T)` | `67.2 ns` / `14.05M ops/s` | `65.6 ns` / `15.23M ops/s` | **No regression (`+8.4%`)** |
| `phys/map_unmap_64K (1T)` | `3,500.0 ns` / `262.5K ops/s` | `3,400.0 ns` / `284.3K ops/s` | **No regression (`+8.3%`)** |
| `phys/alias_create_unmap_64K (1T)` | `3,700.0 ns` / `258.1K ops/s` | `3,600.0 ns` / `269.6K ops/s` | **No regression (`+4.4%`)** |

---

## 7. Sign-Off

Milestone 3 (**Native Execution & ABI Foundation**) satisfies all architectural, security/W^X, Win64 ABI, unwind/SEH, memory lifetime pinning, child-process isolation, zero-regression, and empirical benchmark verification requirements with **0 unresolved defects**.

**Signed:** independent verification (Independent Verification & Correctness Engineer)
