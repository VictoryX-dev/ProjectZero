# Milestone 10 — Hardware Dependency Classification of the Five M10 CTest Entries

> **Issued:** 2026-12-05 by the engineering lead. **Baseline:** `v0.10.0-dxr-complete` (engineering `e1a57ac263c56a879af45d5c3fb366949f456d7a`, public `028e9c0fe3d283b984ab3dfdadd98b2888208ffc`).
> **Question answered:** public CI defers all five `M10*` CTest entries as "GPU-dependent" (78 CPU-only executed / 36 deferred / 114 total). Does each of them need a physical GPU, can it run on the Windows software rasterizer (WARP), or does it need no GPU at all?
> **Method:** source inspection of each test and of the device-selection path it reaches, plus one measured experiment on the reference machine. Nothing in this document changes a test or relaxes hardware validation.

---

## 1. What decides whether a test can run without a physical GPU

Two independent things, and they must not be confused:

1. **Runtime device policy.** `D3d12DeviceContext::create` (`src/graphics/d3d12_device.cpp`) skips every adapter with `DXGI_ADAPTER_FLAG_SOFTWARE` and returns `PlatformWin32` if no hardware adapter yields a device. WARP is used only when the caller sets `D3d12DeviceConfig::allow_software_warp_fallback = true`. No test, benchmark or application in the repository sets it. Every test that creates its device through `GraphicsRuntime` therefore **fails closed on a machine without a hardware adapter, whatever WARP could do.** This is deliberate: a software rasterizer must never be mistaken for hardware validation.
2. **Feature tiers of the adapter.** Whether the adapter reports the DXR, mesh-shader, VRS, sampler-feedback and enhanced-barrier tiers a test asserts.

**Measured on the reference machine (2026-12-05).** `d3d10warp.dll` file version `10.0.26100.9818`, adapter "Microsoft Basic Render Driver", Feature Level 12_0 device created successfully:

| Capability | Hardware (RX 9070 XT) | WARP `10.0.26100.9818` |
| :--- | :---: | :---: |
| `RaytracingTier` | 1.1 | 1.1 |
| `MeshShaderTier` | 1 | 1 |
| `VariableShadingRateTier` | 2 | **1** |
| `SamplerFeedbackTier` | 1.0 | 1.0 |
| `EnhancedBarriersSupported` | yes | yes |
| Highest shader model | 6.6 | 6.6 |

These are properties of that WARP build. A hosted CI runner ships its own WARP build; its tiers have **not** been measured.

**Experiment.** Tests #110–#112 were rebuilt locally (`msvc-release`) with one temporary line selecting the WARP adapter (`allow_software_warp_fallback = true`, `preferred_adapter_index` = the software adapter), run, and the change was reverted; it was never committed. Results are in the table below. Test #112's failure message, "host GPU does not support Tier-2 Variable Rate Shading Image", confirms the software adapter was the one in use.

---

## 2. Classification

| # | CTest entry | What it initializes | Requirements asserted | Classification |
| :-: | :--- | :--- | :--- | :--- |
| 110 | `M10DxrBlasTlasSbtTest.AlignmentValidationCompactionFenceGateAndDispatchRays` | `GraphicsRuntime` (debug layer on), `RaytracingManager`, DXIL library `m10_dxr_reflections_lib.dxil` built by `dxc` | Raytracing supported, inline `RayQuery` supported, tier ≥ 1.1, zero `InfoQueue` errors | **Hardware adapter required by device policy.** Feature-capable on WARP: **passed** in the WARP experiment. Not CPU-only. |
| 111 | `M10MeshVrsFeedbackBarriersTest.MeshPipelineVrsEnhancedBarriersAndSamplerFeedbackGate` | `GraphicsRuntime` (debug layer on), `AdvancedGraphicsManager`, three `m10_meshlet_cull_*.dxil` shaders | Mesh tier ≥ 1, VRS tier ≥ 1, enhanced barriers; sampler feedback is capability-gated (either branch is asserted) | **Hardware adapter required by device policy.** Feature-capable on WARP: **passed** in the WARP experiment. Not CPU-only. |
| 112 | `M10DifferentialDxrMeshTest.AllFourPassesPassZeroFallbacksUnderStrictExactOnly` | `GraphicsRuntime`, `RaytracingManager`, `AdvancedGraphicsManager`, differential validator (guest path vs. native reference) | All passes bit-exact, zero fallbacks; the suite needs a VRS **Tier 2** shading-rate image | **Physical GPU required.** **Failed** deterministically in the WARP experiment (VRS Tier 1 only). |
| 113 | `M10IndependentBinaryAndFlagshipTest.ReadOnlyAuditOfHostD3d12BinariesAndStandaloneComparison` | (a) memory, loader, kernel and shim objects — no graphics device; read-only PE/import audit of `dxcapsviewer.exe` and `d3dconfig.exe` **if they exist**; (b) runs `standalone_win32_d3d12_app.exe` natively and under the loader | (a) PE parsed, imports counted; (b) both runs succeed and their checksums match | **Mixed. No physical GPU feature is required.** Part (a) is CPU-only. Part (b) needs *a* D3D12 adapter: the application itself calls `EnumAdapters1(0)`, creates a Feature Level 12_0 device and a COPY queue, and copies a buffer. It never goes through the runtime's device policy, so on a machine without a GPU it would get the software adapter. Expected to run on WARP; **not measured** (the reference machine cannot hide its GPUs from adapter index 0). |
| 114 | `M10IndependentBinaryAndFlagshipTest.IntegratedFlagshipSmokeWithDebugLayerAndGbvClean` | `M10IntegratedApp::run`: full graphics runtime with debug layer and GPU-based validation, DXR, mesh shaders, VRS (Tier 2 path is capability-gated), residency, audio, saves | Passed summary, zero fallbacks, zero `InfoQueue` errors, non-black first frame, TLAS updates, BLAS compactions and `DispatchRays` calls all > 0 | **Hardware adapter required by device policy.** `M10FlagshipConfig` exposes no adapter selection, so WARP capability is **not measured**. Treat as physical-GPU. |

