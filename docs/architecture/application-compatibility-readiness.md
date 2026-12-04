# Project Zero — External Application Compatibility Readiness Report (`ADR-048`)

> **Authority:** Milestone 9 (`v0.9.0`) — Objective Readiness Assessment per `ADR-007` and `ADR-048`.  
> **Companion Documents:** [compatibility-gaps.md](compatibility-gaps.md), [retail-readiness-blockers.md](retail-readiness-blockers.md), [milestone-9-external-compat-spec.md](milestone-9-external-compat-spec.md).

---

## 1. Executive Verdict

**Is Project Zero (`v0.9.0`) ready to run untailored clean-room Windows x86-64 / Direct3D 12 applications compiled independently of Project Zero's internal headers?**  
**YES — within its documented Win32/UCRT/XInput/SM 6.6/D3D12 compatibility subset**, verified end-to-end across all 8 stages of `ExternalAppCompatibilityHarness` (`external_untailored_app.exe` + `external_forwarder_api.dll` + `external_render_bridge.dll` + offline `dxc.exe`-compiled SM 6.6 `.dxil` shaders, `0` fallback PSOs, `0` D3D12 GBV/InfoQueue errors, `0` memory leaks).

**Is Project Zero (`v0.9.0`) ready to run unmodified retail Xbox Series X|S games?**  
**NO.** Retail Xbox games remain explicitly blocked by proprietary encrypted containers (`XVC`/`MSIXVC`), undocumented `kernelx.dll`/`xgameruntime.dll`/`d3d12_x.dll` ABI surfaces, console-proprietary RDNA2 shader/tile encodings, discrete-GPU Class 7 UMA coherency bounds, and Milestone 10 GPU features (`DXR`, Mesh/Amplification Shaders, VRS).

---

## 2. Four Readiness Questions (Milestone 9 Section 7 Audit)

