# Support

Welcome to Project Zero! Before opening a thread or issue, please use the channels below so maintainers can triage engineering questions and bug reports effectively.

> [!NOTE]
> **Project Scope & Licensing:** Project Zero (`v0.4.0-kernel-compatibility`) is an experimental, clean-room systems runtime research project on Windows x86-64, licensed under **GPL-3.0-or-later** ([`LICENSE`](LICENSE)).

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
- **Performance Report:** Benchmark investigations and measurements for `pz_benchmarks`, `pz_memory_benchmarks`, `pz_exec_benchmarks`, or `pz_kernel_benchmarks`.
- **Security Vulnerabilities:** Do **not** open public issues or discussions. Follow [SECURITY.md](SECURITY.md) for responsible disclosure.

---

## What Is Strictly Out of Scope

Project Zero has **no retail game or commercial application compatibility** at this stage of development.

Please do **not** open discussions or issues asking for:

- Retail game or commercial application compatibility support or troubleshooting
- Commercial game ROMs, ISOs, or copyrighted assets
- Console firmware dumps, decryption keys, or proprietary SDKs

Requests or posts involving proprietary, copyrighted, or retail material will be closed and removed without assistance.
