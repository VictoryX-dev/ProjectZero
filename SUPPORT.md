# Support

Welcome to Project Zero! Before opening a thread or issue, please use the channels below so maintainers can triage engineering questions and bug reports effectively.

> [!NOTE]
> **Project Scope & Licensing:** Project Zero (`v0.5.0-graphics-foundation`) is an experimental, clean-room systems runtime research project on Windows x86-64, licensed under **GPL-3.0-or-later** ([`LICENSE`](LICENSE)).
>
> As of `v0.5.0-graphics-foundation`, the test suite comprises **78 CTest cases** (`68` CPU-only cases across `pz_core`, `pz_platform_vm`, `pz_memory`, `pz_exec`, and `pz_kernel`, plus `10` GPU-dependent `pz_graphics_tests` cases for `pz_graphics`). Building requires Windows SDK `dxc.exe`, and executing `pz_graphics_tests` or `pz_graphics_benchmarks` requires a physical Direct3D 12 hardware GPU.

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
- **Performance Report:** Benchmark investigations and measurements for `pz_benchmarks`, `pz_memory_benchmarks`, `pz_exec_benchmarks`, `pz_kernel_benchmarks`, or `pz_graphics_benchmarks` (physical D3D12 GPU required for `pz_graphics_benchmarks`).
- **Security Vulnerabilities:** Do **not** open public issues or discussions. Follow [SECURITY.md](SECURITY.md) for responsible disclosure.

---

## What Is Strictly Out of Scope

Project Zero has **no retail game or commercial application compatibility** at this stage of development.

Please do **not** open discussions or issues asking for:

- Retail game or commercial application compatibility support or troubleshooting
- Commercial game ROMs, ISOs, or copyrighted assets
- Console firmware dumps, decryption keys, or proprietary SDKs

Requests or posts involving proprietary, copyrighted, or retail material will be closed and removed without assistance.
