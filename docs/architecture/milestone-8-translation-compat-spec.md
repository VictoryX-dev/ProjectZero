# Project Zero — Milestone 8 Binding Architectural Specification
## Shader & Pipeline Translation Foundations, Expanded Graphics/Executable Compatibility, Multi-Gigabyte Memory Validation & 6-Stage Guest Application Integration

> **Baseline Anchor:** Locked Milestone 7 (`v0.7.0-scale-compatibility`, commit `64c2e72e81542d18e35f420be8e025ddb525ba39`)  
> **Prior Verified Baselines:** `v0.1.0-foundation-zero` (`be44ce1`), `v0.2.0-memory-core` (`07e44e7`), `v0.3.0-native-execution` (`172fdde`), `v0.4.0-kernel-compatibility` (`58091da`), `v0.5.0-graphics-foundation` (`3092c82`), `v0.6.0-graphics-execution` (`de7d8a4`)  
> **Governing ADRs:** `ADR-001`–`ADR-036` (preserved) + **`ADR-037`–`ADR-042`** (established in this specification)  
> **Scope & Honesty Notice (`ADR-007`):** Project Zero is a clean-room Windows x86-64 compatibility runtime. All Milestone 8 shader IR formats, guest `.exe`/`.dll` payloads, textures, geometry, and differential reference renderers are **100% independently authored using publicly documented Microsoft PE/COFF, Win64 ABI, HLSL/DXIL, DXGI, and Direct3D 12 specifications**. **Production DXR remains deferred to Milestone 10 (`ADR-027`). `ADR-012`/`ADR-024` Class 7 coherency (`UnsynchronizedConcurrentCpuGpuAliased`) remains deterministically rejected. Fallback PSO substitutions are strictly diagnostic/loading behavior and NEVER count as rendering correctness. Synthetic and clean-room application success does NOT establish retail Xbox game compatibility.**

---

## 1. Strategic Shift: From Controlled Microbenchmarks to Genuine Runtime Compatibility

Milestones 1–7 established verified execution, memory, kernel, D3D12 submission, residency paging, swapchain pacing, and audio/input foundations. Milestone 8 shifts primary engineering focus from synthetic throughput optimization to **deep architectural compatibility and realistic multi-gigabyte application behavior**:

1. **Shader IR & Pipeline State Reconstruction (`ADR-037`):** Runtime-validated guest shader intermediate representation (`PZSH` `GuestShaderIrModule`), static hazard/reflection analysis, root-signature & PSO reconstruction (`PipelineReconstructor`), and live in-process compilation to hardware-signed SM 6.0 DXIL via Windows SDK `dxil.dll` + `dxcompiler.dll` (`IDxcCompiler3`).
2. **Expanded Graphics Semantics & Differential D3D12 Validation (`ADR-038`):** Full guest-driven multi-pass command stream (`SetRenderTargets`, `ClearRenderTarget`, `ClearDepthStencil`, `SetBlendFactor`, `SetStencilRef`, `CopyBufferRegion`, `CopyTextureRegion`, `AliasingBarrier`), full depth/Reversed-Z, front/back stencil, MRT (`0..8`), alpha/additive/min-max blending, depth-bias rasterization, `BC1`–`BC7` + `RGBA16F` + typeless depth formats with arbitrary 4-channel SRV swizzles, strict `StrictExactOnly` PSO correctness policy (`0` fallback substitutions), and pixel-level **Differential Rendering Validation** against an independent native D3D12 reference renderer.
3. **PE32+ `.exe` + Multi-Module Guest `.dll` Linking & Deterministic Diagnostics (`ADR-039`):** Support native PE32+ `.exe` entry-point execution alongside guest-to-guest `.dll` imports (by name and validated ordinal), structured `CompatibilityDiagnostics` across 7 rejection categories (including SEH-caught `UD2`/illegal CPU instructions, unsupported shader opcodes, unresolved imports, and unsupported formats/commands).
4. **Remaining M8 System Services (`ADR-040`):** Sandboxed, quota-enforced, atomic transactional **`SaveContainerService`** (`FNV-1a64` integrity + `FlushFileBuffers` + `MoveFileExW` atomic replace) and deterministic **`SystemInfoService`** (`pz_services`).
5. **Materially Larger Console-Scale Memory Validation (`ADR-041`):** Move beyond M7's `~219 MiB` VRAM footprint to **multi-gigabyte** workloads (`~4.0–7.1 GiB` Series S envelope up to the `7.6 GB` decimal cap, and `~8.0–11.5 GiB` Series X envelope safely within our `31.19 GiB` RAM / `15.42 GiB` DXGI VRAM host), reporting **`Reserved`, `Committed`, `Resident`, `Mapped`, and `ActivelyAccessed`** bytes plus placed-heap fragmentation separately.
6. **6-Stage Progressive Application Integration Gate (`ADR-042`):** Validate an independently authored, multi-module guest application (`payload_m8_complex_app.exe` + `payload_m8_engine_lib.dll`) end-to-end through all 6 compatibility stages, and document exact remaining blockers for future authorized retail testing in [retail-readiness-blockers.md](retail-readiness-blockers.md).

