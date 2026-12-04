# Project Zero — Milestone 9 Binding Architectural Specification
## External Precompiled DXIL & SM 6.6+ Bindless Semantics, Tiled Textures, Delay-Load/Forwarded PE & Win32 ABI Shims, Spatial/ADPCM Audio, Full-Budget Active Memory & 8-Stage External Application Gate

> **Baseline Anchor:** Locked Milestone 8 (`v0.8.0-translation-compat`, commit `267d7ff937a7286f75c5d6aa8d3f868bedeb2ad7`)  
> **Prior Verified Baselines:** `v0.1.0-foundation-zero` (`be44ce1`) through `v0.7.0-scale-compatibility` (`64c2e72`)  
> **Primary Inputs:** [retail-readiness-blockers.md](retail-readiness-blockers.md), [compatibility-gaps.md](compatibility-gaps.md), [development-roadmap.md](development-roadmap.md)  
> **Governing ADRs:** `ADR-001`–`ADR-042` (preserved) + **`ADR-043`–`ADR-048`** (established in this specification)  
> **Scope & Honesty Notice (`ADR-007`):** Project Zero is a clean-room Windows x86-64 compatibility runtime. Milestone 9 closes documented compatibility gaps using **publicly documented Microsoft PE/COFF, Win32/UCRT, DXBC/DXIL, Shader Model 6.6+, D3D12 Tiled Resources / Morton swizzle, and IMA-ADPCM / ITU-R BS.775 specifications**, validated against an independently authored external C application compiled **without** Project Zero headers (`external_untailored_app.exe`) and standalone `dxc.exe`-compiled `.dxil` binaries. **Production DXR, Mesh Shaders, and VRS remain deferred to Milestone 10 (`ADR-027`). `ADR-012`/`ADR-024` Class 7 coherency remains deterministically rejected. Encrypted retail containers (`XVC`/`MSIXVC`) and access-control circumvention are strictly out of scope.**

---

## 1. Architectural Objectives & Gap Closure Mapping

Directly addressing the blockers documented in [retail-readiness-blockers.md](retail-readiness-blockers.md) and [compatibility-gaps.md](compatibility-gaps.md), Milestone 9 delivers:

1. **External Precompiled DXIL Ingestion & SM 6.6+ Bindless Resource Semantics (`ADR-043`):**
   - Ingest, structurally validate (`IDxcValidator`), and reflect (`PSV0` / `ISG1` / `OSG1` / `IDxcContainerReflection` / `ID3D12ShaderReflection`) **external precompiled DXIL binaries** (`vs_6_0`..`vs_6_6`, `ps_6_0`..`ps_6_6`, `cs_6_0`..`cs_6_6`, even when compiled with `-Qstrip_reflect`).
   - Support **Shader Model 6.6+ direct descriptor heap indexing** (`ResourceDescriptorHeap[idx]`, `SamplerDescriptorHeap[idx]` via `D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` `0x400` and `SAMPLER_HEAP_DIRECTLY_INDEXED` `0x800`) and dynamic descriptor table indexing (`NonUniformResourceIndex`), with generation/bounds-checked heap slot indices in `DescriptorSystem`.
2. **Documented Tiled Texture Layouts, Hardware Sparse `64 KiB` Tiles & Format Conversion (`ADR-044`):**
   - Support documented `64 KiB` **2D Morton (Z-order) tiled textures** (`RGBA8`, `BC1`, `BC7`) with deterministic detiling to linear D3D12 upload footprints, documented packed format conversion (`B5G6R5_UNORM`, `B5G5R5A1_UNORM`, `R8G8B8A8` swaps), AND capability-probed native **D3D12 Reserved (`64 KiB` Tiled) Resources** (`CreateReservedResource` + `UpdateTileMappings` + `CopyTiles`), while continuing to reject undocumented console-proprietary macro-tile modes deterministically.
