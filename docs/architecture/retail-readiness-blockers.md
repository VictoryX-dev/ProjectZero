# Project Zero — Retail-Readiness Blocker Audit (`ADR-042`)

> **Authority:** Milestone 8 (`v0.8.0`) — Binding Disclosure per `ADR-007` and `ADR-042`.  
> **Honesty & Scope Statement:** Passing Milestone 8's 6-stage `GuestApplicationHarness` gate, `DifferentialRenderValidator`, and multi-gigabyte endurance stress proves that Project Zero can load, link, translate shaders for, and execute independently authored, multi-module clean-room PE32+ `.exe` + `.dll` applications on Windows x86-64 / Direct3D 12 hardware. **It does NOT establish retail Xbox game compatibility.** This document catalogs every concrete technical, architectural, and legal/clean-room blocker separating Project Zero (`v0.8.0`) from any future authorized retail title testing.

---

## 1. Executive Summary of Remaining Blockers

| # | Blocker Domain | Status in M8 (`v0.8.0`) | Severity | Target Horizon |
| :---: | :--- | :--- | :---: | :--- |
| 1 | **Retail Package Containers & Encryption (`XVC` / `MSIXVC`)** | Unsupported (`[UNKNOWN]` / Clean-Room Boundary) | **Critical** | Future Authorized Research (Post-M8) |
| 2 | **Console OS & GDK System DLL ABI Surface (`kernelx`, `xgameruntime`, `d3d12_x`, `xcrypt`, `xaudio2`)** | Clean-room `pz_guest_imports` ABI only; console DLLs unimplemented | **Critical** | Milestones 9–10+ |
| 3 | **Precompiled Console DXIL, RDNA2 Wave64 & Vendor Shader Intrinsics** | Clean-room `PZSH` -> SM 6.0 DXIL only | **Critical** | Milestones 9–10 |
| 4 | **Hardware Console Texture Tiling / Macro-Tiling & `BCPack` / `DirectStorage` GDeflate** | Linear + standard D3D12 `BC1`–`BC7` only; `ConsoleTiledUnsupported` rejected | **High** | Milestone 9+ |
| 5 | **True Unsynchronized Concurrent CPU+GPU UMA Coherency (`ADR-012` Class 7)** | Deterministically rejected (`UnsupportedFeature`, `ADR-024`) | **High (Hardware-Bounded)** | Architectural / APU-Specific Research |
| 6 | **Advanced GPU Pipeline Stages (`DXR`, `Mesh`/`Amplification`, `VRS`, `Sampler Feedback`, `Geometry`/`Tessellation`, Enhanced Barriers)** | Deterministically rejected / deferred (`ADR-027`) | **High** | Milestone 10 (`DXR` / Advanced GPU) |
| 7 | **PE / Execution Edge Cases (`Delay-Load Imports`, `Forwarded Exports`, `SEH` C++ Exceptions Across Host/Guest Boundaries, `M:N` Fibers, `>8` Static-TLS Modules)** | Deterministically rejected or bounded (`ADR-032`, `ADR-039`) | **Medium** | Milestone 9 |
| 8 | **Hardware Audio Codecs (`XMA2` / Hardware `Opus`), Spatial 7.1/Atmos & Encrypted Cloud Save Sync** | `48 kHz` stereo float32 PCM mixer + local `PZSV` save containers only | **Medium** | Milestone 9+ |

---

## 2. Detailed Engineering Breakdown

### 2.1 Retail Package Containers & Content Protection (`XVC` / `MSIXVC`)
- **Gap:** Retail console software is distributed inside encrypted, integrity-hashed `XVC` / `MSIXVC` virtual disk containers with chunked streaming metadata and OS-managed key derivation.
- **Current State:** `SandboxedFileSystem` (`ADR-022`) serves unencrypted, directory-mounted read-only asset trees validated via `GetFinalPathNameByHandleW`.
- **Blocker:** Project Zero will never bypass DRM or embed proprietary cryptographic keys (`ADR-007`). Any future testing against non-synthetic applications must strictly target user-authorized, unencrypted binaries (e.g., open-source / homebrew / authorized dev-kit builds).