---

## 2. Extended Global Lock Hierarchy (`ADR-010` / `ADR-023` / `ADR-033` Update)

| Level | Subsystem / Component | Lock Ordering & Non-Blocking Invariants |
| :---: | :--- | :--- |
| `0.30`–`0.45` | `GraphicsRuntime`, `GpuCoherencyManager`, `PipelineCache` | Existing M5–M7 levels (`PipelineCache` never holds lock during DXC or D3D12 PSO compile) |
| **`0.46`** | **`ShaderTranslator` Cache *(New M8)*** | `ContentionSharedMutex` protecting 128-bit IR -> DXIL cache; **never** held during `IDxcCompiler3::Compile`! |
| `0.50`–`0.72` | `KernelRuntime`, `GpuQueueContext`, `DescriptorSystem`, `CommandContextPool`, `GuestThreadManager`, `GpuResidencyManager`, `GpuMemoryManager` | Existing M4–M7 levels |
| `1.50`–`1.60` | `ModuleLoader`, `StaticTlsSlotBank` | `ModuleLoader` tracks cross-module dependency leases (`dependent_module_count`) |
| **`5.60`** | **`InputService` / `AudioService` / `SaveContainerService` / `SystemInfoService`** | Leaf service locks; `SaveContainerService` performs disk `FlushFileBuffers` outside shared locks or under per-container mutex (never calling upward into `pz_exec`/`pz_graphics`) |
| **`5.80`** | **`CompatibilityDiagnostics` *(New M8)*** | Leaf `ContentionMutex` + lock-free atomic counters; callable from any subsystem (`0.30`–`5.60`) without cycle risk |

---

## 3. Shader IR, Validated Translation & Pipeline Reconstruction (`ADR-037`)

### 3.1 Clean-Room `GuestShaderIrModule` (`include/pz/graphics/shader_translation.hpp`)
`GuestShaderIrModule` (binary magic `"PZSH"`, version `1`, little-endian + `FNV-1a64` payload CRC) represents guest shaders in a strongly typed, clean-room SSA/register IR:
- **Stages (`GuestShaderStage`):** `Vertex = 0`, `Pixel = 1`, `Compute = 2`. Stages `Geometry = 3`, `Hull = 4`, `Domain = 5`, `Amplification = 6`, `Mesh = 7`, and `Raytracing = 8` are **deterministically rejected** (`ErrorCategory::UnsupportedFeature` + `CompatibilityDiagnostics` `UnsupportedShaderConstruct`).
- **Declarations:**
  - `IrSignatureParam`: semantic (`Position`, `Normal`, `TexCoord`, `Color`, `Tangent`, `SvVertexId`, `SvInstanceId`, `SvPosition`, `SvTarget`, `SvDepth`, `SvDispatchThreadId`, `SvGroupThreadId`, `SvGroupId`, `SvIsFrontFace`), `semantic_index`, `IrValueType` (`Float4`, `Uint4`, `Int4`, `Float`), `interpolation_mode`.
  - `IrResourceDecl`: `IrResourceKind` (`ConstantBuffer`, `Texture2D`, `Texture2DArray`, `StructuredBuffer`, `ByteAddressBuffer`, `RWTexture2D`, `RWStructuredBuffer`, `RWByteAddressBuffer`, `Sampler`), `shader_register`, `register_space`, `stride_or_cbv_vec4_count`.
  - `compute_threads_x/y/z` (validated: non-zero, `x * y * z <= 1024`, `z <= 64`).