3. **Delay-Loaded PE Imports, Forwarded Exports, Multi-Module DAG Lifecycle & Win32/UCRT Shim ABI (`ADR-045`):**
   - Support `IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT` (eagerly validated and bound during Phase 1 W^X staging) and transitive **Forwarded Exports** (`"DLL.Symbol"` and `"DLL.#Ordinal"` with cycle detection, max depth `8`), plus multi-DLL topological DAG load/unload enforcement and expanded `StaticTlsSlotBank` (`16` slots).
   - Introduce **`Win32ShimRegistry`** (`KERNEL32.dll`, `KERNELBASE.dll`, `ucrtbase.dll`, `VCRUNTIME140.dll`, `XInput1_4.dll`) routing guest Win32 heap, virtual memory, SRWLock/CriticalSection/Event/Wait, TLS, QPC clock, and sandboxed `CreateFileW`/`ReadFile`/`WriteFile` calls strictly into Project Zero's budgeted/sandboxed `pz_memory`, `pz_kernel`, and `pz_services` subsystems — never escaping to raw host paths or untracked host heaps.
4. **Multichannel (`5.1` / `7.1`), Compressed (`IMA-ADPCM`) & 3D Spatial Audio (`ADR-046`):**
   - Extend `AudioService` with `Mono`, `Stereo`, `Surround5_1` (`6ch`), and `Surround7_1` (`8ch`) voice submission, ITU-R BS.775 downmixing, publicly documented **IMA-ADPCM (`4:1`)** block decoding, and 3D `SpatialAudioEmitter`/`SpatialAudioListener` distance attenuation + multi-speaker panning.
5. **Full-Budget Active Working-Set Memory Validation & DXGI Overhead Accounting (`ADR-047`):**
   - Expand M8's memory validation to approach **full Series S (`~7.00 GiB` / `7.52 GB` = `98.9%` of `7.6 GB` cap)** and **Series X (`~12.00–12.25 GiB` / `12.88–13.15 GB` = `95.4%–97.4%` of `13.5 GB` cap)** budgets on the `31.19 GiB` RAM / `15.42 GiB` VRAM host, sweeping **multi-gigabyte `ActivelyAccessed` working sets (`~7.0 GiB` Series S / `>= 9.0 GiB` Series X)** across both CPU and GPU compute dispatches, and separately reporting **`logical_resident_heap_bytes` vs. `actual_dxgi_local_usage_bytes` + `driver_and_fixed_overhead_delta_bytes`**.
6. **8-Stage External Application Compatibility Gate & Readiness Report (`ADR-048`):**
   - Validate an untailored external C application (`external_untailored_app.exe` + `external_render_bridge.dll` + `external_forwarder_api.dll` + standalone `.dxil` files, **compiled with zero `pz_*` headers**) across all **8 progressive compatibility stages**, and publish [application-compatibility-readiness.md](application-compatibility-readiness.md).

---

## 2. Extended Global Lock Hierarchy (`ADR-010` / `ADR-037` Update)

All M1–M8 lock levels (`0.30`–`5.80`) remain unchanged, with two leaf-safe additions:
- **Level `0.46` (`ShaderTranslator` & `ExternalDxilIngestor` Cache):** `ContentionSharedMutex` protecting 128-bit DXIL validation/reflection cache; **never** held during `IDxcValidator::Validate` or `IDxcCompiler3::Compile`.
- **Level `1.80` (`Win32ShimContext` Guest Heap / Handle Bridge):** Sits cleanly below `1.50 ModuleLoader` and above `2.00 GuestVaManager` / `3.00 PhysicalMemoryManager` / `5.60 Services` / `5.80 CompatibilityDiagnostics` (acquires `0.90 GuestHandleTable` only on top-level guest Win32 handle calls when `1.50` is NOT held!).

---

## 3. External Precompiled DXIL Ingestion & SM 6.6+ Bindless Semantics (`ADR-043`)

