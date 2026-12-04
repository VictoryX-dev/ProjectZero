// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/core/compatibility_matrix.hpp"

#include <array>

namespace pz::core {

namespace {

constexpr std::array<CompatibilityFeatureEntry, 31> kCompatibilityMatrix{{
    // --- CpuExecutionAndAbi ---
    {
        .id = "exec.win64_native_abi",
        .domain = CompatibilityDomain::CpuExecutionAndAbi,
        .feature_name = "Native x86-64 Win64 ABI (DirectIdentity, XMM6-15, MXCSR, stack align)",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "Direct native x86-64 execution with ABI verifier trampoline and 16-byte stack alignment.",
        .verified_by_test = "pz_exec_tests: Win64AbiTest.*",
    },
    {
        .id = "exec.seh_unwind_pdata",
        .domain = CompatibilityDomain::CpuExecutionAndAbi,
        .feature_name = "PE32+ .pdata / UNWIND_INFO & SEH Fault Containment",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "RtlAddFunctionTable registration with bounded UNWIND_INFO validation and SEH guard.",
        .verified_by_test = "pz_exec_tests: UnwindAndSehTest.*",
    },
    {
        .id = "exec.static_tls_well_formed",
        .domain = CompatibilityDomain::CpuExecutionAndAbi,
        .feature_name = "PE32+ Static TLS (__declspec(thread) + PIMAGE_TLS_CALLBACK)",
        .support_level = CompatibilitySupportLevel::SupportedWithConstraints,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "OS-sanctioned 8-slot host donor bank (<= 64 KiB, <= 64 B align, dedicated non-exec .tls section). Zero gs:[58h]/TEB writes or .text patching (ADR-032).",
        .verified_by_test = "pz_m7_tests: StaticTlsAndCompatTest.*",
    },
    {
        .id = "exec.static_tls_malformed_or_merged",
        .domain = CompatibilityDomain::CpuExecutionAndAbi,
        .feature_name = "Malformed / Mid-Section Merged .tls or Oversized (>64 KiB) Static TLS",
        .support_level = CompatibilitySupportLevel::DeterministicallyRejected,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Deterministically rejected to prevent SECREL out-of-bounds memory corruption (ADR-032).",
        .verified_by_test = "pz_kernel_tests: ThreadAndTlsTest.StaticTlsPayloadDeterministicallyRejected",
    },

    // --- PeModuleLoader ---
    {
        .id = "pe.wx_sections",
        .domain = CompatibilityDomain::PeModuleLoader,
        .feature_name = "Writable + Executable (W+X) PE Sections",
        .support_level = CompatibilitySupportLevel::DeterministicallyRejected,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Strict W^X enforcement (ADR-014): no section may be simultaneously writable and executable.",
        .verified_by_test = "pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically",
    },
    {
        .id = "pe.clr_managed",
        .domain = CompatibilityDomain::PeModuleLoader,
        .feature_name = "CLR / .NET Managed PE Images",
        .support_level = CompatibilitySupportLevel::DeterministicallyRejected,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Only native unmanaged AMD64 PE32+ modules are supported.",
        .verified_by_test = "pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically",
    },
    {
        .id = "pe.delay_imports",
        .domain = CompatibilityDomain::PeModuleLoader,
        .feature_name = "PE Delay-Load Import Directory",
        .support_level = CompatibilitySupportLevel::DeterministicallyRejected,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "All imports must be eagerly bound through deny-by-default HostImportRegistry.",
        .verified_by_test = "pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically",
    },
    {
        .id = "pe.ordinal_imports",
        .domain = CompatibilityDomain::PeModuleLoader,
        .feature_name = "PE Ordinal-Based Imports",
        .support_level = CompatibilitySupportLevel::DeterministicallyRejected,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Imports must resolve explicitly by symbol name through HostImportRegistry.",
        .verified_by_test = "pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically",
    },
    {
        .id = "pe.forwarded_exports",
        .domain = CompatibilityDomain::PeModuleLoader,
        .feature_name = "PE Forwarded Exports",
        .support_level = CompatibilitySupportLevel::DeterministicallyRejected,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Export targets must resolve directly inside the loaded module image.",
        .verified_by_test = "pz_exec_tests: PeParserTest.RejectsUnsupportedFeaturesDeterministically",
    },
    {
        .id = "pe.relocations_dir64",
        .domain = CompatibilityDomain::PeModuleLoader,
        .feature_name = "PE32+ DIR64 Base Relocations",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "Supports IMAGE_REL_BASED_ABSOLUTE and IMAGE_REL_BASED_DIR64; rejects RELOCS_STRIPPED if relocated.",
        .verified_by_test = "pz_exec_tests: ModuleLoaderTest.*",
    },

    // --- MemoryAndCoherency ---
    {
        .id = "mem.guest_va_and_aliasing",
        .domain = CompatibilityDomain::MemoryAndCoherency,
        .feature_name = "Guest VA Placeholders & Multi-View MapViewOfFile3 Aliasing",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "DirectIdentity and ApertureRebased modes with VirtualAlloc2 placeholders and section aliasing.",
        .verified_by_test = "pz_memory_tests: GuestVaAndAliasTest.*",
    },
    {
        .id = "mem.console_pressure_profiles",
        .domain = CompatibilityDomain::MemoryAndCoherency,
        .feature_name = "Series S (7.6 GB) & Series X (13.5 GB) Guest Budget Pressure Profiles",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::OutOfMemory,
        .notes = "Explicit decimal GB vs binary GiB enforcement (ADR-011, ADR-033).",
        .verified_by_test = "pz_m7_tests: ResidencyAndBudgetTest.*",
    },
    {
        .id = "mem.coherency_6_verified_classes",
        .domain = CompatibilityDomain::MemoryAndCoherency,
        .feature_name = "ADR-012 Verified 6-Class CPU/GPU Coherency Engine",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "ImmutableGpu, ExplicitStagedUploadReadback, PrivateWriteWatchCoherent, SmallBufferShadowDiff (<=64 KiB AVX2), ScopedEpochPageTrap (VEH), DirectGpuUploadHeap (capability-gated).",
        .verified_by_test = "pz_graphics_tests: CoherencyTest.*",
    },
    {
        .id = "mem.coherency_class7_unsync_aliased",
        .domain = CompatibilityDomain::MemoryAndCoherency,
        .feature_name = "Unsynchronized Concurrent CPU+GPU Aliased VRAM (ADR-012 Class 7)",
        .support_level = CompatibilitySupportLevel::DeterministicallyRejected,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Hardware-bounded on discrete PCIe GPUs: ID3D12Heap cannot back Win32 CreateFileMapping2 CPU section views (ADR-024).",
        .verified_by_test = "pz_graphics_tests: CoherencyTest.WorkloadH_SixVerifiedClassesAndClass7Rejection",
    },

    // --- KernelAndThreading ---
    {
        .id = "kernel.handle_table_nonwrapping",
        .domain = CompatibilityDomain::KernelAndThreading,
        .feature_name = "32-Shard 40-Bit Generation Non-Wrapping GuestHandleTable",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::OutOfMemory,
        .notes = "Permanent slot retirement upon generation cap; zero handle wraparound (ADR-018).",
        .verified_by_test = "pz_kernel_tests: HandleTableTest.*",
    },
    {
        .id = "kernel.sync_and_wait_all",
        .domain = CompatibilityDomain::KernelAndThreading,
        .feature_name = "Kernel Event/Mutex/Semaphore, Atomic Non-Destructive wait_all, WaitOnAddress",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "Ascending object_id lock order, auto-reset signal preservation, cooperative cancellation.",
        .verified_by_test = "pz_kernel_tests: SyncPrimitivesTest.*",
    },
    {
        .id = "kernel.guest_threads_1to1",
        .domain = CompatibilityDomain::KernelAndThreading,
        .feature_name = "1:1 OS-Backed Guest Threads with Cooperative Cancellation & StrandedOnShutdown",
        .support_level = CompatibilitySupportLevel::SupportedWithConstraints,
        .rejection_category = ErrorCategory::InvalidState,
        .notes = "Never calls TerminateThread; non-cooperative threads are safely stranded with pinned ModuleExecutionLease (ADR-020).",
        .verified_by_test = "pz_kernel_tests: KernelRuntimeTest.NonCooperativeThreadStrandedOnShutdownInChildProcess",
    },
    {
        .id = "kernel.mn_user_fibers",
        .domain = CompatibilityDomain::KernelAndThreading,
        .feature_name = "M:N User-Mode Cooperative Fiber Scheduler",
        .support_level = CompatibilitySupportLevel::DeferredToFutureMilestone,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Not implemented; 1:1 OS threads are used for native SEH/TLS compatibility.",
        .verified_by_test = "pz_m7_tests: StaticTlsAndCompatTest.CompatibilityMatrixCoversAllRejections",
    },

    // --- StorageAndIo ---
    {
        .id = "io.sandboxed_readonly_iocp",
        .domain = CompatibilityDomain::StorageAndIo,
        .feature_name = "Sandboxed Read-Only Filesystem & Win32 IOCP Async I/O",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::PermissionDenied,
        .notes = "Post-open GetFinalPathNameByHandleW containment; 5-state IOCP request ownership; unbuffered 4 KiB alignment.",
        .verified_by_test = "pz_kernel_tests: AsyncIoTest.*",
    },
    {
        .id = "io.guest_fs_escape_or_write",
        .domain = CompatibilityDomain::StorageAndIo,
        .feature_name = "Guest Path Traversal, UNC/Absolute Escape, or Unsandboxed Writes",
        .support_level = CompatibilitySupportLevel::DeterministicallyRejected,
        .rejection_category = ErrorCategory::PermissionDenied,
        .notes = "Strictly blocked by SandboxedFileSystem canonical containment.",
        .verified_by_test = "pz_kernel_tests: FilesystemTest.RejectsTraversalAbsoluteUncAndDirectory",
    },

    // --- GraphicsD3d12 ---
    {
        .id = "gfx.d3d12_multi_queue_sync",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "D3D12 Direct + Async Compute + Copy Queues & Parallel Command Batching",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "GPU-side cross-queue waits, UINT64_MAX device-loss fence guard, thread-safe batch ExecuteCommandLists.",
        .verified_by_test = "pz_m7_tests: ScaleComputePsoTest.*",
    },
    {
        .id = "gfx.gpu_residency_lru",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "Multi-Heap Placed Allocator & Fence-Safe LRU GpuResidencyManager",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::OutOfMemory,
        .notes = "Priority-aware Evict/MakeResident paging; never evicts in-flight or CriticalPinned heaps (ADR-033).",
        .verified_by_test = "pz_m7_tests: ResidencyAndBudgetTest.*",
    },
    {
        .id = "gfx.pipeline_cache_async",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "128-Bit PipelineCache, ID3D12PipelineLibrary1 & Async Graphics/Compute PSOs",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::ConfigError,
        .notes = "Strict vendor/device/driver/FNV-1a64 envelope validation + non-blocking fallback PSO substitution (ADR-028, ADR-035).",
        .verified_by_test = "pz_m7_tests: ScaleComputePsoTest.*",
    },
    {
        .id = "gfx.execute_indirect",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "Validated ExecuteIndirect (Draw, DrawIndexed, Dispatch, Root Constants/Views)",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::InvalidArgument,
        .notes = "Validates stride, 4-byte alignment, ordering, root-sig match, bounds/non-overlap, and UAV->INDIRECT_ARGUMENT.",
        .verified_by_test = "pz_m6_tests: M6ExecuteIndirectTest.*",
    },
    {
        .id = "gfx.asset_streamer_10state",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "10-State Bounded Async AssetStreamer with Fallback SRV",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "Never exposes SRV before Copy->Direct visibility completes (ADR-029).",
        .verified_by_test = "pz_m6_tests: M6AssetStreamerTest.*",
    },
    {
        .id = "gfx.dxgi_flip_swapchain_pacer",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "Windowed Flip-Model DXGI Swapchain & Waitable FramePacer",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "Flip-discard, tearing capability-gated, waitable latency object, zero busy-spin (ADR-030).",
        .verified_by_test = "pz_m6_tests: M6SwapchainAndPacerTest.*",
    },
    {
        .id = "gfx.dxr_raytracing",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "Hardware Raytracing (DXR BLAS/TLAS/DispatchRays)",
        .support_level = CompatibilitySupportLevel::DeferredToFutureMilestone,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Explicitly deferred to Milestone 10 (ADR-027); enum seams return UnsupportedFeature.",
        .verified_by_test = "pz_m6_tests: M6PipelineAndCommandStreamTest.RejectsDxrSeamDeterministically",
    },
    {
        .id = "gfx.mesh_amplification_shaders",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "Mesh & Amplification Shader Pipelines (AS/MS)",
        .support_level = CompatibilitySupportLevel::DeferredToFutureMilestone,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Deferred to future graphics expansion milestone; VS/PS/CS + ExecuteIndirect active.",
        .verified_by_test = "pz_m7_tests: StaticTlsAndCompatTest.CompatibilityMatrixCoversAllRejections",
    },
    {
        .id = "gfx.enhanced_barriers",
        .domain = CompatibilityDomain::GraphicsD3d12,
        .feature_name = "D3D12 Enhanced Barriers (ID3D12GraphicsCommandList7)",
        .support_level = CompatibilitySupportLevel::DeferredToFutureMilestone,
        .rejection_category = ErrorCategory::UnsupportedFeature,
        .notes = "Bounded by Windows SDK 10.0.22621.0 header level; legacy D3D12 barriers are the verified baseline.",
        .verified_by_test = "pz_m6_tests: M6SubresourceStateTest.*",
    },

    // --- SystemServices ---
    {
        .id = "services.input_gamepad",
        .domain = CompatibilityDomain::SystemServices,
        .feature_name = "4-Port InputService (SyntheticScripted & Dynamic XInput1_4)",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "Radial deadzone normalization, vibration state, zero hot-path allocations (ADR-036).",
        .verified_by_test = "pz_m7_tests: ServicesAndPacingTest.*",
    },
    {
        .id = "services.audio_48khz_mixer",
        .domain = CompatibilityDomain::SystemServices,
        .feature_name = "48 kHz Stereo 32-Voice AudioService (Deterministic & Optional WASAPI Shared)",
        .support_level = CompatibilitySupportLevel::Supported,
        .rejection_category = ErrorCategory::None,
        .notes = "Bounded lock-ordered ring mixer, [-1, +1] clamp, clean fallback to NullDeterministic when headless (ADR-036).",
        .verified_by_test = "pz_m7_tests: ServicesAndPacingTest.*",
    },
}};

}  // namespace

std::span<const CompatibilityFeatureEntry> query_compatibility_matrix() noexcept {
    return kCompatibilityMatrix;
}

const CompatibilityFeatureEntry* find_compatibility_feature(std::string_view id) noexcept {
    for (const auto& entry : kCompatibilityMatrix) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

}  // namespace pz::core