- **Validated Opcodes (`IrOpcode`):**
  - Arithmetic & Vector: `Mov`, `Add`, `Sub`, `Mul`, `Mad`, `Div`, `Rcp`, `Rsqrt`, `Sqrt`, `Abs`, `Neg`, `Frac`, `Floor`, `Min`, `Max`, `Saturate`, `Lerp`, `Dp2`, `Dp3`, `Dp4`, `Sin`, `Cos`, `Pow`, `Exp2`, `Log2`, `Ftoi`, `Itof`, `Utof`, `BitAnd`, `BitOr`, `BitXor`, `ShiftLeft`, `ShiftRightU32`.
  - Comparison & Selection: `CmpLt`, `CmpLe`, `CmpEq`, `CmpGe`, `Select`.
  - Memory & Sampling: `LoadCbvVec4`, `SampleTex2D`, `SampleTex2DLevel`, `LoadTex2D`, `LoadByteBuffer4`, `StoreByteBuffer4`, `LoadStructElem`, `StoreStructElem`, `AtomicAddU32`.
  - Control & Sync: `DiscardIfNegative` (Pixel only!), `GroupBarrierWithSync` (Compute only!), `Return`.
  - **Explicit Unsupported Opcodes (`>= 0xFF00`, e.g., `WaveMatrixMultiplyUnsupported`, `RayQueryInlineUnsupported`, `QuadReadAcrossUnsupported`):** Deterministically rejected during IR verification with `UnsupportedFeature` + diagnostic record!

### 3.2 `ShaderTranslator` & `PipelineReconstructor`
1. **Structural Verification:** Checks CRC, register indices (`< num_temps <= 128`), swizzle/writemask legality, stage-restricted opcodes (no `DiscardIfNegative` in VS/CS; no `UAV` writes in VS unless explicitly supported; mandatory `SvPosition` write in VS; `SvTarget` bounds `0..7` in PS).
2. **In-Process DXC Compilation (`dxil.dll` + `dxcompiler.dll`):**
   - Lowers verified `GuestShaderIrModule` to deterministic SM 6.0 HLSL (`-WX -Ges -O3 -T vs_6_0|ps_6_0|cs_6_0`).
   - Loads `dxil.dll` then `dxcompiler.dll` dynamically from the Windows SDK (`<Windows-SDK-bin>/x64/` or PATH) using `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS` so `dxcompiler.dll` signs the output DXIL container in-process!
   - Validates the resulting DXIL container (`"DXBC"` header + non-empty `DXIL` chunk) and caches `TranslatedShaderArtifact` (`dxil_bytes`, `hlsl_debug_source`, `ShaderReflectionInfo`, `compile_time_ns`) by 128-bit canonical IR hash.
3. **`PipelineReconstructor`:**
   - Reconstructs a canonical `RootSignatureDesc` + `GraphicsPipelineDesc` / `ComputePipelineDesc` from `(vs_reflection, ps_reflection, guest_render_state)` or `(cs_reflection)`, verifying that VS outputs cover all PS non-system inputs (`InvalidArgument` + diagnostic on signature mismatch!) and that PS `SV_TargetN` masks match bound `rtv_formats`.

