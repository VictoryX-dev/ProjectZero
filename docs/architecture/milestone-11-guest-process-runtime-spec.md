# Project Zero — Milestone 11-A Binding Specification: Guest Process Runtime, Modular ABI Providers & Application Gates G1–G7

> **Status:** Binding (Phase II, first increment of Milestone 11 from [post-m10-readiness-and-roadmap.md](post-m10-readiness-and-roadmap.md)).
> **Baseline:** `v0.10.0-dxr-complete` (`e1a57ac`), re-verified 2026-12-04: 114/114 CTest entries on `msvc-release` and `msvc-debug`.
> **Governing ADRs:** `ADR-054`–`ADR-062` ([decisions.md](decisions.md)); all `ADR-001`–`ADR-053` invariants remain in force. `ADR-060`–`ADR-062` were added after verification waves 1 and 2; section 9 states the runtime and gate rules they and the wave findings produced. Since 2026-12-06 (`ee85f3f`) the guest-private runtime of `ADR-062` is the only runtime mode; the forwarded runtime of `ADR-056`/`ADR-061` and its provider `pz_crt` no longer exist and are mentioned only as history.
> **Scope statement (`ADR-007`):** This milestone makes *unmodified, stock-toolchain Windows x86-64 D3D12 applications* (MSVC `/MD`, C++ runtime, Win32 window, DXGI swapchain) initialize and present inside the guest runtime. It is a prerequisite for console application bring-up, not console compatibility. Nothing here implements `kernelx`, `xgameruntime`, or `d3d12_x`/`d3d12_xs` ABIs.

---

## 1. Why this milestone comes first (dependency evidence)

Phase I never executed a guest that links the Microsoft C/C++ runtime: every payload through M10 is freestanding (`/NODEFAULTLIB`, custom entry point). A representative stock application (C++23, `/MD`, `wWinMain`, `RegisterClassExW`/`CreateWindowExW`, `D3D12CreateDevice`, `CreateDXGIFactory2`, `D3DCompileFromFile`, `std::thread`, `std::ifstream`, C++ exceptions, `thread_local`) built with MSVC 14.42 imports **140 symbols from 14 DLLs**; the M10 shim resolves fewer than 15 of them:

| Import DLL | Symbols | M10 status |
| :--- | ---: | :--- |
| `MSVCP140.dll` | 56 | none |
| `api-ms-win-crt-runtime-l1-1-0.dll` | 18 | none |
| `KERNEL32.dll` (CRT startup set) | 16 | 4 |
| `api-ms-win-crt-stdio-l1-1-0.dll` | 14 | none |
| `VCRUNTIME140.dll` / `VCRUNTIME140_1.dll` | 11 | none |
| `USER32.dll` | 10 | none |
| `api-ms-win-crt-locale` / `heap` / `filesystem` / `math` | 13 | 3 (`malloc`/`free`) |
| `d3d12.dll` (ordinal 101), `dxgi.dll`, `D3DCOMPILER_47.dll` | 3 | 2 |

Every console title is also a PE32+ image with a C/C++ runtime, a process lifetime, a window, threads and a presentation loop. The dependency order is therefore:

1. **M11-A (this spec):** guest process model, C/C++ runtime, windowing, DXGI presentation boundary, gates G1–G7 on unmodified Windows D3D12 applications.
2. **M11-B:** public GDK user-mode runtime surface (`XGameRuntime`, `XTaskQueue`, `XAsync`, `GameInput`) from public headers and documentation only; writable storage mapping; gate G8.
3. **M11-C:** static-TLS scaling beyond 8 donor slots (not on the M11-A critical path). Historical: with the host-forwarded runtime DLLs of the original design (until 2026-12-06) a typical application consumed one donor slot. The number of slots a guest consumes with its private runtime modules is not recorded in this document.
4. **M12:** console-specific ABI work. Requires authorized, unencrypted console builds supplied by their rights holder, and uses public information only.

## 2. Architecture

### 2.1 Subsystem 12 — ABI providers (`pz::abi`, `ADR-054`)

New libraries, layered above `pz_exec`/`pz_kernel`/`pz_services`:

| Library | Directory | Contents |
| :--- | :--- | :--- |
| `pz_abi` | `include/pz/abi/`, `src/abi/core/` | provider framework, import ledger, `GuestProcess`, KERNEL32 process/startup set, the guest-private C/C++ runtime (`private_runtime.cpp`, `private_win32.cpp`, `private_heap.cpp`, `private_sync.cpp`) |
| `pz_abi_desktop` | `src/abi/window/`, `src/abi/dxgi/` | `USER32`/`GDI32` window provider, DXGI/D3D12/D3DCompiler bridge, presentation-boundary capture |

`Win32ShimContext` (`ADR-045`) stays the owner of the budgeted heap, sandboxed file handles, events and guest TLS; providers reach it through a narrow internal interface instead of duplicating state. Existing `Win32ShimContext::register_into` behaviour must remain bit-for-bit compatible for M9/M10 tests.

**Import dispositions.** Every import resolved through a provider is exactly one of:

| Disposition | Meaning |
| :--- | :--- |
| `Interposed` | Implemented by Project Zero (budget, sandbox, guest-process state, guest threads). |
| `HostForwarded` | Bound to the export of a system DLL already installed on the host, permitted by an explicit table: the window provider and the DXGI bridge forward to `USER32`, `GDI32`, `d3d12.dll`, `dxgi.dll` and `D3DCOMPILER_47.dll`; the KERNEL32 provider and the private-runtime import policy forward a short list of KERNEL32/NTDLL/ADVAPI32 functions (`kKernel32PureForwards`, `kNtdllPureForwards` in `src/abi/core/kernel32_provider.cpp`, `kHostForwarded` in `src/abi/core/private_win32.cpp`) that are stateless or touch only memory the guest passes. The Microsoft C/C++ runtime DLLs are never host-forwarded (section 2.3, `ADR-062` item 2). |
| `Rejected` | No binding. Recorded in `CompatibilityDiagnostics` (`ImportResolution`) with module and symbol. |

Unknown symbols in a host-forwarded DLL default to `Rejected`, never to `HostForwarded`. Host DLLs are loaded from the system directory only (`LOAD_LIBRARY_SEARCH_SYSTEM32`); a guest package can never supply the DLL that a `HostForwarded` import binds to. In the original design (until 2026-12-06) host forwarding also covered an allow-list of runtime DLL names (`ucrtbase.dll`, `api-ms-win-crt-*.dll`, `VCRUNTIME140.dll`, `VCRUNTIME140_1.dll`, `MSVCP140*.dll`); the guest-private runtime replaced that rule (`ADR-062` items 2 and 3).

`HostImportRegistry` gains a **module-level resolver** hook (exact module name and `api-ms-win-crt-` style prefix) consulted after exact symbols and forwarders, so a provider can classify a whole DLL from a policy table without registering hundreds of names. Each resolution is appended to an **`ImportLedger`** (`module`, `symbol`/ordinal, disposition, provider) that the gate harness reports.

### 2.2 Guest process model (`ADR-055`)

`pz::abi::GuestProcess` owns one guest EXE and its providers:

