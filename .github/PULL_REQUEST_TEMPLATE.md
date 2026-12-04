## Summary

<!-- Describe what this PR changes and why. Keep diffs focused on a single subsystem or well-defined concern. -->

## Subsystem(s) Affected

- [ ] `pz_core` / `pz_platform_vm` (Core / Foundation)
- [ ] `pz_memory` (Memory Core)
- [ ] `pz_exec` (Native Execution / ABI)
- [ ] `benchmarks`
- [ ] `tests`
- [ ] Build / CMake / CI
- [ ] Documentation / Community

## Architecture & ADR Impact

<!-- Reference relevant documents in docs/architecture/ (e.g., overview.md, decisions.md, subsystem-boundaries.md). -->

- Does this change introduce or modify an Architecture Decision Record (ADR), subsystem boundary, or lock hierarchy level? (`Yes` / `No` — explain if `Yes`):

## Verification & Testing Checklist

- [ ] Configured and built cleanly with `msvc-debug` (`/W4 /WX`, zero warnings)
- [ ] Configured and built cleanly with `msvc-release` (`/W4 /WX`, zero warnings)
- [ ] Configured and built cleanly with `msvc-asan` (`/W4 /WX`, zero warnings)
- [ ] Passed `ctest --preset msvc-debug`, `ctest --preset msvc-release`, and `ctest --preset msvc-asan`
- [ ] Added deterministic unit and/or regression tests (verified with `ctest --preset <preset> --repeat until-fail:5` where applicable)

## Clean-Room & Legal Compliance Checklist

- [ ] Contains **no** proprietary SDKs, leaked headers, or decompiled/disassembled commercial code
- [ ] Contains **no** retail binaries, game ROMs/ISOs, console firmware, or copyrighted assets
- [ ] All test payloads, PE32+ fixtures, and benchmarks are original, clean-room, and self-authored
- [ ] Acknowledges that repository licensing is currently pending maintainer approval and introduces no incompatible third-party code
