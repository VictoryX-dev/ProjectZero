# Milestone 10 — Architectural Approval Record

> **Decision:** **APPROVED WITH RECORDED LIMITATIONS**
> **Date of decision:** 2026-12-05
> **Approver:** Engineering lead (lead architect for Phase II). The approver took over the project after Milestone 10 was implemented, verified and tagged, and took no part in its implementation or its verification.
> **Approved baseline:** tag `v0.10.0-dxr-complete` — engineering commit `e1a57ac263c56a879af45d5c3fb366949f456d7a`, public commit `028e9c0fe3d283b984ab3dfdadd98b2888208ffc`, build-input digest `a0c29bb23f9001643f5f6df20ea047c38add2e3b60073520e223355370b647e1` ([release-provenance.md](release-provenance.md)).

---

## 1. Why This Record Exists, and What It Is Not

The Milestone 10 verification report ([milestone-10-verification.md](milestone-10-verification.md)) ends: "Milestone 10 is SIGNED OFF for Lead Architect final approval." No such approval was recorded. The milestone was tagged and later published with the verifier's sign-off only.

This record supplies that decision **after the fact and says so**. It is dated when it was made. It does not claim that an approval existed at tagging time, and the verification report has not been edited. Where this record disagrees with wording in the report, both stand as written: the report is the verifier's evidence, this is the approver's assessment of it.

**Scope of the approval.** Milestone 10 is accepted as a sound architectural baseline on which Phase II may build. That is all it means. It is not a statement about retail game compatibility, about any console system ABI, or about behaviour under real applications — none of which Milestone 10 exercised.

---

## 2. Basis of the Decision

### 2.1 Checks re-performed by the approver

