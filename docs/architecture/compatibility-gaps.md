# Project Zero — Runtime Compatibility Matrix & Gap Audit (`ADR-036`–`ADR-042`)

> **Authority:** Milestone 8 (`v0.8.0`) — Mirrors `pz::core::query_compatibility_matrix()` (`include/pz/core/compatibility_matrix.hpp`, `src/core/compatibility_matrix.cpp`) 1:1 (43 entries across all 7 domains).  
> **Scope Notice (`ADR-007`):** Project Zero is a clean-room Windows x86-64 compatibility runtime validated on independently authored clean-room workloads and multi-module `.exe` + `.dll` guest applications. Every unsupported or deferred feature fails deterministically with a documented `pz::core::ErrorCategory` and `CompatibilityDiagnostics` record — zero silent no-op stubs. See [retail-readiness-blockers.md](retail-readiness-blockers.md) for the explicit list of remaining blockers separating M8 from future authorized retail application testing.

---

## 1. CPU Execution & Win64 ABI (`CpuExecutionAndAbi`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `exec.win64_native_abi` | Native x86-64 Win64 ABI (`DirectIdentity`, `XMM6–15`, `MXCSR`, stack align) | `Supported` | `None` | Direct native x86-64 execution with ABI verifier trampoline and 16-byte stack alignment. | `pz_exec_tests: Win64AbiTest.*` |
| `exec.seh_unwind_pdata` | PE32+ `.pdata` / `UNWIND_INFO` & SEH Fault Containment | `Supported` | `None` | `RtlAddFunctionTable` registration with bounded `UNWIND_INFO` validation and SEH guard. | `pz_exec_tests: UnwindAndSehTest.*` |
| `exec.illegal_or_priv_cpu_instruction` | Illegal or Privileged x86-64 Instructions (`UD2` / Ring-0 Opcodes) | `DeterministicallyRejected` | `UnsupportedFeature` | Caught by SEH guard (`0xC000001D` / `0xC0000096`); records faulting RVA + up to 16 instruction bytes into `CompatibilityDiagnostics` (`ADR-039`). | `pz_m8_tests: M8ExeImportsSaveDiagTest.*` |
| `exec.static_tls_well_formed` | PE32+ Static TLS (`__declspec(thread)` + `PIMAGE_TLS_CALLBACK`) | `SupportedWithConstraints` | `UnsupportedFeature` | OS-sanctioned 8-slot host donor bank (`<= 64 KiB`, `<= 64 B` alignment, dedicated non-exec `.tls` section). Zero `gs:[58h]`/`TEB` writes or `.text` patching (`ADR-032`). | `pz_m7_tests: M7StaticTlsAndCompatTest.*` |
| `exec.static_tls_malformed_or_merged` | Malformed / Mid-Section Merged `.tls` or Oversized (`> 64 KiB`) Static TLS | `DeterministicallyRejected` | `UnsupportedFeature` | Deterministically rejected to prevent `SECREL` out-of-bounds corruption (`ADR-032`). | `pz_kernel_tests: ThreadAndTlsTest.StaticTlsPayloadDeterministicallyRejected` |

---

## 2. PE32+ Module Loader (`PeModuleLoader`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `pe.exe_and_multi_module_dll_linking` | PE32+ `.exe` Entry-Point Execution & Cross-Module Guest `.dll` Linking | `Supported` | `InvalidState` | Supports PE32+ `.exe` (`!is_dll`) and `.dll` images, `export_module_symbols_to_registry`, and dependency ref-counting blocking premature provider unload (`ADR-039`). | `pz_m8_tests: M8ExeImportsSaveDiagTest.*` |
| `pe.wx_sections` | Writable + Executable (`W+X`) PE Sections | `DeterministicallyRejected` | `UnsupportedFeature` | Strict `W^X` enforcement (`ADR-014`). | `pz_exec_tests: PeParserTest.UnsupportedFeatureMatrixDetection` |
| `pe.clr_managed` | CLR / `.NET` Managed PE Images | `DeterministicallyRejected` | `UnsupportedFeature` | Only native unmanaged AMD64 PE32+ modules are supported. | `pz_exec_tests: PeParserTest.UnsupportedFeatureMatrixDetection` |
| `pe.delay_imports` | PE Delay-Load Import Directory | `DeterministicallyRejected` | `UnsupportedFeature` | All imports must be eagerly bound through deny-by-default `HostImportRegistry`. | `pz_exec_tests: PeParserTest.UnsupportedFeatureMatrixDetection` |
| `pe.ordinal_imports` | PE Ordinal-Based Imports (Opt-In Validated Ordinals) | `SupportedWithConstraints` | `UnsupportedFeature` | Rejected by default; permitted when `ModuleLoadOptions::allow_ordinal_imports=true` and explicitly registered via `HostImportRegistry::register_ordinal` (`ADR-039`). Unregistered ordinals emit `UnresolvedImportSymbol`. | `pz_m8_tests: M8ExeImportsSaveDiagTest.*` |
| `pe.forwarded_exports` | PE Forwarded Exports | `DeterministicallyRejected` | `UnsupportedFeature` | Export targets must resolve directly inside the loaded module image. | `pz_exec_tests: PeParserTest.UnsupportedFeatureMatrixDetection` |
| `pe.relocations_dir64` | PE32+ `DIR64` Base Relocations | `Supported` | `None` | Supports `ABSOLUTE` and `DIR64`; rejects `RELOCS_STRIPPED` when relocated. | `pz_exec_tests: ModuleLoaderTest.*` |