### Q1. Which external applications can Project Zero load, link, and execute accurately today?
Project Zero (`v0.9.0`) accurately executes independently authored, unmanaged AMD64 PE32+ `.exe` + `.dll` applications that:
- Use standard PE32+ features including `DIR64` base relocations, `.pdata`/`UNWIND_INFO` SEH frames, dedicated `.tls` static TLS (`<= 8` concurrent modules, `<= 64 KiB`, `<= 64 B` alignment), explicit named/ordinal imports, **`/DELAYLOAD` delay-load imports** (eagerly bound in Phase 1 W^X staging), and **transitive forwarded exports** (up to depth `8` with cycle detection).
- Rely on the documented **`Win32ShimContext`** subset of `KERNEL32.dll`, `KERNELBASE.dll`, `ucrtbase.dll`, `VCRUNTIME140.dll`, and `XInput1_4.dll` (budgeted `HeapAlloc`/`VirtualAlloc`/`malloc`/`calloc`/`realloc`/`free`, `CreateEventW`/`SetEvent`/`ResetEvent`/`WaitForSingleObject`/`CloseHandle`, `SRWLOCK`, `CRITICAL_SECTION`, `TlsAlloc`/`TlsGetValue`/`TlsSetValue`/`TlsFree`, `QueryPerformanceCounter`/`Frequency`, `GetSystemTimeAsFileTime`, `XInputGetState`/`SetState`, and sandboxed `CreateFileW`/`ReadFile`/`WriteFile`/`GetFileSizeEx`/`SetFilePointerEx` over `assets\` and `saves\`).
- Ship **offline-compiled SM 6.0–6.6 `.dxil` shader binaries** (`vs_6_x`, `ps_6_x`, `cs_6_x`, including `-Qstrip_reflect` binaries) using `ResourceDescriptorHeap[]`, `SamplerDescriptorHeap[]`, `NonUniformResourceIndex`, Reversed-Z depth, front/back stencil, 8-RT MRT, independent blending, `BC1`–`BC7` + `RGBA16F` + typeless depth + 16-bit packed conversion, `64 KiB` 2D Morton-tiled textures, D3D12 `64 KiB` Reserved Tiled Resources (`UpdateTileMappings`), placed aliasing (`AliasingBarrier`), and `ExecuteIndirect`.
- Stream `48 kHz` `Mono`/`Stereo`/`5.1`/`7.1` PCM or `IMA-ADPCM` (`4:1`) audio with 3D spatial attenuation/panning and persist crash-safe saves through `SaveContainerService`.

### Q2. Which compatibility gaps were closed between Milestone 8 and Milestone 9?
| M8 Blocker | M9 Resolution | Verification Evidence |
| :--- | :--- | :--- |
| Only clean-room `PZSH` IR shaders supported | **`ExternalDxilIngestor`** (`IDxcValidator` + `PSV0`/`ISG1`/`OSG1`/`RDEF` reflection, even `-Qstrip_reflect`) | `pz_m9_tests: M9DxilBindlessTiledDiffTest.*` |
| No SM 6.6 bindless heap indexing | `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` (`0x400`), `SAMPLER_HEAP_DIRECTLY_INDEXED` (`0x800`), `resolve_gpu_heap_index()` | `pz_m9_tests: M9DxilBindlessTiledDiffTest.*` |
| Linear textures only; no hardware sparse tiles | **`TiledTextureManager`**: `64 KiB` 2D Morton detiling (`RGBA8`/`RGBA16F`/`BC1`/`BC7`), 16-bit packed conversion, native `CreateReservedResource` + `UpdateTileMappings` | `pz_m9_tests: M9DxilBindlessTiledDiffTest.*` |
| Delay-load imports & forwarded exports rejected | Eager W^X `IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT` binding + transitive forwarded exports (depth `<= 8`, cycle rejection) | `pz_m9_tests: M9PeDelayForwardWin32Test.*` |
| Guest apps required custom `pz_guest_imports` headers | **`Win32ShimContext`** (`KERNEL32`/`KERNELBASE`/`ucrtbase`/`VCRUNTIME140`/`XInput1_4`) routed strictly into budgeted/sandboxed Project Zero subsystems | `pz_m9_tests: M9PeDelayForwardWin32Test.*` |
| Stereo PCM audio only | **`AudioService` M9**: `5.1`/`7.1` ITU-R BS.775 downmixing, clean-room `IMA-ADPCM` codec, 3D spatial attenuation/panning (rejecting `XMA2`) | `pz_m9_tests: M9SpatialAdpcmAudioTest.*` |
| Partial-budget (`5–9.5 GiB`) memory tests without DXGI delta disclosure | Full-budget Series S (`~7.0 GiB` / `98.8%`) & Series X (`~12.2 GiB` / `97%`) active CPU+GPU compute sweeps + **`ResidencyOverheadBreakdown`** | `pz_m9_benchmarks` & `milestone-9-external-app-endurance.json` |

### Q3. Which concrete gaps remain for Milestone 10 and beyond?
1. **Milestone 10 Scope (Planned Next):**
   - Production **Hardware Raytracing (`DXR` BLAS/TLAS/`DispatchRays`/inline `RayQuery`, `ADR-027`)**,
   - **Mesh & Amplification Shaders (`AS`/`MS`)**,
   - **Variable Rate Shading (`VRS`)** and **Sampler Feedback**,
   - Windows SDK upgrade for **D3D12 Enhanced Barriers (`ID3D12GraphicsCommandList7`)**,
   - Expanded shader model / compute-based `DirectStorage` `GDeflate` streaming research.
2. **Out-of-Scope / Hardware- or Clean-Room-Bounded Blockers:**
   - **Encrypted retail console containers (`XVC`/`MSIXVC`) & DRM:** Strictly out of clean-room scope (`ADR-007`).
   - **Proprietary console system DLLs (`kernelx.dll`, `xgameruntime.dll`, `d3d12_x.dll`):** Unimplemented; any missing import fails closed with `CompatibilityDiagnostics::UnresolvedImportSymbol`.
   - **Undocumented console macro-tiled texture layouts (`ConsoleTiledUnsupported`), planar video (`NV12`/`P010`), and proprietary `XMA2` audio:** Deterministically rejected with diagnostics.
   - **Unsynchronized concurrent CPU+GPU aliased VRAM (`ADR-012` Class 7):** Hardware-bounded on discrete PCIe GPUs (`ADR-024`).
   - **Full Win32 GUI/Windowing (`USER32`/`GDI32`), Winsock networking, C++ EH across host/guest boundaries, and `> 8` concurrent static-TLS modules:** Bounded/deferred.

### Q4. How does Project Zero guarantee honesty and fail-closed diagnostics when an unsupported feature is encountered?
- **Zero Silent Stubs (`ADR-007`):** Unregistered imports, unsupported shader stages (`Geometry`/`Hull`/`Domain`/`Mesh`/`Amplification`/`Library`), invalid DXIL containers, `XMA2` audio, `ConsoleTiledUnsupported` layouts, W+X `VirtualAlloc` requests, and host filesystem escape attempts all fail deterministically with explicit `ErrorCategory` codes AND structured records in `CompatibilityDiagnostics` (Lock Level `5.80`, 7 categories, JSON export).
- **Zero Fallback Correctness Cheating (`ADR-038`):** All differential validation passes and Stages `5`–`8` of `ExternalAppCompatibilityHarness` enforce `PipelineFallbackPolicy::StrictExactOnly` (`fallback_substitutions == 0`).
- **Explicit Memory Honesty (`ADR-041`, `ADR-047`):** All 5 memory categories (`Reserved`, `Committed`, `Resident`, `Mapped`, `ActivelyAccessed` with non-zero CPU+GPU checksums) and `ResidencyOverheadBreakdown` (`logical_resident_placed_heap_bytes` vs `actual_dxgi_local_usage_bytes` + `driver_and_metadata_overhead_bytes`) are reported distinctly.
