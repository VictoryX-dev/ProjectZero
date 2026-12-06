# Project Zero — Retail-Readiness Blocker Audit (`ADR-042`)

> **Authority:** Binding disclosure per `ADR-007` and `ADR-042`. First issued at Milestone 8 (`v0.8.0-translation-compat`); **revised 2026-12-05 against the verified Milestone 10 baseline (`v0.10.0-dxr-complete`)**. The Milestone 8 text is preserved in the history of this file.
> **Honesty & Scope Statement:** Milestone 10 completes Project Zero's foundational architecture. It proves that the runtime can load, link and execute independently built x86-64 PE32+ applications that restrict themselves to a small Win32 surface, ingest precompiled DXIL, and drive modern Direct3D 12 — including hardware raytracing and mesh shading — correctly on Windows hardware. **It does NOT establish retail Xbox game compatibility, and architectural completion must not be read as such.** No console system ABI is implemented. Every guest executed through Milestone 10 was freestanding (no C/C++ runtime); the first runtime-linked guests are the subject of Milestone 11-A. This document lists every concrete technical, architectural and legal blocker between the `v0.10.0` baseline and any future authorized testing of real titles.

---

## 1. Summary of Blockers at `v0.10.0`

| # | Blocker Domain | Status at `v0.10.0` | Change Since the M8 Audit | Severity | Target |
| :---: | :--- | :--- | :--- | :---: | :--- |
| 1 | **Retail Package Containers & Encryption (`XVC` / `MSIXVC`)** | Unsupported. Clean-room boundary. | None. | **Critical** | **Permanently out of scope** for encrypted packages (`ADR-007`). |
| 2 | **Console OS & GDK System DLL ABI (`kernelx`, `xgameruntime`, `d3d12_x`, `xg_x`, `xcrypt`, `xaudio2_9`, `GameInput`)** | **Not implemented.** A bounded Win32/UCRT/XInput shim and an opt-in bridge to the standard Windows `d3d12.dll`/`dxgi.dll` exist. Applications linked against the Microsoft C/C++ runtime do not yet run as guests. | M9 added the Win32/UCRT/XInput shim; M10 added the Windows D3D12/DXGI COM bridge. Neither is a console ABI. | **Critical** | M11-A (process runtime, C/C++ runtime, window, DXGI), M11-B (public GDK user-mode runtime), M12 (console-specific ABI, authorized inputs only). |
| 3 | **Console Shader Binaries, Vendor Intrinsics & Legacy Bytecode** | External precompiled DXIL (SM 6.0–6.6, including `-Qstrip_reflect`), SM 6.6 bindless, and SM 6.5 mesh/amplification/raytracing-library stages are **supported**. Console-specific shader conventions, vendor intrinsics and DXBC SM 5.x are not. | M9 closed external DXIL and bindless; M10 closed `as`/`ms`/`lib` stages. | **High** | M12. |
| 4 | **Console Texture Tiling, `BCPack` & `DirectStorage` GDeflate** | Standard `64 KiB` 2D Morton detiling, 16-bit packed conversion and D3D12 reserved (tiled) resources are **supported**. Proprietary console tile modes, `BCPack` and GDeflate are rejected. | M9 closed the documented layouts. | **High** | M13 for documented layouts; undocumented layouts remain out of scope. |
| 5 | **Unsynchronized Concurrent CPU+GPU Aliasing (`ADR-012` Class 7)** | Deterministically rejected (`UnsupportedFeature`, `ADR-024`). | None. | **High (hardware-bounded)** | No transparent solution on discrete PCIe GPUs. |
| 6 | **Advanced GPU Pipeline Features** | **Implemented and verified in M10:** DXR 1.0 (`DispatchRays`) and DXR 1.1 (inline `RayQuery`), Mesh/Amplification shaders, VRS Tier 1/2, capability-gated Sampler Feedback, native Enhanced Barriers. **Still rejected:** Geometry/Hull/Domain stages, Work Graphs, Opacity Micromaps, Shader Execution Reordering, planar video formats. | **Closed for the M10 feature set** (`ADR-049`, `ADR-050`). This row was "deferred" in the M8 audit. | **Medium** (remainder only) | M12 (`GS`/`HS`/`DS` if real engines need them); the rest unscheduled. |
| 7 | **Execution & Loader Constraints** | Delay-load imports and forwarded exports are **supported** (opt-in). Still open: C/C++ runtime and C++ exceptions for guests, more than 8 static-TLS modules, fibers, Control Flow Guard and run-time code generation. | M9 closed delay-load and forwarders. | **High** | M11-A (runtime, exceptions), M11-C (static TLS); fibers unscheduled; W^X stays. |
| 8 | **Audio Codecs, Audio Graph, Networking & Cloud Services** | `5.1`/`7.1` downmix, `IMA-ADPCM` and 3D spatial panning are **supported**. `XMA2` is deterministically rejected. No `XAudio2` graph, Opus, object audio, networking or cloud saves. | M9 closed multichannel, ADPCM and spatial panning. | **Medium** | M11-B (input), M13 (`XAudio2` graph and DSP); `XMA2` only if a clean-room legal path exists. |