* **Identity.** `GetModuleHandleW(nullptr)` returns the guest EXE image base; `GetModuleFileNameW(nullptr)` returns `<guest_package_root>\<exe name>` (default guest root `G:\`). Guest paths under the guest package root map into the read-only `SandboxedFileSystem` root; relative paths resolve against the guest package root; everything else fails with `ERROR_ACCESS_DENIED` and a diagnostic. Host directory names are never exposed.
* **Startup state.** Per-guest command line (`GetCommandLineW/A`), `STARTUPINFOW`, environment block (empty unless configured) and module identity are served by the KERNEL32 provider. The C-runtime startup state (`argc`/`argv`/`wargv`, app type, `_fmode`/`_commode`, new-handler mode, the invalid-parameter/purecall/terminate handlers, the `_crt_atexit` and `_crt_at_quick_exit` tables and the thread-local-EXE-atexit callback) is the state of the guest's own `ucrtbase`/`vcruntime140` instance, initialized by the guest executable's startup code. None of it reads or mutates the host process's CRT state. Until 2026-12-06 the provider `pz_crt` held this state for a forwarded runtime.
* **Main thread.** The guest entry point always runs on a dedicated guest thread created through `GuestThreadManager`, never on the embedder's thread.
* **Non-returning exit.** `ExitProcess`, `TerminateProcess(GetCurrentProcess(), …)`, `exit`, `_exit`, `_Exit`, `quick_exit`, `abort`, `terminate` and `ExitThread`/`_endthreadex` never return to the guest. `exit` and `quick_exit` run the handlers and destructors inside the guest's own `ucrtbase`; the project's interposers for these imports (`pe_exit`, `pe_quick_exit` in `src/abi/core/private_runtime.cpp`, `begin_private_runtime_exit` in `src/abi/core/guest_runtime.cpp`) first claim the exit and tell the providers that the exit began (GPU drain, window-state safety), then call the runtime's own function, which ends in `ExitProcess`. The calling guest thread ends through an explicit `[[noreturn]]` guest-thread exit path that performs the same manager bookkeeping as a normal return (state, exit code, lease and TLS release) and then leaves the thread without unwinding guest frames (process termination does not run guest destructors). Other guest threads receive cooperative cancellation; threads that do not stop are reported as stranded (`ADR-020`) and quarantine the host process (section 9.2); `TerminateThread` stays forbidden.
* **Result.** `GuestExitStatus { reason, exit_code, fault, stranded_threads, quarantined }` with `reason ∈ { ReturnedFromEntry, ExitRequested, AbortOrTerminate, UnhandledFault, RejectedImportCalled, Timeout }` (`RejectedImportCalled` is reserved: a `Rejected` import fails `load()` and is never bound). A guest that leaves stranded threads quarantines the host process (section 9.2); how a guest process ends fatally is section 9.3.

### 2.3 C/C++ runtime (`ADR-062`; replaces the forwarding rule of `ADR-056`)

> Historical: until 2026-12-06 this section described a host-forwarded runtime. Guest imports of the Universal CRT, VC runtime and C++ standard library bound to the host's installed Microsoft runtime DLLs, and the provider `pz_crt` (`src/abi/crt/`, `include/pz/abi/crt_provider.hpp`; `ADR-056`, `ADR-061`) interposed the heap, startup and exit, thread, path-taking stdio, environment and throw families. The provider, its policy tables and the test-only switch that selected the private runtime were deleted in `f886d99` and `4f38306` (merged in `ee85f3f`). The private runtime of `ADR-062` is the only mode.

Each guest process gets its own instance of the Microsoft C/C++ runtime closure: `ucrtbase`, `vcruntime140`, `vcruntime140_1`, the `msvcp140` family and `concrt140`. The project's `ModuleLoader` maps them as guest modules, reading the bytes at run time from the guest package directory first and otherwise from the host system directory; the bytes are never stored in the repository or redistributed (`ADR-062` item 1). An import of the guest executable that names a runtime DLL or an `api-ms-win-crt-*` set binds to those private modules; no runtime function is forwarded to the host's runtime instance. The private modules' own Win32 imports go through the same three-way disposition as any guest import and are recorded in the ledger with the importing module (section 9.8). Where the former forwarded design interposed a family, the guest's own runtime now serves it on top of interposed Win32 functions:

| Family | Where it is served now |
| :--- | :--- |
| Heap (`malloc`, `calloc`, `realloc`, `free`, `_aligned_*`, `new`/`delete`) | The guest's own `ucrtbase`/`vcruntime140` over the process heap handle, which names a per-guest heap (`src/abi/core/private_heap.cpp`, budgeted). Calls of `HeapAlloc`, `HeapReAlloc` and non-null `HeapFree` are counted as heap service calls for gate G4. |
| Process startup (`_initialize_*_environment`, `_configure_*_argv`, `__p___argc`, `_set_app_type`, `_crt_atexit`, `_register_thread_local_exe_atexit_callback`, handlers, `signal`) | The guest's own runtime, run by the executable's startup code over the per-guest KERNEL32 state of section 2.2. |
| Process exit (`exit`, `quick_exit`, `abort`, `terminate`) | Imports of these four names are bound to the interposers `pe_exit`, `pe_quick_exit`, `pe_abort`, `pe_terminate` (`private_runtime.cpp`), which tell the providers the exit began and then call the runtime's own function; `_exit`, `_Exit` and `ExitProcess` end in the interposed `ExitProcess`. Section 9.3. |
| Initializer tables (`_initterm`, `_initterm_e`) | The executable's own imports are bound to two counting loops (provider `pz_gate_g3_instrumentation`, `ADR-062` item 2) so that gate G3 has initializer counts; the same imports of the private runtime modules go to the private `ucrtbase`. Section 4, G3. |
| Threads (`_beginthreadex`, `_beginthread`, `std::thread`, `_Thrd_*`) | The runtime calls `CreateThread`, which is interposed: guest threads through `GuestThreadManager`, with shim context, module lease and static TLS established before guest code runs. |
| Path-taking stdio and file system (`fopen`, `_wopen`, `remove`, `rename`, `_stat*`, `_access*`, `__std_fs_*`, `tmpfile`) | The runtime calls the interposed Win32 file functions. Reads go through `SandboxedFileSystem`; writes, file creation and deletion are refused with a recorded diagnostic. Section 9.8 (paths and devices). |
| Environment and child processes (`getenv`, `_putenv`, `system`, `_spawn*`, `_exec*`, `_popen`) | The guest environment block; process creation is refused. |
| C++ exception throw (`_CxxThrowException`) | The private `vcruntime140`. `RtlPcToFileHeader` is interposed (`p_RtlPcToFileHeader`, `private_win32.cpp`) and answers the base of a guest module, which the operating system's own lookup does not know. |

A guest's standard handles are guest-owned duplicates of the host process's standard handles (`ADR-062` item 4); output is not redirected and reaches wherever the host's standard output goes. Standard-stream objects of the C and C++ libraries are the guest instance's own (`ADR-062` Context, W2A-1).

Known limitation to record in the compatibility matrix: whether `std::exception_ptr` transport (`std::current_exception`, `std::rethrow_exception`) of a guest-thrown exception is complete in the private runtime is not established by any test in this repository (no test under `tests/` uses it). The limitation recorded for the forwarded runtime (the throw image was resolved through the operating system) does not apply to it.

### 2.4 Window provider (`ADR-057`)

`USER32` window-class, window, message-queue and geometry entry points bind to the host with interposition:

* The guest's windows are **real host top-level windows** (DXGI requires a real `HWND`), tracked per guest process (bounded count), destroyed and their classes unregistered at guest exit.
* `WindowMode::Headless` (default, used by all tests): windows are never shown, activated or given focus; `ShowWindow`/`SetForegroundWindow`/`SetFocus` update tracked state only. Paint semantics are reproduced faithfully: a window the guest has shown and not validated (`BeginPaint`/`EndPaint`/`ValidateRect`) receives `WM_PAINT` from `GetMessage`/`PeekMessage` when its queue is otherwise empty. `WindowMode::Visible` forwards presentation state to the desktop and is opt-in.
* Guest `WNDPROC` callbacks run on the guest thread that pumps messages. Message retrieval honours guest cancellation so a shut-down request cannot block forever in `GetMessage`.
* Out of scope for M11-A (rejected with diagnostics): dialogs, menus, common controls, clipboard, hooks, raw input, GDI drawing beyond the stock-object and cursor/icon loading calls a window class needs.

### 2.5 DXGI / D3D12 / D3DCompiler bridge (`ADR-058`)

* `CreateDXGIFactory`, `CreateDXGIFactory1`, `CreateDXGIFactory2` return a **factory proxy**; swapchain creation returns a **swapchain proxy**. All other COM objects (adapters, device, queues, lists, resources) are the host's objects, used directly by guest code (`ADR-052`).
* The swapchain proxy accepts only windows owned by the window provider, refuses exclusive fullscreen in headless mode with a diagnostic, counts presents, and performs **presentation-boundary capture**: for selected present indices it copies the back buffer about to be presented into a readback buffer on the application's own queue (state `PRESENT → COPY_SOURCE → PRESENT`, own allocator/list/fence, blocking only on captured frames) and hands a `FrameCapture { present_index, width, height, format, rgba8 pixels, fnv1a64 }` to the embedder. Capture must be invisible to the application: identical HRESULTs, back-buffer index sequence and reference counts.
* `D3D12CreateDevice` (name and ordinal 101), `D3D12GetDebugInterface`, `D3D12SerializeRootSignature`, `D3D12SerializeVersionedRootSignature`, `D3D12CreateRootSignatureDeserializer`, `D3D12EnableExperimentalFeatures` are forwarded. The embedder may request the D3D12 debug layer (and GPU-based validation) before first device creation, and can read the device's `ID3D12InfoQueue` afterwards (message counts by severity, and count of `CREATE_PIPELINESTATE`/`CREATE_GRAPHICS…`/`CREATE_COMPUTE…` creation messages).
* `D3DCompile`, `D3DCompile2`, `D3DReflect`, `D3DCreateBlob`, `D3DGetBlobPart`, `D3DStripShader` are forwarded (in-memory). `D3DCompileFromFile` is interposed: the source (and `#include`s through a sandboxed `ID3DInclude`) is read via `SandboxedFileSystem`, then compiled with the host compiler. DXBC is accepted natively by host D3D12; no translation is involved.

## 3. KERNEL32 additions (process/startup set)

Interposed: `GetModuleHandleW/A/ExW`, `GetModuleFileNameW/A`, `GetStartupInfoW`, `GetCommandLineW/A`, `GetCurrentProcess`, `TerminateProcess`, `ExitProcess`, `ExitThread`, `CreateThread`, `GetExitCodeThread`, `SetUnhandledExceptionFilter`, `UnhandledExceptionFilter`, `IsDebuggerPresent` (always `FALSE`), `OutputDebugStringA/W` (to the runtime log), `GetEnvironmentVariableW/A`, `GetEnvironmentStringsW`, `FreeEnvironmentStringsW`, `LoadLibrary*`/`GetProcAddress`/`FreeLibrary` (guest modules and already-bound provider modules only; anything else fails with a diagnostic), `WaitForSingleObjectEx`, `WaitForMultipleObjects(Ex)`, `CreateSemaphore*`, `CreateMutex*`, `ReleaseSemaphore`, `ReleaseMutex`, `InitializeConditionVariable`/`SleepConditionVariable*`/`Wake*ConditionVariable`, `InitOnceExecuteOnce`, `FlsAlloc`/`FlsGetValue`/`FlsSetValue`/`FlsFree`, `GetFileAttributes*`, `GetFileType`, `FindFirstFile*` (sandboxed), `CreateFileA`.

`HostForwarded` (pure): `RtlCaptureContext`, `RtlLookupFunctionEntry`, `RtlVirtualUnwind`, `RtlUnwindEx`, `RtlPcToFileHeader`, `RaiseException`, `InitializeSListHead` and the other `SList` calls, `IsProcessorFeaturePresent`, `EncodePointer`/`DecodePointer`, `MultiByteToWideChar`/`WideCharToMultiByte`, `GetACP`/`GetOEMCP`/`GetCPInfo`, `lstr*`, `GetSystemInfo`, `GetNativeSystemInfo`, `GetLocalTime`/`GetSystemTime`, `QueryPerformance*`, `GetTickCount`, interlocked and string/locale-neutral helpers.

The list is extended from real import evidence (ledger output on the conformance guests and external samples), keeping each symbol in exactly one disposition.

## 4. Progressive application gates (`ADR-059`)

Implemented by `pz::app::AppCompatGate`, `run_application_gates` and the `pz_app_gate_runner` CLI (exit codes and the `--require-gate` ratchet: section 9.1). Each gate has a pass criterion, evidence fields in the JSON report, and structured failure diagnostics. A gate is `Passed`, `Failed` or `NotReached`; no gate may pass on mocked or placeholder behaviour, and later gates are `NotReached` once one fails.

| Gate | Pass criterion | Evidence |
| :--- | :--- | :--- |
| **G1** Authorized executable validation | Readable PE32+ AMD64 native image; not CLR; not an encrypted/packaged container; no W+X section; an authorization manifest (name, origin, license, SHA-256 of the image) is present and its digest matches. | PE summary, digest, manifest fields |
| **G2** Module loading & dependency resolution | Image and guest DLL dependencies load; every import is `Interposed` or `HostForwarded`; zero `Rejected`/unresolved. | Import ledger totals per DLL and disposition; list of failures |
| **G3** Entry-point execution & TLS | Entry point invoked on the guest main thread; static TLS (if any) initialized; C/C++ initializers (`_initterm_e`/`_initterm`) completed; no fault before the first G4 event or normal exit. | Thread id, TLS slot, initializer counts (`initializers.tables_started`, `initializers.tables_completed`, `initializers.image_imports_initterm`), fault record. The counts come from the provider `pz_gate_g3_instrumentation`: the executable's own imports of `_initterm` and `_initterm_e` are bound to counting loops (`pg_initterm`, `pg_initterm_e` in `src/abi/core/private_runtime.cpp`), recorded in the ledger as `Interposed` with that provider and reason; imports of the same functions by the private runtime modules are not counted. Diagnostics: `G3_INITIALIZERS_INCOMPLETE` (started and completed differ), `G3_INITIALIZERS_NOT_STARTED` (the image imports `_initterm`/`_initterm_e`, its entry point ran and no table was started; 0 started == 0 completed is not evidence for such an image), `G3_TLS_CALLBACKS_NOT_RUN`, `G3_TLS_CALLBACKS_WRONG_THREAD` (section 9.4). Until `455fc80` the private runtime produced counts of zero for every guest (section 7.5 of the verification document). |
| **G4** System-service initialization | Runtime services the application requested initialized without rejection: heap, files, threads, and for windowed applications a registered class and created window. | Service call counters (the heap counter counts `HeapAlloc`, `HeapReAlloc` and non-null `HeapFree` in `src/abi/core/private_heap.cpp`), rejection list |
| **G5** Graphics initialization | D3D12 device created through the bridge; command queue and swapchain for a provider-owned window created; zero D3D12 debug-layer errors so far. | Adapter, feature level, swapchain desc, InfoQueue counts |
| **G6** Shader & pipeline compatibility | At least one pipeline state object created (D3D12 creation message count ≥ 1) and zero debug-layer `ERROR`/`CORRUPTION` messages; all shader compiles requested through the bridge succeeded. | Compile count, PSO creation count, message counts |
| **G7** First valid rendered frame | A captured frame at the presentation boundary where `Present` returned `S_OK`, the device is not removed, the image is non-uniform (≥ 2 distinct colours and ≥ 1 % of pixels differ from the modal colour), debug-layer error count is still zero, and — when a reference is supplied — the differential against it is within the stated tolerance. | Capture PNG, FNV-1a64, histogram summary, differential result |
| **G8** Interactive rendering with input & audio | M11-B | — |
| **G9** Sustained execution under memory pressure & streaming | Later | — |
| **G10** Real-world correctness & performance characterization | Later | — |

Gates G5–G7 are evaluated with the D3D12 debug layer enabled. Performance numbers are out of scope for M11-A.

## 5. Test inputs

| Input | Role | Notes |
| :--- | :--- | :--- |
| `m11_md_console_app.exe` | In-tree `/MD` C++23 console conformance guest (zero `pz/` headers) | CRT startup, `argv`, heap, `std::string`/containers, iostream, `fopen`/`ifstream` on a sandboxed asset, C++ exceptions across frames and threads, `std::thread` + `thread_local`, `atexit`, `exit(code)`. Self-checks and reports through its exit code and stdout. Must produce the same result natively and as a guest. |
| `m11_md_windowed_d3d12_app.exe` | In-tree `/MD` C++23 windowed D3D12 conformance guest (zero `pz/` headers) | `wWinMain`, window class, message pump rendering on `WM_PAINT`, flip-model swapchain, `D3DCompileFromFile` on a sandboxed `.hlsl`, one PSO, vertex-coloured triangle on a known clear colour, quits after N frames. Runs natively as an ordinary Windows program. |
| External authorized applications | Gate evidence on software not written for Project Zero | Built unmodified from their public sources with the stock toolchain; each needs a G1 manifest. Fetching third-party sources requires the project owner's approval. |

In-tree conformance guests are regression inputs. Gate claims about external software may only cite external inputs.

## 6. Work packages & file ownership

The internal work-package and ownership table is omitted from the public copy.

Historical note: work package E owned `include/pz/abi/crt_provider.hpp` and `src/abi/crt/`. Both were deleted at `4f38306` (merged in `ee85f3f`) when the guest-private runtime became the only mode.

## 7. Invariants specific to this milestone

1. No host CRT, window-station or DXGI state outlives a guest process: atexit tables, handlers, windows, classes, proxies and capture resources are released at guest exit, and a second guest process in the same host process starts clean.
2. No import is bound without a ledger entry; no symbol has two dispositions.
3. No guest-supplied path reaches a host file API without passing `SandboxedFileSystem` containment.
4. No RWX memory, no TEB/PEB writes, no patching of host DLL code or vtables, no `TerminateThread` (`ADR-014`, `ADR-016`, `ADR-020`).
5. No application-specific behaviour: every interposition is a documented API semantic (`ADR-052`).
6. All existing 114 CTest entries keep passing unmodified.

## 8. Verification (two waves)

* **Wave 1:** targeted tests per work package; full suite on `msvc-debug`, `msvc-release`, `msvc-relwithdebinfo`, `msvc-asan`; D3D12 debug layer + GPU-based validation on the windowed paths; native-versus-guest differential for both conformance guests; independent read-only review with defects resolved or recorded.
* **Wave 2:** integrated gate runs (G1–G7) producing JSON reports and captures; 100 consecutive guest process create/run/destroy cycles in one host process with flat handle, window-class, heap and VRAM counts; external authorized application gate runs once inputs are approved.
* **Wave 3:** independent verification of the guest-private runtime by two verifiers (findings `V3A-1`..`V3A-20` and `V3B-1`..`V3B-28`), with fix rounds between the passes. It is recorded, finding by finding, in section 8 of [milestone-11a-verification.md](../verification/milestone-11a-verification.md). Milestone 11-A is not verified until that document says so.

---

## 9. Normative runtime and gate rules (added after the first two verification waves)

> Sections 9.1-9.9 state behaviour as implemented; each rule names the file and function it is derived from. Sections 9.1, 9.2, 9.4-9.7 were derived at `a5e0f40`; sections 9.2 (item 5), 9.3, 9.8 and 9.9 were rewritten for `ee85f3f`, the commit at which the private runtime became the only runtime mode. Where this section and an earlier section of this document differ, this section governs. Measurements and their limits are recorded in [milestone-11a-verification.md](../verification/milestone-11a-verification.md); that report is not a claim that any rule below has been independently verified.

### 9.1 Gate-runner exit codes and the `--require-gate` ratchet

Source: `src/app/app_gate_runner.cpp` (`main`, `fault_lies_after_required_gate`), `AppGateReport::all_evaluated_gates_passed`, `AppGateReport::passed_through` in `src/app/app_compat_gate.cpp`.

The exit code is the same in every mode, including `--audit-only`.

| Code | Meaning |
| ---: | :--- |
| 0 | The gate condition is met and the run was clean. |
| 1 | The gate condition is not met. |
| 2 | Usage error (unknown option, malformed value, invalid gate name for `--require-gate`). |
| 3 | Internal error of the runner: the report cannot be written, the providers cannot be created, or the run was refused because an earlier gate run in the same host process left stranded guest threads (section 9.2). |
| 4 | The gate condition is met, but the guest ended by an unhandled fault that no judged gate expresses (report member `guest_ended_by_fault`), for example a fault after the first captured frame, where G1-G7 stay `Passed`. |
| 5 | The gate condition is met, but guest threads could not be stopped (report member `stranded_threads`). The run is never reported as clean, whichever gate the incident is attributed to. |

**Gate condition.**

* Without `--require-gate`: G1 is `Passed` and no gate is `Failed`. Gates that are `NotReached` do not count as failures (`all_evaluated_gates_passed`).
* With `--require-gate <G>`: every gate from G1 through `<G>` is `Passed` (`passed_through`). Gates after `<G>` are deliberately not judged, whatever their state. This is a ratchet: "this application must get at least this far". It is not a request to evaluate fewer gates; the report still states every gate.

**Precedence.** Codes are decided in this order: internal error (3), gate condition not met (1), stranded threads (5), unhandled fault (4), clean (0). The code 5 is never suppressed by `--require-gate`. The code 4 is suppressed under `--require-gate <G>` only when the report attributes the fault to a gate after `<G>` (`guest_fault_gate` equal to `G<n>` with `n` greater than the required gate); a fault recorded as `after_last_gate`, `after_last_applicable_gate` or unattributed is always judged.

**Gate states stay as measured.** A guest that faults after its first presented frame keeps G1-G7 `Passed`; exit code 4 and `guest_ended_by_fault` carry the fault. Gates are never rewritten to hide or to express a later event.

### 9.2 Quarantine rule

Source: `src/abi/core/guest_process.cpp` (`record_host_quarantine`, `GuestProcess::run`, `GuestProcess::teardown`, `GuestProcess::create`, `GuestProcess::load`), `src/app/app_gate_guest_run.cpp` (`g_stranded_by_earlier_run`, `run_application_gates`), `include/pz/abi/guest_process.hpp`.

A guest thread that does not stop within `GuestProcessConfig::drain_timeout` after the guest process exit was requested is *stranded* (`ADR-020`; the thread is never terminated). A stranded thread may run guest code, and call into providers, at any later time. Therefore:

1. When `teardown()` finds stranded threads it **quarantines** the guest process instead of tearing it down: nothing a stranded thread can reach is reset, closed, freed or unmapped. Streams, descriptors, files and handles stay open; the runtime tables, the image mapping, the providers, the shim, the active runtime binding and the exit event stay alive. Provider notifications from guest threads are switched off, and providers are **not** told that the guest process exited (`on_guest_process_exit` is not called). Everything is leaked deliberately for the life of the host process.
2. `GuestExitStatus::stranded_threads` is the number of stranded threads and `GuestExitStatus::quarantined` is true. `GuestProcess::host_quarantine_stranded_threads()` returns the count and stays non-zero for the life of the host process.
3. Once the host process is quarantined, `GuestProcess::create()` and `GuestProcess::load()` fail with `ErrorCategory::InvalidState` and a message that names the cause. No further guest process can run in that host process.
4. The embedder must keep its providers alive for the life of the host process after a quarantine. `run_application_gates` leaks its window provider, DXGI bridge and capture sink in that case, records `GUEST_THREADS_STRANDED` on the earliest gate that did not pass (or `after_last_gate` / `after_last_applicable_gate`), and refuses every later gate run in the same host process with an error (runner exit code 3); a refused run evaluates nothing, not even G1.
5. No private runtime module entry point runs while the host is quarantined (`entry_points_allowed` in `src/abi/core/private_runtime.cpp`).

A thread that spins in guest code and never reaches a cancellation point is the typical cause. Cancellation points are the interposed waits, lock acquisitions (critical sections, slim reader/writer locks, condition variables, `INIT_ONCE`), heap entry points, runtime calls such as `printf` and `malloc`, reads from pipes and character devices, message retrieval and sleeps; a loop of pure guest computation that makes none of these calls is not one. No mechanism that forces such a thread to stop is specified.

### 9.3 Fatal-end rule

Source: `src/abi/core/guest_runtime.cpp` (`hook_on_finish`, `hook_tls_exit`, `ended_by_host`, `begin_private_runtime_exit`, `prepare_process_exit`, `end_guest_thread_for_fault`), `GuestRuntime::fatal_end` in `src/abi/core/guest_runtime.hpp`.

The guest process **ends fatally** when any of these happens: an unhandled SEH fault leaves a guest thread; `abort`/`std::terminate` end through the fast-fail path (abort behaviour includes `_CALL_REPORTFAULT`); `TerminateProcess(GetCurrentProcess(), ...)`; the fast-fail fallback of the private runtime (section 9.8); heap corruption that the guest heap reports (status `0xC0000374`, for example a `free` of a block the guest heap did not issue); a fault in an FLS callback; a fault that crosses a window-procedure kernel-callback boundary (section 9.6). The runtime sets `fatal_end` before cancellation is signalled. From then on:

* no guest code runs on any guest thread: no FLS callback, no TLS callback (`DLL_THREAD_DETACH`/`DLL_PROCESS_DETACH`), no `atexit` handler, no static or `thread_local` destructor;
* no private-runtime module entry point runs (section 9.8);
* the project flushes no guest stream at a fatal end: the function that did so for the forwarded runtime (`flush_guest_std_streams`) was deleted with `pz_crt` at `4f38306`. What the guest's own `ucrtbase` flushes on each end route is what that code does; no test in this repository pins it for the fatal ends. (Until `4f38306` the standard streams were still flushed on fast-fail, `_exit` and `TerminateProcess`, a recorded deviation from native.)

`abort` without `_CALL_REPORTFAULT` (set with `_set_abort_behavior`) is not fatal in this sense: it is `_exit(3)` and ends as `AbortOrTerminate` with exit code 3 (`terminate_guest_process`, `note_private_runtime_abort`). A fault during the exit phase (an `atexit` handler, a static destructor, a `thread_local` destructor) replaces the recorded exit status (`ADR-061` item 5; `hook_on_finish` and `end_guest_thread_for_fault` call `replace_exit_status`).

A thread that is still running when the process ends normally (cancelled or stranded) receives no thread-detach notification and runs no `thread_local` destructor, as natively. A thread that ends in any other way receives its FLS callbacks, then `DLL_THREAD_DETACH` (section 9.5). The thread that ends the process normally (`exit`, `quick_exit`, `_exit`, `ExitProcess`, `abort` without `_CALL_REPORTFAULT`, or the guest main thread ending) receives its FLS callbacks and then `DLL_PROCESS_DETACH`. A fault in a TLS detach callback is swallowed and counted (`tls_detach_callback_faults`), as the Windows loader does; a fault in an FLS callback is fatal. `exit()` and `quick_exit()` run their `atexit`/`at_quick_exit` handlers and the static and `thread_local` destructors inside the guest's own `ucrtbase`, as natively; the project's interposer claims the exit first (`begin_private_runtime_exit`). A nested `exit()` made by the exit owner from one of its own callbacks is passed to the runtime, which handles it as natively (the test `M11E3Exit.W2A7_NestedExitContinuesTheAtexitTableLikeNative` compares it with a native run); `exit()` or `quick_exit()` on another thread while the exit callbacks run blocks until the process ends, as natively; `ExitProcess`, `_exit` or `abort` from an exit handler end the process at once with their own code (`prepare_process_exit`).

**Host time limit.** When the host ends the guest (`GuestProcess::run`: `GuestProcessConfig::timeout` expired; exit cause `Timeout`), every guest thread is cancelled, including the thread that had already claimed the exit and was still inside it (an `atexit` handler or a destructor that never finished). No FLS callback, TLS detach callback (`DLL_THREAD_DETACH`, `DLL_PROCESS_DETACH`) or module entry point is started afterwards, and no `thread_local` destructor runs: `hook_tls_exit` returns no notification for such a thread (`ended_by_host` in `guest_runtime.cpp`). Before the host claims the exit it resumes every guest thread the guest suspended (`GuestRuntime::on_exit_signalled`, section 9.8). A late callback of an exit owner that waits, sleeps or spins can therefore no longer strand the thread after the host's decision (test `M11X8.AGuestEndedByTheHostTimeLimitInsideExitRunsNoLateCallback`).

### 9.4 Deferred process TLS callbacks

Source: `ModuleLoadOptions::defer_process_tls_callbacks` in `include/pz/exec/module_loader.hpp`; `ModuleLoader::load_module`, `ensure_current_thread_tls(handle, TlsAttachReason::Process)`, `run_process_detach_on_current_thread` in `src/exec/module_loader.cpp`; `GuestProcess::load` in `src/abi/core/guest_process.cpp`.

`GuestProcess` loads the guest image with `defer_process_tls_callbacks = true`. The loader then never runs the image's TLS callbacks with `DLL_PROCESS_ATTACH` or `DLL_PROCESS_DETACH` on the embedder's thread (they would change the embedder's floating-point control word, thread-locale mode and structured-exception translator).

* `DLL_PROCESS_ATTACH` runs once, on the **guest main thread**, before the entry point.
* `DLL_PROCESS_DETACH` runs once, on the thread that ends the guest process normally, and never after a fatal end or after the host time limit (section 9.3). That thread's own `DLL_THREAD_DETACH` for the module is dropped, as natively.
* The default of the option is `false`; every Milestone 1-10 caller keeps the old behaviour.

Gate G3 judges this rule from the loader's module record (`tls_callbacks_in_image`, `tls_process_attach_callbacks_run`, `tls_process_attach_host_thread_id` equal to the guest main thread id). It fails with `G3_TLS_CALLBACKS_NOT_RUN` or `G3_TLS_CALLBACKS_WRONG_THREAD`.

### 9.5 TLS callback order per notification

Source: `src/exec/module_loader.cpp` (the four detach sites: thread detach, deferred process detach, `unload_module`, loader teardown), `include/pz/exec/module_loader.hpp`.

The callbacks of one image's TLS callback table are called **in table order for every notification**: `DLL_PROCESS_ATTACH`, `DLL_THREAD_ATTACH`, `DLL_THREAD_DETACH` and `DLL_PROCESS_DETACH`. Across modules, `DLL_THREAD_DETACH` drains modules in reverse attachment order.

This corrects the statement in [milestone-7-scale-compatibility-spec.md](milestone-7-scale-compatibility-spec.md) (lines 105 and 107) that detach callbacks run in reverse order. That document is historical and is not edited; the loader before commit `d29a201` did call the callbacks of a table in reverse order at thread and process detach, which differs from the Windows loader. Attach was already in table order.

Order at the end of a guest thread (`hook_tls_exit`, `hook_on_finish` in `src/abi/core/guest_runtime.cpp`): FLS callbacks, then the loader's TLS callbacks for the executable, then the private modules' `DLL_THREAD_DETACH`.

### 9.6 Window-procedure fault guard (`STATUS_FATAL_USER_CALLBACK_EXCEPTION`, `0xC000041D`)

Source: `src/abi/window/window_provider.cpp` (`trampoline_proc`, `call_guest_proc_guarded`, `guest_proc_fault_filter`, `route_of_exception`, `send_as_kernel_callback`), `GuestProcessServices::filter_guest_fault` and `end_guest_thread_for_fault` in `include/pz/abi/abi_provider.hpp`.

On Windows, an exception that leaves a window procedure entered through a kernel callback (`ntdll!KiUserCallbackDispatcher`) does not propagate across the kernel transition: the process's unhandled-exception filter is consulted with the original exception and the process then ends with `0xC000041D`. An exception that leaves a window procedure called directly in user mode propagates to the guest frames above it. In the host process the first case would end the host, so the window provider guards every guest window-procedure call.

`trampoline_proc` calls the guest procedure through `call_guest_proc_guarded` under an SEH filter. The filter virtually unwinds a copy of the exception context (at most 512 steps, reading only the thread's own stack, taking no lock and allocating nothing) past the trampoline, and classifies the first frame that decides where the exception goes:

| Frame found above the trampoline | Route | Effect |
| :--- | :--- | :--- |
| `ntdll!KiUserCallbackDispatcher`, or `send_as_kernel_callback` (a message the provider delivers where Windows delivers it from kernel mode) | Kernel callback | The guest's unhandled-exception filter is consulted with the original exception. Unless it returns `EXCEPTION_CONTINUE_EXECUTION` or ends the process itself, the guest thread and process end with `0xC000041D` through the anchored exit path (`ADR-055`); the fault record keeps the original code and address; the end is fatal (section 9.3); the host survives. The stat `callback_boundary_faults` counts the event. |
| A frame inside the guest image | Direct | The exception continues unchanged. A guest handler further up sees it; an outer trampoline judges it again from its own frame. |
| Any other frame (USER32, NTDLL, other system code, provider or runtime frames) | Skipped | Unwinding continues. |
| No unwind progress, a frame outside the thread's stack, the dispatcher not resolved, or the step limit | Unknown | The exception continues unchanged. |

### 9.7 Dispatch-path table

How each way of entering a guest window procedure is classified, as exercised by `tests/m11/m11_desktop_fault_tests.cpp`:

| Entry path | Route | Exception leaving the procedure |
| :--- | :--- | :--- |
| `WM_PAINT` retrieved from the queue and dispatched | Kernel callback | `0xC000041D` |
| `UpdateWindow` (headless mode synthesizes `WM_PAINT` with a same-thread send through `send_as_kernel_callback`) | Kernel callback | `0xC000041D` |
| `ShowWindow` delivering `WM_SHOWWINDOW` (same emulation) | Kernel callback | `0xC000041D` |
| `SetWindowPos` changing the size | Kernel callback | `0xC000041D` |
| `SendMessage` made from inside a kernel-callback window procedure | Kernel callback | `0xC000041D` |
| `CreateWindowEx` delivering `WM_CREATE` | Kernel callback | `0xC000041D` |
| `DispatchMessage` of a posted message | Direct | Propagates; unhandled it reaches the base frame with the original code; a guest `__except` or `try`/`catch` around the loop handles it |
| Same-thread `SendMessage` from a posted message's procedure | Direct | As above |

A C++ exception on a kernel-callback path never reaches the guest's `catch` around its message loop. With a guest unhandled-exception filter that returns `EXCEPTION_EXECUTE_HANDLER` the process ends with `0xC000041D`; with no guest filter the guest runtime's own filter terminates the process and the guest ends as `AbortOrTerminate` with `0xC0000409` (the native status).

**Not covered by the guard.** Callbacks that do not enter through `trampoline_proc` (for example `TimerProc` and enumeration callbacks) have no guard; their exceptions propagate as exceptions through provider frames. Stack overflow inside a callback window procedure and windows created on worker threads are not covered by tests (recorded at `dbea4b7`).

### 9.8 The guest-private C/C++ runtime (`ADR-062`)

Source: `src/abi/core/private_runtime.cpp`, `private_win32.cpp`, `private_heap.cpp`, `private_sync.cpp`, `blocking_mark.hpp`, `guest_runtime.cpp`, `kernel32_provider.cpp`; `GuestProcess::create` and `GuestProcess::resolve_imports` in `src/abi/core/guest_process.cpp`.

Each guest process has its **own instance** of the Microsoft C/C++ runtime closure (`ucrtbase`, `vcruntime140`, `vcruntime140_1`, the `msvcp140` family, `concrt140`), mapped by the project's `ModuleLoader` as guest modules. This is the only runtime mode since `ee85f3f` (2026-12-06). There is no mode switch: the former member `GuestProcessConfig::private_runtime` was deleted once the last test stopped setting it. Historical: until 2026-12-06 the default was the host-forwarded runtime of `ADR-056`/`ADR-061` (provider `pz_crt`) and the private runtime was an opt-in mode (`ADR-062`, selected by `GuestProcessConfig::private_runtime`, by the test-only switch `PZ_TEST_FORCE_PRIVATE_RUNTIME=1` and, for the `private.`-prefixed test registrations, by the CMake option `PZ_M11_PRIVATE_RUNTIME_SUITES`); the member, the switch, the option and the provider were removed in `f886d99` and `4f38306`. Whether the acceptance criteria of `ADR-062` item 9 hold is judged in [milestone-11a-verification.md](../verification/milestone-11a-verification.md), which at `ee85f3f` records Milestone 11-A as not verified.

* **Source of the bytes.** The runtime DLL bytes are read at run time from the guest's own directory first and otherwise from the host system directory. They are never stored in the repository or redistributed. If the closure cannot be found or loaded, the guest load fails with a named cause; there is no fallback (`ADR-062` item 8).
* **One import policy.** The private modules' own Win32 imports have one disposition each, recorded in the ledger with the importing module. There is no blanket forwarding: a symbol without a registered disposition is `Rejected` and fails the load with the module and symbol named (`install_private_import_policy`). Every ADVAPI32 import outside the registered set is `Rejected`. The executable's own `_initterm` and `_initterm_e` imports are the one place where an import that names a runtime function is not bound to the private runtime: they are bound to the counting loops of the provider `pz_gate_g3_instrumentation`, which call the table entries in order and forward nothing (section 4, G3).
* **Handle provenance.** A handle value the runtime did not issue to this guest fails with `ERROR_INVALID_HANDLE` and a recorded refusal in every handle-taking function (`classify_guest_handle`). Thread-pool objects (work, timer, wait) are accepted only if they are members of the guest's own tables; a value that is not gets a recorded refusal and the native exception in the guest (`0xC000000D` for guest memory, a closed object or the wrong kind; `0xC0000005` otherwise).
* **Blocking acquisitions are cancellation points.** Critical sections, slim reader/writer locks, condition variables and `INIT_ONCE` are served so that a waiter can be abandoned when the guest process exits: an uncontended acquisition checks for exit; a contended waiter registers in a shard table keyed by the lock's address and sleeps in bounded, cancellable slices; condition variables are served by the runtime's own engine (`cv_sleep`, `cv_wake`). Thread-pool work, timer and wait callbacks run on persistent guest worker threads, at most 500; reaching the cap is a recorded refusal and the callback waits for a free worker.
* **Exit-owner phases.** The exiting thread's FLS-callback phase, its static-TLS detach callbacks and the private modules' `DLL_PROCESS_DETACH` each have an anchor of their own (`run_exit_owner_phase`). A lock wait, condition-variable wait or `INIT_ONCE` wait there that no remaining thread can complete abandons the phase: the end is fatal, the recorded exit status is unchanged and a debug-log line states why; where a native process would wait for ever (a condition variable or `INIT_ONCE` in that phase) the guest ends instead. An exit path taken inside such a phase ends the guest at once, as natively. An exit path (`ExitProcess`, `exit`, `_exit`, `quick_exit`) taken inside a static-TLS `DLL_THREAD_DETACH` callback, a `thread_local` destructor or a thread-detach notification ends the guest with `0xC0000409` (the loader's fast-fail, code 3), as natively (`loader_fast_fail_on_exit`).
* **Host time limit.** Section 9.3: once the host ends the guest every guest thread is cancelled, the thread that had claimed the exit included, and no FLS callback, TLS detach callback or module entry point is started afterwards.
* **The host's end never depends on the guest.** The host's own end of a guest (time limit, teardown) must not wait without bound on anything a guest thread can hold or keep busy (`ADR-062`, rules fixed during verification). **This rule is not met at `ee85f3f`:** findings `V3B-25` and `V3B-28` (the host's end blocked on a lock that a suspended or busy guest thread holds) are open (section 8 of the verification document).
* **Thread suspension.** A guest's `SuspendThread` of another guest thread leaves that thread suspended only where it holds nothing of the host's (`suspend_at_safepoint`): its instruction pointer is in guest code, or it is inside a system call that guest code made directly, or it is inside the blocking kernel call of one of the runtime's own marked waits (`blocking_mark.hpp`: a process-wide table of 4096 slots; the mark is set only around the one kernel call). Otherwise the thread is resumed and stopped again a moment later. Two fallbacks end the search so that the call returns, each counted and named once per thread in the debug log after all threads are resumed: (c) a thread seen in the same system-call context in 4 samples spanning at least 2 ms is taken to be blocked in an unmarked system call and stays suspended; (d) a thread still running host code after 1000 ms stays suspended. Every thread the guest suspended is resumed before the host ends the guest (`resume_guest_threads_at_exit`, called when the exit is signalled and before the host's time-limit path claims the exit). After the exit is signalled `SuspendThread` returns -1 with `ERROR_ACCESS_DENIED` and `ResumeThread` returns 0, as measured natively after `ExitProcess` began. `GetThreadContext` is served for the guest's own threads; `SetThreadContext`, `NtSuspendThread`/`ZwSuspendThread`, `NtResumeThread`, `NtSuspendProcess`, `TerminateThread`, `DebugActiveProcess` and `Wow64SuspendThread` are refused and recorded.
* **`CREATE_SUSPENDED`.** Supported with these deviations: `DLL_THREAD_ATTACH` is delivered at creation, not at resume; an OS-suspended thread that is never resumed still strands at exit; a thread that was never resumed never runs its entry.
* **Memory.** *Executable protections are refused:* `VirtualAlloc` and `VirtualProtect` with `PAGE_EXECUTE*` are a recorded refusal with `ERROR_ACCESS_DENIED` (no dynamic code); requests that are invalid natively keep their native error (87). *Image code is immutable:* making a page of an executable section writable (`PAGE_READWRITE`, `WRITECOPY`, `EXECUTE_READWRITE`, `EXECUTE_WRITECOPY`) is a recorded refusal with error 5 and `old` is not written; transitions that do not make a code page writable follow native behaviour (including restoring execute on pages of executable sections); data sections behave natively. *The guest's own reservations are real host reservations* and behave natively inside them (reserve, commit, decommit, release, `MEM_RESET`, requested addresses, `GUARD`, `NOACCESS`, `READONLY`); `VirtualQuery` of free address space answers `MEM_FREE`, host-owned memory is a recorded refusal, and the guest's own image and each runtime module report one `MEM_IMAGE` allocation. *Heap pages stay `PAGE_READWRITE`:* on guest heap memory only `PAGE_READWRITE` without modifiers is served (answered without a host call); every other protection, `MEM_RESET`, commit with `PAGE_READWRITE|PAGE_GUARD` and `VirtualFree` are refused with error 5. *Stack:* on a guest thread's stack only the thread's own part (pages wholly below the page of its innermost anchor's stack pointer) is served, and only `PAGE_READWRITE` or `PAGE_READWRITE|PAGE_GUARD` (`VirtualProtect`, and `VirtualAlloc` `MEM_COMMIT` for `_resetstkoflw`); another thread's stack, the host's part, other protections and `VirtualFree` are refused. `SetThreadStackGuarantee` is interposed. *Unwind data keeps read access:* `PAGE_NOACCESS` and `PAGE_GUARD` are refused on every image page that holds the exception directory, an `UNWIND_INFO`, chained info or the handler data after it (`scan_unwind_pages`). *Virtual-memory limit:* the reserved address space of a guest is limited to 115,967 allocation granules (7,600,013,312 bytes, the title-accessible budget of `ADR-033` rounded up to a granule); each reservation is charged from its granule-aligned base to its end rounded up to 64 KiB (`kGuestVirtualLimitHeld`, `granule_up`, `held_bytes`), the account returns to exactly zero when everything is released, and a request over the limit is a recorded refusal with `ERROR_NOT_ENOUGH_MEMORY`. The limit counts reserved, not committed, bytes; thread stacks (each bounded by `kMaxGuestStackReserve`, 1 GiB) and the guest heap (bounded by the host's commit limit) are outside it. Reservations are released at teardown, never for a quarantined guest.
* **Paths and devices.** Of the DOS devices only `NUL` is opened: `nul` in any case, with trailing periods and spaces and one trailing `:`, alone or after an existing in-package path, `\\.\nul` and `\\?\nul`; it yields the host NUL device in a guest-owned handle that is closed at teardown (`host_names_nul_device`). Every other device name, a device name with an extension, and `:` in a name other than the exact `::$DATA` suffix of the last component, are refused with a recorded diagnostic (`M11AbiE2.F15_DosDeviceNamesAreRefusedWithDiagnostics`, `M11X5.OtherDosDevicesStayRefused`). Path normalization follows the documented order (`resolve_guest_read_path`): `.` and `..` on the raw components first, one trailing period removed from a non-final component, invalid characters give 123 where the prefix directory exists, the final component loses trailing periods and spaces; a missing directory gives 3.
* **Fast-fail.** A fast-fail interrupt cannot be intercepted in-process. `IsProcessorFeaturePresent(PF_FASTFAIL_AVAILABLE)` answers 0 to guest modules (natively 1) so that the runtime takes its documented fallback; the guest then ends as `AbortOrTerminate` with `0xC0000409`, the original condition is recorded (`fastfail_condition`, `fastfail_via`) and the end is fatal (section 9.3). For the executable's own `/GS` failure path the whole native sequence (probe, `SetUnhandledExceptionFilter(NULL)`, `UnhandledExceptionFilter` with the exact record, from the same image on the same thread) is recognised (`exe_fastfail_fallback`). A hand-written copy of that sequence that expects to continue is ended with `0xC0000409` and a diagnostic where natively it continues: a recorded difference. A `__fastfail` instruction compiled into guest code ends the host (section 9.9).
* **`GetModuleHandle*`, `LoadLibrary*`, `GetProcAddress`.** Module identity is answered from the guest's module list (`ADR-062` item 4); `kernel32`, `kernelbase` and `ntdll` are answered with the host's module handles (`GuestRuntime::host_module`). A lookup that is not served fails as a missing module or function would, and the refusal record names module, caller and reason. The Win32 import surface of the closure is served by `install_private_import_policy`; the verifiers' export sweep found no export of KERNEL32, KERNELBASE, NTDLL, ADVAPI32 or the API-set handles reachable as a raw host function outside the registered `HostForwarded` names.
* **Refused at run time, with a record:** the Concurrency Runtime scheduler of `concrt140` (it needs `combase.dll`; a `concrt140` guest that needs the scheduler ends `0xC0000409` with the refusal recorded, and the host and a following guest are unaffected), loading further guest DLLs, vectored exception handlers (`AddVectoredExceptionHandler`, `RtlAddVectoredExceptionHandler`, `AddVectoredContinueHandler` do not resolve), user-mode APCs, fibers, `std::chrono::tzdb` (ICU) and the state-changing memory, function-table and second-heap functions outside the served set (41 do not resolve; `M11Verify3A` pins the list).
* **Lifecycle.** `DLL_PROCESS_ATTACH` of the private modules runs on the guest main thread before the executable's TLS callbacks and entry point; thread notifications run on guest threads; no module entry point runs after a fatal end, after the host time limit, or while the host is quarantined.
* **Residual limits (`ADR-062` Known Limits).** In-process containment holds for non-adversarial guests only. A fast-fail instruction compiled directly into guest code, and a guest write that overruns operating-system heap metadata or overwrites host memory, can end the host process. *Exception dispatch (ruled 2026-12-06, findings `V3A-18` and `V3A-19`):* in-process hosting does not contain a guest whose exception dispatch on its own thread cannot reach the host's anchor frame or recurses to stack exhaustion (faulting filters or handlers, a stack overflow during dispatch, a corrupt stack or unwind data); the host process ends with the guest. Three measured cases need no memory function (an `__except` filter that always faults, a stack overflow whose filter recurses, `RtlRestoreContext` onto a misaligned stack); a native process dies in all of them. A test group (`M11Verify3AInProcessHostingLimit`) pins the limit exactly. A guest thread that never reaches a cancellation point is stranded when the guest ends and the host is quarantined (section 9.2). Host graphics objects of a windowed guest that ends abnormally are reported (`GuestExitStatus::unreleased_host_objects`), not released. The remedy for all of these is hosting the guest in a separate operating-system process, a design decision for a later milestone.

### 9.9 Limits of gate evidence

* Gate evidence about the application is valid for non-adversarial guests. The in-process guest holds raw host D3D12 objects; an adversarial guest can silence the debug-layer info queue. The bridge detects the loss of its observation (`observation_lost`, sticky, reported as `G5_DEBUG_OBSERVATION_LOST` / `G6_DEBUG_OBSERVATION_LOST`), but this is not a claim of resistance to an adversarial guest.
* A fast-fail compiled into guest code, an overrun of operating-system heap metadata, and a guest whose exception dispatch cannot reach the host's anchor frame (section 9.8) can end the host process.
* Gate claims about external software may cite only external inputs (`ADR-059`); in-tree conformance guests are regression inputs.
