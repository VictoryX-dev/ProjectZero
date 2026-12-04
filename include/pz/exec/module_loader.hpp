// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace pz::exec {

struct ModuleTag {};
using ModuleHandle = core::StrongId<ModuleTag, std::uint64_t>;

struct ModuleLoadOptions {
    bool prefer_preferred_base{true};
    core::GuestVirtAddr explicit_guest_base{0};
    bool allow_relocation{true};
    bool allow_static_tls{true};
    bool allow_ordinal_imports{false};
    bool allow_delay_imports{false};
    bool allow_forwarded_exports{false};
    std::vector<ModuleHandle> required_guest_modules{};
};

struct LoadedSectionInfo {
    std::string name{};
    core::GuestVirtAddr guest_base{0};
    core::HostVirtAddr host_base{0};
    core::ByteSize mapped_size{0};
    platform::vm::PageAccess access{platform::vm::PageAccess::NoAccess};
    memory::PhysicalAllocationId backing_id{};
};

struct LoadedModuleInfo {
    ModuleHandle handle{};
    bool is_dll{false};
    core::GuestVirtAddr preferred_base{0};
    core::GuestVirtAddr actual_guest_base{0};
    core::HostVirtAddr actual_host_base{0};
    core::ByteSize mapped_size{0};
    core::GuestVirtAddr entry_point{0};
    bool was_relocated{false};
    bool has_registered_unwind{false};
    std::uint32_t active_execution_count{0};
    std::uint32_t dependent_module_count{0};
    bool has_static_tls{false};
    std::uint32_t assigned_tls_index{0};
    std::uint64_t total_tls_bytes{0};
    std::size_t delay_import_count{0};
    std::size_t forwarded_export_count{0};
    std::vector<LoadedSectionInfo> sections{};
};

class ModuleLoader;

class ModuleExecutionLease {
public:
    ModuleExecutionLease() noexcept = default;
    ~ModuleExecutionLease() noexcept;

    ModuleExecutionLease(ModuleExecutionLease&& other) noexcept;
    ModuleExecutionLease& operator=(ModuleExecutionLease&& other) noexcept;

    ModuleExecutionLease(const ModuleExecutionLease&) = delete;
    ModuleExecutionLease& operator=(const ModuleExecutionLease&) = delete;

    [[nodiscard]] bool valid() const noexcept { return loader_ != nullptr && handle_.is_valid(); }
    [[nodiscard]] ModuleHandle module_handle() const noexcept { return handle_; }

private:
    friend class ModuleLoader;
    ModuleExecutionLease(
        ModuleLoader* loader,
        ModuleHandle handle,
        memory::VaPinGuard pin) noexcept;

    void release() noexcept;

