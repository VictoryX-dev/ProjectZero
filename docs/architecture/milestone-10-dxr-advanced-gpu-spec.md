# Project Zero — Milestone 10 Binding Architectural Specification
## Production Hardware Raytracing (DXR 1.0/1.1), Mesh/Amplification Shaders, VRS, Sampler Feedback, Enhanced Barriers, Unmodified D3D12 Binary Auditing & Post-Roadmap Transition

> **Baseline Anchor:** Locked Milestone 9 (`v0.9.0-external-compat`, commit `b99a3c249ec726653688a4358144eb99381f5f7c`)  
> **Prior Verified Baselines:** `v0.1.0-foundation-zero` (`99d8dcf`) through `v0.8.0-translation-compat` (`2a7b71d`)  
> **Roadmap Role:** **Final Milestone of the Original 10-Milestone Project Zero Architectural Roadmap** ([development-roadmap.md](development-roadmap.md)), closing `ADR-027` and Prevention Matrix #14 while establishing the transition blueprint toward real-world external compatibility engineering.  
> **Governing ADRs:** `ADR-001`–`ADR-048` (preserved) + **`ADR-049`–`ADR-053`** (established in this specification)  
> **Scope & Honesty Notice (`ADR-007`):** Completing Milestone 10 completes Project Zero's foundational clean-room runtime architecture — **it does NOT imply commercial retail Xbox game compatibility or production end-user readiness**. `ADR-012`/`ADR-024` Class 7 coherency (`UnsynchronizedConcurrentCpuGpuAliased`) remains deterministically rejected on discrete PCIe GPUs, and encrypted retail containers (`XVC`/`MSIXVC`) remain permanently out of scope.

---

## 1. Architectural Scope & Verified Host SDK Capabilities

Empirical inspection of Windows SDK `10.0.22621.0` (`<d3d12.h>`, `dxc.exe`, `dxil.dll`, `dxcompiler.dll`) and the host **AMD Radeon RX 9070 XT** (`Feature Level 12_2`, `Max Shader Model 6.7`) confirms native header and hardware support for:
- **`ID3D12Device5` & `ID3D12GraphicsCommandList4` (`D3D12_RAYTRACING_TIER_1_1`):** Production DXR 1.0 (`CreateStateObject`, `BuildRaytracingAccelerationStructure`, `EmitRaytracingAccelerationStructurePostbuildInfo`, `CopyRaytracingAccelerationStructure`, `DispatchRays`) and DXR 1.1 (inline `RayQuery` in `cs_6_5`/`ps_6_5`).
- **`ID3D12GraphicsCommandList6` (`D3D12_MESH_SHADER_TIER_1`):** Amplification (`as_6_5`) and Mesh (`ms_6_5`) shaders via `ID3D12Device2::CreatePipelineState` (`D3D12_PIPELINE_STATE_STREAM_DESC`) and `DispatchMesh`.
- **`ID3D12GraphicsCommandList5` (`D3D12_VARIABLE_SHADING_RATE_TIER_1` / `TIER_2`):** Per-draw `RSSetShadingRate` and screen-space `R8_UINT` `RSSetShadingRateImage`.
- **`ID3D12Device8` (`D3D12_SAMPLER_FEEDBACK_TIER_0_9` / `1_0`):** Live hardware capability probing (`CreateSamplerFeedbackUnorderedAccessView` + `ResolveSubresourceRegion` when supported by the adapter/driver, or deterministic `UnsupportedFeature` + structured diagnostic when `SamplerFeedbackTier == 0`).
- **`ID3D12GraphicsCommandList7` (`EnhancedBarriersSupported == TRUE`):** Native D3D12 Enhanced Barriers (`Barrier` with `D3D12_GLOBAL_BARRIER`, `D3D12_TEXTURE_BARRIER`, and `D3D12_BUFFER_BARRIER`).

---

## 2. Global Lock Hierarchy Update (`ADR-010` / `ADR-043` Extension)

All M1–M9 lock levels (`0.30`–`5.80`) are preserved unchanged, adding:
- **Level `0.69` (`RaytracingManager` AS/RTPSO/SBT Registry):** Sits strictly below `0.68 CommandContextPool` and above `0.71 GpuResidencyManager` / `0.72 GpuMemoryManager` / `5.00 RetirementManager`. **Never** held during `ID3D12Device5::CreateStateObject` compilation or CPU fence waits!

---

## 3. Production Hardware Raytracing (`pz::graphics::RaytracingManager` — `ADR-049`)