---

## 3. Memory & CPU/GPU Coherency (`MemoryAndCoherency`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `mem.guest_va_and_aliasing` | Guest VA Placeholders & Multi-View `MapViewOfFile3` Aliasing | `Supported` | `None` | `DirectIdentity` and `ApertureRebased` modes with `VirtualAlloc2` placeholders and section aliasing. | `pz_memory_tests: GuestVaAndAliasTest.*` |
| `mem.console_pressure_profiles` | Series S (`7.6 GB`) & Series X (`13.5 GB`) Multi-GB Profiles & 5-Category Telemetry | `Supported` | `OutOfMemory` | Explicit decimal `GB` (`10^9`) vs. binary `GiB` (`2^30`) enforcement + `Reserved/Committed/Resident/Mapped/ActivelyAccessed` + fragmentation telemetry (`ADR-011`, `ADR-033`, `ADR-041`). | `pz_m8_tests: M8MultiGbMemoryAndAppGateTest.*` |
| `mem.coherency_6_verified_classes` | `ADR-012` Verified 6-Class CPU/GPU Coherency Engine | `Supported` | `None` | `ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff` (`<= 64 KiB` AVX2), `ScopedEpochPageTrap` (VEH), `DirectGpuUploadHeap` (capability-gated). | `pz_graphics_tests: CoherencyTest.*` |
| `mem.coherency_class7_unsync_aliased` | Unsynchronized Concurrent CPU+GPU Aliased VRAM (`ADR-012` Class 7) | `DeterministicallyRejected` | `UnsupportedFeature` | Hardware-bounded on discrete PCIe GPUs: `ID3D12Heap` cannot back Win32 `CreateFileMapping2` CPU views (`ADR-024`). | `pz_graphics_tests: CoherencyTest.WorkloadH_SixVerifiedClassesAndClass7Rejection` |

---

## 4. Kernel, Threading & Storage I/O (`KernelAndThreading`, `StorageAndIo`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `kernel.handle_table_nonwrapping` | 32-Shard 40-Bit Generation Non-Wrapping `GuestHandleTable` | `Supported` | `OutOfMemory` | Permanent slot retirement at generation cap; zero wraparound (`ADR-018`). | `pz_kernel_tests: HandleTableTest.*` |
| `kernel.sync_and_wait_all` | Kernel Event/Mutex/Semaphore, Atomic Non-Destructive `wait_all`, `WaitOnAddress` | `Supported` | `None` | Ascending `object_id` lock order, auto-reset signal preservation, cooperative cancellation. | `pz_kernel_tests: SyncPrimitivesTest.*` |
| `kernel.guest_threads_1to1` | 1:1 OS-Backed Guest Threads with Cooperative Cancellation & `StrandedOnShutdown` | `SupportedWithConstraints` | `InvalidState` | Never calls `TerminateThread`; non-cooperative threads strand safely with pinned `ModuleExecutionLease` (`ADR-020`). | `pz_kernel_tests: KernelRuntimeTest.NonCooperativeThreadStrandedOnShutdownInChildProcess` |
| `kernel.mn_user_fibers` | M:N User-Mode Cooperative Fiber Scheduler | `DeferredToFutureMilestone` | `UnsupportedFeature` | Not implemented; 1:1 OS threads preserve native SEH/TLS compatibility. | `pz_m7_tests: M7StaticTlsAndCompatTest.CompatibilityMatrixCoversAllSevenDomainsAndRejections` |
| `io.sandboxed_readonly_iocp` | Sandboxed Read-Only Filesystem & Win32 IOCP Async I/O | `Supported` | `PermissionDenied` | Post-open `GetFinalPathNameByHandleW` containment; 5-state IOCP request ownership. | `pz_kernel_tests: AsyncIoTest.*` |
| `io.guest_fs_escape_or_write` | Guest Path Traversal, UNC/Absolute Escape, or Unsandboxed Writes | `DeterministicallyRejected` | `PermissionDenied` | Strictly blocked by `SandboxedFileSystem` and `SaveContainerService` canonical containment. | `pz_kernel_tests: FilesystemTest.RejectsTraversalAbsoluteUncAndDirectory` |
| `io.transactional_save_containers` | Sandboxed Quota-Enforced Transactional `SaveContainerService` | `Supported` | `PermissionDenied` | Isolated canonical `save_root`, `PZSV` `FNV-1a64` CRC envelope, `FlushFileBuffers` + `MoveFileExW` atomic replace, corruption detection (`ADR-040`). | `pz_m8_tests: M8ExeImportsSaveDiagTest.*` |