---

## 4. Expanded Graphics Compatibility, Formats/Swizzles & Differential Validation (`ADR-038`)

### 4.1 Format, Block-Compression & Swizzle Compatibility (`include/pz/graphics/format_compatibility.hpp`)
- Define `GuestTextureFormat` & `FormatCompatibilityInfo`:
  - **Supported Color/HDR/Integer (`Supported`):** `RGBA8_UNORM` (`28`), `RGBA8_UNORM_SRGB` (`29`), `BGRA8_UNORM` (`87`), `BGRA8_UNORM_SRGB` (`91`), `R10G10B10A2_UNORM` (`24`), `R11G11B10_FLOAT` (`26`), `RGBA16_FLOAT` (`10`), `RGBA32_FLOAT` (`2`), `RG16_FLOAT` (`34`), `R32_FLOAT` (`41`), `R16_FLOAT` (`54`), `R8_UNORM` (`61`), `R16_UINT` (`57`), `R32_UINT` (`42`).
  - **Supported Block-Compressed (`Supported`, enforces `4x4` block footprint & 256-byte row-pitch alignment):** `BC1_UNORM` (`71`), `BC1_UNORM_SRGB` (`72`), `BC3_UNORM` (`77`), `BC4_UNORM` (`80`), `BC5_UNORM` (`83`), `BC6H_UF16` (`95`), `BC7_UNORM` (`98`), `BC7_UNORM_SRGB` (`99`).
  - **Supported Depth/Stencil & Typeless Views (`Supported`):** `D32_FLOAT` (`40`, typeless resource `R32_TYPELESS` `39` -> DSV `40` + SRV `41`), `D24_UNORM_S8_UINT` (`45`, typeless `R24G8_TYPELESS` `44` -> DSV `45` + SRV `R24_UNORM_X8_TYPELESS` `46`), `D16_UNORM` (`55`), `D32_FLOAT_S8X24_UINT` (`20`).
  - **Deterministically Rejected (`UnsupportedFeature` + `CompatibilityDiagnostics`):** Planar video (`NV12`, `P010`), undocumented console tiled/macro-tiled swizzle modes (`GuestTextureLayout::ConsoleTiledUnsupported`), and ASTC/ETC mobile formats.
- **Arbitrary 4-Channel SRV Swizzle (`ShaderChannelSwizzle`):**
  - Encode `SwizzleComponent` (`Red=0`, `Green=1`, `Blue=2`, `Alpha=3`, `ForceZero=4`, `ForceOne=5`) into exact `D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(r, g, b, a)` in `DescriptorSystem::create_texture2d_srv_ex(...)` (defaulting to `D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING` = `0x1688`).

### 4.2 Full Render/Depth/Stencil/Blend State & Guest Command Expansion
1. **Backward-Compatible `GraphicsPipelineDesc` Extensions (`include/pz/graphics/pipeline_cache.hpp`):**
   - `CompareFunc` (`Never=1`, `Less=2`, `Equal=3`, `LessEqual=4`, `Greater=5`, `NotEqual=6`, `GreaterEqual=7`, `Always=8`; default `Less` — enables **Reversed-Z `GreaterEqual`**!).
   - `StencilOp` (`Keep=1`, `Zero=2`, `Replace=3`, `IncrSat=4`, `DecrSat=5`, `Invert=6`, `Incr=7`, `Decr=8`), `StencilFaceDesc`, `bool stencil_enable{false}`, `uint8_t stencil_read_mask{0xFF}`, `uint8_t stencil_write_mask{0xFF}`, `front_stencil`, `back_stencil`.
   - `BlendFactor` & `BlendOp` (`Add=1`, `Subtract=2`, `RevSubtract=3`, `Min=4`, `Max=5`), `RenderTargetBlendDesc` (`blend_enable`, `src_blend`, `dst_blend`, `blend_op`, `src_blend_alpha`, `dst_blend_alpha`, `blend_op_alpha`, `write_mask = 0x0F`), `bool independent_blend_enable{false}`, `std::array<RenderTargetBlendDesc, 8> rt_blends{}` (when `independent_blend_enable == false` and legacy `blend_enable == true`, preserves M6 standard alpha blend!).
   - Rasterizer additions: `bool front_counter_clockwise{false}`, `int32_t depth_bias{0}`, `float slope_scaled_depth_bias{0.0f}`, `float depth_bias_clamp{0.0f}`.
   - Canonical 128-bit `PipelineCacheKey` **must** hash all new depth/stencil/blend/rasterizer fields!
   - **Strict Fallback Policy (`PipelineFallbackPolicy`):** `StrictExactOnly = 0` (any missing/uncompiled PSO fails closed; `0` fallback substitutions permitted) vs. `DiagnosticLoadingFallback = 1` (emits `DiagnosticPipelineFallbackUsed` to `CompatibilityDiagnostics` and increments `fallback_substitutions`).