---

## 2. Detailed Engineering Breakdown

### 2.1 Retail Package Containers & Content Protection (`XVC` / `MSIXVC`)
- **Gap:** Retail console software is distributed inside encrypted, integrity-hashed `XVC` / `MSIXVC` containers with OS-managed key derivation.
- **Current State:** `SandboxedFileSystem` (`ADR-022`) serves unencrypted, directory-mounted, read-only asset trees with post-open path containment.
- **Blocker:** Project Zero will never bypass DRM or embed proprietary keys (`ADR-007`). Testing against non-synthetic applications targets only user-authorized, unencrypted binaries (open-source applications, homebrew, builds supplied by a rights holder). Application gate `G1` rejects packaged or encrypted inputs before anything is loaded (`ADR-059`).

### 2.2 Console System DLL ABI Surface
- **Gap:** GDK and console executables import hundreds to thousands of symbols across `kernelx.dll`, `kernelbase.dll`, `ntdll.dll`, `xgameruntime.dll`, `d3d12_x.dll`, `xg_x.dll`, `xaudio2_9.dll`, `ws2_32.dll` and the C/C++ runtime, including console-only entry points, `XTaskQueue` asynchronous dispatch, `XUser`/`XGameSave` providers and `D3D12XBOX_*` extensions.
- **Current State:** Imports bind deny-by-default (`ADR-015`, `ADR-039`); every unresolved symbol produces a diagnostic, never a silent stub. `Win32ShimContext` (`ADR-045`) covers a bounded part of `KERNEL32`/`KERNELBASE`/`api-ms-win-core-*`/`ucrtbase`/`VCRUNTIME140`/`XInput1_4`. The opt-in bridge (`ADR-052`) forwards the standard Windows `d3d12.dll`/`dxgi.dll` factories; it is explicitly not the console graphics ABI.
- **Measured distance to an ordinary application:** a stock `/MD` C++23 windowed D3D12 program built with the unmodified MSVC toolchain imports 140 symbols from 14 DLLs; the `v0.10.0` shim resolves fewer than 15 of them. The independent audit of `dxcapsviewer.exe` and `d3dconfig.exe` shows the same picture for desktop tools (`USER32`, `GDI32`, `COMCTL32`, `ole32`, `ADVAPI32` and others unresolved).
- **Blocker:** A guest process model and modular ABI providers (Milestone 11-A, `ADR-054`–`ADR-058`) come first, then the public GDK user-mode runtime (11-B). The console-specific layers have no public headers; they can be approached only from documented behaviour and authorized builds. Leaked SDK material is forbidden.

### 2.3 Console Shader Binaries, Wave-Size Assumptions & Vendor Intrinsics
- **Gap:** Retail titles ship precompiled shaders and may rely on console-specific resource-binding conventions, wave-size assumptions, vendor intrinsics and, in older content, DXBC SM 5.x bytecode.
- **Current State:** `ShaderTranslator` (`ADR-037`) lowers clean-room `PZSH` IR (Vertex/Pixel/Compute) to signed DXIL. `ExternalDxilIngestor` (`ADR-043`) validates and reflects external precompiled DXIL, including stripped containers, with SM 6.6 heap-direct indexing. Since M10 it accepts Mesh, Amplification and raytracing-library stages on opt-in (`ADR-049`, `ADR-050`).
- **Blocker:** Geometry/Hull/Domain stages are rejected on both paths. DXBC SM 5.0/5.1 is not ingested. Console-specific binding conventions and intrinsics are `[UNKNOWN]` without authorized material. Large-scale pipeline pre-warming without hitches is unproven.

### 2.4 Console Texture Tiling, `BCPack` & GDeflate
- **Gap:** Console titles may upload pre-tiled surfaces in hardware-specific layouts and stream `BCPack`/GDeflate-compressed assets through hardware decompression.
- **Current State:** Linear and standard block-compressed formats (`ADR-038`); `64 KiB` 2D Morton detiling, 16-bit packed formats and D3D12 reserved resources with `UpdateTileMappings` (`ADR-044`). `ConsoleTiledUnsupported`, planar video and mobile formats are deterministically rejected.
- **Blocker:** Detiling undocumented hardware layouts without clean-room documentation is out of scope. GDeflate and `BCPack` are not implemented.

### 2.5 Unsynchronized Concurrent CPU+GPU Shared-Memory Aliasing (`ADR-012` Class 7)
- **Gap:** Unified-memory consoles let CPU cores and the GPU alias the same physical pages concurrently without explicit transfers.
- **Current State:** `GpuCoherencyManager` supports six verified coherency classes and deterministically rejects Class 7 (`ADR-024`).
- **Blocker:** On discrete PCIe GPUs an `ID3D12Heap` cannot back a Win32 section view. Class 7 would need unified-memory hardware or explicit software coherency with a known performance cost. This is a permanent hardware truth, not a scheduling matter.