---

## 5. Direct3D 12 Graphics (`GraphicsD3d12`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `gfx.pzsh_shader_ir_and_dxil` | Clean-Room `PZSH` Shader IR (VS/PS/CS) -> Live In-Process Signed SM 6.0 DXIL | `Supported` | `UnsupportedFeature` | Structural IR verification, reflection, `PipelineReconstructor`, dynamic `dxil.dll` + `dxcompiler.dll` `IDxcCompiler3` (`-WX -Ges -O3`), 128-bit IR cache (`ADR-037`). | `pz_m8_tests: M8ShaderIrAndPipelineTest.*` |
| `gfx.unsupported_shader_stages_or_opcodes` | Geometry/Hull/Domain/Mesh/Amplification/Raytracing Shader IR & Unsupported Opcodes (`>= 0xFF00`) | `DeterministicallyRejected` | `UnsupportedFeature` | Deterministically rejected during IR validation and logged to `CompatibilityDiagnostics::UnsupportedShaderConstruct` (`ADR-037`). | `pz_m8_tests: M8ShaderIrAndPipelineTest.*` |
| `gfx.formats_bc1_bc7_typeless_swizzle` | Color/HDR/`BC1`–`BC7` Formats, Typeless Depth SRVs & 4-Channel Shader Swizzles | `Supported` | `UnsupportedFeature` | Enforces `4x4` block alignment & 256-byte row pitch, `R32_TYPELESS`/`R24G8_TYPELESS` DSV+SRV aliasing, `D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING` (`ADR-038`). | `pz_m8_tests: M8FormatsRenderAndDiffTest.*` |
| `gfx.planar_video_or_console_tiled_formats` | Planar Video (`NV12`/`P010`), ASTC/ETC & Undocumented Console Tiled/Macro-Tiled Textures | `DeterministicallyRejected` | `UnsupportedFeature` | Deterministically rejected with `UnsupportedResourceFormatOrLayout` diagnostic (`ADR-038`). | `pz_m8_tests: M8FormatsRenderAndDiffTest.*` |
| `gfx.multipass_render_state_and_diff_validator` | Reversed-Z Depth, Front/Back Stencil, MRT, Independent Blend & Differential D3D12 Validation | `Supported` | `UnsupportedFeature` | `StrictExactOnly` PSO policy (`0` fallbacks for correctness), `GuestCommandOpcode` `17..24`, pixel-level differential parity `<= 1 ULP` vs native D3D12 (`ADR-038`). | `pz_m8_tests: M8FormatsRenderAndDiffTest.*` |
| `gfx.d3d12_multi_queue_sync` | D3D12 Direct + Async Compute + Copy Queues & Parallel Command Batching | `Supported` | `None` | GPU-side cross-queue waits, `UINT64_MAX` device-loss guard, batch `ExecuteCommandLists` (`ADR-034`). | `pz_m7_tests: ScaleComputePsoTest.*` |
| `gfx.gpu_residency_lru` | Multi-Heap Placed Allocator & Fence-Safe LRU `GpuResidencyManager` | `Supported` | `OutOfMemory` | Priority-aware `Evict`/`MakeResident` paging; never evicts in-flight or `CriticalPinned` heaps; `transition_cv` concurrency safety (`ADR-033`). | `pz_m7_tests: ResidencyAndBudgetTest.*` |
| `gfx.pipeline_cache_async` | 128-Bit `PipelineCache`, `ID3D12PipelineLibrary1`, `StrictExactOnly` & Async Graphics/Compute PSOs | `Supported` | `ConfigError` | Strict vendor/device/driver/FNV-1a64 envelope validation + `StrictExactOnly` correctness policy vs `DiagnosticLoadingFallback` (`ADR-028`, `ADR-035`, `ADR-038`). | `pz_m8_tests: M8ShaderIrAndPipelineTest.*` |
| `gfx.execute_indirect` | Validated `ExecuteIndirect` (`Draw`, `DrawIndexed`, `Dispatch`, Root Constants/Views) | `Supported` | `InvalidArgument` | Validates stride, 4-byte alignment, ordering, root-sig match, bounds/non-overlap, `UAV -> INDIRECT_ARGUMENT`. | `pz_m6_tests: M6ExecuteIndirectTest.*` |
| `gfx.asset_streamer_10state` | 10-State Bounded Async `AssetStreamer` with Fallback SRV | `Supported` | `None` | Never exposes SRV before `Copy -> Direct` visibility completes (`ADR-029`). | `pz_m6_tests: M6AssetStreamerTest.*` |
| `gfx.dxgi_flip_swapchain_pacer` | Windowed Flip-Model DXGI Swapchain & Waitable `FramePacer` | `Supported` | `None` | Flip-discard, capability-gated tearing, waitable latency object, zero busy-spin (`ADR-030`). | `pz_m6_tests: M6SwapchainAndPacerTest.*` |
| `gfx.dxr_raytracing` | Hardware Raytracing (DXR `BLAS`/`TLAS`/`DispatchRays`) | `DeferredToFutureMilestone` | `UnsupportedFeature` | Explicitly deferred to **Milestone 10** (`ADR-027`); enum seams return `UnsupportedFeature`. | `pz_m6_tests: M6PipelineAndCommandStreamTest.RejectsDxrSeamDeterministically` |
| `gfx.mesh_amplification_shaders` | Mesh & Amplification Shader Pipelines (`AS`/`MS`) | `DeferredToFutureMilestone` | `UnsupportedFeature` | Deferred to Milestone 10; VS/PS/CS + `ExecuteIndirect` active. | `pz_m8_tests: M8ShaderIrAndPipelineTest.*` |
| `gfx.enhanced_barriers` | D3D12 Enhanced Barriers (`ID3D12GraphicsCommandList7`) | `DeferredToFutureMilestone` | `UnsupportedFeature` | Bounded by Windows SDK `10.0.22621.0` headers; legacy D3D12 barriers are the verified baseline. | `pz_m6_tests: M6SubresourceStateTest.*` |

