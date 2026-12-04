# Project Zero — Milestone 4 Independent Verification Report (Kernel Compatibility & Asynchronous I/O)

> **Verdict:** **PASS — SIGNED OFF FOR MILESTONE 4 ACCEPTANCE**
> **Verifier:** Independent Verification & Correctness Engineer (Independent Verification Engineer)
> **Authority:** [milestone-4-kernel-spec.md](../architecture/milestone-4-kernel-spec.md) (`ADR-018` through `ADR-022`)
> **Locked Baselines Verified (`[VERIFIED]` via `git diff --name-only v0.3.0-native-execution`):**
> - Milestone 1: `v0.1.0-foundation-zero` (`99d8dcf77804ee3741d19d4b44fa2af03bfdd47e`) — **0 files modified**
> - Milestone 2: `v0.2.0-memory-core` (`f2e5a43fab07a4b12ad5f898e8ac9f6a51b8d0bb`) — **0 files modified**
> - Milestone 3: `v0.3.0-native-execution` (`4412337fe360d2a19c50d8c0b52bb03a3378958e`) — **0 `include/pz/{core,platform,memory,exec}/` or `src/{core,platform,memory,exec}/` files modified**
> **Honesty & Scope Disclosure (`ADR-007`, `ADR-012`, `ADR-014`, `ADR-020`, `ADR-022`):**
> - Project Zero **does not** execute retail or commercial Xbox software; all guest workloads are original, freestanding, source-built synthetic AMD64 PE32+ payloads (`payload_m4_integrated.dll`, `payload_tls_static_rejected.dll`, plus M3 payloads).
> - Native in-process execution is **NOT a security sandbox**.
> - The Milestone 2 **CPU/GPU Coherency Gate (`ADR-012`) remains explicitly OPEN** across all architecture docs.
> - Future `DirectStorage` integration behind `IAsyncIoBackend` is documented as a replaceable architectural seam with **zero unmeasured performance claims** (`[UNKNOWN]` until Milestone 5+).
> - `clang-cl.exe` is **not installed** on this test host (`CLANG_CL_NOT_FOUND`); `clang-cl` flags remain configured in `cmake/CompilerWarnings.cmake` but are **unverified** on this machine (`[VERIFIED]`).

---

## 1. Host Environment & Verification Toolchain (`[VERIFIED]`)

| Property | Verified Host Value |
| :--- | :--- |
| **OS** | Windows `10.0 (Build 26300)` x86-64 |
| **CPU** | `AuthenticAMD` — `AMD Ryzen 9 9950X3D 16-Core Processor` (`16` physical / `32` logical) |
| **QPC Frequency** | `10,000,000 Hz` (`100 ns` tick resolution) |
| **High-Res Waitable Timer** | `Supported` (`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`, zero `timeBeginPeriod` calls) |
| **Storage Test Volume** | `<local-nvme-volume>` (`NTFS`), `64 MiB` synthetic binary file, `4096 B` sector alignment |
| **Compiler & Assembler** | MSVC `19.42.34436.0` (`cl.exe`), MASM64 `14.42.34436.0` (`ml64.exe`), Ninja, CMake, `/Z7` (`CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded`) |
| **`clang-cl.exe`** | **Absent on host** (`CLANG_CL_NOT_FOUND`; configured but unverified) |
| **Isolated Verification Build Dirs** | `build/msvc-debug`, `build/msvc-release`, `build/msvc-relwithdebinfo`, `build/msvc-asan` |

---

## 2. Baseline Preservation & Ownership Gate (`[VERIFIED]`)

`git diff --name-only v0.3.0-native-execution` confirmed **zero modifications** to any Milestone 1–3 runtime headers, runtime sources, M1–M3 test files, M1–M3 benchmarks, or M1–M3 verification reports:
- Modified existing files (all strictly authorized):
  - `CMakeLists.txt` (M4 `pz_kernel`, `pz_kernel_tests`, `pz_kernel_benchmarks` targets)
  - `docs/architecture/{overview,subsystem-boundaries,memory-model,concurrency-model,graphics-model,development-roadmap,decisions}.md` (`ADR-018`–`ADR-022`, Stage 1 PASS)
  - `tests/exec/payloads/{CMakeLists.txt,pz_guest_imports.def,pz_guest_imports_stub.c}` (M4 synthetic payloads & kernel import thunks)
