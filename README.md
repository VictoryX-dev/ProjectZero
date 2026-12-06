<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/assets/wordmark.svg" />
    <source media="(prefers-color-scheme: light)" srcset=".github/assets/wordmark-light.svg" />
    <img alt="Project Zero" src=".github/assets/wordmark.svg" width="560" />
  </picture>
</p>

<h3 align="center">Built from zero. Engineered for native execution. Designed for correctness, compatibility and performance.</h3>

<p align="center">
  <em>The architecture is complete. The real challenge begins. Now: application-driven compatibility.</em>
</p>

<p align="center">
  <a href="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml"><img alt="CI — Windows x64 MSVC" src="https://github.com/VictoryX-dev/ProjectZero/actions/workflows/ci.yml/badge.svg" /></a>
  <img alt="Phase I: 10 / 10 Milestones Complete" src="https://img.shields.io/badge/Phase%20I-10%20%2F%2010%20Milestones-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Pre-release: v0.11.0-boot-candidate.2" src="https://img.shields.io/badge/Pre--release-v0.11.0--boot--candidate.2-A78BFA?style=flat-square&labelColor=09090B" />
  <img alt="Latest verified milestone: v0.10.0-dxr-complete" src="https://img.shields.io/badge/Verified-v0.10.0--dxr--complete-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="C++23" src="https://img.shields.io/badge/C%2B%2B-23-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Platform: Windows x86-64" src="https://img.shields.io/badge/Platform-Windows%20x86--64-8B5CF6?style=flat-square&labelColor=09090B" />
  <img alt="Graphics: Direct3D 12" src="https://img.shields.io/badge/Graphics-Direct3D%2012-A78BFA?style=flat-square&labelColor=09090B" />
  <a href="LICENSE"><img alt="License: GPL-3.0-or-later" src="https://img.shields.io/badge/License-GPL--3.0--or--later-8B5CF6?style=flat-square&labelColor=09090B" /></a>
</p>

---

Project Zero is an experimental C++23 compatibility runtime for Windows x86-64, built from first principles around explicit memory ownership, native x86-64 execution, deterministic synchronization, and modern Direct3D 12 graphics.

## Where the project is today

> [!IMPORTANT]
> **`v0.11.0-boot-candidate.2` is a pre-release development checkpoint, not a playable release.** It is the second *application-boot candidate* (an earlier freeze, `.1`, was superseded before publication and has no release): a frozen state for application-driven compatibility work. **No authorized console application has been run on it**, and nothing here claims compatibility with any commercial title. Everything below is proven on the project's own probe guests only.