    ModuleLoader* loader_{nullptr};
    ModuleHandle handle_{};
    memory::VaPinGuard va_pin_{};
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class ModuleLoader {
public:
    ModuleLoader(
        memory::GuestVaManager& va_mgr,
        memory::PhysicalMemoryManager& phys_mgr,
        UnwindRegistry& unwind_registry) noexcept;
    ~ModuleLoader() noexcept;

    ModuleLoader(const ModuleLoader&) = delete;
    ModuleLoader& operator=(const ModuleLoader&) = delete;

    [[nodiscard]] core::Result<ModuleHandle> load_module(
        std::span<const std::byte> pe_file_bytes,
        const HostImportRegistry& imports,
        const ModuleLoadOptions& options = {}) noexcept;

    [[nodiscard]] core::Status unload_module(ModuleHandle handle) noexcept;

    [[nodiscard]] core::Result<core::GuestVirtAddr> resolve_export(
        ModuleHandle handle,
        std::string_view export_name) const noexcept;

    [[nodiscard]] core::Result<core::GuestVirtAddr> resolve_export_by_ordinal(
        ModuleHandle handle,
        std::uint16_t ordinal) const noexcept;

    // Registers all non-forwarded named and ordinal exports (plus forwarded exports when
    // allow_forwarded_exports was enabled for provider) into `registry` under `import_dll_name`.
    [[nodiscard]] core::Result<std::size_t> export_module_symbols_to_registry(
        ModuleHandle provider,
        std::string_view import_dll_name,
        HostImportRegistry& registry) const noexcept;

    // Resolves an export from `handle`, transitively following forwarded exports through
    // `registry` up to `max_depth` hops (default 8; cycles fail deterministically with InvalidArgument).
    [[nodiscard]] core::Result<core::GuestVirtAddr> resolve_export_with_forwarding(
        ModuleHandle handle,
        std::string_view export_name,
        const HostImportRegistry& registry,
        std::uint32_t max_depth = 8u) const noexcept;

    [[nodiscard]] core::Result<LoadedModuleInfo> query_module(ModuleHandle handle) const;

    [[nodiscard]] core::Result<ModuleExecutionLease> acquire_execution_lease(
        ModuleHandle handle) noexcept;

    // Fast-path inline check: returns false (< 1 ns relaxed load) when zero static-TLS
    // modules are loaded, ensuring 0% overhead on non-TLS execution hot paths.
    [[nodiscard]] bool has_any_static_tls_modules() const noexcept {
        return active_static_tls_modules_.load(std::memory_order_acquire) != 0u;
    }

    // Ensures the calling OS thread has initialized its donor TLS block and executed
    // DLL_THREAD_ATTACH callbacks for `handle` (zero locks on steady-state fast path).
    // Caller MUST hold a ModuleExecutionLease for `handle`!
    [[nodiscard]] core::Status ensure_current_thread_tls(ModuleHandle handle) noexcept;

    // Invokes DLL_THREAD_DETACH callbacks in reverse attachment order for all static-TLS
    // modules attached on the calling OS thread (called by GuestThreadManager before
    // releasing ModuleExecutionLease, and by host FLS destructor on thread exit).
    void notify_current_thread_exit() noexcept;

    [[nodiscard]] std::size_t loaded_module_count() const noexcept;

private:
    friend class ModuleExecutionLease;

    struct LoadedModuleRecord {
        ModuleHandle handle{};
        bool is_dll{false};
        memory::VaHandle va_handle{};
        core::GuestVirtAddr preferred_base{0};
        core::GuestVirtAddr actual_guest_base{0};
        core::HostVirtAddr actual_host_base{0};
        core::ByteSize mapped_size{0};
        core::GuestVirtAddr entry_point{0};
        bool was_relocated{false};
        UnwindTableHandle unwind_handle{};
        std::uint32_t active_execution_count{0};
        std::uint32_t dependent_module_count{0};
        std::vector<ModuleHandle> required_dependencies{};
        bool has_static_tls{false};
        StaticTlsSlotLease tls_slot{};
        std::uint32_t tls_size_of_zero_fill{0};
        std::uint64_t tls_total_bytes{0};
        std::vector<std::byte> tls_template{};
        std::vector<void*> tls_callbacks{};
        std::vector<LoadedSectionInfo> sections{};
        std::vector<memory::PhysicalAllocationId> all_backings{};
        std::map<std::string, core::GuestVirtAddr, std::less<>> exports{};
        std::map<std::uint16_t, core::GuestVirtAddr> ordinal_exports{};
        struct ForwardedExportRecord {
            std::string name{};
            std::uint16_t ordinal{0};
            std::string target_module{};
            std::string target_symbol_or_ordinal{};
        };
        std::vector<ForwardedExportRecord> forwarded_exports{};
        std::size_t delay_import_count{0};
    };

    void release_execution_lease(ModuleHandle handle) noexcept;
    void cleanup_module_unlocked(LoadedModuleRecord& rec) noexcept;

    memory::GuestVaManager& va_mgr_;
    memory::PhysicalMemoryManager& phys_mgr_;
    UnwindRegistry& unwind_registry_;

    // Level 1.5 lock (ADR-017): acquired before Level 1.60 StaticTlsSlotBank and Level 2 GuestVaManager.
    mutable memory::ContentionMutex mutex_{};
    std::atomic<std::uint64_t> next_module_id_{1};
    std::atomic<std::uint32_t> active_static_tls_modules_{0};
    std::unordered_map<std::uint64_t, LoadedModuleRecord> modules_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::exec