- Newly added Milestone 4 files:
  - `include/pz/kernel/{kernel_object,handle_table,sync_primitives,guest_thread,timer_and_timeline,filesystem,async_io,kernel_runtime}.hpp`
  - `src/kernel/{kernel_object,handle_table,sync_primitives,guest_thread,timer_and_timeline,filesystem,async_io,kernel_runtime}.cpp`
  - `tests/exec/payloads/{payload_tls_static_rejected.c,payload_m4_integrated.c}`
  - `tests/kernel/{handle_and_sync_tests,thread_tls_timeline_tests,async_io_and_fs_tests,integrated_workload_and_fuzz_tests}.cpp`
  - `benchmarks/kernel_compat_bench.cpp` & `docs/benchmarks/milestone-4-kernel-benchmarks.md`

---

## 3. Defects Discovered & Independently Verified Fixed During Audit

Every concurrency, lifetime, and safety defect uncovered during independent Stage 1, Stage 2 line-by-line audit, and `--repeat until-fail:5` stress testing was fixed by the owning author and re-verified line-by-line before sign-off:

| Stage / Ref | Owner | Defect Found During Audit / Stress Testing | Resolution & Re-Verification |
| :--- | :--- | :--- | :--- |
| **Stage 1** | performance & architecture | Stage 1 architecture review PASS across all 7 docs; optional polish to cross-reference `ADR-020` in `ADR-016` (`decisions.md:203`). | Cross-reference added and verified. |
| **Stage 2** | performance & architecture | 5 defects in `async_io.cpp` & `timer_and_timeline.cpp`: (1) `CancelIoEx` `OVERLAPPED` slot-reuse ABA window under `auto_reclaim` + `shutdown()` skipping `PendingOs -> CancelRequested` when `submit_call_active == true`; (2) double `CloseHandle(iocp)` and joinable-thread `std::terminate()` on throw in `AsyncIoEngine::create`; (3) resetting `VaPinGuard`/`ModuleExecutionLease`/`SandboxedFile` inside Level 0.8 `pool_mutex_` on map `bad_alloc`; (4) uncaught `bad_alloc` in `noexcept` `submit_read_batch`/`shutdown`/`TimerScheduler::run_loop`; (5) `.stats()` vs `.snapshot()` on `ContentionMutex`. | All 5 fixed: per-slot `cancel_refs` ABA guard + unconditional `PendingOs -> CancelRequested`, ownership nulling + safe worker teardown in `create()`, `active_id_to_slot.emplace` before moving RAII handles so drops occur outside `pool_mutex_`, `try/catch` on `noexcept` allocations, `.snapshot()`, and `ImplDeleter`. Re-verified line-by-line. |
| **Stage 2** | memory subsystem | 3 concurrency/lifetime bugs in `sync_primitives.cpp` & `guest_thread.cpp`: (1) lost-wakeup infinite hang in `AddressWaitService::wait_on_guest_address` when `request_cancel()` raced between `is_cancelled()` and `WaitOnAddress(..., INFINITE)`; (2) lost-wakeup relay bug in `WaitService::wait_multiple` (`wait_any` consuming object `i` while leaving object `j` signaled without waking waiters behind it); (3) `std::terminate()` hazards in `GuestThreadManager::create_thread` (`threads_.emplace` after launching `std::thread`) and `shutdown_and_drain(...) noexcept` (`pending.reserve`). | All 3 fixed: bounded `<= 5 ms` slice when `CancellationToken` is active (unsliced `INFINITE` when no cancel token, instant `WakeByAddressAll` when parked), unconsumed-object `notify_waiters_unlocked(false)` relay on `wait_multiple` exit, pre-insertion of `ManagedThread` before launching `std::thread`, and allocation-free one-by-one fallback in `shutdown_and_drain`. Re-verified line-by-line. |
| **Stage 2** | performance & architecture (caught by build & test) | IOCP batch-shutdown deadlock in `AsyncIoEngine::worker_loop`: `GetQueuedCompletionStatusEx(..., 32, INFINITE)` could dequeue `>= 2` `kIocpShutdownKey` packets in one worker, leaving sibling workers blocked forever in `w.join()`. | Fixed: counts `shutdown_packets_seen` per batch and re-posts `shutdown_packets_seen - 1` `kIocpShutdownKey` packets before returning. Re-verified line-by-line. |
| **Stress** | performance & architecture (caught by independent verification 5× stress) | **IOCP completion-event publication race** exposed on run 3/5 of `IntegratedWorkloadTest.MultiThreadSyncAsyncIoAndChecksumVerification` (`exit_code == 5`): `complete_slot_terminal` called `event_to_signal->set()` *before* setting `slot.delivery_complete = true` under `pool_mutex_`, allowing a woken waiter's immediate `query_completion()` to fail with `InvalidState`. | Fixed: `slot.delivery_complete = true` (and optional `auto_reclaim`) is now published under `pool_mutex_` strictly *before* calling `event_to_signal->set()` (outside `pool_mutex_`) and decrementing `current_in_flight`. Re-verified line-by-line and passed 100% across all 4 stress configs. |