### 2.2 Console System DLL ABI Surface (`kernelx.dll`, `xgameruntime.dll`, `d3d12_x.dll`, etc.)
- **Gap:** Real GDK / console executables import hundreds to thousands of Win32/WinRT/XDK/GDK symbols across `kernelx.dll`, `kernelbase.dll`, `ntdll.dll`, `xgameruntime.dll`, `d3d12_x.dll`, `dxgi.dll`, `xaudio2_9.dll`, `ws2_32.dll`, and `ucrtbase.dll` (including undocumented/console-only entrypoints, structured `XTaskQueue` async dispatch, `XUser`/`XGameSave` providers, and `D3D12XBOX_*` extensions).
- **Current State:** `ModuleLoader` and `HostImportRegistry` bind imports strictly deny-by-default (`ADR-015`, `ADR-039`) and emit `DiagnosticCategory::UnresolvedImportSymbol` for every unimplemented symbol rather than fabricating silent zero-returning stubs.
- **Blocker:** Implementing a broad, spec-accurate compatibility shim layer for documented Win32/GDK APIs—while keeping undocumented console-exclusive extensions honestly surfaced via `CompatibilityDiagnostics`—requires multi-milestone API coverage work (M9+).

### 2.3 Precompiled Console DXIL, RDNA2 Wave64 & Proprietary Shader Intrinsics
- **Gap:** Retail titles ship precompiled DXIL (or console-specific compiled shader binaries / RDNA2 ISA) rather than clean-room `PZSH` IR, and frequently rely on SM 6.5–6.7 features, Wave64 wave-size assumptions, vendor intrinsics (`AGS` / `NVAPI` / `D3D12X` resource/descriptor extensions), root signature version `1.1`/`1.2`, and dynamic resource indexing (`ResourceDescriptorHeap[]`).
- **Current State:** `ShaderTranslator` (`ADR-037`) validates and lowers clean-room `PZSH` IR (`Vertex`/`Pixel`/`Compute`) to live hardware-signed SM 6.0 DXIL via in-process `dxil.dll` + `dxcompiler.dll`. Unsupported stages (`Geometry`, `Hull`, `Domain`, `Amplification`, `Mesh`, `Raytracing`) and unsupported opcodes (`>= 0xFF00`) fail deterministically.
- **Blocker:** Supporting external precompiled DXIL containers (parsing LLVM 3.7 bitcode metadata, patching/rewriting console-specific resource bindings or wave assumptions, and expanding to SM 6.6+ bindless descriptor indexing) is a major M9–M10 subsystem.

### 2.4 Hardware Console Texture Tiling, `BCPack` & `DirectStorage` GDeflate
- **Gap:** Console titles frequently upload pre-swizzled RDNA2 micro/macro-tiled texture surfaces directly into placed heaps (`XGTextureAddressComputer` / `D3D12X` tile modes) and stream `BCPack` / `GDeflate`-compressed asset chunks via hardware decompression queues.
- **Current State:** `FormatCompatibility` (`ADR-038`) supports linear and standard D3D12 `BC1`/`BC3`/`BC4`/`BC5`/`BC6H`/`BC7` block-compressed textures (`4x4` footprint + 256-byte row-pitch rules), typeless depth views, and 4-channel SRV swizzles, while deterministically rejecting `GuestTextureLayout::ConsoleTiledUnsupported`, `NV12`, `P010`, and mobile formats.
- **Blocker:** Detiling undocumented hardware swizzle layouts without clean-room documentation is out of scope; GPU compute-based `GDeflate` decompression and documented linear/BC streaming remain future M9+ work.

### 2.5 Unsynchronized Concurrent CPU+GPU Shared-Memory Aliasing (`ADR-012` Class 7)
- **Gap:** Unified Memory Architecture (UMA) consoles allow CPU cores and GPU shader units to concurrently alias and coherently access the same physical DRAM pages without explicit PCIe transfers or `ID3D12Heap`/`CreateFileMapping2` boundary splits.
- **Current State:** `GpuCoherencyManager` supports 6 verified coherency classes (`ImmutableGpu`, `ExplicitStagedUploadReadback`, `PrivateWriteWatchCoherent`, `SmallBufferShadowDiff`, `ScopedEpochPageTrap`, and capability-gated `DirectGpuUploadHeap` over ReBAR), and deterministically rejects Class 7 (`UnsynchronizedConcurrentCpuGpuAliased`, `ADR-024`).
- **Blocker:** On discrete PCIe GPUs (including the RX 9070 XT test host), `ID3D12Heap` cannot back Win32 `CreateFileMapping2` CPU views. Class 7 remains hardware-bounded on discrete GPUs and would require APU-specific research or explicit software coherency/fencing traps with known performance penalties.

