# Contributing to Project Zero

Thank you for your interest in contributing to **Project Zero**. Project Zero is an experimental, clean-room systems runtime research project built from first principles on **Windows x86-64** (`v0.10.0-dxr-complete`).

> [!IMPORTANT]
> **Licensing (`GPL-3.0-or-later`):** Project Zero is licensed under the **GNU General Public License v3.0 or later** (`SPDX-License-Identifier: GPL-3.0-or-later`; see [`LICENSE`](LICENSE)). All contributions are accepted under `GPL-3.0-or-later`, and all existing third-party notices and license headers must be preserved. Do not incorporate incompatible or proprietary dependencies without prior maintainer review.

---

## Engineering Standards

Every contribution to Project Zero is held to strict systems-engineering standards:

- **First-Principles Systems Engineering:** Designs must reflect measured OS, hardware, and ABI realities rather than assumptions. Follow the evidence taxonomy (`[VERIFIED]`, `[INFERRED]`, `[UNKNOWN]`) documented in [decisions.md](docs/architecture/decisions.md) (`ADR-007`).
- **Modern C++23 (`MSVC 2022`):** Target C++23 on Windows x86-64 with warnings treated as errors (`/W4 /WX` via `PZ_WARNINGS_AS_ERRORS=ON`).
- **Zero Undefined Behavior:** Code must pass cleanly under Debug, Release, and AddressSanitizer (`msvc-asan`) builds with zero compiler warnings or sanitizer findings.
- **Explicit Ownership & Error Handling:** Use explicit resource lifetimes and `std::expected`-based error propagation at runtime boundaries (`ADR-006`). Avoid hidden global state, speculative lock-free structures (`ADR-004`), and violations of the global lock hierarchy (`ADR-010`, `ADR-017`).
- **W^X & Security Discipline:** Never map persistent or transient `RWX` (`PAGE_EXECUTE_READWRITE`) memory (`ADR-014`). Note that `pz_exec` is an experimental native execution harness and **not** a security sandbox—see [SECURITY.md](SECURITY.md).
- **Deterministic Tests:** Every change must be backed by deterministic unit and/or regression tests using GoogleTest and CTest. Avoid flaky timing-based assertions or external network dependencies.

---

## Architecture Documentation

Before proposing or implementing changes, review the architecture specifications and Architecture Decision Records (ADRs) in [`docs/architecture/`](docs/architecture/):

- [overview.md](docs/architecture/overview.md) — Project scope, system overview, and subsystem map
- [decisions.md](docs/architecture/decisions.md) — Accepted ADRs (`ADR-001` through the current milestone)
- [subsystem-boundaries.md](docs/architecture/subsystem-boundaries.md) — Explicit subsystem ownership and dependency boundaries
- [memory-model.md](docs/architecture/memory-model.md) — Virtual/physical memory model, aliasing, and coherency
- [concurrency-model.md](docs/architecture/concurrency-model.md) — Lock hierarchy and thread-safety invariants
- [graphics-model.md](docs/architecture/graphics-model.md) — Graphics command architecture blueprint
- [development-roadmap.md](docs/architecture/development-roadmap.md) — Milestone progression

---

## Building & Running the Test Suite

### Prerequisites

- **OS:** Windows 10 / 11 (x86-64)
- **Toolchain:** Visual Studio 2022 (MSVC `cl.exe` and MASM64 `ml64.exe`) and Windows SDK DirectX Shader Compiler (`dxc.exe`)
- **Graphics Hardware (for `pz_graphics_tests` / `pz_m6_tests` / `pz_m7_tests` / `pz_m8_tests` / `pz_m9_tests` / `pz_graphics_benchmarks` / `pz_m6_benchmarks` / `pz_m7_benchmarks` / `pz_m8_benchmarks` / `pz_m9_benchmarks` / `pz_synthetic_scene_app` / `pz_m7_heavy_workload_app` / `pz_m8_app_harness` / `pz_m8_complex_app_runner` / `pz_m9_app_harness` / `pz_m9_external_app_runner`):** Direct3D 12-capable physical GPU (plus Windows *Graphics Tools* optional feature for D3D12 Debug Layer / GBV)
- **Build System:** CMake **3.28+** and **Ninja**
- **Test Framework:** GoogleTest & CTest (configured automatically via CMake)

Run commands from an **x64 Native Tools Command Prompt for VS 2022** (or a shell initialized with `vcvars64.bat`).