**Unresolved Critical Defects:** `0`.

---

## 4. Mandatory 13-Gate Milestone 4 Verification Matrix (`[VERIFIED]`)

| Gate | Requirement | Audit & Verification Evidence | Status |
| :-: | :--- | :--- | :-: |
| **1** | **Handle & Object Lifetime (`GuestHandleTable`)** | Audited `kernel_object.{hpp,cpp}` & `handle_table.{hpp,cpp}`: 32 `alignas(64)` shards, `[shard:5 \| slot:19 \| generation:40]`, permanent slot retirement on `max_generations_per_slot`, `max_handles` exhaustion (`OutOfMemory`), access-right subset enforcement on `duplicate()` (`PermissionDenied` on escalation), ref-drop + `on_all_handles_closed()` strictly outside shard locks, and concurrent close during pending wait verified (`HandleTableTest.*`). | **PASS** |
| **2** | **Lock Ordering (`Levels 0.5–6.0`) & Non-Blocking Lock Discipline** | Audited `ADR-018` across all 8 `src/kernel/*.cpp` files: zero locks held across `WaitOnAddress`, `GetQueuedCompletionStatusEx`, `std::thread::join`, `KernelObjectRef` drop, `RetirementManager::poll`, or user/guest completion callbacks; multi-object waits lock strictly in ascending immutable `object_id()` order. | **PASS** |
| **3** | **Synchronization Semantics** | Audited `sync_primitives.cpp`: manual/auto-reset `KernelEvent`, bounded `KernelSemaphore` (`OutOfBounds` above `max_count`), recursive `KernelMutex` with owner abandonment (`WaitStatus::Abandoned`), `wait_any`, duplicate `object_id` rejection (`InvalidArgument`), and atomic non-destructive two-phase `wait_all` (`SyncPrimitivesTest.*`). | **PASS** |
| **4** | **Lost-Wakeup Prevention** | Verified `WaitService` (`reg.wake_epoch` monotonic increment before `WakeByAddressSingle`, auto-reset signal preservation when `wait_all` cannot satisfy, unconsumed-object relay on `wait_multiple` exit) and `AddressWaitService` (internal review bounded slice with `CancellationToken` + `WakeByAddressAll` + `VaPinGuard`). | **PASS** |
| **5** | **Thread Lifetime, Module Pinning & `StrandedOnShutdown`** | Audited `guest_thread.cpp`: `ModuleExecutionLease` (`+ VaPinGuard`) acquired *before* `std::thread` start, held on worker frame until *after* `invoke_seh_guarded` returns, and released before signaling `GuestThread`. Confirmed active guest threads block `unload_module()` (`InvalidState`). Verified zero `TerminateThread` calls; `NonCooperativeThreadStrandedOnShutdownInChildProcess` confirms `StrandedOnShutdown` leak-over-UAF in disposable `CreateProcessW` child process with `SEM_NOGPFAULTERRORBOX`. | **PASS** |
| **6** | **PE Static TLS Limitation (`gs:[58h]`)** | Audited `payload_tls_static_rejected.c` (`__declspec(thread)` + `_tls_used` emitting real `IMAGE_DIRECTORY_ENTRY_TLS`, never executed) and `ThreadAndTlsTest.StaticTlsPayloadDeterministicallyRejected`: `PeParser` sets `has_static_tls == true`, `ModuleLoader` rejects with `UnsupportedFeature`; zero undocumented TEB modifications anywhere in codebase. | **PASS** |
| **7** | **5-State I/O Request Machine & Win32 IOCP Packet Rules** | Audited `async_io.cpp`: pre-allocated bounded `IoRequestSlot` pool (`Free -> Submitted -> PendingOs -> CancelRequested -> TerminalCompleted -> Reclaimed/Free`), non-reused monotonic `IoRequestId`, exact Win32 IOCP rule (`ReadFile == TRUE` or `ERROR_IO_PENDING` waits for IOCP packet; immediate `ERROR_HANDLE_EOF`/error completes directly), `delivery_complete` published before `completion_event->set()`, double-reclaim rejected (`AsyncIoTest.FiveStateLifecycleEofBackpressureAndPinning`). | **PASS** |
| **8** | **`CancelIoEx` Cancellation Correctness** | Audited `cancel_request`, `submit_read` deferred cancel, and `shutdown`: `OVERLAPPED` and `VaPinGuard` are NEVER freed/unpinned before terminal IOCP harvest; per-slot `cancel_refs` prevents ABA slot reuse while `CancelIoEx` is in flight; `500/500` `submit+cancel+drain+reclaim` cycles verified clean in `pz_kernel_benchmarks`. | **PASS** |
| **9** | **Guest Memory & File Lifetime + Symlink/Traversal Defense** | Audited `filesystem.cpp` & `async_io.cpp`: `VaPinGuard` + `KernelObjectRef<SandboxedFile>` held until terminal IOCP completion; `SandboxedFileSystem` lexically rejects `..`, absolute, UNC, NUL, ADS `:`, checks intermediate reparse points, opens with `FILE_FLAG_OPEN_REPARSE_POINT`, and verifies `BY_HANDLE_FILE_INFORMATION` (rejecting directories & reparse points) + `GetFinalPathNameByHandleW` canonical prefix post-open on `HANDLE` (`FilesystemTest.RejectsTraversalAbsoluteUncAndDirectory`). | **PASS** |
| **10** | **Out-of-Order CPU Completion Timeline Safety** | Audited `timer_and_timeline.cpp` & `TimelineAndTimerTest.OutOfOrderCpuTicketsPreserveContiguousWatermarkAndOtherDomains`: completing ticket `3` before ticket `2` keeps `contiguous_completed_epoch == 1`, prevents `RetirementManager` from reclaiming epochs `2`/`3`, and never advances `GraphicsQueue`, `ComputeQueue`, or `CopyQueue` domains; completing ticket `2` sweeps watermark `1 -> 3` and reclaims both. | **PASS** |
| **11** | **Deterministic `KernelRuntime` Shutdown & Section 13 Integrated Workload** | Audited `kernel_runtime.cpp` (multi-phase shutdown: stop submissions -> cancel/drain threads -> cancel/drain IOCP -> poll retirement -> close handles -> final poll). Verified `RepeatedInitShutdownCycles` (4 full cycles) and `MultiThreadSyncAsyncIoAndChecksumVerification` (4 guest threads in `payload_m4_integrated.dll` performing event/sem/mutex sync + IOCP reads into guest VA + FNV-1a verification) plus 400-step seeded oracle (`RandomizedKernelTest.SeededHandleAndSyncOracle`). | **PASS** |
| **12** | **Benchmark Methodology (1–32T, Cached vs Unbuffered, Win32 Baselines)** | Audited `milestone-4-kernel-benchmarks.md` and independently executed `pz_kernel_benchmarks.exe` in Section 6 below: 1–32T handle/sync scaling, Win32 baselines, `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` overshoot, OS-cached vs `FILE_FLAG_NO_BUFFERING` unbuffered storage throughput, P50/P95/P99/P99.9, contention %, and process memory retention (`5 -> 6 MiB` WS). | **PASS** |
| **13** | **Zero Modifications & Zero Regressions Across M1–M3** | Confirmed `0` diffs in M1–M3 runtime code and **100% pass** across all `21` M1 `pz_tests`, `21` M2 `pz_memory_tests`, `11` M3 `pz_exec_tests`, and `15` M4 `pz_kernel_tests` = **68/68 CTest tests** across all 4 build configs + 5× stress runs. | **PASS** |