### 3.1 `ExternalDxilIngestor` (`include/pz/graphics/dxil_ingestion.hpp`)
1. **Container & `IDxcValidator` Verification:**
   - Parses documented `DXBC` container headers (`magic = "DXBC"`, 16-byte digest, version, total size, chunk count, chunk offsets) with checked bounds.
   - Invokes in-process Windows SDK `dxil.dll` **`IDxcValidator::Validate(..., DxcValidatorFlags_InPlaceEdit / Default)`** (`DxcCreateInstance` on `dxil.dll` / `dxcompiler.dll`) to verify LLVM 3.7 bitcode and SM invariants before any blob reaches D3D12! Corrupted or unsigned/invalid containers fail deterministically (`ErrorCategory::InvalidArgument` + `CompatibilityDiagnostics`).
2. **Reflection Extraction (`IDxcContainerReflection` + `PSV0`/`ISG1`/`OSG1` Chunk Parser):**
   - Extracts `DxilShaderMetadata`:
     - `GuestShaderStage` + `shader_model_major` / `shader_model_minor` (from `DXIL` program header `Version` word: type bits `[31:16]`: `0=Pixel`, `1=Vertex`, `2=Geometry`, `3=Hull`, `4=Domain`, `5=Compute`, `7=Library`, `13=Mesh`, `14=Amplification`).
     - **Deterministic Stage & SM Gate:** Accepts `Vertex`, `Pixel`, `Compute` with SM `6.0` through `6.7` (`<= adapter.max_shader_model`). Deterministically rejects `Geometry`, `Hull`, `Domain`, `Library` (`DXR`), `Mesh`, and `Amplification` with `ErrorCategory::UnsupportedFeature` + actionable `CompatibilityDiagnosticRecord` (`UnsupportedShaderConstruct`, naming exact stage & SM!).
     - Parses `PSV0` (`PSVRuntimeInfo0`/`PSVRuntimeInfo1`/`PSVRuntimeInfo2`) + `RDEF` (`ID3D12ShaderReflection` when present, falling back to `PSV0` resource bind entries + `ISG1`/`OSG1` signature chunks when `-Qstrip_reflect` was used!) to detect:
       - `uses_resource_descriptor_heap` (SM 6.6+ `ResourceDescriptorHeap[]`),
       - `uses_sampler_descriptor_heap` (SM 6.6+ `SamplerDescriptorHeap[]`),
       - `uses_wave_intrinsics`, `uses_native_16bit`, compute `[numthreads(X,Y,Z)]`, bound `CBV`/`SRV`/`UAV`/`Sampler` register ranges (including unbounded bindless arrays `bind_count == 0` / `UINT32_MAX`), VS input semantics, and PS `SV_Target` mask.
3. **SM 6.6+ Bindless Root Signature & Descriptor Semantics:**
   - Extend `RootSignatureDesc` (`include/pz/graphics/pipeline_cache.hpp`):
     - `bool cbv_srv_uav_heap_directly_indexed{false};` (`D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED = 0x400`)
     - `bool sampler_heap_directly_indexed{false};` (`D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED = 0x800`)
     - `bool unbounded_descriptor_table` / `D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE` support on `RootParamDesc` for dynamic descriptor table indexing (`Texture2D g_tex[]`).
     - Include both new flags in `PipelineCache` root-signature layout hashing!
   - Extend `DescriptorSystem` (`include/pz/graphics/descriptors.hpp`):
     - `core::Result<std::uint32_t> resolve_gpu_heap_index(DescriptorHeapKind kind, const GpuDescriptorTableHandle& handle, std::uint32_t slot_offset = 0) const noexcept;`
     - Validates `handle.is_valid()`, `slot_offset < handle.count`, and active generation before returning `handle.base_index + slot_offset` for passing via 32-bit root constants into SM 6.6 `ResourceDescriptorHeap[index]` / `SamplerDescriptorHeap[index]` shaders!

---

## 4. Documented Tiled Textures, Sparse `64 KiB` Tiles & Format Conversion (`ADR-044`)