| Check | Result |
| :--- | :--- |
| Full CTest suite, `msvc-release` and `msvc-debug` (2026-12-04) | 114 / 114 passed in each configuration. Built from the Phase II integration branch; see the note on build inputs in the next row. |
| Full CTest suite, `msvc-relwithdebinfo` and `msvc-asan` (2026-12-05) | 114 / 114 passed in each; no AddressSanitizer report. All four configurations were built from the Phase II integration branch, whose build inputs at that point equalled the approved baseline plus at most four inert additions (three comment-only CMake include files and one header that nothing included); no Milestone 1–10 source, test or shader differed from the baseline. |
| Five M10 entries specifically (#110–#114), including the debug-layer and GPU-based-validation flagship smoke | Passed in all four configurations |
| SHA-256 of the two audited host tools, recomputed | Equal to the digests in the verification report (`dxcapsviewer.exe` `C6F672B5…97297C`, `d3dconfig.exe` `34E6AA14…0FA8F0`): the audit left them unmodified and they are the same binaries |
| Compatibility matrix | 53 entries in `src/core/compatibility_matrix.cpp`, mirrored by `compatibility-gaps.md` |
| Evidence artefacts cited by the report | Present: endurance telemetry JSON, benchmark report, two screenshots |
| Change set `v0.9.0-external-compat` → `v0.10.0-dxr-complete` | 27 files added, 23 modified. No Milestone 1–9 test source was modified. The modified files under `src/` and `include/` (18 files, +2,041 / −44 lines) were read hunk by hunk — see 2.3 |
| Acceleration-structure hazard that `ADR-049` exists to prevent | `RaytracingManager` emits a UAV barrier after every build, refit and compaction (six call sites); scratch and results are `256 B`-aligned and retired by fence epoch |
| Hardware-dependency classification of the M10 tests | [milestone-10-test-classification.md](milestone-10-test-classification.md) |
| Publication provenance | Public and engineering build inputs are identical for all ten milestones ([release-provenance.md](release-provenance.md)) |

### 2.2 Evidence accepted from the verification report without re-execution

Re-running these would repeat expensive historical work without changing the decision; they are accepted as reported, and that reliance is a stated limitation (section 4, L4).

- The `5×` repeat-until-fail matrix (2,280 / 2,280 executions across four configurations).
- The 930-second integrated endurance run and its zero-drift memory telemetry.
- Benchmark figures.
- The `clang-tidy` 18.1.8 front-end check.
- The differential triptych and flagship screenshots as *visual* evidence (the differential test itself was re-run and passes).

### 2.3 "Reported correctness fixes"

The approval request asked for the correctness fixes reported during Milestone 10 to be inspected. **The repository contains no itemised record of any.** Milestone 10 is a single commit; its message lists features; the verification report lists no defect found and no fix applied. Individual fixes therefore could not be identified or inspected, and this record does not pretend otherwise.

What could be inspected was every change Milestone 10 made to code that existed before it, which is where a fix — or a regression — would have to be:

- **`GpuMemoryManager::create_buffer`** — new opt-in `initial_raytracing_as_state` (256-byte width alignment, UAV flag, committed rather than placed, initial state `RAYTRACING_ACCELERATION_STRUCTURE`). Existing paths are unchanged when the flag is false.
- **`ExternalDxilIngestor`** — new opt-in acceptance of mesh, amplification and library stages; Geometry/Hull/Domain still rejected. One behaviour change to Milestone 9 code: `reflection_stripped` is no longer set when a statistics part is present. The Milestone 9 tests that cover stripped containers pass.
- **`Win32ShimContext`** — new D3D12/DXGI bridge entries, `CreateEventA`/`CreateEventExW`, and a second kind of event handle used only when the bridge is enabled (see L5). With the bridge disabled, the event functions take the same path as before.
- **`D3d12DeviceContext`, command recording, guest command stream, frame telemetry, differential validator** — additions only (capability probes, new recorder methods, two new opcodes with validation, new telemetry fields, new differential passes).

Nothing in this change set weakens an existing check.

---

## 3. Defects and Inconsistencies Found

None of these affects the correctness of the runtime behaviour Milestone 10 claims. Several affect how accurately the evidence was described.

| ID | Finding | Severity | Disposition |
| :--- | :--- | :---: | :--- |
| **F1** | **"Independent" and "unmodified" overstate two pieces of evidence.** `standalone_win32_d3d12_app.exe` is an in-tree C program written for this project and built freestanding (`/NODEFAULTLIB`); it is "unmodified" only in the sense of using no Project Zero headers. The two Microsoft tools were audited read-only (PE and import tables); they were never executed. No third-party application and no application linked against the C/C++ runtime ran in Milestone 10. | Documentation | Wording corrected in the roadmap, the compatibility matrix and the readiness documents. The verification report is left as written. |
| **F2** | **Mislabelled metric.** `StandaloneD3d12Comparison::d3d12_dxgi_resolved_imports` was assigned the module's *section count*. No test asserted it and no pass/fail decision used it. | Low | **Fixed after the tag**, in a corrective commit made together with this record (2026-12-05): the field now counts the symbols imported from `d3d12.dll` and `dxgi.dll`, and test #113 asserts it. Not part of `v0.10.0`. |
| **F3** | **Silent conditional in test #113.** The host-tool audit runs only if the tool files exist and makes no assertion otherwise, so on a machine without them the test passes without auditing anything. On the reference machine both exist. | Low | **Addressed after the tag** (2026-12-05), additively: three new CTest entries `M10HostBinaryAuditTest.*` audit the in-tree sample on every build, treat a missing file as an error, and report `SKIPPED` when neither host tool is installed. They create no graphics device. Test #113 itself is unchanged. Not part of `v0.10.0`. |
| **F4** | **The auditor counts every import-by-ordinal as unresolved**, even one the registry has registered. Its unresolved totals are therefore upper bounds. The error is in the conservative direction. | Low | Open. Superseded by the Phase II gate `G2` evaluator, which resolves ordinals through the registry. |
| **F5** | The report states "0 edits to existing M1–M9 test sources". True of test sources; `tests/exec/payloads/CMakeLists.txt` (a build list) gained 24 lines to build the new payload. | Note | Recorded. |
| **F6** | **Stale status documents.** After the tag, the roadmap still described Milestone 10 as in progress, the retail-readiness audit and three Milestone-6-era documents still described DXR as deferred, and prevention-matrix row 14 still read "deferred". | Documentation | Corrected in a corrective commit made together with this record (2026-12-05). |
| **F7** | **Contradictory matrix wording.** `gfx.unsupported_shader_stages_or_opcodes` named mesh, amplification and raytracing stages as rejected while three other entries list them as supported. The rejection applies to `PZSH` IR, not to external DXIL. | Documentation | Entry reworded in source and mirror. No support level changed; still 53 entries. |
| **F8** | **A private agent-instruction file was tracked in engineering history since Milestone 1**, contrary to the project's own rule. It never reached public history (verified, [release-provenance.md](release-provenance.md) section 4). | Process | Removed from tracking going forward; ignore rules added. History is not rewritten. |
| **F9** | Public CI describes all five M10 suites as requiring physical DXR/mesh hardware. One needs no physical GPU and two are feature-capable on a current software rasterizer. | Documentation | Classified; correction communicated to the publication role. |

---

## 4. Limitations of This Approval

- **L1 — Synthetic workloads only.** Every Milestone 10 result comes from in-tree tests, shaders and applications written to exercise the runtime. How DXR, mesh shading and VRS behave under a real engine's usage is unknown until Phase II gates run on real applications.
- **L2 — One hardware configuration.** AMD Ryzen 9 9950X3D and AMD Radeon RX 9070 XT. No NVIDIA, Intel, integrated or memory-constrained system.
- **L3 — One toolchain.** MSVC. `clang-cl` builds are unverified.
- **L4 — Partial re-execution.** The approver re-ran the suite once per configuration. The repeat matrix, the endurance run and the benchmarks are accepted from the verifier's report (2.2).
- **L5 — Bridge-mode events bypass the kernel handle table.** With the D3D12 bridge enabled, `CreateEvent*` returns a real host event handle so that `ID3D12Fence::SetEventOnCompletion` accepts it. Those handles are tracked for cleanup but are outside guest handle accounting and budgets. Acceptable for the bridge as scoped by `ADR-052`; to be revisited by the Phase II DXGI bridge.
- **L6 — Verifier independence was by role.** Implementation and verification were separate roles within one development effort, not separate organisations. This approval is the first review by someone outside that effort, and it re-executed only part of the evidence.
- **L7 — No defect log.** See 2.3. From Milestone 11-A onward, every verification report lists each defect found, its severity and the commit that fixed it, so that the next approval can inspect them.
- **L8 — Not a compatibility claim.** No console ABI, no runtime-linked guest, no retail container, no Class 7 coherency. See [retail-readiness-blockers.md](../architecture/retail-readiness-blockers.md).

---

## 5. Regression Baseline Going Forward

- **Milestone 10 baseline:** 114 CTest entries, all passing on `msvc-debug`, `msvc-release`, `msvc-relwithdebinfo` and `msvc-asan` on the reference machine.
- **After the corrections recorded here** (F2, F6, F7 — one metric, one added assertion, documentation and two matrix strings): 114 / 114 on `msvc-release` and `msvc-debug` (2026-12-05).
- **After the F3 follow-up and the first Phase II merge** (2026-12-05): 174 CTest entries — the 114 above, 3 CPU-only host-audit entries, 57 application-gate entries.
- Phase II adds tests; it does not remove or relax any of these 114.

## 6. Follow-Ups Owned by Engineering

| Item | From | Target |
| :--- | :--- | :--- |
| Explicit skip and split for the host-tool audit in test #113 | F3 | Done 2026-12-05 (`tests/m10/m10_host_binary_audit_cpu_tests.cpp`) |
| Opt-in, clearly labelled software-adapter test mode | Test classification | Milestone 11-A verification |
| Defect log in every verification report | L7 | Milestone 11-A onward |
| Re-examine bridge-mode event handles under the DXGI bridge | L5 | Milestone 11-A |
| First results on a second GPU vendor | L2 | Milestone 14, earlier if hardware is available |