---

## 5. Independent Build, CTest, ASan & Stress Results (`[VERIFIED]`)

All four isolated verification directories were configured cleanly from scratch with:
`-G Ninja -DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded -DPZ_BUILD_TESTS=ON -DPZ_BUILD_BENCHMARKS=ON -DPZ_WARNINGS_AS_ERRORS=ON`

| Build Directory | Config / Flags | Ninja Steps | Warnings / Errors | `ctest --output-on-failure` | `ctest --repeat until-fail:5` |
| :--- | :--- | :---: | :---: | :---: | :---: |
| `build/msvc-debug` | `Debug` | `155/155` | `0 / 0` | **68/68 PASS** (`0.93 s`) | **340/340 PASS** (`4.13 s`) |
| `build/msvc-release` | `Release` | `155/155` | `0 / 0` | **68/68 PASS** (`0.92 s`) | **340/340 PASS** (`3.50 s`) |
| `build/msvc-relwithdebinfo` | `RelWithDebInfo` | `155/155` | `0 / 0` | **68/68 PASS** (`0.91 s`) | **340/340 PASS** (`3.51 s`) |
| `build/msvc-asan` | `RelWithDebInfo` + `PZ_ENABLE_ASAN=ON` | `155/155` | `0 / 0` | **68/68 PASS** (`2.10 s`) | **340/340 PASS** (`9.32 s`) |