---

## 6. System Services & Application Gates (`SystemServices`)

| Feature ID | Feature | Support Level | Rejection `ErrorCategory` | Notes / Constraints | Verified By |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `services.input_gamepad` | 4-Port `InputService` (`SyntheticScripted` & Dynamic `XInput1_4`) | `Supported` | `None` | Radial deadzone normalization, vibration state, zero hot-path allocations (`ADR-036`). | `pz_m7_tests: ServicesAndPacingTest.*` |
| `services.audio_48khz_mixer` | `48 kHz` Stereo 32-Voice `AudioService` (`NullDeterministic` & Optional WASAPI Shared) | `Supported` | `None` | Bounded lock-ordered ring mixer, `[-1, +1]` clamp, clean headless fallback (`ADR-036`). | `pz_m7_tests: ServicesAndPacingTest.*` |
| `services.system_info` | Deterministic `SystemInfoService` (Console Profile, QPC Clock, User UID, Locale) | `Supported` | `None` | Provides deterministic virtual console environment queries without leaking host OS state (`ADR-040`). | `pz_m8_tests: M8ExeImportsSaveDiagTest.*` |
| `services.compatibility_diagnostics` | Unified 7-Category `CompatibilityDiagnostics` Ring & JSON Export | `Supported` | `None` | Lock Level `5.80` leaf sink capturing CPU, shader, import, PE, format, command, and fallback diagnostics (`ADR-039`). | `pz_m8_tests: M8ExeImportsSaveDiagTest.*` |
| `services.guest_app_6stage_gate` | 6-Stage Progressive `GuestApplicationHarness` Integration Gate | `Supported` | `InvalidState` | Validates clean-room multi-module `.exe` + `.dll` guest apps through `Load -> Entry -> Services -> Graphics/IR -> First Frame (0 Fallbacks) -> Interactive Loop` (`ADR-042`). | `pz_m8_tests: M8MultiGbMemoryAndAppGateTest.*` |
| `services.retail_console_containers_and_abi` | Retail Console Packaging (`XVC`/`MSIXVC`) & Proprietary Console System DLL ABIs | `DeferredToFutureMilestone` | `UnsupportedFeature` | Out of scope for clean-room M8; all remaining blockers explicitly documented in [retail-readiness-blockers.md](retail-readiness-blockers.md) (`ADR-007`, `ADR-042`). | `pz_m7_tests: M7StaticTlsAndCompatTest.CompatibilityMatrixCoversAllSevenDomainsAndRejections` |
