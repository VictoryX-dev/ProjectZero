## Summary

<!-- Describe what this PR changes and why. Keep diffs focused on a single subsystem or well-defined concern. -->

## Subsystem(s) Affected

- [ ] `pz_core` / `pz_platform_vm` (Core / Foundation)
- [ ] `pz_memory` (Memory Core)
- [ ] `pz_exec` / `pz_win32_shim` (Native Execution / ABI / Multi-Module `.exe` + `.dll` / `.didat` Delay-Load & Forwarded Exports / `pz_win32_shim` / `CompatibilityDiagnostics`)
- [ ] `pz_kernel` (Kernel Compatibility & Async I/O)
- [ ] `pz_graphics` (D3D12 Foundation, Command Execution, Streaming, Presentation, Residency, `ShaderTranslator`, `ExternalDxilIngestor`, SM 6.6 Bindless, `TiledTextureManager` & `PipelineReconstructor`)
- [ ] `pz_services` (Host Services: `InputService` XInput, `AudioService` WASAPI / Spatial & `IMA-ADPCM`, `SaveContainerService` `PZSV`, `SystemInfoService`)
- [ ] `benchmarks` (`pz_*_benchmarks`, `pz_m6_benchmarks`, `pz_m7_benchmarks`, `pz_m8_benchmarks`, `pz_m9_benchmarks`, `pz_m10_benchmarks`, `pz_synthetic_scene_app`, `pz_m7_heavy_workload_app`, `pz_m8_app_harness`, `pz_m8_complex_app_runner`, `pz_m9_external_app_runner`)
- [ ] `tests` (`114` distinct CTest cases: `78` CPU-only `-E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"` + `36` GPU `-R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"`)
- [ ] Build / CMake / CI
- [ ] Documentation / Community

## Architecture & ADR Impact

<!-- Reference relevant documents in docs/architecture/ (e.g., overview.md, decisions.md, subsystem-boundaries.md). -->

- Does this change introduce or modify an Architecture Decision Record (ADR), subsystem boundary, or lock hierarchy level? (`Yes` / `No` — explain if `Yes`):

## Verification & Testing Checklist

- [ ] Configured and built cleanly with `msvc-debug` (`/W4 /WX`, zero warnings)
- [ ] Configured and built cleanly with `msvc-release` (`/W4 /WX`, zero warnings)
- [ ] Configured and built cleanly with `msvc-asan` (`/W4 /WX`, zero warnings)
- [ ] Passed CPU-only CTest suite (`78` cases via `ctest --preset <preset> -E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"`) across `msvc-debug`, `msvc-release`, and `msvc-asan`
- [ ] If touching `pz_graphics` (execution, presentation, streaming, residency, telemetry, `ShaderTranslator`, `ExternalDxilIngestor`, SM 6.6 bindless, `TiledTextureManager`, `PipelineReconstructor`, or formats): passed all `36` GPU-dependent tests (`-R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"`: `10` `pz_graphics_tests` + `9` `pz_m6_tests` + `3` M7 GPU tests + `6` M8 GPU tests + `3` M9 GPU tests + `5` M10 GPU tests) on a physical D3D12 hardware GPU with zero D3D12 validation errors or leaked objects
- [ ] Added deterministic unit and/or regression tests (verified with `ctest --preset <preset> --repeat until-fail:5` where applicable)

## Clean-Room & Legal Compliance Checklist

- [ ] Contains **no** proprietary SDKs, leaked headers, or decompiled/disassembled commercial code
- [ ] Contains **no** retail binaries, game ROMs/ISOs, console firmware, or copyrighted assets
- [ ] All test payloads, PE32+ fixtures, shaders, and benchmarks are original, clean-room, and self-authored
- [ ] Contributes under **GPL-3.0-or-later** ([`LICENSE`](LICENSE)) and introduces no incompatible third-party code