### 2.6 Advanced GPU Pipeline Features — Closed in Milestone 10, With a Stated Remainder
- **Implemented and verified (`v0.10.0`):**
  - **Hardware raytracing (`ADR-049`):** `RaytracingManager` — `256 B`-aligned BLAS/TLAS, refit, two-phase fence-gated BLAS compaction, fence-retired non-overlapping scratch, raytracing pipeline state objects, `64 B`/`32 B`-validated shader binding tables, `DispatchRays`, inline `RayQuery`.
  - **Mesh and Amplification shaders, VRS Tier 1/2, Sampler Feedback, Enhanced Barriers (`ADR-050`):** `DispatchMesh`, per-draw rates and shading-rate images, capability-probed sampler feedback with deterministic rejection where the tier is absent, native `ID3D12GraphicsCommandList7` barriers.
  - **Evidence:** differential bit-exact passes against a native D3D12 reference with zero fallback pipeline substitutions, debug layer and GPU-based validation clean, a 930-second integrated endurance run. See [milestone-10-verification.md](../verification/milestone-10-verification.md) and the approval record [milestone-10-architectural-approval.md](../verification/milestone-10-architectural-approval.md).
- **What that evidence does not show:** all of it comes from synthetic, in-tree workloads on one GPU vendor. Correct operation of these features under a real engine's usage patterns is unproven until Phase II gates `G5`–`G10` run on real applications.
- **Still rejected:** Geometry/Hull/Domain stages; Shader Model 6.8+ Work Graphs; Opacity Micromaps; Shader Execution Reordering; planar video surfaces.

### 2.7 Execution, PE Loader & Threading Constraints
- **Supported since M9:** eagerly bound delay-load imports and transitive forwarded exports (depth ≤ 8, cycle-checked), both opt-in (`ADR-045`).
- **Still open:**
  - **C/C++ runtime for guests.** No guest linked against the Microsoft C/C++ runtime has run. Process start-up and exit, the runtime heap, `atexit`, C++ exceptions, standard streams and `std::thread` are Milestone 11-A work.
  - **Static TLS capacity.** `StaticTlsSlotBank` (`ADR-032`) provides 8 donor slots (≤ `64 KiB`, ≤ `64 B` alignment, template wholly inside one non-executable section — including merged into `.rdata`, as the stock MSVC linker emits it; `ADR-060`); a ninth concurrent static-TLS module fails with `OutOfMemory`. Reversed, out-of-image, cross-section or executable-section template ranges are rejected.
  - **Threads.** 1:1 OS threads (`ADR-020`); `M:N` fibers are not implemented.
  - **Code integrity and generated code.** `W+X` sections, CLR images and run-time executable allocation are rejected under strict W^X (`ADR-014`). Control Flow Guard is not provided for guest images.
  - **Isolation.** Guest code runs natively in the host process. This is a compatibility runtime, not a security sandbox.

### 2.8 Audio Codecs, Audio Graph, Networking & Cloud Services
- **Supported since M9:** `48 kHz` 32-voice mixer with `5.1`/`7.1` ITU-R BS.775 downmix, clean-room `IMA-ADPCM`, 3D spatial panning (`ADR-036`, `ADR-046`); local transactional save containers (`ADR-040`).
- **Still open:** `XMA2` (deterministically rejected), Opus, the `XAudio2` voice/submix/effect graph, object-based spatial formats, `GameInput`, sockets and online services, cloud-synchronized saves.

### 2.9 Validation Breadth
- **Single hardware configuration.** Every hardware result through M10 was measured on one machine (AMD Ryzen 9 9950X3D, AMD Radeon RX 9070 XT). NVIDIA, Intel and memory-constrained systems are untested.
- **Toolchain.** MSVC only. `clang-cl` builds are unverified.
- **Public CI** executes the CPU-only tests; GPU-dependent tests run on the reference machine. See [milestone-10-test-classification.md](../verification/milestone-10-test-classification.md).

---

## 3. Sequencing Toward Authorized Real-World Applications

1. **Milestones 8–10 (completed, tagged `v0.8.0`–`v0.10.0`):** shader translation and differential validation; external DXIL, bindless, documented tiling, Win32 shims, multichannel audio; hardware raytracing, mesh shading, VRS, sampler feedback, enhanced barriers and the Phase II roadmap.
2. **Milestone 11-A (current):** guest process runtime, C/C++ runtime provider, window provider, DXGI bridge; gates `G1`–`G7` (authorized executable validation through first valid rendered frame) on unmodified stock-toolchain Windows D3D12 applications.
3. **Milestone 11-B / 11-C:** public GDK user-mode runtime and input (`G8`); static-TLS scaling.
4. **Milestone 12:** authorized, unencrypted application and engine bring-up (`G9`–`G10`); console-specific ABI work strictly against builds supplied by a rights holder.
5. **Milestones 13–14:** rendering and audio fidelity; multi-vendor hardware and release engineering.

Ordering and gate definitions: `ADR-059` and [post-m10-readiness-and-roadmap.md](post-m10-readiness-and-roadmap.md). **Since 2026-12-06 (`ADR-063`) items 3-5 are no longer worked in this order:** work is driven by one authorized, unencrypted console application at a time (intake, initialization, first frame, interactive execution), and each item is implemented when that application needs it.