### 4.1 `TiledTextureManager` (`include/pz/graphics/tiled_textures.hpp`)
1. **Documented `64 KiB` Morton (Z-Order) Software Detiling & Format Conversion:**
   - Add `GuestTextureLayout::Standard64KB_MortonTiled` to `format_compatibility.hpp` (keeping `GuestTextureLayout::ConsoleTiledUnsupported` deterministically rejected!).
   - Implement exact 2D Morton (`part1by1` bit-interleaving) `8×8` micro-tile within `64 KiB` standard tile encoder/decoder (`encode_linear_to_morton_64kb`, `detile_morton_64kb_to_d3d12_linear`) supporting `RGBA8_UNORM`/`SRGB` (`128×128` texels/tile), `RGBA16_FLOAT` (`128×64` texels/tile), `BC1_UNORM` (`512×256` texels = `128×64` blocks/tile), and `BC7_UNORM` (`256×256` texels = `64×64` blocks/tile).
   - Implement deterministic packed-format conversion (`convert_packed_format_to_rgba8`: `B5G6R5_UNORM`, `B5G5R5A1_UNORM`, `B4G4R4A4_UNORM` -> `RGBA8_UNORM`) when guest textures request legacy 16-bit packed formats without native RTV/UAV support.
2. **Native D3D12 `64 KiB` Reserved (Virtual Tiled) Resources:**
   - Probe `D3D12_FEATURE_D3D12_OPTIONS::TiledResourcesTier` in `D3d12DeviceContext` / `TiledTextureManager`.
   - Implement `create_reserved_tiled_texture_2d`, `map_tiles_to_heap` (`ID3D12CommandQueue::UpdateTileMappings` binding `64 KiB` virtual tile coordinates `(tile_x, tile_y, mip)` onto `GpuMemoryManager` persistent `ID3D12Heap` tile offsets, tracked by queue fence epochs!), and `unmap_tiles`!

### 4.2 Expanded Differential Validation (`DifferentialRenderValidator` M9 Suite)
Retain `PipelineFallbackPolicy::StrictExactOnly` (`fallback_substitutions == 0`) across **all** passes, expanding `DifferentialRenderValidator` to verify:
1. **External Precompiled SM 6.6 Bindless Shaders** (`ResourceDescriptorHeap[material_srv_idx]` + `SamplerDescriptorHeap[sampler_idx]` indexing across heterogeneous `RGBA8`, `BC1`, `BC7`, and `StructuredBuffer` descriptors in a single draw/dispatch),
2. **Dynamic Non-Uniform Descriptor Indexing** (`NonUniformResourceIndex(instance_id)` across per-pixel diverging material IDs),
3. **Morton-Tiled `BC7`/`RGBA8` Detiling & D3D12 Reserved (`UpdateTileMappings`) Sparse Tiled Texture Rendering**,
4. **Placed Resource Aliasing (`AliasingBarrier`) & Multi-Pass Graphics <-> Compute Resource Transitions** (G-Buffer -> Compute Lighting/SSAO-style pass -> Composite, reusing transient aliased VRAM heaps safely!).
- **Equivalence Tolerance Discipline:** Integer/bit-copy, stencil, and lookup passes require **`max_channel_diff == 0` (`0` ULP)**. Floating-point transcendental/filtering passes (`RGBA8_UNORM` quantized from IEEE `float32` FMA chains across SM 6.6 vs reference shaders) document and enforce **`max_channel_diff <= 1` (`<= 1/255` quantization ULP, `0` pixels `> 1` ULP)**.

---

## 5. Delay-Load/Forwarded PE, Multi-Module DAG, Win32 ABI Shims & Spatial/ADPCM Audio (`ADR-045`, `ADR-046`)