2. **Expanded `GuestCommandOpcode` (`include/pz/graphics/guest_command_stream.hpp`):**
   - Add opcodes `17..24`:
     - `SetRenderTargets = 17` (`0..8` `CpuDescriptorHandle` RTVs + optional `CpuDescriptorHandle` DSV, resolved & validated via `DescriptorSystem`!),
     - `ClearRenderTarget = 18` (`CpuDescriptorHandle` RTV + `float rgba[4]`),
     - `ClearDepthStencil = 19` (`CpuDescriptorHandle` DSV + `clear_depth`, `clear_stencil`, `float depth`, `uint8_t stencil`),
     - `SetBlendFactor = 20` (`float rgba[4]`),
     - `SetStencilRef = 21` (`uint32_t stencil_ref`),
     - `CopyBufferRegion = 22` (`dst_id`, `dst_off`, `src_id`, `src_off`, `num_bytes` — bounds & non-overlap validated!),
     - `CopyTextureRegion = 23` (`dst_id`, `dst_subres`, `src_id`, `src_subres` / buffer footprint),
     - `AliasingBarrier = 24` (`before_id`, `after_id`).
   - Unknown opcodes emit `CompatibilityDiagnostics` (`UnsupportedGraphicsCommandOrState`) and fail `validate_stream()` deterministically with `ErrorCategory::UnsupportedFeature`.

### 4.3 Differential Rendering Validator (`include/pz/graphics/differential_validator.hpp`)
`DifferentialRenderValidator` executes multi-pass test suites comparing:
- **Path A (Project Zero Runtime):** `GuestShaderIrModule` -> `ShaderTranslator` -> `PipelineReconstructor` -> `GuestCommandStream` (Direct AND Command IR lowering) -> offscreen `RGBA8_UNORM` / `RGBA16_FLOAT` render targets.
- **Path B (Native D3D12 Reference):** Standalone raw `ID3D12Device` / `ID3D12GraphicsCommandList` reference renderer using precompiled reference DXC HLSL.
- **Acceptance Criterion:** `fallback_substitutions == 0`, `mismatched_pixels_over_1_ulp == 0` (`max_channel_diff <= 1` on `UNORM8` across Reversed-Z depth occlusion, Stencil portal masking, 2-RT MRT G-buffer + lighting, Alpha/Additive blending, Swizzled `BGR1` / `BC1` / `BC7` sampling, and Compute tone-mapping!).

---

## 5. Executable/Import Expansion, System Services & Diagnostics (`ADR-039`, `ADR-040`)

