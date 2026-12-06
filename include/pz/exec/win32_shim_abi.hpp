// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>

#include "pz/core/error.hpp"
#include "pz/exec/host_imports.hpp"

namespace pz::memory {
class GuestVaManager;
class PhysicalMemoryManager;
class MemoryBudgetTracker;
}  // namespace pz::memory

namespace pz::kernel {
class KernelRuntime;
class SandboxedFileSystem;
}  // namespace pz::kernel

namespace pz::services {
class SaveContainerService;
class SystemInfoService;
class InputService;
}  // namespace pz::services

namespace pz::exec {

struct Win32ShimDeps {
    memory::GuestVaManager* va_manager{nullptr};
    memory::PhysicalMemoryManager* physical_memory{nullptr};
    memory::MemoryBudgetTracker* budget_tracker{nullptr};
    kernel::KernelRuntime* kernel_runtime{nullptr};
    kernel::SandboxedFileSystem* asset_fs{nullptr};
    services::SaveContainerService* save_service{nullptr};
    services::SystemInfoService* system_info{nullptr};
    services::InputService* input_service{nullptr};
    // ADR-052: opt-in documented Windows d3d12.dll / dxgi.dll COM bridge for unmodified
    // standard Windows <d3d12.h> executables (distinct from Xbox console kernelx/d3d12_x).
    bool enable_host_d3d12_com_bridge{false};
    // M11-A (ADR-055): CreateEvent* returns real unnamed host event handles (as the D3D12 bridge
    // mode does) without registering any d3d12/dxgi thunks, and the guest-visible last-error
    // value is mirrored into the host thread's last error so forwarded host functions and shim
    // functions share one GetLastError() view. Off by default: M9/M10 behaviour is unchanged.
    bool host_event_handles{false};
    bool mirror_last_error_to_host{false};
};

struct Win32ShimMetrics {
    std::uint64_t heap_alloc_calls{0};
    std::uint64_t heap_realloc_calls{0};
    std::uint64_t heap_free_calls{0};
    std::uint64_t heap_live_bytes{0};
    std::uint64_t virtual_alloc_calls{0};
    std::uint64_t virtual_free_calls{0};
    std::uint64_t virtual_live_bytes{0};
    std::uint64_t sync_calls{0};
    std::uint64_t tls_calls{0};
    std::uint64_t file_open_calls{0};
    std::uint64_t file_read_calls{0};
    std::uint64_t file_write_calls{0};
    std::uint64_t file_rejected_escapes{0};
    std::uint64_t xinput_calls{0};
    std::uint64_t clock_calls{0};
    std::uint64_t d3d12_com_bridge_calls{0};
};

// Budgeted, sandboxed Win32 / UCRT / XInput host shim bridge (ADR-045, Lock Level 1.80).
// Routes documented KERNEL32.dll, KERNELBASE.dll, ucrtbase.dll, VCRUNTIME140.dll, and
// XInput1_4.dll imports strictly into Project Zero's GuestVaManager, PhysicalMemoryManager,
// KernelRuntime, SandboxedFileSystem (assets/...), SaveContainerService (saves/...), and
// InputService — never escaping to raw host paths or unbudgeted host heap allocations.
class Win32ShimContext {
public:
    class ScopedActiveContext {
    public:
        explicit ScopedActiveContext(Win32ShimContext& ctx) noexcept;
        ~ScopedActiveContext() noexcept;

        ScopedActiveContext(const ScopedActiveContext&) = delete;
        ScopedActiveContext& operator=(const ScopedActiveContext&) = delete;

    private:
        Win32ShimContext* previous_{nullptr};
    };

    [[nodiscard]] static core::Result<std::unique_ptr<Win32ShimContext>> create(
        const Win32ShimDeps& deps) noexcept;

    ~Win32ShimContext() noexcept;

    Win32ShimContext(const Win32ShimContext&) = delete;
    Win32ShimContext& operator=(const Win32ShimContext&) = delete;

    // Registers all documented Win32/UCRT/XInput shim thunks into `registry`.
    [[nodiscard]] core::Status register_into(HostImportRegistry& registry) noexcept;

    // Sets/clears the process default fallback context used by guest worker threads that
    // inherit no thread-local ScopedActiveContext override.
    void set_as_default_context() noexcept;
    void clear_default_context() noexcept;

    [[nodiscard]] Win32ShimMetrics metrics() const noexcept;

    // Releases all live guest-budgeted HeapAlloc/VirtualAlloc blocks and open file handles.
    void shutdown() noexcept;

    struct Impl;
    [[nodiscard]] Impl* impl_raw() noexcept { return impl_.get(); }

private:
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit Win32ShimContext(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::exec
