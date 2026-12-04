# Support

Welcome to Project Zero! Before opening a thread or issue, please use the channels below so maintainers can triage engineering questions and bug reports effectively.

> [!NOTE]
> **Project Scope & Licensing:** Project Zero (`v0.10.0-dxr-complete`) is an experimental, clean-room systems runtime research project on Windows x86-64, licensed under **GPL-3.0-or-later** ([`LICENSE`](LICENSE)).
>
> As of `v0.10.0-dxr-complete`, the test suite comprises **114 distinct CTest cases** (`78` CPU-only cases across `pz_core`, `pz_platform_vm`, `pz_memory`, `pz_exec`, `pz_kernel`, `pz_services` (XInput/WASAPI/spatial & `IMA-ADPCM` audio/`SaveContainerService`/`SystemInfoService`), `pz_win32_shim`, M7 CPU-only tests, `3` M8 CPU-only `M8ExeImportsSaveDiagTest.*` tests, and `2` M9 CPU-only tests `M9PeDelayForwardWin32Test.*` & `M9SpatialAdpcmAudioTest.*` via `-E "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"`, plus `36` GPU-dependent cases via `-R "^(Graphics|M6|M7Scale|M7ResidencyAndBudgetTest\.MultiHeap|M8(Shader|Formats|MultiGb)|M9(Dxil|FullBudget)|M10)"`: `10` `pz_graphics_tests` + `9` `pz_m6_tests` + `3` M7 GPU tests + `6` M8 GPU tests + `3` M9 GPU tests + `5` M10 DXR / mesh / VRS / feedback / barrier / flagship tests for `pz_graphics`). Building requires Windows SDK `dxc.exe` (also used live at runtime by `ShaderTranslator` and `ExternalDxilIngestor`), and executing `pz_graphics_tests`, `pz_m6_tests`, `pz_m7_tests`, `pz_m8_tests`, `pz_m9_tests`, `pz_m10_tests`, `pz_graphics_benchmarks`, `pz_m6_benchmarks`, `pz_m7_benchmarks`, `pz_m8_benchmarks`, `pz_m9_benchmarks`, `pz_m10_benchmarks`, `pz_synthetic_scene_app`, `pz_m7_heavy_workload_app`, `pz_m8_app_harness`, `pz_m8_complex_app_runner`, `pz_m9_external_app_runner`, or `pz_m10_flagship_runner` requires a physical Direct3D 12 hardware GPU.

---

## Where to Ask Questions

- **GitHub Discussions ([VictoryX-dev/ProjectZero/discussions](https://github.com/VictoryX-dev/ProjectZero/discussions)):**
  - **Q&A:** Questions about building with CMake/Ninja/MSVC, running presets (`msvc-debug`, `msvc-release`, `msvc-asan`), or navigating the codebase.
  - **Technical Discussions:** Questions or discussions regarding architecture blueprints (`docs/architecture/`), memory/execution models, Win64 ABI details, and ADRs.

---

## Where to File Issues

Please use the structured templates in [`.github/ISSUE_TEMPLATE/`](.github/ISSUE_TEMPLATE/) (blank issues are disabled):

- **Bug Report:** Reproducible runtime crashes, build failures, `/W4 /WX` compiler errors, ASan findings, or CTest failures.
- **Feature Request:** Architectural or engineering proposals aligned with Project Zero's clean-room roadmap.
- **Performance Report:** Benchmark investigations and measurements for `pz_benchmarks`, `pz_memory_benchmarks`, `pz_exec_benchmarks`, `pz_kernel_benchmarks`, `pz_graphics_benchmarks`, `pz_m6_benchmarks`, `pz_m7_benchmarks`, `pz_m8_benchmarks`, `pz_m9_benchmarks`, `pz_m10_benchmarks`, `pz_synthetic_scene_app`, `pz_m7_heavy_workload_app`, `pz_m8_app_harness`, `pz_m8_complex_app_runner`, `pz_m9_app_harness`, or `pz_m9_external_app_runner` (physical D3D12 GPU required for `pz_graphics_benchmarks`, `pz_m6_benchmarks`, `pz_m7_benchmarks`, `pz_m8_benchmarks`, `pz_m9_benchmarks`, `pz_m10_benchmarks`, `pz_synthetic_scene_app`, `pz_m7_heavy_workload_app`, `pz_m8_app_harness`, `pz_m8_complex_app_runner`, `pz_m9_app_harness`, and `pz_m9_external_app_runner`).
- **Security Vulnerabilities:** Do **not** open public issues or discussions. Follow [SECURITY.md](SECURITY.md) for responsible disclosure.

---

## What Is Strictly Out of Scope

Project Zero has **no retail game or commercial application compatibility** at this stage of development.

Please do **not** open discussions or issues asking for:

- Retail game or commercial application compatibility support or troubleshooting
- Commercial game ROMs, ISOs, or copyrighted assets
- Console firmware dumps, decryption keys, or proprietary SDKs

Requests or posts involving proprietary, copyrighted, or retail material will be closed and removed without assistance.
