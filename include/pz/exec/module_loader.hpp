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
    // WP-E3 (W2A-6): when true, load_module(), unload_module() and ~ModuleLoader() never run the
    // image's TLS callbacks with DLL_PROCESS_ATTACH / DLL_PROCESS_DETACH (they would run on the
    // embedder thread). The embedder runs them on the guest threads a native loader would use:
    // ensure_current_thread_tls(handle, TlsAttachReason::Process) on the first guest thread and
    // run_process_detach_on_current_thread() on the thread that ends the process. Default off:
    // unchanged M1-M10 behaviour.
    bool defer_process_tls_callbacks{false};
};

// Which notification a thread's first static-TLS initialization delivers to the TLS callbacks.
enum class TlsAttachReason : std::uint8_t {
    Thread,   // DLL_THREAD_ATTACH (every thread)
    Process,  // DLL_PROCESS_ATTACH (once per module; only for defer_process_tls_callbacks modules)
};

// Result of a batch of TLS callback invocations on the calling thread.
struct TlsCallbackReport {
    std::uint32_t invoked{0};       // callbacks entered
    bool faulted{false};            // a callback raised an SEH exception (the batch stopped there)
    std::uint32_t seh_exception_code{0};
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
    // ---- TLS callbacks (WP-E3) -------------------------------------------------------------------
    std::size_t tls_callback_count{0};                // entries in the image's TLS callback array
    bool process_tls_callbacks_deferred{false};       // loaded with defer_process_tls_callbacks
    std::uint32_t process_attach_callbacks_run{0};    // DLL_PROCESS_ATTACH callbacks entered
    std::uint32_t process_attach_host_thread_id{0};   // thread they ran on (0 = not run)
    std::uint32_t process_detach_callbacks_run{0};    // DLL_PROCESS_DETACH callbacks entered
    std::uint32_t process_detach_host_thread_id{0};   // thread they ran on (0 = not run)
    // Faults raised inside DLL_THREAD_DETACH / DLL_PROCESS_DETACH callbacks. The Windows loader
    // swallows them (measured: the process carries on), so the loader does too and only counts them.
    std::uint32_t detach_callback_faults{0};
    std::uint32_t first_detach_callback_fault_code{0};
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
    // Same; with TlsAttachReason::Process the callbacks receive DLL_PROCESS_ATTACH instead of
    // DLL_THREAD_ATTACH. Process is accepted once per module, only for a module loaded with
    // defer_process_tls_callbacks, and only on a thread whose block for `handle` is not yet
    // initialized; the thread and the number of callbacks are recorded (LoadedModuleInfo).
    [[nodiscard]] core::Status ensure_current_thread_tls(ModuleHandle handle, TlsAttachReason reason) noexcept;

    // Invokes DLL_THREAD_DETACH callbacks for all static-TLS modules attached on the calling OS
    // thread: modules in reverse attachment order, the callbacks of one module in TLS-table order,
    // as natively (called by GuestThreadManager before
    // releasing ModuleExecutionLease, and by host FLS destructor on thread exit).
    void notify_current_thread_exit() noexcept;

    // Forgets every static-TLS attachment of this loader on the calling OS thread WITHOUT running
    // any callback (neither now nor from the host FLS destructor at OS thread exit): for a guest
    // thread that a native process would have killed (WP-E3, W2A-9).
    void discard_current_thread_exit() noexcept;

    // Runs the DLL_PROCESS_DETACH callbacks of a defer_process_tls_callbacks module, in TLS-table
    // order (as natively), on the calling thread (the thread that ends the guest process), once per module and
    // only after its deferred DLL_PROCESS_ATTACH ran. The calling thread's DLL_THREAD_DETACH for
    // the module is dropped (natively the exiting thread receives only DLL_PROCESS_DETACH). A fault
    // stops the batch and is swallowed (counted), as by the Windows loader. Caller MUST hold a
    // ModuleExecutionLease for `handle`.
    TlsCallbackReport run_process_detach_on_current_thread(ModuleHandle handle) noexcept;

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
        bool defer_process_tls_callbacks{false};
        bool process_attach_started{false};
        bool process_detach_started{false};
        std::uint32_t process_attach_callbacks_run{0};
        std::uint32_t process_attach_host_thread_id{0};
        std::uint32_t process_detach_callbacks_run{0};
        std::uint32_t process_detach_host_thread_id{0};
        std::uint32_t detach_callback_faults{0};
        std::uint32_t first_detach_callback_fault_code{0};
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
    // Counts a fault raised inside a detach callback of `handle` (swallowed, as natively).
    void note_detach_callback_fault(ModuleHandle handle, std::uint32_t code) noexcept;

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