### 2.6 Deferred GPU Pipeline Features (`DXR`, Mesh/Amplification, VRS, Tessellation, Enhanced Barriers)
- **Gap:** Modern titles use Hardware Raytracing (`DXR` BLAS/TLAS/`DispatchRays`/inline `RayQuery`), Mesh & Amplification Shaders (`AS`/`MS`), Variable Rate Shading (`VRS`), Sampler Feedback, Geometry/Hull/Domain tessellation shaders, and D3D12 Enhanced Barriers (`ID3D12GraphicsCommandList7`).
- **Current State:** Production `DXR` is explicitly deferred to **Milestone 10 (`ADR-027`)**; `Mesh`/`Amplification`/`Geometry`/`Hull`/`Domain` shaders are deterministically rejected in `ShaderTranslator` (`ADR-037`); Enhanced Barriers are bounded by Windows SDK `10.0.22621.0` headers.
- **Blocker:** Planned sequentially across Milestones 9–10 after core translation and compatibility infrastructure stabilizes.

### 2.7 Execution, PE Loader & Threading Constraints
- **Gap:** Large C++ binaries may use PE delay-load imports, forwarded DLL exports, >8 simultaneous DLLs with static `.tls` sections, static `.tls` templates exceeding `64 KiB`, full C++ EH (`__CxxFrameHandler4`) propagation across host/guest call boundaries, or custom `M:N` user-mode fiber schedulers.
- **Current State:**
  - `StaticTlsSlotBank` (`ADR-032`) provides 8 OS-sanctioned donor slots (`<= 64 KiB`, `<= 64 B` alignment, dedicated non-exec `.tls` section), rejecting malformed/merged `.tls` layouts and returning `OutOfMemory` beyond 8 concurrent static-TLS modules.
  - `PeParser`/`ModuleLoader` reject `W+X` sections, CLR images, delay-load imports, and forwarded exports, while supporting PE32+ `.exe` + `.dll` multi-module linking and opt-in validated ordinal imports (`ADR-039`).
  - `GuestThreadManager` uses 1:1 OS threads (`ADR-020`) rather than `M:N` fibers.
- **Blocker:** Expanding donor bank capacity (if needed), supporting eager-bound delay-import tables, and handling forwarded export resolution cleanly inside `ModuleLoader` are targeted for Milestone 9.

### 2.8 Audio Codecs, Spatial Audio & Networked/Cloud Services
- **Gap:** Retail applications commonly rely on hardware-accelerated `XMA2` / `Opus` audio decoding, 7.1 / Windows Sonic / Dolby Atmos spatial mixing, multiplayer sockets (`Winsock2` / `PlayFab`), and encrypted cloud-synced save containers.
- **Current State:** `AudioService` (`ADR-036`) provides a deterministic `48 kHz` stereo float32 32-voice mixer (`NullDeterministic` + optional WASAPI shared output), and `SaveContainerService` (`ADR-040`) provides local sandboxed, quota-enforced, `FNV-1a64`-verified transactional save blobs.
- **Blocker:** Software `Opus` decoding, multichannel downmixing, and sandboxed networking/profile abstractions remain Milestone 9+ work.

---

## 3. Recommended Sequencing Toward Authorized Real-World Applications

1. **Milestone 8 (Current):** Lock verified `PZSH` -> live DXIL translation, full multi-pass D3D12 render state + differential parity (`0` fallbacks), PE32+ `.exe` + `.dll` multi-module linking, unified 7-category diagnostics, transactional save storage, multi-GB 5-category memory endurance, and the 6-stage `GuestApplicationHarness`.
2. **Milestone 9:** Expand documented Win32/CRT/GDK-subset host shim surface, delay-load & forwarded-export PE support, external precompiled DXIL reflection/loading, SM 6.6 bindless descriptors, and multichannel audio / codec decoding.
3. **Milestone 10:** Production DXR (`BLAS`/`TLAS`/`DispatchRays`, `ADR-027`), Mesh/Amplification shaders, VRS, and SDK-upgraded Enhanced Barriers.