### 5.1 Delay-Load Imports, Forwarded Exports & Multi-Module DAG (`pz_exec`)
1. **Delay-Load Imports (`IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT`):**
   - `PeParser` parses `PeDelayImportModule` descriptors (`attributes`, `module_name`, `iat_rva`, `int_rva`, `symbols`).
   - Keep `PeFeatureSupport::supported_for_execution` default `false` when `has_delay_imports` or `has_forwarded_exports` is true (preserving 100% of M3 `PeParserTest` assertions!), while setting `supported_with_extended_loader = true` and adding `bool allow_delay_imports{false}` + `bool allow_forwarded_exports{false}` on `ModuleLoadOptions`!
   - When `allow_delay_imports == true`, `ModuleLoader` resolves every delay-import symbol against `HostImportRegistry` and writes the resolved `uint64_t` target addresses directly into the delay-IAT (`rvaIAT`) during Phase 1 W^X staging! Any unresolved delay-import fails `load_module` deterministically (`ErrorCategory::UnsupportedFeature` + `UnresolvedImportSymbol` diagnostic).
2. **Forwarded Exports (`"TARGET_DLL.Symbol"` / `"TARGET_DLL.#Ordinal"`):**
   - `PeExportSymbol` records `std::string forwarder_target{}` when `is_forwarded == true`.
   - When `allow_forwarded_exports == true`, `ModuleLoader::export_module_symbols_to_registry` and `resolve_export_with_forwarding` resolve transitive forwarders up to depth `8` (detecting cycles deterministically with `ErrorCategory::InvalidArgument` + `UnsupportedPeFeature` diagnostic!).
3. **Static-TLS Slot Capacity Expansion:** Increase `StaticTlsSlotBank` donor count or configurable slot reuse cleanly (keep existing `pz_tls_donor_0..7` + validate multi-module DAG topological unload so cyclic or in-use dependency unloads fail closed with `InvalidState`).
4. **Expanded Documented Win32 / UCRT Subset Host Shim (`include/pz/exec/win32_shim_abi.hpp`):**
   - `Win32ShimContext` binds `GuestVaManager`, `PhysicalMemoryManager`, `MemoryBudgetTracker`, `KernelRuntime`, `SandboxedFileSystem`, `SaveContainerService`, `SystemInfoService`, and `InputService` to register documented `KERNEL32.dll`, `KERNELBASE.dll`, `ucrtbase.dll`, `VCRUNTIME140.dll`, and `XInput1_4.dll` imports into `HostImportRegistry`:
     - **Guest-Budgeted Heap & VM:** `GetProcessHeap`, `HeapAlloc`, `HeapReAlloc`, `HeapFree`, `VirtualAlloc`, `VirtualFree`, `malloc`, `calloc`, `realloc`, `free` — **100% backed by `GuestVaManager` + `PhysicalMemoryManager` (`MemoryBudgetTracker` charged; zero raw host `::HeapAlloc` leaks!)**.
     - **Sync, Threading & TLS:** `CreateEventW`, `SetEvent`, `ResetEvent`, `WaitForSingleObject`, `CloseHandle` (mapped to `GuestHandleTable`!), `InitializeSRWLock`, `AcquireSRWLockExclusive`, `ReleaseSRWLockExclusive`, `InitializeCriticalSectionAndSpinCount`, `EnterCriticalSection`, `LeaveCriticalSection`, `DeleteCriticalSection`, `TlsAlloc`, `TlsGetValue`, `TlsSetValue`, `TlsFree` (`GuestTlsManager`), `GetCurrentThreadId`, `Sleep`, `SwitchToThread`.
     - **Clock, LastError & Sandboxed File I/O:** `QueryPerformanceCounter`, `QueryPerformanceFrequency`, `GetSystemTimeAsFileTime`, `GetLastError`, `SetLastError`, and **`CreateFileW` / `ReadFile` / `WriteFile` / `GetFileSizeEx` / `SetFilePointerEx`** strictly routing `assets\...` to read-only `SandboxedFileSystem` and `saves\...` to transactional `SaveContainerService` (rejecting any outside path with `ERROR_ACCESS_DENIED` + `CompatibilityDiagnostics`!).
     - **Controller Input (`XInput1_4.dll`):** `XInputGetState`, `XInputSetState` routed directly to `pz::services::InputService`!