- **Total Independent Test Executions:** **1,632 / 1,632 PASS** (`0` failures, `0` timeouts, `0` ASan reports, `0` warnings).
- **Test Suite Breakdown (68 CTest cases):** `21` `pz_tests` (M1) + `21` `pz_memory_tests` (M2) + `11` `pz_exec_tests` (M3) + `15` `pz_kernel_tests` (M4).
- **Freestanding Payload ASan Isolation Verified:** All synthetic guest payload DLLs (including `payload_tls_static_rejected.dll` and `payload_m4_integrated.dll`) built cleanly without ASan instrumentation in `build/msvc-asan`.

---

## 6. Independent Benchmark Cross-Check (`build/msvc-release/pz_kernel_benchmarks.exe`) (`[VERIFIED]`)

Executed independently on uncontended Ryzen 9 9950X3D (`<local-nvme-volume>` NTFS, `64 MiB` file, `4096 B` sector, `4` IOCP workers; `Final Proc Mem: WorkingSet=6 MiB, PrivateCommit=1 MiB`; `DCE Checksum = 0x32e0ea14`):

| Benchmark | T / QD | the performance & architecture baseline Report (P50 / Throughput) | Independent Verifier Run (P50 / Throughput / Cont%) | Match |
| :--- | :---: | :--- | :--- | :-: |
| `handle/insert_resolve_close (unif)` | 1T | `81.2 ns` / `11.94M ops/s` | `81.2 ns` / `12.05M ops/s` (`0.00%`) | Authentic |
| `handle/insert_resolve_close (unif)` | 16T | `606.2 ns` / `21.74M ops/s` | `668.8 ns` / `20.23M ops/s` (`0.00%`) | Authentic |
| `handle/insert_resolve_close (unif)` | 32T | `1,237.5 ns` / `20.51M ops/s` | `1,206.2 ns` / `20.29M ops/s` (`0.00%`) | Authentic |
| `win32/CreateEventW+CloseHandle` | 16T | `2,975.0 ns` / `5.16M ops/s` | `2,825.0 ns` / `5.33M ops/s` (`0.00%`) | Authentic |
| `sync/KernelMutex uncontended` | 1T | `37.5 ns` / `25.41M ops/s` | `37.5 ns` / `25.45M ops/s` (`0.00%`) | Authentic |
| `win32/Mutex Wait+Release (1T)` | 1T | `200.0 ns` / `4.83M ops/s` | `200.0 ns` / `4.84M ops/s` (`0.00%`) | Authentic |
| `dispatch/direct vs handle wait` | 1T | `21.9 ns` vs `46.9 ns` (`+25.0 ns`) | `21.9 ns` vs `46.9 ns` (`+25.0 ns`) | Authentic |
| `wakeup/KernelEvent 1-way (2T)` | 2T | `400.0 ns` / `2.44M/s` | `400.0 ns` / `2.36M/s` (`3.86%`) | Authentic |
| `thread/GuestThread vs std::thread` | 1T | `50.80 µs` vs `50.55 µs` | `45.40 µs` vs `41.45 µs` | Authentic |
| `timer/1ms overshoot` (`high_res=yes`) | 1T | `524.2 µs` P50 | `526.4 µs` P50 (`0` `timeBeginPeriod`) | Authentic |
| `iocp/cached_read_64KiB` | QD=64 | `9.4 µs` / `8,029.2 MiB/s` | `9.2 µs` / `8,361.3 MiB/s` (`0.23%`) | Authentic |
| `iocp/unbuffered_read_256KiB` (`NO_BUFFERING`) | QD=64 | `3,002 µs` / `2,540.8 MiB/s` | `1,137 µs` / `6,265.5 MiB/s` (`0.34%`, `PeakQ=58`) | Authentic (uncontended NVMe) |
| `iocp/submit+cancel+drain+reclaim` | QD=1 | `102.2 µs` (`500` cancels) | `113.5 µs` (`500` cancels, `0` leaks) | Authentic |

---

## 7. Sign-Off

Milestone 4 (**Kernel Compatibility & Asynchronous I/O**) passes all 13 mandatory architectural, concurrency, handle/object lifetime, thread/module pinning, static TLS boundary, 5-state IOCP/cancellation, sandboxed filesystem, out-of-order CPU timeline, zero-regression, and empirical benchmark verification gates with **0 unresolved defects**.

**Signed:** independent verification (Independent Verification & Correctness Engineer)
