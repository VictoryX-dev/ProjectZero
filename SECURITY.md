# Security Policy

## Scope & Threat Model

> [!WARNING]
> **Project Zero's `pz_exec` native execution harness is an experimental systems research runtime — it is NOT a security sandbox (`ADR-014`).**
>
> **Do NOT use Project Zero to load or execute untrusted, unknown, commercial, or proprietary binaries.**

### Why `pz_exec` Is Not a Security Boundary

Under `ADR-013` and `ADR-014`, Project Zero's `pz_exec` executes guest x86-64 code natively in-process on the host CPU using `DirectIdentity` virtual addressing. While Project Zero enforces strict memory-hygiene invariants—including:

- Zero persistent or transient `RWX` (`PAGE_EXECUTE_READWRITE`) allocations (`ADR-014`)
- Cross-alias `W^X` enforcement via `PhysicalBackingDesc::enforce_wx` (`ADR-017`)
- PE32+ header and bounds validation hardened against mutated inputs
- Isolated FLS-backed `ExecutionContext` without TEB tampering (`ADR-016`) and PE32+ Static TLS Donor Bank (`StaticTlsSlotBank`, `pz_tls_donor_0..7.dll`) with zero TEB tampering and zero code patching
- `RtlAddFunctionTable` SEH unwind registration (`ADR-017`)
- Disposable child-process execution for native execution and fault tests (`CreateProcessW`)
- Honest reporting of host process mitigations (`ACG`, `CFG`, `CET`, `MicrosoftSignedOnly`, `VBS`) via `query_process_mitigations()`

**none of these mechanisms isolate untrusted machine code from the host process or host OS.** Any natively executed guest payload runs with the privileges of the host process.

Likewise, `SandboxedFileSystem`'s path containment (`GetFinalPathNameByHandleW` post-open verification) provides **synthetic guest I/O isolation** to keep synthetic test workloads scoped to a designated guest root—it is **not** an OS-level security sandbox capable of containing untrusted native code.

Accordingly, **"guest code can escape the runtime or call host OS facilities"** is outside the threat model and is **not** a supported vulnerability class.

In-scope security issues include:

- Memory corruption, integer overflows, or out-of-bounds reads/writes in Project Zero's parsers (such as the PE32+ parser including `.didat` delay-load imports and forwarded exports, `PZSH` shader IR parser in `ShaderTranslator`, precompiled DXIL / `PSV0` parser in `ExternalDxilIngestor`, `IMA-ADPCM` decoder, or `PZSV` atomic save container parser / `FNV-1a64` CRC validation in `SaveContainerService`), memory manager, kernel object/handle services, `pz_win32_shim`, or build/test tooling when processing malformed inputs prior to execution.
- Regressions violating Project Zero's documented `W^X` invariants (`ADR-014`, `ADR-017`).

---

## Supported Versions

| Version / Branch | Status | Notes |
| :--- | :--- | :--- |
| `v0.11.0-boot-candidate.2` / `master` | Pre-release (unverified checkpoint) | Active development (`HEAD`) — application-driven compatibility work |
| `v0.10.0-dxr-complete` | Supported | Latest verified milestone — Phase I architecture complete |
| `v0.9.0-external-compat` | Unsupported | Superseded by `v0.10.0-dxr-complete` |
| `v0.8.0-translation-compat` | Unsupported | Superseded by `v0.9.0-external-compat` |
| `v0.7.0-scale-compatibility` | Unsupported | Superseded by `v0.8.0-translation-compat` |
| `v0.6.0-graphics-execution` | Unsupported | Superseded by `v0.7.0-scale-compatibility` |
| `v0.5.0-graphics-foundation` | Unsupported | Superseded by `v0.6.0-graphics-execution` |
| `v0.4.0-kernel-compatibility` | Unsupported | Superseded by `v0.5.0-graphics-foundation` |
| `v0.3.0-native-execution` | Unsupported | Superseded by `v0.4.0-kernel-compatibility` |
| `v0.2.0-memory-core` | Unsupported | Superseded by `v0.3.0-native-execution` |
| `v0.1.0-foundation-zero` | Unsupported | Superseded by `v0.2.0-memory-core` |

---

## Reporting a Vulnerability

Please **do not** disclose security vulnerabilities, parser exploits, or memory-safety bugs in public GitHub Issues or Discussions.

### Disclosure Channel

- **Preferred:** Use **GitHub Private Vulnerability Reporting / Security Advisories** on the repository (`https://github.com/VictoryX-dev/ProjectZero/security/advisories`) once enabled.
- If Private Vulnerability Reporting is not yet enabled on the repository, contact the repository maintainers privately via GitHub before posting any public details.

### What to Include

To help maintainers reproduce and triage your report quickly, please include:

1. **Affected Target & Commit:** Subsystem (`pz_core`, `pz_platform_vm`, `pz_memory`, `pz_exec`, `pz_win32_shim`, `pz_kernel`, `pz_graphics`, `pz_services`), file paths, and commit hash / tag (e.g., `v0.10.0-dxr-complete`).
2. **Environment Details:** Windows build, MSVC 2022 version, Windows SDK `dxc.exe` version, CMake preset (`msvc-debug`, `msvc-release`, `msvc-asan`), and D3D12 hardware GPU adapter/driver (if reporting a `pz_graphics` issue; `pz_graphics_tests`, `pz_m6_tests`, `pz_m7_tests`, `pz_m8_tests`, `pz_m9_tests`, `pz_synthetic_scene_app`, `pz_m7_heavy_workload_app`, `pz_m8_app_harness`, `pz_m8_complex_app_runner`, `pz_m9_app_harness`, and `pz_m9_external_app_runner` require `dxc.exe` and a physical D3D12 GPU).
3. **Minimal Reproducer:** A minimal synthetic test case (for example, malformed PE32+ input bytes or unit test snippet) — **never** include retail binaries or proprietary files.
4. **Observed Output:** Sanitizer report (`msvc-asan`), crash dump summary, or CTest failure output.

### Coordination Policy

Please allow maintainers reasonable time to investigate, verify, and patch confirmed parser or memory-safety vulnerabilities prior to any public disclosure.