**Build-time dependency shared by all five:** the `m10_*.dxil` shaders are compiled with `dxc` during the build. That is a toolchain requirement, not a GPU requirement, and it is satisfied on the hosted runner (the public build step is green).

**Summary.** None of the five is CPU-only as written. One (#112) needs physical hardware by feature tier. Three (#110, #111, #114) are refused on software adapters by the runtime's own policy; two of those are demonstrably feature-capable on a current WARP. One (#113) needs no physical GPU and is deferred today only because its name matches the `M10` filter.

---

## 3. Consequences for public CI

Hardware validation coverage is unchanged by everything below: the full 114-entry suite continues to run on the physical reference GPU under the debug layer for every milestone.

1. **The 78 / 36 split is a correct description of what runs today** and may stay as published. The stated reason should be corrected. It is not true that all five M10 suites "require physical D3D12 DXR/mesh hardware"; accurate wording is: *"four M10 suites create their device through the runtime, which rejects software adapters by design; one of them additionally needs VRS Tier 2 hardware."*
2. **#113 can be moved out of the deferred set.** Replace the trailing `M10` alternative of the CTest filter with
   `M10(Dxr|Mesh|Differential)|M10IndependentBinaryAndFlagshipTest\.IntegratedFlagship`
   which keeps #110, #111, #112 and #114 deferred and lets #113 run. Because part (b) has not been measured on a GPU-less machine, introduce it as a non-blocking step first (`continue-on-error: true`), observe one run, then make it blocking and update the counts to 79 executed / 35 deferred. Do not describe it as "CPU-only" — it executes on the runner's software D3D12 adapter. On a runner that has neither audited tool installed, part (a) performs no assertions (see section 4, item 1).
3. **Do not enable WARP for #110, #111 or #114 from the CI side.** There is no supported switch, and adding one in a workflow would bypass the runtime's device policy.

---

## 4. Engineering follow-ups recorded (not publication work)

1. **Silent conditional in #113.** The host-tool audit is wrapped in `if (std::filesystem::exists(...))` with no `else`. Where neither tool is installed, the test passes without having audited anything. **Addressed 2026-12-05, after the baseline, without changing #113:** `tests/m10/m10_host_binary_audit_cpu_tests.cpp` adds three CTest entries, `M10HostBinaryAuditTest.*`. They build the same memory, loader, kernel and shim objects as part (a) and create no graphics device: one audits the in-tree `standalone_win32_d3d12_app.exe` (always present), one requires a missing file to be an error, and one audits whichever of the two host tools is installed and reports `SKIPPED` when neither is. **These three are CPU-only** and belong in the executed set on a hosted runner; the filter proposed in section 3 already lets them run. They are not part of `v0.10.0` and do not change the 114-entry counts published for it.
2. **Opt-in software-adapter test mode.** Tests #110 and #111 pass on WARP `10.0.26100.9818`. An explicit, off-by-default test-harness option that selects the software adapter and **labels every result as software-rasterized** would let hosted CI execute a meaningful part of the graphics suites, and later the Phase II application gates G5–G7, without weakening the hardware gate. It must not be a silent fallback and must not change the runtime default.
3. **Flagship adapter selection.** `M10FlagshipConfig` cannot select an adapter, so #114 cannot be measured on WARP at all.

These are tracked with the Milestone 11-A verification work.