### 5.1 PE32+ `.exe` + Cross-Module `.dll` Linking & Validated Ordinals
- **`PeParser` (`pe_parser.{hpp,cpp}`):**
  - Record `bool is_dll` (`(coff_chars & 0x2000u) != 0`). Both `.exe` (`!is_dll`) and `.dll` (`is_dll`) AMD64 PE32+ images are supported.
  - Retain `has_ordinal_imports` metadata in `PeFeatureSupport`, **and** allow `PeFeatureSupport::supported_for_execution = true` for ordinal imports **provided** `ModuleLoader::load_module` resolves every ordinal import explicitly against registered ordinal tables in `HostImportRegistry` or loaded guest dependency modules! Any unresolved ordinal or symbol deterministically fails `load_module` with `ErrorCategory::UnsupportedFeature` (or `InvalidArgument` — keep `UnsupportedFeature` when an unregistered ordinal import is encountered so existing M3 `PeParserTest` / `ModuleLoaderTest` expectations remain consistent: specifically, keep `ModuleLoadOptions::allow_ordinal_imports{false}` default `false` or check existing M3 tests!).
  - **CRITICAL M3 REGRESSION GUARD:** Check `tests/exec/pe_parser_and_fuzzer_tests.cpp`! In M3, `PeParserTest.RejectsUnsupportedFeaturesDeterministically` checks `supported_for_execution` on synthetic mutated headers! Keep `PeFeatureSupport::supported_for_execution` behavior 100% compatible with M3 tests, OR add `PeFeatureSupport::supported_with_extended_loader` + `ModuleLoadOptions::allow_ordinal_imports{false}` (when `true`, `ModuleLoader` permits `has_ordinal_imports` and resolves explicit ordinals via `HostImportRegistry::resolve_ordinal(mod, ord)`!). **Yes — `supported_with_extended_loader` + `ModuleLoadOptions::allow_ordinal_imports` guarantees 100% zero regression on every existing M3 `PeParserTest` while enabling full validated ordinal import resolution in M8!**
- **Guest-to-Guest Multi-Module Linking (`ModuleLoader` + `HostImportRegistry`):**
  - Add `HostImportRegistry::register_ordinal(module_name, uint16_t ordinal, HostVirtAddr fn)` and `resolve_ordinal(module_name, uint16_t ordinal)`.
  - Add `ModuleLoader::export_module_symbols_to_registry(ModuleHandle provider, std::string_view import_dll_name, HostImportRegistry& registry)` and dependency tracking (`ModuleLoadOptions::required_guest_modules`): pins `provider` so `unload_module(provider)` deterministically returns `ErrorCategory::InvalidState` while any dependent `.exe`/`.dll` remains loaded!
- **Illegal / Privileged CPU Instruction Diagnostics (`seh_guard.cpp` + `execution_engine.cpp`):**
  - When `invoke_seh_guarded` catches `EXCEPTION_ILLEGAL_INSTRUCTION` (`0xC000001D`) or `EXCEPTION_PRIV_INSTRUCTION` (`0xC0000096`), capture `faulting_rva` and up to `16` instruction bytes inside mapped executable bounds and emit a `CompatibilityDiagnosticRecord` (`DiagnosticCategory::UnsupportedCpuInstruction`)!

### 5.2 Unified `CompatibilityDiagnostics` (`include/pz/core/compatibility_diagnostics.hpp`)
- `enum class DiagnosticCategory : std::uint8_t { UnsupportedCpuInstruction = 0, UnsupportedShaderConstruct = 1, UnresolvedImportSymbol = 2, UnsupportedPeFeature = 3, UnsupportedResourceFormatOrLayout = 4, UnsupportedGraphicsCommandOrState = 5, DiagnosticPipelineFallbackUsed = 6, Count = 7 };`
- Singleton/instance `CompatibilityDiagnostics` (`Lock Level 5.80` leaf) storing a bounded 512-entry ring of `CompatibilityDiagnosticRecord`s + lock-free per-category `std::atomic<uint64_t>` counters + JSON export (`export_diagnostics_json`).