| | |
| :--- | :--- |
| **Latest verified milestone** | **Milestone 10, `v0.10.0-dxr-complete`**: Phase I (the original 10-milestone architecture) is complete and independently verified ([release](https://github.com/VictoryX-dev/ProjectZero/releases/tag/v0.10.0-dxr-complete)). |
| **Current pre-release** | **`v0.11.0-boot-candidate.2`**: Milestone 11-A guest process runtime (an **unverified** development checkpoint, see its [report](docs/verification/milestone-11a-verification.md)), a console runtime provider, ownership-aware memory coherency, a dedicated launcher, a performance overlay and an input system. |
| **What changes now** | The project is **transitioning from foundational development to application-driven compatibility testing** ([`ADR-063`](docs/architecture/decisions.md)). Work is driven by one authorized, unencrypted application at a time, resolving blockers in the order they occur: first rendered frame, interactive execution and stability first, measured performance afterwards. No new milestone, rewrite or broad compatibility expansion is planned. |

### What the candidate adds on top of Milestone 10

- **Guest process runtime (Milestone 11-A, unverified checkpoint):** a dedicated guest main thread with per-guest startup/exit state, a virtual package root over the sandboxed file system, modular ABI providers whose every import is recorded as `Interposed`, `HostForwarded` or `Rejected` in an import ledger, and a **guest-private instance of the Microsoft C/C++ runtime** (`ADR-062`). Progressive application gates `G1`-`G7` produce evidence, diagnostics and exit codes.
- **Console runtime provider (`ADR-064`):** console runtime modules exist as *provider modules*: no host DLL stands behind them, and every entry point a title looks up that is not implemented is a recorded, explicit refusal. That refusal list *is* the work list for an application. No desktop D3D12 device is ever handed out in place of a console device.
- **Console graphics path:** console command queue/list layouts (older and newer), command signatures and `ExecuteIndirect`, query heaps, console shader container handling, and render-target / depth / UAV textures at title addresses.
- **Ownership-aware texture coherency:** see [below](#ownership-aware-memory-coherency).
- **Input system:** a `gameinput` provider fed by the host's XInput controllers, with trigger/stick dead zones, button remapping and vibration strength applied by the runtime.
- **Performance overlay:** in-game panel installed through a present hook, with `Minimal`, `Detailed` and `Developer` modes (FPS, frame time, lows, frame-time graph, GPU/CPU/VRAM/RAM, metric sources), a quick-settings menu and controller navigation.
- **Dedicated launcher:** a Tauri + React desktop application (library, settings, controllers, diagnostics) over a schema-validated shared configuration. A run made with explicitly supplied diagnostic parameters is shown as **Diagnostic**, never as a verified pass.

---

## Architecture

```mermaid
flowchart LR
    subgraph UI["User-facing"]
        LA["Launcher<br/>Tauri + React<br/>library · settings · controllers · diagnostics"]
        CFG[("Shared configuration<br/>JSON Schema validated")]
    end
    subgraph HOST["Host process (pz)"]
        RUN["Runner / gate runner<br/>G1–G7 evidence, run_classification"]
        GP["Guest process runtime<br/>PE32+ loader · guest-private C/C++ runtime<br/>import ledger · W^X"]
        PR["ABI providers<br/>Win32 · window · DXGI/D3D12 · console runtime modules"]
        CO["Ownership-aware coherency<br/>write watch · claims · fences"]
        OV["Overlay<br/>present hook"]
        IN["Input<br/>XInput → gameinput provider"]
    end
    GPU[("Host D3D12 device<br/>DXR · mesh · VRS · barriers")]
    REP["Gate report<br/>+ diagnostics"]

    LA --> CFG --> RUN
    RUN --> GP --> PR
    PR --> CO --> GPU
    PR --> OV --> GPU
    IN --> PR
    RUN --> REP --> LA

    classDef impl fill:#1E1B4B,stroke:#8B5CF6,stroke-width:2px,color:#FAFAFA;
    classDef cand fill:#27272A,stroke:#A78BFA,stroke-width:2px,color:#FAFAFA;
    class GPU impl;
    class LA,CFG,RUN,GP,PR,CO,OV,IN,REP cand;
```

**Legend:** violet-bordered boxes are part of the **unverified `v0.11.0-boot-candidate.2` checkpoint**; the host D3D12 foundation underneath (memory, native execution, kernel services, D3D12 graphics, DXR) is the verified Milestone 1-10 architecture. The layered view of that foundation follows.

<details>
<summary><strong>Layered foundation (verified, Milestones 1-10)</strong></summary>

```mermaid
flowchart TD
    L12["1–2. Native x86-64 Execution, PE32+ Delay-Load (.didat) & Forwarded Exports, Static TLS & Diagnostics (pz_exec — M3/M7–M9)"]
    L3["3. Kernel Services, Async I/O & Budgeted Win32/UCRT Shim ABI (pz_kernel / pz_win32_shim — M4/M9)"]
    L4["4. Guest Virtual Address Management (GuestVaManager — M2)"]
    L5["5. Physical Memory Backing, Full-Budget Series S/X Active Sweeps & Fence-Safe GPU Residency (pz_memory / GpuResidencyManager — M2/M5/M7–M9)"]
    L6["6. CPU/GPU Coherency — 6 Verified Classes; Class 7 Unsupported"]
    L7["7. Shader & Command Processing — External Precompiled DXIL (IDxcValidator/PSV0), SM 6.6 Bindless, PZSH IR, Direct & Command IR (M5–M10)"]
    L8["8. Direct3D 12 Backend — Direct Descriptor Heap Indexing, Morton/Reserved Tiled Textures (Tier 4), StrictExactOnly PSOs, ExecuteIndirect, DXR 1.0/1.1, Mesh/Amplification, VRS, Sampler Feedback & Enhanced Barriers (M5–M10)"]
    L9["9. Synchronization & Multi-Domain Resource Retirement (CPU + Direct/Compute/Copy Fences — M2/M5–M9)"]
    L10["10. Native Windows Hardware Integration (Win32 VM / D3D12 / DXGI / XInput / WASAPI / Atomic Saves — M1–M9; Console ABI Open)"]
    L11["11. Platform Services & Diagnostics — Spatial 3D / 5.1–7.1 ITU-R BS.775 / IMA-ADPCM Audio, XInput, Atomic Saves & SystemInfo (pz_services — M7–M9)"]

    L12 --> L3
    L12 --> L4
    L3 --> L4
    L4 --> L5
    L5 --> L6
    L3 --> L7
    L6 --> L7
    L7 --> L8
    L5 --> L9
    L8 --> L9
    L3 --> L11
    L4 --> L10
    L5 --> L10
    L8 --> L10
    L9 --> L10
    L11 --> L10

    classDef implemented fill:#1E1B4B,stroke:#8B5CF6,stroke-width:2px,color:#FAFAFA;
    classDef partial fill:#27272A,stroke:#A78BFA,stroke-width:2px,color:#FAFAFA;
    classDef planned fill:#09090B,stroke:#52525B,stroke-width:2px,stroke-dasharray: 5 5,color:#A1A1AA;

    class L12,L3,L4,L5,L7,L8,L9,L11 implemented;
    class L6,L10 partial;
```

**Legend:** **Purple solid (`#8B5CF6`)** = Implemented (Verified M1–M10) · **Violet solid (`#A78BFA`)** = Partial / Open Boundary (Class 7 Coherency, Console-Specific OS/GPU ABI) · **Muted dashed (`#52525B`)** = Planned.

</details>

---

## Ownership-Aware Memory Coherency

A console title keeps its textures in its own memory and may write them with the CPU at any time, while the GPU samples and renders into them. Project Zero tracks **who owns each subresource** instead of copying everything every frame:

```mermaid
stateDiagram-v2
    [*] --> CpuOwned
    CpuOwned --> CpuDirty: CPU write seen<br/>(write-watch harvest)
    CpuDirty --> Synchronised: uploaded once, before a<br/>submission that reads it
    Synchronised --> CpuDirty: CPU writes again
    Synchronised --> GpuOwned: a submission writes it<br/>(title pages made no-access,<br/>each page's own protection remembered)
    CpuOwned --> GpuOwned: a submission writes it
    GpuOwned --> CpuOwned: first CPU access (fault or explicit prepare):<br/>wait only for that subresource's fences,<br/>read back, restore protection
```

- **On demand, per subresource:** uploads happen once and only before a submission that reads the data; readbacks happen only when the CPU actually touches GPU-owned memory, and wait only for the fences of that subresource's writes.
- **Backing-aware:** protection state is kept per *backing* page, so physical-page aliases are protected, released and synchronised together; a read of a texture that shares bytes with a GPU-owned texture first reads those bytes back.
- **Claims:** while the runtime closes pages for the GPU, the title keeps seeing its own protection through `VirtualQuery`/`VirtualProtect`. Three documented residual windows remain (see [limitations](#transparency--limitations)).
- **Write watch where it is available:** title reservations carry `MEM_WRITE_WATCH` and the runtime harvests written 4 KiB pages. Where memory cannot be watched (for example section views of physical pages) change detection falls back to hashing.

**Measured (one development machine, `msvc-release`, recorded when the measurement was made; `ConsoleBench.TitleTextureChangeDetection`, enabled with `PZ_CONSOLE_BENCH=1`)** with 16 × 16 MiB = 256 MiB of title textures over 24 submissions, detection only:

| Change detection | No writes | 8,192 pages written per frame | Notes |
| :--- | ---: | ---: | :--- |
| Hash every byte at each submission | 36.4 ms | 36.3 ms | cost independent of what changed |
| **Write watch** | **0.25 ms** | **0.34 ms** (+0.37 µs per written page) | the approach the runtime uses where memory is watchable |
| Page guards (measured only, not used) | 0.004 ms (+20.1 ms once to arm) | 3.5 ms (+1.5 µs per written page) | re-arm race not closed; cost measurement only |

With two submitting threads and a writer thread the hashing path showed 60.9 ms per submission (max 73 ms) against 0.43 ms (max 0.72 ms) for write watch. A separate measurement found `before_submission` over synchronised, write-watched subresources costs about 67 µs at 2,000 and about 0.97 ms at 20,000 subresources, which is why per-list read tracking was not added.

> These numbers compare approaches **inside Project Zero** on its own synthetic workload. They are not a comparison with any other runtime, not game performance, and have not been repeated on other hardware.

---

## How This Approach Differs From Existing Victory-Derived Runtimes

Project Zero studies and credits the public [ReVIctory](https://github.com/ReTerryDavis/ReVIctory) repository (GPL-3.0-or-later, studied at commit `22c60db`) and **adapts its general work** (the model of console modules, entry points, runtime areas, graphics objects, console texture layout tables, input mapping) to C++ with the source named in each adapted file ([`ADR-064`](docs/architecture/decisions.md)). The *architecture around* that work is different by design:

| Topic | Project Zero | As described from the studied ReVIctory commit |
| :--- | :--- | :--- |
| **Process model** | The application runs as a **guest process inside a host process**, with a guest-private C/C++ runtime, a sandboxed virtual package root, W^X enforcement and a per-import disposition ledger. | ReVIctory's service layer assumes it owns the process (its own loader, file and memory overrides), which is why its Rust crates are not linked into this runtime. |
| **Unimplemented interfaces** | Provider modules answer only what is implemented; **every miss is a recorded, explicit refusal** surfaced by gate `G4`. Nothing is silently substituted. | Not characterised here. |
| **Texture change detection** | Ownership-aware coherency with write watch where available; hashing only where memory cannot be watched. | Memory that is not watched is hashed whole at each submission (as noted in the source comments of the adapted layout code). |
| **Title-specific work** | None by policy (`ADR-052`): no load-time patches, recompiled title functions, cheats or per-title settings; fixes must be general and carry a regression test. | These are parts of ReVIctory that Project Zero deliberately does **not** take. |
| **Evidence** | Application gates `G1`-`G7` with evidence, diagnostics, exit codes and a `run_classification`; diagnostic runs are never counted as passes. | Not characterised here. |

**This is a statement of design differences, not of superiority.** There is no head-to-head benchmark or compatibility comparison, ReVIctory is described only as studied at the commit above and may have changed, and ReVIctory may support things Project Zero does not. Project Zero currently has *less* demonstrated application compatibility: none.

---

## Launcher, Overlay and Input

- **Launcher** (`launcher/`): Tauri 2 + React 19 + TypeScript desktop application. Pages: Home, Games, Controllers, Diagnostics and settings. The configuration is validated against `schemas/pz-config.schema.json`; the TypeScript types are generated from the schema. **The launcher UI has not been exercised in a window**, so no launcher screenshots are published.
- **Overlay** (`include/pz/overlay/`): `Minimal` / `Detailed` / `Developer` metric panels, a quick-settings menu (including a vibration row) and gamepad navigation, drawn through a present hook. **The overlay UI has not been exercised in a window.**
- **Input** (`pz.abi.console` `gameinput` provider): reads the host's XInput controllers (indices 0-3), applies trigger and stick dead zones, button remapping and vibration strength. **No physical controller, keyboard or vibration hardware has been validated, and mouse readings are not served.**

---

## Visual Showcase (Latest Verified Milestone: Milestone 10)

These are the genuine hardware captures of the latest *verified* milestone. There are no captures yet from the candidate's launcher, overlay or console path, and none will be fabricated. Captured natively on **AMD Radeon RX 9070 XT** hardware via lossless PNG export from the project's own synthetic test scenes. No mockups or post-processing edits, and no game content.

<p align="center">
  <img src="docs/screenshots/m10_dxr_mesh_differential_triptych.png" alt="Milestone 10 three-panel differential: Project Zero DXR, mesh shader and VRS output, independent native D3D12 reference, and an all-zero difference heatmap" width="100%" />
</p>
<p align="center">
  <em><strong>DXR / Mesh / VRS Differential Triptych:</strong> Project Zero output (DXR 1.0 reflections, DXR 1.1 <code>RayQuery</code> shadows, <code>as_6_5</code>/<code>ms_6_5</code> meshlets, Tier-2 VRS rings with Enhanced Barriers) | independent native D3D12 reference | zero-diff heatmap. <strong>7 / 7</strong> passes bit-exact (<code>max_diff = 0</code>, <code>0</code> fallback PSOs).</em>
</p>

<p align="center">
  <img src="docs/screenshots/m10_integrated_flagship_dxr_1440p.png" alt="Milestone 10 2560x1440 four-quadrant integrated synthetic render showing DXR reflections, RayQuery shadows and procedural mesh-shader meshlets" width="100%" />
</p>
<p align="center">
  <em><strong>Integrated Synthetic Flagship (2560×1440):</strong> four-quadrant render of the project's synthetic DXR scene (DXR 1.0 reflections, DXR 1.1 <code>RayQuery</code> hard shadows, and 16 procedural <code>DispatchMesh</code> meshlets). It is a runtime test scene, not game content.</em>
</p>

> Preserved hardware-rendered captures from earlier milestones: **Milestone 9** ([`M9 Differential`](docs/screenshots/m9_external_sm66_bindless_diff.png) · [`M9 External-Style App`](docs/screenshots/m9_external_untailored_app_1440p.png)), **Milestone 8** ([`M8 Differential Triptych`](docs/screenshots/m8_differential_guest_vs_native.png) · [`M8 Multi-Module Series X`](docs/screenshots/m8_complex_app_multigb_series_x.png) · [`M8 Benchmarks`](docs/benchmarks/milestone-8-compat-memory-benchmarks.md)), **Milestone 7** ([`Series X 1440p`](docs/screenshots/m7_heavy_scene_series_x_1440p.png) · [`Series S Residency Pressure`](docs/screenshots/m7_heavy_scene_series_s_residency_pressure.png) · [`M7 Benchmarks`](docs/benchmarks/milestone-7-scale-benchmarks.md)), and **Milestone 6** ([`1080p Steady`](docs/screenshots/m6_synthetic_scene_1080p_steady.png) · [`1440p Indirect`](docs/screenshots/m6_synthetic_scene_1440p_indirect.png) · [`Streaming Fallback`](docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png) · [`M6 Benchmarks`](docs/benchmarks/milestone-6-execution-benchmarks.md)).


---

## Verified at the `v0.11.0-boot-candidate.1` baseline (targeted suites only, no full regression, not repeated for `.2`)

`msvc-release`, Windows x86-64. These are **unit/integration suites against the project's own probe guests**; they are not evidence about any external application.

| Suite | Result |
| :--- | :--- |
| Whole preset build | Builds |
| Console | 167 passed (3 benchmarks skipped by design) |
| Gate | 154 / 154 |
| RuntimeConfig | 17 / 17 |
| Overlay | 52 / 52 |
| WindowProviderTest | 26 / 26 |
| M11GuestProcess / M11WritableDrive / M11PrivateWin32 | 12 / 12 · 7 / 7 · 3 / 3 |
| GuestMemoryObserver | 1 / 1 |
| Launcher | `cargo test --lib` 13 passed; `tsc --noEmit` clean |

Console and core suites ran at the parent commit; the final commit changed only the launcher, the settings schema and one gate test, and the affected suites were re-run on it. Milestone 11-A itself remains an **unverified development checkpoint**: independent verifier B has not approved and the final four-preset, gate and endurance runs were not made ([report](docs/verification/milestone-11a-verification.md)).

---

## Verified Engineering Results of the Latest Verified Milestone (M10 Benchmarks & Endurance)

Measured on **AMD Ryzen 9 9950X3D** + **AMD Radeon RX 9070 XT** (Windows 11 Build 26300, MSVC `19.42.34436.0` Release, `/W4 /WX`, Windows SDK `10.0.22621.0`, **synthetic workloads only**). Sources: [M10 verification report](docs/verification/milestone-10-verification.md), [M10 benchmarks](docs/benchmarks/milestone-10-dxr-advanced-benchmarks.md), [endurance telemetry JSON](docs/benchmarks/milestone-10-integrated-dxr-endurance.json).

### Milestone 10 Core Measurements (`pz_m10_benchmarks.exe` & `pz_m10_flagship_runner.exe`)

| Category | Verified Result | Notes / Methodology |
| :--- | :--- | :--- |
| **Differential Rendering Parity** | **`7 / 7` bit-exact passes** (`max_diff = 0`, **`0` fallback PSOs**) | DXR, mesh, VRS and barrier scenes vs. independent native D3D12 references across `Direct` and `Command IR`, under `StrictExactOnly` |
| **BLAS Compaction** | `3,561.00 KiB` → `1,798.25 KiB` (**`49.502%`** saved) | 20,000-triangle BLAS; dynamic `update_blas` `p50 = 0.494 ms` (independent re-run) |
| **Raytracing Dispatch (`1024×1024`)** | DXR 1.0 `DispatchRays` `0.276 ms` vs. DXR 1.1 `RayQuery` `0.153 ms` | Synthetic scene against a 1,024-instance TLAS; primary-ray throughput is a synthetic microbenchmark figure |
| **Mesh / VRS / Barriers** | `DispatchMesh` `p50 = 0.087 ms` (528 meshlets @ 1440p) · VRS `2×2` **`4.223×`** faster than `1×1` · Enhanced Barrier `114.2 ns` vs. legacy `136.3 ns` | Per-operation timings on the reference GPU |
| **15.5-Min Integrated DXR Endurance (`2560×1440`)** | **`883,542` synthetic frames** (mean **`950.044 FPS`**, `p99 = 1.483 ms`) · **`6.105 GiB`** committed / `6.062 GiB` actively accessed · `883,542` `DispatchRays` + TLAS updates · **`92 / 92`** atomic saves | `930.001 s` continuous run; **`0 B`** drift in VRAM, acceleration-structure and scratch memory between minute 1 and minute 15; `0` fallback PSOs, `0` D3D12 InfoQueue errors, `0` device losses, `0` audio underruns |
| **Full-Budget Memory Profiles** | Series X `12.258 GiB` (`97.495%` of `13.5 GB`) · Series S `7.008 GiB` (`99.009%` of `7.6 GB`) · `0 B` post-teardown | Active CPU+GPU working-set sweeps under bounded residency |
| **Verification Matrix (`5×` Stress)** | **`114` CTest entries / `2,280` repeated executions** across 4 MSVC configs (`Release`, `Debug`, `RelWithDebInfo`, `ASan`) | `0` compiler warnings (`/W4 /WX`), `0` ASan errors, `0` flakes; D3D12 Debug Layer + GBV smoke run with `0` errors |

> `950 FPS` is a mean over a lightweight synthetic scene and says nothing about how real games would perform.

### Historical Milestones Summary (M2–M9)

- **M2 Memory Core:** `PersistentBackingArena` reached **`47.3×`** higher throughput than `VirtualAlloc2` at 32 threads (`6,481,773` vs. `137,177 ops/s`) with **`122.9×` lower P99** — [`milestone-2-memory-benchmarks.md`](docs/benchmarks/milestone-2-memory-benchmarks.md).
- **M3 Native Execution:** Batched `ExecutionEngine::invoke` achieved **`117.2 ns`** per call (`8.52M ops/s`, `0.000 OS/op`) with MASM64 Win64 ABI verification — [`milestone-3-execution-benchmarks.md`](docs/benchmarks/milestone-3-execution-benchmarks.md).
- **M4 Kernel & I/O:** 32-shard `GuestHandleTable` reached **`4.21×`** Win32 handle throughput (`21.74M` vs. `5.16M ops/s`, `0.00%` contention) — [`milestone-4-kernel-benchmarks.md`](docs/benchmarks/milestone-4-kernel-benchmarks.md).
- **M5 D3D12 Foundation:** `16 MiB` Copy DMA measured **`15.09 GiB/s` upload** and **`36.65 GiB/s` readback** — [`milestone-5-graphics-benchmarks.md`](docs/benchmarks/milestone-5-graphics-benchmarks.md).
- **M6 Graphics Execution:** **`20,328,974` synthetic frames** in 30.25-min endurance (`0 B` VRAM drift) with 720p–4K parity across `Direct`, `Command IR`, and `ExecuteIndirect` — [`milestone-6-execution-benchmarks.md`](docs/benchmarks/milestone-6-execution-benchmarks.md).
- **M7 Scale & Residency:** **`4,684,901` synthetic frames** in 15.50-min heavy endurance (`2.79×` parallel command recording speedup, `15.22×` async PSO storm P99 reduction) — [`milestone-7-scale-benchmarks.md`](docs/benchmarks/milestone-7-scale-benchmarks.md).
- **M8 Translation & Multi-GB:** **`14 / 14`** `PZSH` differential passes bit-exact (`max_diff = 0`) and **`7,994,576` synthetic frames** in 15.50-min multi-module endurance (`93 / 93` atomic saves, `0 B` drift) — [`milestone-8-compat-memory-benchmarks.md`](docs/benchmarks/milestone-8-compat-memory-benchmarks.md).
- **M9 External-Style Application:** **`8 / 8`** bit-exact SM 6.6 bindless/tiled differential passes and **`17,529,418` synthetic frames** in 15.5-min endurance with an independently authored external-style payload — [`milestone-9-compat-memory-benchmarks.md`](docs/benchmarks/milestone-9-compat-memory-benchmarks.md).

---

## Phase II: Application-Driven Compatibility

**The architecture is complete. The real challenge begins.** Phase I proved the foundations on desktop hardware with standard Windows binaries and synthetic scenes. Phase II is driven by **one authorized, unencrypted application at a time** ([`ADR-063`](docs/architecture/decisions.md)):

| Stage | Goal |
| :--- | :--- |
| **C0 Intake** | `pz_app_gate_runner --audit-only`: authorization gate `G1` and import ledger `G2`; nothing is executed. The list of missing modules and symbols is the work list. |
| **C1 Initialization** | Implement only the imports and loader features the application demonstrably needs, until its initializers and entry point run (`G3`, `G4`). |
| **C2 First valid rendered frame** | Gates `G5`-`G7`. |
| **C3 Interactive execution** | Input, audio, a sustained frame loop. |
| **C4 Stability and performance** | From measurements of that workload, after the above. |

The first hard dependency is outside the code base: an **authorized, unencrypted console build must be supplied by a rights holder**. Until then the console provider is exercised by in-tree probe guests, which prove the mechanism, not agreement with a real title. The inventory of known work (public GDK user-mode runtime, static-TLS scaling, DXBC ingestion, tessellation, HDR presentation) stays a demand-driven list, not a schedule: no dates, no gameplay commitments, no new milestone.

Standing invariants: no retail-compatibility overclaims, no DRM or encrypted-container circumvention, no leaked or confidential material, Class 7 CPU/GPU aliasing rejected on discrete GPUs, no silent fallbacks, no per-application hacks. Details: [Post-M10 assessment](docs/architecture/post-m10-readiness-and-roadmap.md) and [development roadmap](docs/architecture/development-roadmap.md).

---

## Development Roadmap

**Phase I: Foundational Architecture, 10 / 10 Complete (verified)**

- [x] **Milestones 1-10** (`v0.1.0-foundation-zero` through `v0.10.0-dxr-complete`; see the [releases](https://github.com/VictoryX-dev/ProjectZero/releases))

**Phase II: Application-Driven Compatibility (in progress, not verified)**

- [x] **Milestone 11-A guest process runtime**: unverified development checkpoint, frozen in `v0.11.0-boot-candidate.2` (pre-release)
- [ ] **C0 intake of an authorized console application** (waiting on a rights-holder-supplied, unencrypted build)
- [ ] **C1 initialization → C2 first rendered frame → C3 interactive execution → C4 stability and measured performance**

> *Ten completed architectural milestones and a boot candidate do not mean retail game compatibility. Progress here measures verified runtime architecture, not commercial game coverage.*

---

## Documentation Navigation

| Category | Key Documents |
| :--- | :--- |
| **Candidate / Milestone 11-A Docs** | [M11-A Spec](docs/architecture/milestone-11-guest-process-runtime-spec.md) · [M11-A Verification (unverified checkpoint)](docs/verification/milestone-11a-verification.md) · [M10 Architectural Approval](docs/verification/milestone-10-architectural-approval.md) · [M10 Test Classification](docs/verification/milestone-10-test-classification.md) · [**Release Provenance**](docs/verification/release-provenance.md) · [ADRs](docs/architecture/decisions.md) · [Config schema](schemas/pz-config.schema.json) |
| **Milestone 10 Core Docs** | [**Post-M10 Readiness & Phase II Roadmap**](docs/architecture/post-m10-readiness-and-roadmap.md) · [M10 Spec](docs/architecture/milestone-10-dxr-advanced-gpu-spec.md) · [M10 Verification](docs/verification/milestone-10-verification.md) · [M10 Benchmarks](docs/benchmarks/milestone-10-dxr-advanced-benchmarks.md) · [M10 Endurance JSON](docs/benchmarks/milestone-10-integrated-dxr-endurance.json) · [Independent D3D12 Binary Audit (JSON)](docs/verification/m10-independent-d3d12-binary-audit.json) · [Compatibility Gaps (53-entry matrix)](docs/architecture/compatibility-gaps.md) |
| **Architecture & Decisions** | [Overview](docs/architecture/overview.md) · [Subsystem Boundaries](docs/architecture/subsystem-boundaries.md) · [Memory Model](docs/architecture/memory-model.md) · [Concurrency Model](docs/architecture/concurrency-model.md) · [Graphics Model](docs/architecture/graphics-model.md) · [Roadmap](docs/architecture/development-roadmap.md) · [ADRs (`decisions.md`)](docs/architecture/decisions.md) · [External App Readiness (M9 baseline)](docs/architecture/application-compatibility-readiness.md) · [Retail-Readiness Blockers (M8-era audit)](docs/architecture/retail-readiness-blockers.md) |
| **M1–M10 Specifications** | [M1](docs/architecture/foundation-zero-spec.md) · [M2](docs/architecture/milestone-2-memory-core-spec.md) · [M3](docs/architecture/milestone-3-native-execution-spec.md) · [M4](docs/architecture/milestone-4-kernel-spec.md) · [M5](docs/architecture/milestone-5-graphics-spec.md) · [M6](docs/architecture/milestone-6-graphics-execution-spec.md) · [M7](docs/architecture/milestone-7-scale-compatibility-spec.md) · [M8](docs/architecture/milestone-8-translation-compat-spec.md) · [M9](docs/architecture/milestone-9-external-compat-spec.md) · [M10](docs/architecture/milestone-10-dxr-advanced-gpu-spec.md) |
| **M1–M9 Benchmarks** | [M1](docs/benchmarks/foundation-zero-benchmarks.md) · [M2](docs/benchmarks/milestone-2-memory-benchmarks.md) · [M3](docs/benchmarks/milestone-3-execution-benchmarks.md) · [M4](docs/benchmarks/milestone-4-kernel-benchmarks.md) · [M5](docs/benchmarks/milestone-5-graphics-benchmarks.md) · [M6](docs/benchmarks/milestone-6-execution-benchmarks.md) · [M7](docs/benchmarks/milestone-7-scale-benchmarks.md) · [M8](docs/benchmarks/milestone-8-compat-memory-benchmarks.md) ([JSON](docs/benchmarks/milestone-8-multigb-endurance.json)) · [M9](docs/benchmarks/milestone-9-compat-memory-benchmarks.md) ([JSON](docs/benchmarks/milestone-9-external-app-endurance.json)) |
| **M1–M9 Verification** | [M1](docs/verification/foundation-zero-verification.md) · [M2](docs/verification/milestone-2-verification.md) · [M3](docs/verification/milestone-3-verification.md) · [M4](docs/verification/milestone-4-verification.md) · [M5](docs/verification/milestone-5-verification.md) · [M6](docs/verification/milestone-6-verification.md) · [M7](docs/verification/milestone-7-verification.md) · [M8](docs/verification/milestone-8-verification.md) · [M9](docs/verification/milestone-9-verification.md) |
| **Community & Policies** | [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Security Policy](SECURITY.md) · [Support](SUPPORT.md) · [Code of Conduct](CODE_OF_CONDUCT.md) · [License](LICENSE) |

---

## Building from Source

### Prerequisites

- **OS:** Windows 11 x86-64
- **Toolchain:** Visual Studio 2022 with MSVC `19.42+` (C++23), MASM (`ml64`), CMake `3.28+`, Ninja
- **Windows SDK & GPU:** Windows SDK `dxcompiler.dll` / `dxil.dll` / `dxc.exe`, Windows Graphics Tools (`d3d12SDKLayers.dll`), and a Direct3D 12 hardware GPU (`TiledResourcesTier 4` / SM 6.6+ capable; DXR 1.1, Mesh Shader Tier 1 and VRS Tier 2 for the Milestone 10 tests) for GPU-dependent tests

> GoogleTest `v1.15.2` is fetched automatically via CMake `FetchContent` if `third_party/googletest` is absent.

### Configure, Build, and Test

Run from a **Visual Studio 2022 x64 Native Tools** environment:

```powershell
# Configure and build (Release)
cmake --preset msvc-release
cmake --build --preset msvc-release

# Test suites (many require a D3D12 GPU, Graphics Tools and a desktop session)
ctest --preset msvc-release

# CPU-only subset used by CI on GPU-less runners: see the filter in .github/workflows/ci.yml
# (at v0.10.0-dxr-complete: 114 CTest entries = 78 executed on CI + 36 deferred; the candidate adds suites)

# Optional: build and run with AddressSanitizer enabled
cmake --preset msvc-asan
cmake --build --preset msvc-asan
ctest --preset msvc-asan

# Latest verified milestone's benchmarks and DXR flagship runner (requires a DXR/Mesh-capable D3D12 GPU)
.\build\msvc-release\pz_m10_benchmarks.exe
.\build\msvc-release\pz_m10_flagship_runner.exe

# Opt-in console change-detection benchmark (candidate)
$env:PZ_CONSOLE_BENCH = "1"
```

### Launcher (candidate)

Requires Node.js with npm and a Rust toolchain (stable, `rust-version` 1.80+); WebView2 on Windows.

```powershell
cd launcher
npm ci
npm run typecheck
npm test
cd src-tauri
cargo test --lib
```

The generated TypeScript types come from `schemas/pz-config.schema.json` (`npm run schema:check`). The launcher is part of the unverified candidate and has not been exercised in a window.

---

## Transparency & Limitations

> [!IMPORTANT]
> 1. **This candidate is not a playable release, and retail Xbox gameplay remains unsupported:** `v0.11.0-boot-candidate.2` makes **no claim of compatibility with any commercial title**. **No authorized console application has been run**; everything is proven on the project's own probe guests. Completing Phase I does not mean any percentage of Xbox game compatibility.
> 2. **Default texture layouts stay host-only:** render targets and depth textures in the default (pipe / bank XOR) swizzle modes kept in title memory stay host-only for both console profiles. The console GPUs' pipe / packer configuration and the origin of a texture's base XOR are not established from a usable source. Multisampled addressing, layout 3 and render-target / depth metadata are unsupported.
> 3. **Diagnostic classification:** the setting `diagnostics.textureSwizzle` takes explicitly supplied, **unverified** parameters. A run with it is classified `DIAGNOSTIC` (report field `run_classification`, runner exit code 6) and is **never a verified pass**.
> 4. **Claim windows:** in three documented cases (a page closed from the fault path or after a stalled write, a disturbed claim, and a failed unclaim) the title can briefly see `PAGE_NOACCESS` or read-write instead of its own protection on pages the GPU owns.
> 5. **Physical input is not validated:** no physical controller, keyboard or vibration hardware has been validated; mouse readings are not served.
> 6. **Launcher and overlay UI are unexercised:** neither has been run in a window. Production store entitlement queries are unsupported by decision.
> 7. **Milestone 11-A is an unverified checkpoint:** independent verification was stopped before completion (`ADR-063`); one verifier has not approved and the final four-preset, gate and endurance runs were not made. The hosting runtime also carries known limits against hostile guests; it is accepted only for authorized, non-adversarial applications.
> 8. **Console interfaces are known only through ReVIctory's reading of them:** until an authorized console executable is available, the console provider proves a mechanism, not agreement with a real title. Console-specific system-service and graphics ABI gaps remain.
> 9. **Synthetic rendering is not Xbox GPU compatibility, and standard DXIL ingestion is not proprietary shader compatibility:** differential results compare Project Zero against standard desktop D3D12 on test scenes.
> 10. **Class 7 CPU/GPU aliasing remains unsupported** on discrete PCIe GPUs (`ADR-012`, `ADR-024`), and **encrypted retail package handling is out of scope** (`XVC`/`MSIXVC` decryption is permanently excluded).
> 11. **Native in-process execution is not a security sandbox:** W^X, bounds-checked PE32+ parsing and Win64 ABI checks are for correctness, not isolation against untrusted code.
> 12. **Compiler coverage:** all four MSVC configurations build with `/W4 /WX` at the verified milestone. Full `clang-cl` compilation is **unverified** (only LLVM `clang-tidy` 18.1.8 C++23 AST checks were run).
> 13. **Single-machine, synthetic measurements:** all benchmarks come from one AMD RDNA4 desktop; multi-vendor GPUs and `8 GiB`-VRAM systems are unvalidated. Synthetic FPS and the coherency timings above do not predict commercial game performance.
> 14. **Wording correction for Milestone 10:** the tagged M10 verification report calls the audited host tools and the standalone sample "independent"/"unmodified"; the accurate description is that two third-party host tools were audited read-only and never executed, and an in-tree standalone sample built without Project Zero headers was executed.
> 15. **Known defects and red CI at this candidate:** an AddressSanitizer stack use-after-poison in the game-save submit path and a Debug-build out-of-range read on an empty keyboard-name lookup are known and not yet fixed; further failing suites on the hosted runner are not yet classified. See [CHANGELOG.md](CHANGELOG.md).

---

## FAQ

<details>
<summary><strong>Can Project Zero run retail Xbox Series games right now?</strong></summary>

No. At `v0.11.0-boot-candidate.2` Project Zero runs only its own probe guests (including console-style probe guests that exercise the console provider) and standard Windows test applications. No authorized console application has been run, and the candidate is not a playable release. See the [limitations](#transparency--limitations) and the [Post-M10 assessment](docs/architecture/post-m10-readiness-and-roadmap.md).

</details>

<details>
<summary><strong>What does "10 / 10 milestones complete" mean?</strong></summary>

It means the original architectural roadmap (M1–M10) is implemented and independently verified on desktop hardware. It is not a compatibility percentage. Phase II is about making real, authorized applications work, and it has not started.

</details>

<details>
<summary><strong>Does Project Zero accept console shader binaries?</strong></summary>

Standard precompiled SM 6.0-6.6 `.dxil` containers are validated by Windows SDK `dxil.dll`. The candidate adds an "original bitcode" path for console shader containers: it removes the console-specific additions (each one is listed in the result, nothing is stripped silently), rebuilds a standard container around the unmodified bitcode and feeds the same ingestor. This is exercised only on the project's own probe data; it is **not verified against any real title**, and console-proprietary shader features beyond that path are not supported.

</details>

<details>
<summary><strong>Why is a boot candidate published before a verified milestone?</strong></summary>

Work is now driven by an authorized application rather than by milestone count ([`ADR-063`](docs/architecture/decisions.md)). The candidate freezes a state that builds and passes its targeted suites so that the next stage has a fixed baseline. It is published as a **pre-release**, not as the latest stable version, and Milestone 10 remains the latest verified milestone.

</details>

<details>
<summary><strong>Is the native loader a security sandbox?</strong></summary>

No. `pz_exec` enforces W^X permissions, bounds-checked PE32+ parsing, and Win64 ABI checks for correctness, not isolation against untrusted code.

</details>

---

## License & Legal Disclaimer

Project Zero is licensed under the **GNU General Public License v3.0 or later** (`SPDX-License-Identifier: GPL-3.0-or-later`). See [LICENSE](LICENSE) for details. Third-party dependency **GoogleTest** (`v1.15.2`, fetched via CMake `FetchContent`) remains under its original **BSD-3-Clause** license.

Project Zero is an independent experimental research project. It is **not** affiliated with, authorized by, sponsored by, or endorsed by Microsoft Corporation or Xbox. Project Zero does **not** include, distribute, or provide commercial games, system firmware, proprietary SDKs, encryption keys, or copyrighted game assets. All trademarks belong to their respective owners.


### Third-Party Attribution

- **ReVIctory** (`https://github.com/ReTerryDavis/ReVIctory`, **GPL-3.0-or-later**, studied at commit `22c60db`): the console runtime modules, console graphics objects, texture layout tables, shader container handling and input mapping adapt its general work to C++. Each adapted file names its source, and no file is copied. Title-specific parts, bundled third-party binaries and confidential-SDK-derived parts are not taken ([`ADR-064`](docs/architecture/decisions.md)).
- **AMD address library (addrlib)**, as shipped in Mesa and in AMD's public `GPUOpen-Drivers/pal` repository (**MIT**, Copyright Advanced Micro Devices, Inc.): the swizzle-mode addressing of `include/pz/graphics/console_texture_layout.hpp` and `src/graphics/console_texture_layout.cpp` follows it. The full MIT notice is reproduced in that header.
- **GoogleTest** `v1.15.2` (BSD-3-Clause), fetched by CMake.
- **Launcher dependencies** (Tauri, React, Vite, Tailwind CSS, `lucide-react` and others) are used under their own licenses; the exact versions are pinned in `launcher/package-lock.json` and `launcher/src-tauri/Cargo.lock`.
- Windows SDK components (`dxcompiler.dll`, `dxil.dll`, D3D12 Graphics Tools) are used from the host installation and are not redistributed.
