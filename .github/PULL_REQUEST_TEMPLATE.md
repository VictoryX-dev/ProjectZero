## Summary

<!-- Describe what this PR changes and why. Keep diffs focused on a single subsystem or well-defined concern. -->

## Subsystem(s) Affected

- [ ] `pz_core` / `pz_platform_vm` (Core / Foundation)
- [ ] `pz_memory` (Memory Core)
- [ ] `pz_exec` (Native Execution / ABI)
- [ ] `pz_kernel` (Kernel Compatibility & Async I/O)
- [ ] `pz_graphics` (D3D12 Foundation, Command Execution, Streaming, Presentation, Residency & Scale)
- [ ] `pz_services` (Host Services: `InputService` XInput & `AudioService` WASAPI)
- [ ] `benchmarks` (`pz_*_benchmarks`, `pz_m6_benchmarks`, `pz_m7_benchmarks`, `pz_synthetic_scene_app`, `pz_m7_heavy_workload_app`)
- [ ] `tests` (`95` distinct CTest cases: `73` CPU-only `-E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap)"` + `22` GPU `-R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap)"`)
- [ ] Build / CMake / CI
- [ ] Documentation / Community

## Architecture & ADR Impact

<!-- Reference relevant documents in docs/architecture/ (e.g., overview.md, decisions.md, subsystem-boundaries.md). -->

- Does this change introduce or modify an Architecture Decision Record (ADR), subsystem boundary, or lock hierarchy level? (`Yes` / `No` — explain if `Yes`):

## Verification & Testing Checklist

- [ ] Configured and built cleanly with `msvc-debug` (`/W4 /WX`, zero warnings)
- [ ] Configured and built cleanly with `msvc-release` (`/W4 /WX`, zero warnings)
- [ ] Configured and built cleanly with `msvc-asan` (`/W4 /WX`, zero warnings)
- [ ] Passed CPU-only CTest suite (`73` cases via `ctest --preset <preset> -E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap)"`) across `msvc-debug`, `msvc-release`, and `msvc-asan`
- [ ] If touching `pz_graphics` (execution, presentation, streaming, residency, telemetry, or shaders): passed all `22` GPU-dependent tests (`-R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap)"`: `10` `pz_graphics_tests` + `9` `pz_m6_tests` + `3` M7 GPU tests) on a physical D3D12 hardware GPU with zero D3D12 validation errors or leaked objects
- [ ] Added deterministic unit and/or regression tests (verified with `ctest --preset <preset> --repeat until-fail:5` where applicable)

## Clean-Room & Legal Compliance Checklist

- [ ] Contains **no** proprietary SDKs, leaked headers, or decompiled/disassembled commercial code
- [ ] Contains **no** retail binaries, game ROMs/ISOs, console firmware, or copyrighted assets
- [ ] All test payloads, PE32+ fixtures, shaders, and benchmarks are original, clean-room, and self-authored
- [ ] Contributes under **GPL-3.0-or-later** ([`LICENSE`](LICENSE)) and introduces no incompatible third-party code