### 5.2 Multichannel (`5.1`/`7.1`), `IMA-ADPCM` & 3D Spatial Audio (`pz_services`, `ADR-046`)
Extend `AudioService` (`include/pz/services/audio_service.hpp`):
- `enum class AudioChannelLayout : std::uint8_t { Mono = 1, Stereo = 2, Surround5_1 = 6, Surround7_1 = 8 };`
- **IMA-ADPCM Codec (`decode_ima_adpcm_block` / `encode_ima_adpcm_block`):** Clean-room implementation of documented IMA-ADPCM (`4-bit` nibbles + predictor header -> `float32` PCM), plus deterministic rejection (`UnsupportedFeature` + diagnostic) for proprietary `XMA2` / hardware-only codecs.
- **Multichannel & 3D Spatial Submission:**
  - `submit_voice_multichannel_f32(voice_id, samples, AudioChannelLayout src_layout, const AudioVoiceParams&)` applying ITU-R BS.775 downmix (`FC * 0.7071f`, `Surround * 0.7071f`, `LFE` configurable) into the master mix!
  - `SpatialAudioListener` (`position[3]`, `forward[3]`, `up[3]`) & `SpatialAudioEmitter` (`position[3]`, `min_distance`, `max_distance`, `rolloff_factor`) + `compute_spatial_voice_gains(...)` computing deterministic distance attenuation and stereo/`5.1`/`7.1` speaker gains!

---

## 6. Full-Budget Active Working-Set Memory Validation & DXGI Overhead Analysis (`ADR-047`)

1. **Logical Residency vs. Actual DXGI Overhead (`ResidencyOverheadBreakdown` in `gpu_residency.hpp` / `gpu_memory.hpp`):**
   - Report side-by-side:
     - `logical_resident_placed_heap_bytes` (sum of `Resident` `64 MiB` placed slabs in `GpuResidencyManager`),
     - `non_placed_committed_gpu_bytes` (committed render/depth targets, upload/readback rings, descriptor heaps),
     - `actual_dxgi_local_usage_bytes` (`DXGI_MEMORY_SEGMENT_GROUP_LOCAL` `CurrentUsage`),
     - `actual_dxgi_non_local_usage_bytes` (`DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL` `CurrentUsage`),
     - `driver_and_metadata_overhead_bytes` (`max(0, actual_dxgi_local - (logical_resident + non_placed_committed))` — quantifying WDDM page tables, RDNA4 DCC/HTILE metadata, command allocators, and root-signature/PSO driver allocations!).
2. **Full-Budget Active Working-Set Benchmarks (`pz_m9_benchmarks` on `31.19 GiB` RAM / `15.42 GiB` VRAM Host):**
   - **Series S Full-Budget Active Sweep (`SeriesS_7_6GB` = `7,600,000,000 B` / `7.078 GiB` cap):**
     - Commit **`~6.95–7.03 GiB` (`7.46–7.55 GB` decimal = `98.2%–99.3%` of the full `7.6 GB` Series S title budget!)** (`4.50 GiB` across `72 × 64 MiB` D3D12 placed VRAM heaps + `2.45–2.50 GiB` Guest physical RAM).
     - Execute a **GPU compute active-touch kernel (`m9_active_vram_sweep_cs.hlsl`) + CPU AVX2/64-bit worker sweep** touching **every single `64 MiB` VRAM slab** (paged through a `3.00 GiB` residency cap via `GpuResidencyManager::ensure_resident`) and **every `4 KiB` Guest RAM page**, proving **`~6.95+ GiB` (`7.46+ GB`) `ActivelyAccessed` working set**!
   - **Series X Near-Full-Budget Active Sweep (`SeriesX_13_5GB` = `13,500,000,000 B` / `12.573 GiB` cap):**
     - Commit **`~12.00–12.25 GiB` (`12.88–13.15 GB` decimal = `95.4%–97.4%` of the full `13.5 GB` Series X title budget!)** (`8.00 GiB` across `128 × 64 MiB` D3D12 placed VRAM heaps + `4.00–4.25 GiB` Guest physical RAM, safely within our `15.42 GiB` VRAM / `31.19 GiB` RAM host!).
     - Sweep **all `8.00 GiB` of VRAM slabs (paged through a `5.00 GiB` residency cap = `3.00 GiB` live paging!) + all `4.00+ GiB` of Guest RAM = `~12.00+ GiB` (`12.88+ GB`) `ActivelyAccessed` working set** with verified non-zero GPU readback & CPU checksums!