### 3.1 Capability Detection (`AdapterCapabilities` in `graphics_types.hpp`)
Extend `AdapterCapabilities` (`d3d12_device.cpp`) with:
- `std::uint32_t raytracing_tier{0};` (`0 = None`, `10 = Tier_1_0`, `11 = Tier_1_1`)
- `std::uint32_t mesh_shader_tier{0};` (`0 = None`, `10 = Tier_1`)
- `std::uint32_t variable_shading_rate_tier{0};` (`0 = None`, `1 = Tier_1`, `2 = Tier_2`)
- `std::uint32_t shading_rate_image_tile_size{0};`
- `std::uint32_t sampler_feedback_tier{0};` (`0 = None`, `90 = Tier_0_9`, `100 = Tier_1_0`)
- `std::uint32_t tiled_resources_tier{0};`

### 3.2 BLAS & TLAS Lifecycle, Compaction, Updates & Scratch Discipline (`include/pz/graphics/raytracing.hpp`)
1. **Strict Alignment, State & Scratch Invariants (Closing Prevention Matrix #14):**
   - Result buffers for `BlasHandle` and `TlasHandle` are allocated with `allow_uav = true`, initial & permanent state `D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE` (`0x400000`), and `256 B` alignment (`D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT`).
   - Scratch buffers are allocated from a **256-byte aligned, fence-retired UAV scratch pool** (`D3D12_RESOURCE_STATE_UNORDERED_ACCESS`): two builds in the same command list **never** alias overlapping scratch ranges without an explicit `UAV` barrier, and scratch memory is reclaimed strictly via `RetirementManager` after the building queue's signaled fence epoch completes!
   - Every BLAS build/update/copy and TLAS build/update records an explicit **`UAV` barrier** on the destination acceleration structure resource before subsequent TLAS builds or `DispatchRays` / `RayQuery` dispatches!
2. **Dynamic Updates (`ALLOW_UPDATE` -> `PERFORM_UPDATE`):**
   - `update_blas` and `update_tlas` verify that the target AS was created with `allow_update == true` and matching geometry/instance limits; otherwise they deterministically return `ErrorCategory::InvalidState` and emit `CompatibilityDiagnostics::UnsupportedGraphicsCommandOrState`.
3. **Fence-Safe Two-Phase BLAS Compaction:**
   - Phase A (`record_blas_compaction_query`): Records `EmitRaytracingAccelerationStructurePostbuildInfo` (`POSTBUILD_INFO_COMPACTED_SIZE`) into a UAV query slot + copies `8 B` to a `READBACK` slot, stamping the submission `FenceDependency`.
   - Phase B (`compact_blas_after_fence`): Verifies `completed_epoch >= query_epoch` (returning `InvalidState` if still in flight — **never reading uncompleted readback memory!**), reads exact `compacted_bytes`, allocates the compacted AS buffer, records `CopyRaytracingAccelerationStructure(..., COPY_MODE_COMPACT)` + `UAV` barrier, and retires the uncompacted source BLAS through `RetirementManager` gated on the compaction copy's fence epoch!
4. **Raytracing State Objects (`RtPipelineHandle`) & Validated Shader Binding Tables (`SbtAllocation`):**
   - `create_state_object`: Accepts `lib_6_3`..`lib_6_6` DXIL libraries validated via `ExternalDxilIngestor`, configures hit groups, payload/attribute caps (`max_payload_bytes <= 128`, `max_recursion_depth` in `[1, 31]`), and global root signature (`CreateStateObject` executed outside locks), cached by 128-bit key and retired via `RetirementManager`.
   - `build_shader_binding_table`: Enforces **`64 B` table base alignment** (`D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT`) on `RayGen`, `Miss`, and `HitGroup` sections AND **`32 B` record stride alignment** (`D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT`), failing closed with `ErrorCategory::AlignmentViolation` + diagnostic on misalignment!
5. **Inline `RayQuery` (DXR 1.1) & `DispatchRays` (DXR 1.0):**
   - Support binding TLAS GPU virtual addresses (`get_tlas_gpu_va`) as root SRVs (`SetComputeRootShaderResourceView` / `SetGraphicsRootShaderResourceView`) or descriptor-heap `RAYTRACING_ACCELERATION_STRUCTURE` SRVs (`DescriptorSystem` / `RaytracingManager::create_tlas_srv`) for both `DispatchRays` and SM 6.5+ `RayQuery` shaders!
6. **Dedicated DXR Telemetry (`RaytracingMetrics`):**
   - Separately report `active_blas_count`, `active_tlas_count`, `blas_bytes`, `tlas_bytes`, `scratch_bytes_allocated`, `scratch_bytes_in_flight`, `uncompacted_bytes_total`, `compacted_bytes_total`, `compaction_bytes_saved`, `blas_builds`, `blas_updates`, `blas_compactions`, `tlas_builds`, `tlas_updates`, `dispatch_rays_calls`, and CPU/GPU build & trace durations!

---

## 4. Mesh Shaders, Variable Rate Shading, Sampler Feedback & Enhanced Barriers (`ADR-050`)

Implemented in `include/pz/graphics/advanced_graphics.hpp` + `src/graphics/advanced_graphics.cpp` + `ICommandRecorder`:
1. **Mesh & Amplification Shaders (`MeshPipelineHandle` + `DispatchMesh`):**
   - `ExternalDxilIngestor` accepts `GuestShaderStage::Mesh` (`ms_6_5+`) and `GuestShaderStage::Amplification` (`as_6_5+`) when `allow_m10_advanced_stages = true` (default `true` in `AdvancedGraphicsManager`; configurable so M8/M9 legacy stage-rejection unit tests remain 100% intact!).
   - Creates mesh PSOs via `ID3D12Device2::CreatePipelineState(&D3D12_PIPELINE_STATE_STREAM_DESC)` (optional `AS` + mandatory `MS` + optional `PS` + root sig + raster/blend/depth/RTV/DSV subobjects).
   - `ICommandRecorder::dispatch_mesh(groups_x, groups_y, groups_z)` (`GuestCommandOpcode::DispatchMesh = 25`), validating `groups_x/y/z <= 65535` and `x*y*z <= 4,194,304`.
2. **Variable Rate Shading (`VrsShadingRate` + `ShadingRateImage`):**
   - `ICommandRecorder::set_shading_rate(VrsRate base_rate, VrsCombiner primitive_combiner, VrsCombiner image_combiner)` (`GuestCommandOpcode::SetShadingRate = 26`).
   - Tier-2 `ICommandRecorder::set_shading_rate_image(ID3D12Resource* vrs_image)` (`R8_UINT` tile mask transitioned to `D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE = 0x1000000`).
3. **Sampler Feedback (`SamplerFeedbackManager`):**
   - Capability-gated against `adapter.sampler_feedback_tier`:
     - If `sampler_feedback_tier >= 90` (`Tier 0.9+`): creates opaque `SAMPLER_FEEDBACK_MIN_MIP_OPAQUE` resource + UAV via `ID3D12Device8::CreateSamplerFeedbackUnorderedAccessView` and resolves min-mip feedback to `R8_UINT` readable buffer/texture via `ID3D12GraphicsCommandList1::ResolveSubresourceRegion`!
     - If `sampler_feedback_tier == 0`: deterministically returns `ErrorCategory::UnsupportedFeature` + logs `CompatibilityDiagnostics::UnsupportedGraphicsCommandOrState` (and provides an explicitly labeled `ComputeMinMipFeedbackEmulator` ONLY when opted in, never conflated with native `ID3D12Device8` sampler feedback!).
4. **D3D12 Enhanced Barriers (`ID3D12GraphicsCommandList7::Barrier`):**
   - `ICommandRecorder::enhanced_texture_barrier(...)`, `enhanced_buffer_barrier(...)`, and `enhanced_global_barrier(...)` invoking `ID3D12GraphicsCommandList7::Barrier` directly when `adapter.enhanced_barriers_supported == true`, validated under D3D12 Debug Layer + GBV!

---

## 5. Differential DXR/Mesh/VRS Validation & Integrated Flagship Application (`ADR-051`)

1. **`DifferentialRenderValidator::run_m10_dxr_and_advanced_suite` (`StrictExactOnly`, `0` Fallbacks):**
   - **Pass 1 (`DXR_1_0_DispatchRays_Reflections`):** Compacted BLAS + multi-instance TLAS + validated `64 B`/`32 B` SBT + `lib_6_5` RayGen/ClosestHit/Miss reflection shader vs. standalone raw `ID3D12Device5` reference (`max_channel_diff <= 1` ULP documented float32 ray-triangle intersection/barycentric tolerance; `0` structural pixel mismatches!).
   - **Pass 2 (`DXR_1_1_Inline_RayQuery_DynamicTlas`):** `cs_6_5` inline `RayQuery` hard shadow pass before and after dynamic `update_tlas` instance movement vs. raw native reference (**`max_channel_diff == 0` bit-exact**!).
   - **Pass 3 (`Mesh_And_Amplification_Meshlets`):** `as_6_5` frustum/cone cull + `ms_6_5` procedural meshlets (`DispatchMesh`) vs. raw native `ID3D12GraphicsCommandList6` reference (**`max_channel_diff == 0` bit-exact**!).
   - **Pass 4 (`VRS_Tier2_And_EnhancedBarriers`):** Tier-2 `RSSetShadingRateImage` (`1x1` foveated center / `2x2` periphery) + `ID3D12GraphicsCommandList7::Barrier` texture/buffer layout transitions vs. raw native reference (**`max_channel_diff == 0` bit-exact**!).
2. **Integrated Milestone 10 Flagship Application (`pz_m10_flagship_runner.exe`):**
   - Simultaneously exercises: Rasterization + SM 6.6 Bindless (`ResourceDescriptorHeap[]`) + `as_6_5`/`ms_6_5` Mesh Shaders + GPU-driven `ExecuteIndirect` + **DXR `DispatchRays` reflections & inline `RayQuery` shadows** + **every-frame dynamic TLAS updates & periodic BLAS build/compaction/retirement churn** + VRS + Enhanced Barriers + Async Compute particle physics + **multi-gigabyte (`>= 6.0 GiB` committed & actively accessed) `AssetStreamer` + `GpuResidencyManager` paging** + `5.1` Spatial `IMA-ADPCM` Audio + `XInput` + Win32-shimmed `SaveContainerService`!

---

## 6. Independent Unmodified D3D12 Application Compatibility Audit (`ADR-052`)

`IndependentBinaryAuditor` (`include/pz/app/independent_app_audit.hpp`) executes two complementary, zero-hack compatibility validations:
1. **Unmodified Installed Microsoft Windows / SDK D3D12 Binaries (`dxcapsviewer.exe` & `d3dconfig.exe`):**
   - Reads `C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\dxcapsviewer.exe` and `C:\Windows\System32\d3dconfig.exe` **read-only without modifying a single byte**.
   - Parses full PE32+ headers, sections, `.pdata`, `.tls`, `.reloc`, LoadConfig/CFG flags, and import tables, probes resolution against `Win32ShimContext`, emits structured `CompatibilityDiagnostics` for every unsupported DLL/symbol (`USER32.dll`, `GDI32.dll`, `COMCTL32.dll`, `COMDLG32.dll`, `ole32.dll`, `ADVAPI32.dll`, `SHLWAPI.dll`, `XmlLite.dll`, `VERSION.dll`, `SHELL32.dll`, `api-ms-win-crt-private-*`), and exports `docs/verification/m10-independent-d3d12-binary-audit.json`.
2. **Unmodified Standard Windows `<d3d12.h>` COM Application (`standalone_win32_d3d12_app.exe`):**
   - Compiled purely against standard Windows SDK `<windows.h>`, `<d3d12.h>`, and `<dxgi1_6.h>` (`d3d12.lib`, `dxgi.lib`, `kernel32.lib` — **zero `pz/` headers, runs natively as a standalone Windows process**).
   - `Win32ShimContext` registers documented `d3d12.dll` (`D3D12CreateDevice`), `dxgi.dll` (`CreateDXGIFactory1`, `CreateDXGIFactory2`), and `api-ms-win-core-*` forwarders so Project Zero loads and runs **the exact unmodified `standalone_win32_d3d12_app.exe` binary** inside `GuestVaManager`, verifying bit-identical GPU compute/copy output against native Windows `CreateProcessW` execution — while explicitly distinguishing standard Windows D3D12 COM compatibility from Xbox console (`kernelx.dll`/`d3d12_x.dll`) compatibility!

---

## 7. Secondary `clang-cl` / LLVM Clang Frontend Validation & Post-M10 Roadmap (`ADR-053`)

1. **Empirical Host LLVM / `clang-cl` Validation:**
   - Host inspection confirmed `C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\` contains `clang-tidy.exe` and `clang-format.exe`, while optional compiler component `Microsoft.VisualStudio.Component.VC.Llvm.Clang` (`clang-cl.exe` / `lld-link.exe`) is not installed and Standard Sandbox operates offline without internet package downloads.
   - Verification documents this exact verified `clang-cl.exe` host blocker and runs **`clang-tidy.exe` (`--extra-arg=/std:c++latest`)** across Project Zero C++23 public headers to verify LLVM Clang AST/frontend C++23 compliance.
2. **Comprehensive Post-M10 Readiness & Phase II Roadmap (`docs/architecture/post-m10-readiness-and-roadmap.md`):**
   - Covers all 8 required readiness dimensions and defines Project Zero's **Post-M10 Phase II Real-World Compatibility Roadmap (`Milestones 11–14`)**.