### 5.3 `SaveContainerService` & `SystemInfoService` (`pz_services`, `ADR-040`)
1. **`SaveContainerService` (`include/pz/services/save_container.hpp`):**
   - Confined to a canonical `save_root` directory (`CreateDirectoryW` + `GetFinalPathNameByHandleW` verification, rejecting `..`, symlinks/reparse points, UNC, ADS `:`).
   - Enforces `SaveQuotaConfig` (`max_container_bytes = 64 MiB`, `max_blobs_per_container = 128`, `max_blob_bytes = 16 MiB`).
   - On `write_blob(container_name, blob_key, std::span<const std::byte> data)`: validates quota, writes `[magic="PZSV", version=1, byte_len, fnv1a64_crc, payload]` to `<blob>.tmp`, calls `FlushFileBuffers`, and atomically commits via `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`.
   - On `read_blob(container_name, blob_key)`: verifies header magic & `FNV-1a64` CRC, returning `ErrorCategory::InvalidState` (`CorruptedSaveBlob`) on bit-rot/truncation!
2. **`SystemInfoService` (`include/pz/services/system_services.hpp`):**
   - Exposes deterministic virtual console environment queries (`ConsoleMemoryProfile`, title budget bytes, logical worker core cap, QPC ticks/frequency, synthetic `uint64_t user_uid`, UTF-8 locale `"en-US"`).

---

## 6. Realistic Multi-Gigabyte Memory Validation (`ADR-041`)

To validate genuine console-scale memory behavior beyond M7's `~219 MiB` footprint on our verified host (`31.19 GiB` physical DDR5 RAM, `15,419 MiB` DXGI local VRAM budget on RX 9070 XT):

1. **5-Category Memory Accounting (`MemoryFootprintSnapshot` in `gpu_memory.hpp` / `memory_budget.hpp`):**
   Every M8 benchmark, test, and endurance report **must** measure and report all five categories separately across both CPU/Guest-VA and GPU/D3D12 domains:
   - **`reserved_bytes`:** Guest VA aperture/placeholder reservations + persistent D3D12 `ID3D12Heap` capacity.
   - **`committed_bytes`:** OS-committed `CreateFileMapping2` physical backing + committed/placed D3D12 resources + Win32 `PrivateUsage`.
   - **`resident_bytes`:** Resident D3D12 heap bytes (`GpuResidencyManager`) + live `DXGI_QUERY_VIDEO_MEMORY_INFO::CurrentUsage` + Win32 `WorkingSetSize`.
   - **`mapped_bytes`:** Active `MapViewOfFile3` guest VA views + CPU-mapped `UPLOAD`/`READBACK`/`GPU_UPLOAD` ranges.
   - **`actively_accessed_bytes`:** Bytes verifiably touched (written/read) by CPU guest workers and GPU compute/graphics shaders during the active pass/window (verified via non-zero FNV/XOR checksums!).
2. **Placed-Heap Suballocator Fragmentation Telemetry (`GpuHeapFragmentationStats`):**
   - Track `total_free_bytes`, `largest_free_contiguous_bytes`, `free_block_count`, and `external_fragmentation_ratio = 1.0 - (double(largest_free) / double(max(1, total_free)))` across multi-heap `64 MiB` slabs under mixed `64 KiB`–`16 MiB` allocation/retirement churn!