---

## 7. 8-Stage External Application Compatibility Gate (`ADR-048`)

`ExternalAppCompatibilityHarness` (`include/pz/app/external_app_harness.hpp`) validates `external_untailored_app.exe` (compiled **without** any `#include "pz/..."`, using standard Win32 `KERNEL32.dll` + `XInput1_4.dll` + `/DELAYLOAD:external_render_bridge.dll` + forwarded exports through `external_forwarder_api.dll` + standalone offline `dxc.exe`-compiled SM 6.6 `.dxil` files on disk!):

1. **`Stage 1 — ExecutableLoading`:** Parse & map `external_untailored_app.exe` (`IMAGE_FILE_EXECUTABLE_IMAGE`, W^X, `.pdata`, `.tls`).
2. **`Stage 2 — DependencyAndImportResolution`:** Topologically load `external_render_bridge.dll` and `external_forwarder_api.dll`, resolve forwarded exports (`external_forwarder_api -> external_render_bridge`), eagerly bind `/DELAYLOAD` IAT slots, and bind `Win32ShimRegistry` (`KERNEL32`, `ucrtbase`, `XInput1_4`).
3. **`Stage 3 — EntryPointExecution`:** Run `.tls` initializers / `PIMAGE_TLS_CALLBACK`s and enter `external_untailored_app.exe`'s native PE entry point.
4. **`Stage 4 — SystemAndGraphicsInitialization`:** Application allocates guest-budgeted Win32 `HeapAlloc`/`VirtualAlloc` memory, Win32 `CreateEventW`/SRWLock sync primitives, and initializes D3D12 bindless heaps, multi-GB placed slabs, and `GpuResidencyManager`.
5. **`Stage 5 — ExternalShaderIngestion`:** Application opens standalone `.dxil` files (`vs_6_6`, `ps_6_6`, `cs_6_6`) from `assets/shaders/` via shimmed Win32 `CreateFileW`/`ReadFile`, ingested and validated via `ExternalDxilIngestor` (`IDxcValidator` + `PSV0` SM 6.6 bindless reflection) and compiled into PSOs under **`PipelineFallbackPolicy::StrictExactOnly` (`0` fallbacks)**.
6. **`Stage 6 — FirstValidRenderedFrame`:** Renders Frame `0` using SM 6.6 `ResourceDescriptorHeap[]` / `SamplerDescriptorHeap[]` bindless indexing, Morton-detiled `BC7`/`RGBA8` textures, aliased render-target heaps, and graphics->compute post-processing (`0` fallbacks, `0` GBV/InfoQueue errors, verified non-black & checksummed).
7. **`Stage 7 — InteractiveApplicationLoop`:** Multi-frame interactive loop driven by `XInputGetState` controller input + async asset streaming + dynamic bindless material switching.
8. **`Stage 8 — SustainedExecutionWithAudioInputStorage`:** Sustained multi-gigabyte execution (`>= 900s` in Wave 2!) with `5.1` spatial IMA-ADPCM decoded audio, `XInputGetState`, active multi-GB `MakeResident`/`Evict` paging, and persistent state checkpoints written/verified via Win32 `CreateFileW`/`WriteFile`/`ReadFile` (`saves\checkpoint.dat` -> transactional `SaveContainerService`).

---

## 8. Disjoint Worker File Ownership & Verification Gates

| Worker | Model | Exclusive File Ownership |
| :--- | :--- | :--- |