### Configure, Build, and Test Presets

Project Zero defines standard presets in [`CMakePresets.json`](CMakePresets.json). All pull requests are expected to pass the full test suite (**114 distinct CTest cases** as of `v0.10.0-dxr-complete`: `78` CPU-only cases across `pz_core`, `pz_platform_vm`, `pz_memory`, `pz_exec`, `pz_kernel`, `pz_services` (XInput/WASAPI/spatial & `IMA-ADPCM` audio/`SaveContainerService`/`SystemInfoService`), `pz_win32_shim`, M7 CPU-only tests, `3` M8 CPU-only `M8ExeImportsSaveDiagTest.*` tests, and `2` M9 CPU-only tests (`M9PeDelayForwardWin32Test.*` and `M9SpatialAdpcmAudioTest.*`), plus `36` GPU-dependent cases — `10` `pz_graphics_tests` + `9` `pz_m6_tests` + `3` M7 GPU tests + `6` M8 GPU tests + `3` M9 GPU tests + `5` M10 GPU tests) across Debug, Release, and ASan presets:

> [!NOTE]
> `pz_graphics`, `pz_services`, `pz_win32_shim`, `pz_tls_donor_0..7.dll`, offline `dxc.exe` HLSL shaders, live `IDxcCompiler3` `ShaderTranslator` (`PZSH` IR -> DXIL), `ExternalDxilIngestor`, `pz_m9_external_dxil`, `pz_m6_benchmarks`, `pz_m7_benchmarks`, `pz_m8_benchmarks`, `pz_m9_benchmarks`, `pz_m10_benchmarks`, `pz_synthetic_scene_app`, `pz_m7_heavy_workload_app`, `pz_m8_app_harness`, `pz_m8_complex_app_runner`, `pz_m9_app_harness`, and `pz_m9_external_app_runner` compile on any Windows x64 toolchain with `dxc.exe`, while executing the `36` GPU-dependent `^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)` tests (`10` `pz_graphics_tests` + `9` `pz_m6_tests` + `3` M7 GPU tests + `6` M8 GPU tests + `3` M9 GPU tests + `5` M10 GPU tests) requires a D3D12 hardware GPU (`allow_software_warp_fallback` defaults to `false`). On GPU-less machines or VMs, run the `78` CPU-only cases explicitly with `ctest --preset <preset> -E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)" --output-on-failure` (and list or run GPU-dependent tests with `-R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"`).

#### MSVC Debug (`msvc-debug`)

```powershell
cmake --preset msvc-debug
cmake --build --preset msvc-debug
ctest --preset msvc-debug
```

#### MSVC Release (`msvc-release`)

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
```

#### MSVC AddressSanitizer (`msvc-asan`)

```powershell
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan
```

### Determinism & Stress Verification

To verify that tests are deterministic and free of race conditions or flaky state, run repeated CTest passes:

```powershell
ctest --preset msvc-debug --repeat until-fail:5
ctest --preset msvc-release --repeat until-fail:5
ctest --preset msvc-asan --repeat until-fail:5
```

---

## Pull Request Expectations

1. **Focused Diffs:** Keep pull requests tightly scoped to a single subsystem, bug fix, or architectural change. Avoid unrelated formatting churn.
2. **Tests Required:** Include unit and regression tests for all new functionality and bug fixes. Bug fixes should include a regression test that fails prior to the fix.
3. **Zero Warnings & Clean Sanitizer Runs:** Verify clean builds and passing tests under `msvc-debug`, `msvc-release`, and `msvc-asan` with `/W4 /WX` enabled.
4. **Architecture Alignment:** Respect subsystem boundaries and lock hierarchy rules. If your change introduces or alters an architectural invariant, document it alongside the relevant ADR in `docs/architecture/decisions.md`.
5. **Complete the PR Template:** Fill out all sections and checklists in [`.github/PULL_REQUEST_TEMPLATE.md`](.github/PULL_REQUEST_TEMPLATE.md).

---

## Clean-Room & Legal Policy

Project Zero is strictly **clean-room**:

- **Never** submit, reference, or incorporate retail game binaries, ISOs, console firmware, decryption keys, or copyrighted game assets.
- **Never** submit or depend on proprietary console SDKs, leaked headers, or decompiled/disassembled commercial code.
- **All** synthetic test payloads, PE32+ fixtures, and benchmarks must be original and self-authored.

Submissions violating this policy will be rejected and removed immediately.