3. **Hardware Multi-Gigabyte Workload Tiers:**
   - **Fast CI / Unit Tier (`pz_m8_tests` across 4 configs including ASan):** `512 MiB`–`1.5 GiB` multi-slab pressure & fragmentation verification (keeps 4-config × 5× CTest runtime fast and ASan shadow-memory friendly).
   - **Realistic Console-Scale Release Benchmark & Endurance Tiers (`pz_m8_benchmarks` & Wave 2 `pz_m8_complex_app_runner`):**
     - **Series S Realistic Multi-GB Workload (`SeriesS_7_6GB` budget = `7,600,000,000 B` / `7.078 GiB`):** Reserves `8.0 GiB` Guest VA, commits **`~5.5 GiB – 6.8 GiB` (`5.9–7.3 GB` decimal, >90% of Series S's `7.6 GB` title budget!)** across D3D12 `64 MiB` placed VRAM heaps (`~4.0 GiB`) + Guest physical RAM sections (`~1.5–2.5 GiB`), enforces a **`2.5 GiB`–`3.0 GiB` VRAM residency cap** forcing active multi-gigabyte `Evict`/`MakeResident` cycling across `64+` slabs while actively reading/writing multi-GB buffers/textures on CPU and GPU!
     - **Series X High-Water Workload (`SeriesX_13_5GB` budget = `13,500,000,000 B` / `12.573 GiB`):** Reserves `16.0 GiB` Guest VA and commits **`~9.0 GiB – 10.5 GiB` (`9.66–11.27 GB` decimal)** across D3D12 placed VRAM heaps (`~6.0 GiB`) + Guest physical RAM (`~3.0–4.5 GiB`) — approaching the `13.5 GB` Series X budget as closely as safe without starving Windows 11 + WDDM compositor on a `31.19 GiB` RAM / `15.42 GiB` VRAM PC — under a **`4.0 GiB` VRAM residency cap**!

---

## 7. 6-Stage Progressive Application Compatibility Gate (`ADR-042`)

`GuestApplicationHarness` (`include/pz/app/guest_app_harness.hpp`) executes and records structured evidence for an independently authored multi-module application (`payload_m8_complex_app.exe` + `payload_m8_engine_lib.dll`) that is **not** hardwired to precompiled host shaders:

1. **Stage 1 — Executable Validation & Multi-Module Loading:** Parse & load `payload_m8_engine_lib.dll` followed by `payload_m8_complex_app.exe`, binding both named and explicit-ordinal guest-to-guest imports plus structured host APIs (`pz_kernel`, `pz_gfx`, `pz_services`) and registering `.pdata` unwind tables.
2. **Stage 2 — Native Entry-Point Execution:** Execute `payload_m8_complex_app.exe`'s PE `AddressOfEntryPoint`, running `.tls` template initialization and `PIMAGE_TLS_CALLBACK`s and returning a validated `PzGuestAppCallbacks` dispatch table.
3. **Stage 3 — Import Resolution & Kernel/Service Initialization:** Guest initializes worker `GuestThread`s, sync primitives, `SandboxedFileSystem` asset mounts, `SystemInfoService` profile discovery, and writes/reads an initial `SaveContainerService` boot checkpoint.
4. **Stage 4 — Guest-Driven Graphics Initialization:** Guest dynamically constructs `PZSH` `GuestShaderIrModule` bytecodes (VS, PS, CS), translates them to live DXIL via `ShaderTranslator`, reconstructs root signatures & multi-pass PSOs (`Reversed-Z Depth`, `Stencil Portal`, `2-RT MRT G-Buffer`, `Alpha Blend`, `Compute Post-Process`) under **`PipelineFallbackPolicy::StrictExactOnly` (`0` fallback PSOs)**, creates swizzled/compressed textures & buffers, and queues `AssetStreamer` transfers.
5. **Stage 5 — First Valid Rendered Frame:** Guest records and submits Frame `0` end-to-end (`Clear` -> `Reversed-Z + Stencil` -> `MRT` -> `Alpha Blend` -> `Compute Post-Process`), verified non-black with `0` fallback substitutions, `0` compatibility errors, and `0` D3D12 InfoQueue/GBV errors.
6. **Stage 6 — Interactive Multi-Subsystem Application Loop:** Sustained execution combining `InputService` camera/simulation control, static-TLS `GuestThread` simulation, `AudioService` 32-voice synthesis, periodic `SaveContainerService` checkpoints, `AssetStreamer` churn, and multi-gigabyte `GpuResidencyManager` paging.

---

## 8. Disjoint Worker File Ownership & Verification Gates

| Worker | Model | Exclusive File Ownership |
| :--- | :--- | :--- |

