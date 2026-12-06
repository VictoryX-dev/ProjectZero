// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/abi/guest_process.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "guest_memory_observation.hpp"
#include "guest_runtime.hpp"
#include "kernel32_provider.hpp"
#include "private_runtime.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/exec/win32_shim_abi.hpp"
#include "pz/exec/win32_shim_internal.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/system_services.hpp"

namespace pz::abi {

namespace {

constexpr std::uint32_t kTimeoutExitCode = 258u;  // WAIT_TIMEOUT

// ---- Host quarantine (WP-E3, W2A-3) ----------------------------------------------------------------
// A guest process whose threads could not be stopped (stranded, ADR-020) is quarantined at teardown:
// everything a stranded thread can reach stays alive, so the host process can never run another
// guest. The message lives in static storage (core::Error holds a string_view).
std::atomic<std::size_t> g_quarantined_stranded{0};
std::once_flag g_quarantine_once;
char g_quarantine_message[200] = {};

void record_host_quarantine(std::size_t stranded) noexcept {
    std::call_once(g_quarantine_once, [stranded]() noexcept {
        (void)std::snprintf(g_quarantine_message, sizeof(g_quarantine_message),
                            "a previous guest process in this host process was quarantined: it left %zu stranded "
                            "thread(s) that may still run guest code; no further guest process can run in this host "
                            "process",
                            stranded);
        g_quarantined_stranded.store(stranded, std::memory_order_release);
    });
}

[[nodiscard]] core::Error host_quarantine_error() noexcept {
    return core::Error::make(core::ErrorCategory::InvalidState, std::string_view{g_quarantine_message});
}

[[nodiscard]] GuestLoadError load_error(core::Error e, std::string detail, std::string module = {},
                                        std::string symbol = {}) {
    return GuestLoadError{.error = e, .module = std::move(module), .symbol = std::move(symbol), .detail = std::move(detail)};
}

[[nodiscard]] GuestExitReason to_public(detail::ExitCause c) noexcept {
    switch (c) {
        case detail::ExitCause::ReturnedFromEntry:
            return GuestExitReason::ReturnedFromEntry;
        case detail::ExitCause::ExitRequested:
            return GuestExitReason::ExitRequested;
        case detail::ExitCause::AbortOrTerminate:
            return GuestExitReason::AbortOrTerminate;
        case detail::ExitCause::UnhandledFault:
            return GuestExitReason::UnhandledFault;
        case detail::ExitCause::RejectedImportCalled:
            return GuestExitReason::RejectedImportCalled;
        case detail::ExitCause::Timeout:
            return GuestExitReason::Timeout;
        case detail::ExitCause::None:
            break;
    }
    return GuestExitReason::ReturnedFromEntry;
}

[[nodiscard]] std::string_view exception_name(std::uint32_t code) noexcept {
    switch (code) {
        case 0xC0000005u: return "EXCEPTION_ACCESS_VIOLATION";
        case 0xC0000006u: return "EXCEPTION_IN_PAGE_ERROR";
        case 0xC000001Du: return "EXCEPTION_ILLEGAL_INSTRUCTION";
        case 0xC0000025u: return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
        case 0xC000008Cu: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
        case 0xC000008Du: return "EXCEPTION_FLT_DENORMAL_OPERAND";
        case 0xC000008Eu: return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
        case 0xC0000090u: return "EXCEPTION_FLT_INVALID_OPERATION";
        case 0xC0000094u: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
        case 0xC0000095u: return "EXCEPTION_INT_OVERFLOW";
        case 0xC0000096u: return "EXCEPTION_PRIV_INSTRUCTION";
        case 0xC00000FDu: return "EXCEPTION_STACK_OVERFLOW";
        case 0xC0000409u: return "STATUS_STACK_BUFFER_OVERRUN (fail fast)";
        case 0x80000003u: return "EXCEPTION_BREAKPOINT";
        case 0x80000004u: return "EXCEPTION_SINGLE_STEP";
        case 0xE06D7363u: return "unhandled C++ exception (0xE06D7363)";
        default: return "unhandled exception";
    }
}

[[nodiscard]] std::string hex64(std::uint64_t v) {
    char buf[24];
    (void)std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

// "<module>+0x<offset>" for an address in the guest image or a host module; module base names
// only (never host directory names).
[[nodiscard]] std::string locate_address(const detail::GuestRuntime& rt, std::uint64_t address) {
    char buf[64];
    if (rt.image_base != 0u && address >= rt.image_base && address - rt.image_base < rt.image_size) {
        (void)std::snprintf(buf, sizeof(buf), "+0x%llX", static_cast<unsigned long long>(address - rt.image_base));
        return detail::narrow_utf8(rt.exe_name) + buf + " (guest image)";
    }
    HMODULE m = nullptr;
    if (address != 0u &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(static_cast<std::uintptr_t>(address)), &m) != FALSE &&
        m != nullptr) {
        wchar_t path[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(m, path, MAX_PATH);
        std::wstring_view name{path, n};
        if (const auto slash = name.find_last_of(L"\\/"); slash != std::wstring_view::npos) {
            name.remove_prefix(slash + 1u);
        }
        (void)std::snprintf(buf, sizeof(buf), "+0x%llX",
                            static_cast<unsigned long long>(address - reinterpret_cast<std::uintptr_t>(m)));
        return detail::narrow_utf8(name) + buf + " (host module)";
    }
    return "an address outside every loaded module";
}

// The first fault captured in a guest thread's top-level filter, described.
[[nodiscard]] std::optional<GuestFault> captured_fault(const detail::GuestRuntime& rt) {
    if (rt.fault_state.load(std::memory_order_acquire) != 2) {
        return std::nullopt;
    }
    const detail::FaultCapture& f = rt.first_fault;
    GuestFault out{};
    out.code = f.code;
    out.address = f.address;
    std::string d{exception_name(f.code)};
    if ((f.code == 0xC0000005u || f.code == 0xC0000006u) && f.parameter_count >= 2u) {
        const char* kind = f.parameters[0] == 0u ? "read" : (f.parameters[0] == 1u ? "write" : "execute (DEP)");
        d += std::string{": "} + kind + " of address " + hex64(f.parameters[1]);
    }
    d += " at " + hex64(f.address) + " = " + locate_address(rt, f.address);
    d += f.on_main_thread ? " on the guest main thread" : " on a guest worker thread";
    out.description = std::move(d);
    return out;
}

// V3B-9 (ADR-062 item 6): the condition a fast-fail emulation recorded, and where it was raised.
void fill_fast_fail(const detail::GuestRuntime& rt, const detail::PrivateRuntimeState& priv, GuestExitStatus& st) {
    const std::uint32_t condition = priv.fastfail_condition.load(std::memory_order_acquire);
    if (condition == 0u) {
        return;
    }
    st.fast_fail_condition = condition;
    const char* const via = priv.fastfail_via.load(std::memory_order_acquire);
    std::string site;
    if (const std::uintptr_t caller = rt.fast_fail_caller.load(std::memory_order_acquire); caller != 0u) {
        const void* const p = reinterpret_cast<const void*>(caller);
        std::string module;
        std::uintptr_t base = 0u;
        if (rt.image_base != 0u && caller >= rt.image_base && caller - rt.image_base < rt.image_size) {
            module = detail::narrow_utf8(rt.exe_name);
            base = rt.image_base;
        } else if (const detail::PrivateModule* m = detail::private_module_for(rt, p); m != nullptr) {
            module = m->file_name;
            base = m->base;
        }
        if (!module.empty()) {
            char off[24];
            (void)std::snprintf(off, sizeof(off), "+0x%llX", static_cast<unsigned long long>(caller - base));
            site = module + off;
        }
    }
    if (via != nullptr) {
        site += (site.empty() ? "via " : " via ");
        site += via;
    }
    st.fast_fail_site = std::move(site);
}

// Binds the embedder thread to the guest for host-side phases that may run guest callbacks
// (static-TLS callbacks during load/unload).
class ScopedEmbedderBinding {
public:
    ScopedEmbedderBinding(detail::GuestRuntime& rt, exec::Win32ShimContext& shim) noexcept
        : shim_scope_(shim) {
        detail::bind_thread_runtime(&rt);
    }
    ~ScopedEmbedderBinding() noexcept { detail::bind_thread_runtime(nullptr); }
    ScopedEmbedderBinding(const ScopedEmbedderBinding&) = delete;
    ScopedEmbedderBinding& operator=(const ScopedEmbedderBinding&) = delete;

private:
    exec::Win32ShimContext::ScopedActiveContext shim_scope_;
};

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct GuestProcess::Impl {
    GuestProcessConfig cfg{};
    detail::GuestRuntime rt{};

    // Guest stack (declaration order == construction order; destroyed in reverse).
    std::unique_ptr<memory::MemoryBudgetTracker> budget{};
    std::unique_ptr<memory::PhysicalMemoryManager> phys{};
    std::unique_ptr<memory::GuestVaManager> va{};
    std::unique_ptr<exec::UnwindRegistry> unwind{};
    std::unique_ptr<exec::ModuleLoader> loader{};
    std::unique_ptr<exec::ExecutionEngine> engine{};
    std::unique_ptr<kernel::KernelRuntime> krt{};
    std::unique_ptr<services::SystemInfoService> sysinfo{};
    std::unique_ptr<exec::Win32ShimContext> shim{};
    std::unique_ptr<exec::HostImportRegistry> registry{};
    ImportLedger ledger{};

    detail::Kernel32ProcessProvider kernel32{};
    std::vector<AbiProvider*> attached{};
    // Private C/C++ runtime instance (ADR-062); created by resolve_imports().
    std::unique_ptr<detail::PrivateRuntimeState> priv{};

    std::vector<std::byte> image_bytes{};
    std::optional<ImageImportReport> report{};
    std::optional<GuestLoadError> first_import_failure{};
    exec::ModuleHandle module{};
    HANDLE exit_event{nullptr};
    std::uint32_t embedder_thread_id{0};
    bool has_static_tls{false};  // from the loader's module record, cached at load()
    std::int32_t static_tls_slot{-1};
    std::uint64_t static_tls_bytes{0};
    bool runtime_active{false};
    bool resolve_attempted{false};
    bool resolved{false};
    bool load_attempted{false};
    bool loaded{false};
    bool ran{false};
    bool torn_down{false};
    bool leak_on_destroy{false};
    bool quarantined{false};
    std::optional<GuestExitStatus> status{};
    // Static-TLS callback facts, copied from the loader's module record when run() ends (WP-E3).
    std::optional<exec::LoadedModuleInfo> tls_facts{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

GuestProcess::GuestProcess(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

GuestProcess::~GuestProcess() {
    if (!impl_) {
        return;
    }
    teardown();
    if (impl_->leak_on_destroy) {
        // Stranded guest threads may still execute inside this guest stack and the host runtime
        // DLLs (ADR-020: never TerminateThread). Keep everything alive for the life of the host
        // process rather than freeing memory under them.
        (void)impl_.release();
    }
}

std::size_t GuestProcess::host_quarantine_stranded_threads() noexcept {
    return g_quarantined_stranded.load(std::memory_order_acquire);
}

core::Result<std::unique_ptr<GuestProcess>> GuestProcess::create(GuestProcessConfig config) noexcept {
    if (host_quarantine_stranded_threads() != 0u) {
        return std::unexpected(host_quarantine_error());
    }
    try {
        if (config.host_package_root.empty() || config.exe_relative_path.empty()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "host_package_root and exe_relative_path are required"));
        }
        std::wstring root = config.guest_package_root;
        if (root.size() == 2u && root[1] == L':') {
            root.push_back(L'\\');
        }
        const bool drive_root = root.size() == 3u && root[1] == L':' && root[2] == L'\\' &&
                                ((root[0] >= L'A' && root[0] <= L'Z') || (root[0] >= L'a' && root[0] <= L'z'));
        if (!drive_root) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "guest_package_root must be a drive root such as G:\\"));
        }
        config.guest_package_root = root;
        auto impl = std::make_unique<Impl>();
        impl->cfg = std::move(config);
        return std::unique_ptr<GuestProcess>(new GuestProcess(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory creating GuestProcess"));
    }
}

detail::GuestRuntime* GuestProcess::runtime_internal() noexcept {
    return &impl_->rt;
}

const ImportLedger& GuestProcess::ledger() const noexcept {
    return impl_->ledger;
}

std::optional<ImageImportReport> GuestProcess::import_report() const {
    return impl_->report;
}

std::vector<std::string> GuestProcess::debug_output() const {
    std::lock_guard lock{impl_->rt.mutex};
    return impl_->rt.debug_log;
}

std::span<const std::byte> GuestProcess::image_bytes() const noexcept {
    return impl_->image_bytes;
}

GuestRunFacts GuestProcess::run_facts() const {
    const Impl& s = *impl_;
    const detail::GuestRuntime& rt = s.rt;
    GuestRunFacts f{};
    f.main_thread_started = rt.main_thread_started.load(std::memory_order_acquire);
    f.main_thread_host_id = rt.main_host_thread_id.load(std::memory_order_relaxed);
    f.embedder_thread_host_id = s.embedder_thread_id;
    const bool finished = rt.main_thread_finished.load(std::memory_order_acquire);
    const bool filtered = rt.main_thread_fault_filtered.load(std::memory_order_relaxed);
    // A main thread that "faulted" without any SEH exception reaching its filter failed before
    // its entry point was called (start hook / static-TLS initialization).
    const bool pre_entry_failure =
        finished && rt.main_thread_finish_faulted.load(std::memory_order_relaxed) && !filtered;
    f.entry_invoked = f.main_thread_started && !pre_entry_failure &&
                      (rt.main_thread_import_activity.load(std::memory_order_acquire) || filtered || finished);
    f.image_has_static_tls = s.has_static_tls;
    f.static_tls_slot = s.static_tls_slot;
    f.static_tls_bytes = s.static_tls_bytes;
    f.static_tls_initialized = f.image_has_static_tls && f.entry_invoked;
    f.initializer_tables_started = rt.initializer_tables_started.load(std::memory_order_relaxed);
    f.initializer_tables_completed = rt.initializer_tables_completed.load(std::memory_order_relaxed);
    f.initializer_entries_run = rt.initializer_entries_run.load(std::memory_order_relaxed);
    f.first_service_event_reached = rt.first_service_event.load(std::memory_order_acquire);
    f.heap_calls = rt.service_calls[static_cast<std::size_t>(detail::ServiceKind::Heap)].load(std::memory_order_relaxed);
    f.file_calls = rt.service_calls[static_cast<std::size_t>(detail::ServiceKind::File)].load(std::memory_order_relaxed);
    f.thread_calls = rt.service_calls[static_cast<std::size_t>(detail::ServiceKind::Thread)].load(std::memory_order_relaxed);
    f.other_service_calls =
        rt.service_calls[static_cast<std::size_t>(detail::ServiceKind::Other)].load(std::memory_order_relaxed);
    {
        std::lock_guard lock{rt.mutex};
        f.refusals_total = rt.runtime_rejections;
        f.refusals.reserve(rt.refusal_records.size());
        for (const auto& r : rt.refusal_records) {
            f.refusals.push_back(GuestRuntimeRefusal{r.module, r.what, r.detail});
        }
    }
    if (s.status.has_value()) {
        f.finished = true;
        f.exit = s.status;
        f.fault = s.status->fault;
        f.exited_normally = !s.status->fault.has_value() &&
                            (s.status->reason == GuestExitReason::ReturnedFromEntry ||
                             s.status->reason == GuestExitReason::ExitRequested);
    }
    if (!f.fault.has_value()) {
        // A fault on a thread that did not end the process first (e.g. after a timeout claim).
        f.fault = captured_fault(rt);
    }
    // Static-TLS callbacks (WP-E3): the snapshot taken when run() ended, else the live record.
    std::optional<exec::LoadedModuleInfo> tls = s.tls_facts;
    if (!tls.has_value() && s.loader && s.module.is_valid()) {
        try {
            if (auto q = s.loader->query_module(s.module); q.has_value()) {
                tls = std::move(*q);
            }
        } catch (...) {
        }
    }
    if (tls.has_value()) {
        f.tls_callbacks_observable = true;
        f.tls_callbacks_in_image = static_cast<std::uint32_t>(tls->tls_callback_count);
        f.tls_process_attach_callbacks_run = tls->process_attach_callbacks_run;
        f.tls_process_attach_host_thread_id = tls->process_attach_host_thread_id;
        f.tls_process_detach_callbacks_run = tls->process_detach_callbacks_run;
        f.tls_process_detach_host_thread_id = tls->process_detach_host_thread_id;
        f.tls_detach_callback_faults = tls->detach_callback_faults;
        f.first_tls_detach_callback_fault_code = tls->first_detach_callback_fault_code;
    }
    f.stranded_threads = s.krt ? s.krt->threads().stranded_thread_count() : 0u;
    f.quarantined = s.quarantined || f.stranded_threads != 0u;
    return f;
}

core::Result<std::filesystem::path> GuestProcess::resolve_guest_read_path(std::wstring_view guest_path) const noexcept {
    return impl_->rt.resolve_guest_read_path(guest_path);
}

kernel::SandboxedFileSystem* GuestProcess::asset_filesystem() noexcept {
    return impl_->krt ? impl_->krt->filesystem() : nullptr;
}

void* GuestProcess::exit_requested_event() const noexcept {
    return impl_->exit_event;
}

std::uintptr_t GuestProcess::guest_image_base() const noexcept {
    return impl_->rt.image_base;
}

WindowMode GuestProcess::window_mode() const noexcept {
    return impl_->cfg.window_mode;
}

namespace {
// D-5: the calling thread is a guest thread of `rt` that can leave through its exit anchor.
[[nodiscard]] bool on_anchored_guest_thread_of(const detail::GuestRuntime& rt) noexcept {
    return detail::current_runtime() == &rt && kernel::GuestThreadManager::current_thread_has_exit_anchor();
}
}  // namespace

std::int32_t GuestProcess::filter_guest_fault(void* exception_pointers) noexcept {
    if (!on_anchored_guest_thread_of(impl_->rt)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return detail::apply_guest_fault_filter(impl_->rt, exception_pointers);
}

bool GuestProcess::end_guest_thread_for_fault(std::uint32_t exit_status, std::uint32_t fault_code) noexcept {
    if (!on_anchored_guest_thread_of(impl_->rt)) {
        return false;
    }
    detail::end_guest_thread_for_fault(impl_->rt, exit_status, fault_code);
}

bool GuestProcess::request_exit(std::uint32_t exit_code) noexcept {
    // The claim is lock-free and signals the exit event: run() wakes and drains the guest threads
    // exactly as after its time-out, with this cause and code instead.
    return impl_->rt.claim_exit(detail::ExitCause::ExitRequested, exit_code);
}

namespace {
struct ProviderThreadStart {
    GuestProcessServices::ProviderThreadEntry entry{nullptr};
    void* context{nullptr};
};

// Host-trampoline entry of a provider thread. Not noexcept and nothing with a destructor is live
// across `entry` (it may call guest code): guest exceptions and the exit unwind pass through
// unchanged, as for the private runtime's thread-pool worker.
std::uint64_t provider_thread_trampoline(std::uint64_t arg, std::uint64_t) {
    auto* const heap = reinterpret_cast<ProviderThreadStart*>(static_cast<std::uintptr_t>(arg));
    const ProviderThreadStart start = *heap;
    delete heap;
    start.entry(start.context);
    return 0u;
}
}  // namespace

core::Status GuestProcess::create_provider_thread(ProviderThreadEntry entry, void* context,
                                                  std::string_view debug_name) noexcept {
    if (entry == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "provider thread entry is null"));
    }
    auto* const start = new (std::nothrow) ProviderThreadStart{entry, context};
    if (start == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating a provider thread"));
    }
    detail::GuestRuntime& rt = impl_->rt;
    auto created = detail::create_guest_thread(rt, reinterpret_cast<std::uintptr_t>(&provider_thread_trampoline),
                                               static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(start)), false,
                                               debug_name, 0u, false, /*host_trampoline=*/true);
    if (!created.has_value()) {
        delete start;
        return std::unexpected(created.error());
    }
    // Not joinable by the guest: release the handle the runtime issued for it.
    {
        std::lock_guard lock{rt.handles_mutex};
        rt.issued_handles.erase(created->host_handle);
    }
    (void)::CloseHandle(static_cast<HANDLE>(created->host_handle));
    return core::Status{};
}

core::Status GuestProcess::set_title_memory_limit(std::uint64_t bytes) noexcept {
    Impl& s = *impl_;
    if (bytes == 0u) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "the title memory limit is 0"));
    }
    // Only while the providers attach (resolve_imports, before the image is mapped): no guest code has run
    // and no reservation was charged yet.
    if (!s.runtime_active || s.resolved || s.torn_down) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "the title memory limit is set while the providers attach"));
    }
    s.rt.guest_virtual_limit = bytes;
    return core::Status{};
}

core::Status GuestProcess::set_guest_memory_observer(GuestMemoryObserver* observer) noexcept {
    if (observer != nullptr && (!impl_->runtime_active || impl_->torn_down)) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "a guest memory observer is registered while the guest process exists"));
    }
    return detail::set_guest_memory_observer(observer);
}

core::Status GuestProcess::claim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept {
    return detail::claim_guest_memory(address, size);
}

core::Status GuestProcess::unclaim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept {
    return detail::unclaim_guest_memory(address, size);
}

core::Status GuestProcess::guest_memory_backing(std::uintptr_t address, std::uint64_t size,
                                                std::vector<GuestBackingPage>& pages) noexcept {
    return detail::guest_memory_backing(address, size, pages);
}

core::Status GuestProcess::guest_memory_views(const GuestBackingPage& page, std::vector<std::uintptr_t>& addresses) noexcept {
    return detail::guest_memory_views(page, addresses);
}

core::Result<std::uint8_t*> GuestProcess::map_guest_host_view(const GuestBackingPage& page, std::uint64_t size) noexcept {
    return detail::map_guest_host_view(page, size);
}

core::Status GuestProcess::unmap_guest_host_view(std::uint8_t* view) noexcept {
    return detail::unmap_guest_host_view(view);
}

core::Status GuestProcess::harvest_guest_written_pages(std::uintptr_t address, std::uint64_t size,
                                                       std::vector<std::uintptr_t>& written) noexcept {
    return detail::harvest_guest_written_pages(address, size, written);
}

namespace {

// Is `inner` the directory `outer` or inside it (canonical paths, compared case-insensitively by component)?
[[nodiscard]] bool path_within(const std::filesystem::path& outer, const std::filesystem::path& inner) noexcept {
    try {
        auto o = outer.begin();
        auto i = inner.begin();
        for (; o != outer.end(); ++o, ++i) {
            if (o->empty()) {
                continue;  // a trailing separator
            }
            if (i == inner.end() || CompareStringOrdinal(o->c_str(), -1, i->c_str(), -1, TRUE) != CSTR_EQUAL) {
                return false;
            }
        }
        return true;
    } catch (...) {
        return true;  // undecidable: treated as overlapping (the mount is refused)
    }
}

}  // namespace

core::Result<wchar_t> GuestProcess::mount_writable_drive(const std::filesystem::path& host_dir) noexcept {
    Impl& s = *impl_;
    detail::GuestRuntime& rt = s.rt;
    std::lock_guard lock{rt.mount_mutex};
    if (s.torn_down) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "the guest process was torn down; its mount ended with it"));
    }
    try {
        std::error_code ec;
        if (host_dir.empty()) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "the host directory is empty"));
        }
        // canonical: the directory must exist; reparse points on the way are resolved, so the root that is
        // enforced is the directory the files really land in.
        const std::filesystem::path dir = std::filesystem::canonical(host_dir, ec);
        if (ec || !std::filesystem::is_directory(dir, ec) || ec) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                     "the host directory to mount does not exist or is not a directory"));
        }
        const std::filesystem::path package = std::filesystem::weakly_canonical(s.cfg.host_package_root, ec);
        if (ec || package.empty()) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                     "the guest package root cannot be resolved"));
        }
        if (path_within(package, dir) || path_within(dir, package)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "the writable directory must neither lie inside the guest package nor contain it"));
        }
        if (const wchar_t mounted = rt.writable_drive_letter(); mounted != 0) {
            if (CompareStringOrdinal(rt.writable_root.c_str(), -1, dir.c_str(), -1, TRUE) == CSTR_EQUAL) {
                return mounted;  // the same directory: the same letter
            }
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                     "a guest process has one writable drive; another directory is "
                                                     "already mounted"));
        }
        // The highest letter of D..Z that is not the package's. The guest sees no host drive (GetLogicalDrives
        // answers its own drives), so no letter is taken from the host.
        const std::wstring& package_root = s.cfg.guest_package_root;  // "G:\" (validated by create())
        const wchar_t package_letter = (package_root[0] >= L'a' && package_root[0] <= L'z')
                                           ? static_cast<wchar_t>(package_root[0] - L'a' + L'A')
                                           : package_root[0];
        const wchar_t letter = (package_letter == L'Z') ? L'Y' : L'Z';
        rt.writable_root = dir;
        rt.writable_letter.store(letter, std::memory_order_release);
        return letter;
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory mounting a drive"));
    }
}

GuestProcessMetrics GuestProcess::metrics() const noexcept {
    GuestProcessMetrics m{};
    Impl& s = *impl_;
    if (s.shim) {
        m.shim_heap_live_bytes = s.shim->metrics().heap_live_bytes;
        m.shim_open_handles = exec::shim_internal::open_handle_count(*s.shim);
    }
    {
        std::lock_guard lock{s.rt.handles_mutex};
        m.issued_host_handles = s.rt.issued_handles.size();
        m.runtime_rejections = s.rt.runtime_rejections;
    }
    if (s.priv) {
        // Bounded: a stranded thread of a quarantined guest may hold the state lock.
        if (s.priv->mutex.try_lock()) {
            std::lock_guard lock{s.priv->mutex, std::adopt_lock};
            std::size_t n = 0;
            for (void* h : s.priv->owned_handles) {
                const bool std_dup = h == s.priv->std_handles[0] || h == s.priv->std_handles[1] || h == s.priv->std_handles[2];
                n += std_dup ? 0u : 1u;
            }
            m.open_guest_handles = n;
        } else {
            m.open_guest_handles = static_cast<std::size_t>(-1);
        }
    }
    if (s.loader) {
        m.loaded_modules = s.loader->loaded_module_count();
    }
    if (s.krt) {
        m.active_threads = s.krt->threads().active_thread_count();
        m.stranded_threads = s.krt->threads().stranded_thread_count();
    }
    m.threads_created = s.rt.threads_created.load(std::memory_order_relaxed);
    return m;
}

std::expected<ImageImportReport, GuestLoadError> GuestProcess::resolve_imports() noexcept {
    Impl& s = *impl_;
    detail::GuestRuntime& rt = s.rt;
    if (s.resolve_attempted || s.torn_down || s.registry) {
        return std::unexpected(load_error(
            core::Error::make(core::ErrorCategory::InvalidState, "GuestProcess::resolve_imports may be called once"),
            "resolve_imports called twice"));
    }
    s.resolve_attempted = true;
    if (host_quarantine_stranded_threads() != 0u) {
        return std::unexpected(load_error(host_quarantine_error(), std::string{g_quarantine_message}));
    }
    try {
        // ---- Package and image -----------------------------------------------------------------
        std::error_code ec;
        const std::filesystem::path root = std::filesystem::weakly_canonical(s.cfg.host_package_root, ec);
        if (ec || !std::filesystem::is_directory(root, ec)) {
            return std::unexpected(load_error(
                core::Error::make(core::ErrorCategory::InvalidArgument, "host package root is not a directory"),
                s.cfg.host_package_root.string()));
        }
        const std::filesystem::path exe_host = std::filesystem::weakly_canonical(root / s.cfg.exe_relative_path, ec);
        const std::wstring rootw = root.wstring();
        if (ec || exe_host.wstring().rfind(rootw, 0) != 0u) {
            return std::unexpected(load_error(
                core::Error::make(core::ErrorCategory::PermissionDenied, "guest EXE lies outside the package root"),
                s.cfg.exe_relative_path.string()));
        }
        if (s.cfg.image_bytes.has_value()) {
            // Verified bytes from the embedder: the file is not read again (no TOCTOU).
            s.image_bytes = std::move(*s.cfg.image_bytes);
            s.cfg.image_bytes.reset();
        } else {
            std::ifstream ifs(exe_host, std::ios::binary | std::ios::ate);
            if (!ifs.is_open()) {
                return std::unexpected(load_error(
                    core::Error::make(core::ErrorCategory::InvalidArgument, "cannot open guest EXE"), exe_host.string()));
            }
            const auto size = static_cast<std::size_t>(ifs.tellg());
            s.image_bytes.resize(size);
            ifs.seekg(0, std::ios::beg);
            ifs.read(reinterpret_cast<char*>(s.image_bytes.data()), static_cast<std::streamsize>(size));
            if (!ifs) {
                return std::unexpected(load_error(
                    core::Error::make(core::ErrorCategory::InvalidArgument, "cannot read guest EXE"), exe_host.string()));
            }
        }
        // PE32+ stack sizes of the guest EXE (ADR-061 item 6: the main thread reserves
        // SizeOfStackReserve; CreateThread(0) uses it too). Malformed headers are rejected by the
        // module loader later; here they just leave the host default.
        {
            const auto rd = [&](std::size_t off, std::size_t n) -> std::uint64_t {
                std::uint64_t v = 0;
                if (off <= s.image_bytes.size() && n <= s.image_bytes.size() - off) {
                    std::memcpy(&v, s.image_bytes.data() + off, n);
                }
                return v;
            };
            const std::uint64_t nt = rd(0x3Cu, 4u);
            if (rd(0u, 2u) == 0x5A4Du && nt < s.image_bytes.size() && rd(static_cast<std::size_t>(nt), 4u) == 0x4550u &&
                rd(static_cast<std::size_t>(nt) + 24u, 2u) == 0x20Bu) {
                rt.image_stack_reserve = rd(static_cast<std::size_t>(nt) + 24u + 72u, 8u);
                rt.image_stack_commit = rd(static_cast<std::size_t>(nt) + 24u + 80u, 8u);
            }
        }

        // ---- Guest stack --------------------------------------------------------------------------
        s.budget = std::make_unique<memory::MemoryBudgetTracker>(memory::MemoryBudgetConfig::series_s_pressure_profile());
        s.phys = std::make_unique<memory::PhysicalMemoryManager>(*s.budget);
        memory::GuestVaConfig va_cfg{};
        va_cfg.mode = memory::AddressingMode::DirectIdentity;
        auto va = memory::GuestVaManager::create(va_cfg, *s.budget, *s.phys);
        if (!va.has_value()) {
            return std::unexpected(load_error(va.error(), "GuestVaManager::create failed"));
        }
        s.va = std::move(*va);
        s.unwind = std::make_unique<exec::UnwindRegistry>();
        s.loader = std::make_unique<exec::ModuleLoader>(*s.va, *s.phys, *s.unwind);
        s.engine = std::make_unique<exec::ExecutionEngine>(*s.loader, *s.va);
        kernel::KernelRuntimeConfig kcfg{};
        kcfg.sandbox_root = root;
        auto krt = kernel::KernelRuntime::create(kcfg, *s.va, *s.loader, *s.engine);
        if (!krt.has_value()) {
            return std::unexpected(load_error(krt.error(), "KernelRuntime::create failed"));
        }
        s.krt = std::move(*krt);
        s.sysinfo = std::make_unique<services::SystemInfoService>(services::SystemInfoConfig{
            .memory_profile = memory::ConsoleMemoryProfile::SeriesS_7_6GB,
            .title_budget_bytes = 7'600'000'000ULL,
        });
        exec::Win32ShimDeps deps{};
        deps.va_manager = s.va.get();
        deps.physical_memory = s.phys.get();
        deps.budget_tracker = s.budget.get();
        deps.kernel_runtime = s.krt.get();
        deps.asset_fs = s.krt->filesystem();
        deps.system_info = s.sysinfo.get();
        deps.host_event_handles = true;
        deps.mirror_last_error_to_host = true;
        auto shim = exec::Win32ShimContext::create(deps);
        if (!shim.has_value()) {
            return std::unexpected(load_error(shim.error(), "Win32ShimContext::create failed"));
        }
        s.shim = std::move(*shim);
        s.registry = std::make_unique<exec::HostImportRegistry>();
        s.exit_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (s.exit_event == nullptr) {
            return std::unexpected(load_error(
                core::Error::make(core::ErrorCategory::PlatformWin32, "CreateEventW failed", GetLastError()), "exit event"));
        }

        // ---- Runtime identity and startup state -----------------------------------------------------
        rt.registry = s.registry.get();
        rt.ledger = &s.ledger;
        rt.loader = s.loader.get();
        rt.threads = &s.krt->threads();
        rt.guest_handles = &s.krt->handles();
        rt.shim = s.shim.get();
        rt.asset_fs = s.krt->filesystem();
        rt.services = this;
        rt.exit_event = s.exit_event;
        rt.sandbox_root = (rt.asset_fs != nullptr) ? rt.asset_fs->canonical_root() : root;
        rt.guest_root = s.cfg.guest_package_root;
        std::wstring rel = s.cfg.exe_relative_path.wstring();
        std::replace(rel.begin(), rel.end(), L'/', L'\\');
        rt.exe_guest_path = rt.guest_root + rel;
        rt.exe_name = s.cfg.exe_relative_path.filename().wstring();
        rt.issued_handle_limit = (s.cfg.issued_handle_limit != 0u)
                                     ? std::min(s.cfg.issued_handle_limit, detail::kMaxIssuedHandles)
                                     : detail::kMaxIssuedHandles;
        if (const auto st = rt.prepare_startup_state(s.cfg.arguments, s.cfg.environment); !st.has_value()) {
            return std::unexpected(load_error(st.error(), "startup state"));
        }
        if (!detail::activate_runtime(&rt)) {
            return std::unexpected(load_error(
                core::Error::make(core::ErrorCategory::InvalidState, "another guest process is active in this host process"),
                "one active GuestProcess per host process"));
        }
        s.runtime_active = true;

        // ---- Providers ---------------------------------------------------------------------------------
        if (const auto st = s.shim->register_into(*s.registry); !st.has_value()) {
            return std::unexpected(load_error(st.error(), "Win32ShimContext::register_into failed"));
        }
        s.registry->for_each_symbol([&](std::string_view mod, std::string_view sym) {
            const auto r = s.registry->resolve(mod, sym);
            rt.record_import(detail::kProviderShim, mod, sym, 0u, false, ImportDisposition::Interposed,
                             r.has_value() ? static_cast<std::uintptr_t>(r->value()) : 0u);
        });
        s.registry->for_each_ordinal([&](std::string_view mod, std::uint16_t ord) {
            const auto r = s.registry->resolve_ordinal(mod, ord);
            rt.record_import(detail::kProviderShim, mod, {}, ord, true, ImportDisposition::Interposed,
                             r.has_value() ? static_cast<std::uintptr_t>(r->value()) : 0u);
        });
        const AbiProviderContext ctx{.registry = s.registry.get(), .ledger = &s.ledger, .process = this};
        std::vector<AbiProvider*> providers{&s.kernel32};
        for (AbiProvider* p : s.cfg.providers) {
            if (p != nullptr) {
                providers.push_back(p);
            }
        }
        for (AbiProvider* p : providers) {
            if (const auto st = p->attach(ctx); !st.has_value()) {
                return std::unexpected(load_error(st.error(), "provider attach failed: " + std::string{p->name()}));
            }
            s.attached.push_back(p);
        }
        rt.thread_exit_providers = s.attached;  // no guest thread exists yet
        rt.thread_exit_notifications.store(true, std::memory_order_release);
        {
            // Map the guest's own runtime DLLs and bind their imports (no guest code runs). There is no
            // other runtime mode: a guest the private runtime cannot serve fails here (ADR-062 item 8).
            s.priv = std::make_unique<detail::PrivateRuntimeState>();
            s.priv->collect_inventory = !s.cfg.private_runtime_inventory.empty();
            rt.priv = s.priv.get();
            detail::PrivateLoadFailure pf{};
            if (!detail::private_runtime_prepare(rt, *s.priv, *s.registry, *s.loader, s.image_bytes,
                                                 exe_host.parent_path(), pf)) {
                return std::unexpected(load_error(
                    core::Error::make(core::ErrorCategory::UnsupportedFeature, "private runtime could not be prepared"),
                    "private runtime: " + pf.detail, pf.module, pf.symbol));
            }
        }
        // Attribute exact registrations made by providers that did not report them.
        std::vector<std::pair<std::string, std::string>> exact;
        s.registry->for_each_symbol([&](std::string_view mod, std::string_view sym) {
            // A private runtime module's exports (thousands) are attributed when an EXE import binds
            // to one (below); private_runtime_prepare reports its own interposers.
            if (s.priv && detail::private_module_named(*s.priv, mod)) {
                return;
            }
            exact.emplace_back(mod, sym);
        });
        for (const auto& [mod, sym] : exact) {
            const auto r = s.registry->resolve(mod, sym);
            const std::uintptr_t addr = r.has_value() ? static_cast<std::uintptr_t>(r->value()) : 0u;
            if (const auto e = s.ledger.find(mod, sym); e.has_value()) {
                if (addr != 0u && e->disposition != ImportDisposition::Rejected) {
                    std::lock_guard lock{rt.mutex};
                    rt.address_dispositions[addr] = {e->disposition, e->provider};
                }
            } else {
                rt.record_import("unattributed", mod, sym, 0u, false, ImportDisposition::Interposed, addr);
            }
        }

        // ---- Resolve every import through the registry before mapping ----------------------------------
        auto rows = s.ledger.join_image_imports(s.image_bytes);
        if (!rows.has_value()) {
            return std::unexpected(load_error(rows.error(), "cannot parse the guest import table"));
        }
        std::optional<GuestLoadError> first_failure{};
        const std::string exe_label = "<exe>" + detail::narrow_acp(rt.exe_name);
        if (s.priv) {
            // The EXE's own KERNEL32 imports outside the pz_kernel32 policy are bound the same way
            // as the private runtime's (and inventoried).
            s.priv->loading = exe_label;
        }
        for (const auto& row : rows->rows) {
            const auto r = row.by_ordinal ? s.registry->resolve_ordinal(row.module_name, row.ordinal)
                                          : s.registry->resolve(row.module_name, row.symbol_name);
            const auto existing = row.by_ordinal ? s.ledger.find_ordinal(row.module_name, row.ordinal)
                                                 : s.ledger.find(row.module_name, row.symbol_name);
            if (!r.has_value()) {
                if (!existing.has_value() || existing->disposition != ImportDisposition::Rejected) {
                    rt.record_import("pz_abi", row.module_name, row.symbol_name, row.ordinal, row.by_ordinal,
                                     ImportDisposition::Rejected, 0u);
                }
                if (!first_failure.has_value()) {
                    std::string sym = row.by_ordinal ? ("#" + std::to_string(row.ordinal)) : row.symbol_name;
                    first_failure = load_error(
                        core::Error::make(core::ErrorCategory::UnsupportedFeature, "guest import rejected"),
                        "import " + row.module_name + "!" + sym + " is Rejected by the guest-process import policy",
                        row.module_name, sym);
                }
                continue;
            }
            if (!existing.has_value()) {
                ImportDisposition d = ImportDisposition::Interposed;
                std::string provider = "unattributed";
                {
                    std::lock_guard lock{rt.mutex};
                    const auto it = rt.address_dispositions.find(static_cast<std::uintptr_t>(r->value()));
                    if (it != rt.address_dispositions.end()) {
                        d = it->second.first;
                        provider = it->second.second;
                    }
                }
                if (provider == "unattributed" &&
                    detail::private_module_for(rt, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(r->value()))) != nullptr) {
                    provider = std::string{detail::kProviderPrivate};  // an export of a private runtime module
                }
                rt.record_import(provider, row.module_name, row.symbol_name, row.ordinal, row.by_ordinal, d,
                                 static_cast<std::uintptr_t>(r->value()));
            }
        }
        if (s.priv) {
            detail::private_runtime_inventory_exe(rt, *s.priv, *s.registry, s.image_bytes, exe_label);
            s.priv->loading.clear();
        }
        auto joined = s.ledger.join_image_imports(s.image_bytes);
        if (!joined.has_value()) {
            return std::unexpected(load_error(joined.error(), "import report failed"));
        }
        s.report = std::move(*joined);
        s.first_import_failure = std::move(first_failure);
        s.resolved = true;
        return *s.report;
    } catch (...) {
        return std::unexpected(load_error(
            core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory resolving the guest imports"),
            "resolve_imports"));
    }
}

std::expected<void, GuestLoadError> GuestProcess::load() noexcept {
    Impl& s = *impl_;
    detail::GuestRuntime& rt = s.rt;
    if (s.load_attempted || s.torn_down) {
        return std::unexpected(load_error(
            core::Error::make(core::ErrorCategory::InvalidState, "GuestProcess::load may be called once"), "load called twice"));
    }
    s.load_attempted = true;
    if (host_quarantine_stranded_threads() != 0u) {
        return std::unexpected(load_error(host_quarantine_error(), std::string{g_quarantine_message}));
    }
    if (!s.resolve_attempted) {
        if (auto r = resolve_imports(); !r.has_value()) {
            return std::unexpected(std::move(r.error()));
        }
    } else if (!s.resolved) {
        return std::unexpected(load_error(
            core::Error::make(core::ErrorCategory::InvalidState, "import resolution failed earlier"), "resolve_imports"));
    }
    if (s.first_import_failure.has_value()) {
        return std::unexpected(*s.first_import_failure);
    }
    try {
        // ---- Map the image (static-TLS callbacks may run guest code on this thread) --------------------
        exec::ModuleLoadOptions opt{};
        opt.allow_delay_imports = true;
        opt.allow_forwarded_exports = true;
        opt.allow_ordinal_imports = true;
        opt.allow_static_tls = true;
        // WP-E3 (W2A-6): the image's TLS callbacks never run on the embedder thread. The guest
        // main thread delivers DLL_PROCESS_ATTACH before the entry point; the thread that ends the
        // guest process normally delivers DLL_PROCESS_DETACH (natively the loader does both).
        opt.defer_process_tls_callbacks = true;
        core::Result<exec::ModuleHandle> mod = std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "not loaded"));
        {
            ScopedEmbedderBinding bind{rt, *s.shim};
            if (s.priv) {
                // The private runtime's DLL_PROCESS_ATTACH runs on the guest main thread
                // (private_on_thread_init), before the EXE's deferred TLS callbacks.
                s.priv->loading = "<exe>" + detail::narrow_acp(rt.exe_name);
            }
            mod = s.loader->load_module(s.image_bytes, *s.registry, opt);
            if (s.priv) {
                s.priv->loading.clear();
                // The EXE's imports are bound: only they bind to the gate G3 instrumentation.
                detail::private_runtime_exe_mapped(*s.priv, *s.registry);
            }
        }
        if (!mod.has_value()) {
            std::string module_name;
            std::string symbol_name;
            {
                std::lock_guard lock{rt.mutex};
                if (!rt.rejected_imports.empty()) {
                    module_name = rt.rejected_imports.front().first;
                    symbol_name = rt.rejected_imports.front().second;
                }
            }
            return std::unexpected(load_error(mod.error(), "ModuleLoader::load_module failed: " + std::string{mod.error().message},
                                              module_name, symbol_name));
        }
        s.module = *mod;
        const auto info = s.loader->query_module(s.module);
        if (!info.has_value()) {
            return std::unexpected(load_error(info.error(), "query_module failed"));
        }
        rt.exe_module = s.module;
        rt.image_base = static_cast<std::uintptr_t>(info->actual_host_base.value());
        rt.image_size = info->mapped_size.value();
        s.has_static_tls = info->has_static_tls;
        s.static_tls_slot = info->has_static_tls ? static_cast<std::int32_t>(info->assigned_tls_index) : -1;
        s.static_tls_bytes = info->total_tls_bytes;

        auto report = s.ledger.join_image_imports(s.image_bytes);
        if (!report.has_value()) {
            return std::unexpected(load_error(report.error(), "import report failed"));
        }
        s.report = std::move(*report);
        if (s.report->unrecorded != 0u || s.report->totals.rejected != 0u) {
            return std::unexpected(load_error(
                core::Error::make(core::ErrorCategory::InvalidState, "an import was bound without a ledger entry"),
                "ledger invariant violated"));
        }
        s.loaded = true;
        return {};
    } catch (...) {
        return std::unexpected(load_error(
            core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory loading the guest process"), "load"));
    }
}

core::Result<GuestExitStatus> GuestProcess::run() noexcept {
    Impl& s = *impl_;
    detail::GuestRuntime& rt = s.rt;
    if (!s.loaded || s.ran || s.torn_down) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "GuestProcess::run requires a loaded, unrun guest"));
    }
    s.ran = true;
    s.embedder_thread_id = GetCurrentThreadId();
    const auto info = s.loader->query_module(s.module);
    if (!info.has_value() || info->entry_point.value() == 0u) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "guest image has no entry point"));
    }
    // DirectIdentity addressing: the entry point's guest VA is its host VA.
    auto main = detail::create_guest_thread(rt, static_cast<std::uintptr_t>(info->entry_point.value()), 0u, true, "guest main");
    if (!main.has_value()) {
        return std::unexpected(main.error());
    }
    const HANDLE main_handle = static_cast<HANDLE>(main->host_handle);
    // milliseconds::max() is "no limit" (GuestProcessConfig::timeout): the wait is INFINITE, not a large number.
    const DWORD timeout_ms = s.cfg.timeout == std::chrono::milliseconds::max()
                                 ? INFINITE
                                 : static_cast<DWORD>(std::min<long long>(s.cfg.timeout.count(), 0x7FFFFFFFLL));
    const auto drain_ms = static_cast<DWORD>(std::min<long long>(s.cfg.drain_timeout.count(), 0x7FFFFFFFLL));
    HANDLE waits[2] = {main_handle, s.exit_event};
    const DWORD w = WaitForMultipleObjects(2u, waits, FALSE, timeout_ms);
    if (w == WAIT_TIMEOUT) {
        // The host ends the guest (X12, V3B-25 / V3B-28). From here until every guest thread has ended or is
        // declared stranded the host never waits without bound on anything a guest thread can hold or keep busy:
        // the claim and the status are lock-free and signal_exit() sets the cancellation flag and the exit event
        // before anything else; its hook (resume_guest_threads_at_exit) then resumes every thread the guest left
        // suspended under the suspension table's leaf lock alone, and records nothing (its debug-log lines are
        // written at teardown, once no guest thread runs). GuestRuntime::mutex is not taken until the drain is
        // over - a guest thread looping in a service that takes it cannot keep the host out; it ends at its next
        // cancellation point or is stranded by the drain.
        if (!rt.claim_exit(detail::ExitCause::Timeout, kTimeoutExitCode) && rt.exit_phase_in_progress()) {
            // An exit path claimed the exit but its callbacks never finished (e.g. an atexit
            // handler blocked): the run timed out, it did not exit cleanly.
            rt.replace_exit_status(detail::ExitCause::Timeout, kTimeoutExitCode, 0u);
            rt.signal_exit();
        }
    }
    // Exit requested (or main finished): give the main thread the drain window, then cancel and
    // drain every guest thread cooperatively; threads that do not stop are stranded (ADR-020).
    (void)WaitForSingleObject(main_handle, drain_ms);
    rt.signal_exit();
    (void)s.krt->threads().shutdown_and_drain(core::Duration{static_cast<std::uint64_t>(drain_ms) * 1'000'000ULL});

    GuestExitStatus st{};
    {
        const detail::ExitStatus recorded = rt.exit_status.load();  // lock-free: a stranded thread may hold rt.mutex
        st.reason = to_public(recorded.cause);
        st.exit_code = recorded.code;
        if (recorded.cause == detail::ExitCause::UnhandledFault) {
            st.fault = GuestFault{.code = recorded.fault};
        }
    }
    if (st.fault.has_value()) {
        if (auto captured = captured_fault(rt); captured.has_value() && captured->code == st.fault->code) {
            st.fault = std::move(captured);
        } else {
            st.fault->description = std::string{exception_name(st.fault->code)} +
                                    ": no exception record was captured for this fault";
        }
    }
    if (!rt.exit_requested()) {
        // The main thread ended without reporting (should not happen); treat as returned.
        st.reason = GuestExitReason::ReturnedFromEntry;
    }
    if (s.priv) {
        try {
            fill_fast_fail(rt, *s.priv, st);
        } catch (...) {
            // Out of memory naming the site: the condition (set first) is kept.
        }
    }
    st.stranded_threads = s.krt->threads().stranded_thread_count();
    // A stranded thread can never be stopped: teardown() will quarantine the guest (W2A-3).
    st.quarantined = st.stranded_threads != 0u;
    if (st.quarantined) {
        record_host_quarantine(st.stranded_threads);
    }
    try {
        if (auto q = s.loader->query_module(s.module); q.has_value()) {
            s.tls_facts = std::move(*q);
        }
    } catch (...) {
    }
    s.status = st;
    return st;
}

void GuestProcess::teardown() noexcept {
    Impl& s = *impl_;
    detail::GuestRuntime& rt = s.rt;
    if (s.torn_down) {
        return;
    }
    s.torn_down = true;
    std::size_t stranded = 0;
    if (s.krt) {
        rt.signal_exit();
        (void)rt.claim_exit(detail::ExitCause::ExitRequested, 0u);
        const auto drain_ns = static_cast<std::uint64_t>(std::max<long long>(s.cfg.drain_timeout.count(), 0)) * 1'000'000ULL;
        (void)s.krt->threads().shutdown_and_drain(core::Duration{drain_ns});
        stranded = s.krt->threads().stranded_thread_count();
    }

    if (stranded != 0u) {
        // WP-E3 (W2A-3): QUARANTINE. A stranded guest thread may still run guest code at any time
        // (ADR-020: it is never terminated), so nothing it can reach is reset, closed, freed or
        // unmapped: the guest's streams, descriptors, files and handles stay open, the runtime's
        // tables stay, the image stays mapped, the providers stay attached and are NOT told the
        // process exited, the host runtime DLL references, the shim, the active runtime binding
        // and the exit event stay. Everything is leaked deliberately for the life of the host
        // process, which can never run another guest process (create()/load() fail and name the
        // cause). Provider notifications from guest threads are switched off (W2A-10): a stranded
        // thread that ends later never calls into a provider, which the embedder must keep alive.
        {
            std::unique_lock lock{rt.provider_notify_mutex};
            rt.thread_exit_notifications.store(false, std::memory_order_release);
        }
        record_host_quarantine(stranded);
        s.quarantined = true;
        if (s.status.has_value()) {
            s.status->stranded_threads = stranded;
            s.status->quarantined = true;
        }
        s.leak_on_destroy = true;
        if (s.priv) {
            // V3B-5: quarantine keeps guest memory and resets nothing a stranded thread may use,
            // but severs every path by which the HOST process could enter guest code through a
            // registration made on the guest's behalf: the console control handlers (natively they
            // end with the guest process). Thread-pool work, timers and waits, FLS callbacks and
            // the unhandled-exception filter run guest code only on guest threads.
            const auto wait_ms = static_cast<std::uint32_t>(std::clamp<long long>(s.cfg.drain_timeout.count(), 1, 0x7FFFFFFFLL));
            if (!detail::private_runtime_quarantine(*s.priv, wait_ms)) {
                rt.record_refusal("SetConsoleCtrlHandler",
                                  "quarantine: the guest's console control handlers could not be removed (a stranded "
                                  "guest thread held the runtime state lock)");
            }
            // V3B-11: the inventory is written for a quarantined guest too (reads state only).
            if (!s.cfg.private_runtime_inventory.empty()) {
                detail::private_runtime_write_inventory(*s.priv, s.cfg.private_runtime_inventory, stranded);
            }
        }
        return;
    }

    // The guest's C streams and descriptors belong to its private runtime instance: they were
    // flushed by its exit path and the handles behind them are guest-owned (private_runtime_teardown
    // closes every one left open).
    std::unordered_map<void*, detail::IssuedHandle> issued;
    std::vector<kernel::GuestHandle> thread_handles;
    {
        std::lock_guard lock{rt.mutex};
        {
            std::lock_guard hlock{rt.handles_mutex};  // a leaf, taken inside rt.mutex only here
            issued.swap(rt.issued_handles);
        }
        thread_handles.swap(rt.guest_thread_handles);
    }
    for (const auto& [h, rec] : issued) {
        if (rec.kind == detail::IssuedKind::FindFile) {
            (void)FindClose(static_cast<HANDLE>(h));
        } else {
            (void)CloseHandle(static_cast<HANDLE>(h));
        }
    }
    if (s.krt) {
        for (const auto gh : thread_handles) {
            (void)s.krt->handles().close(gh);
        }
    }
    if (s.loader && s.module.is_valid() && s.shim) {
        ScopedEmbedderBinding bind{rt, *s.shim};
        (void)s.loader->unload_module(s.module);
        s.module = exec::ModuleHandle{};
    }
    if (s.priv) {
        // Private runtime: inventory, then remove its console control handlers, unload its
        // modules (reverse order), destroy the guest heap and close guest-owned handles. (A
        // quarantined guest never gets here: see the stranded branch above.)
        if (!s.cfg.private_runtime_inventory.empty()) {
            detail::private_runtime_write_inventory(*s.priv, s.cfg.private_runtime_inventory, 0u);
        }
        if (s.shim) {
            ScopedEmbedderBinding bind{rt, *s.shim};
            detail::private_runtime_teardown(rt, *s.priv, stranded == 0u);
        } else {
            detail::private_runtime_teardown(rt, *s.priv, stranded == 0u);
        }
    }
    {
        // Exclusive: waits for a notification in flight on a guest thread (every guest thread has
        // finished here, but its hook may still be returning), then stops all later ones.
        std::unique_lock lock{rt.provider_notify_mutex};
        rt.thread_exit_notifications.store(false, std::memory_order_release);
    }
    for (auto it = s.attached.rbegin(); it != s.attached.rend(); ++it) {
        (*it)->on_guest_process_exit();
        // V3B-17: host objects the dead guest still keeps alive, as the provider determined them
        // after releasing its own references.
        if (const auto* reporter = dynamic_cast<const HostObjectRetentionReporter*>(*it);
            reporter != nullptr && s.status.has_value()) {
            try {
                HostObjectRetention r = reporter->unreleased_host_objects();
                HostObjectRetention& dst = s.status->unreleased_host_objects;
                if (r.evaluated) {
                    dst.d3d12_children_complete = dst.evaluated ? (dst.d3d12_children_complete && r.d3d12_children_complete)
                                                                : r.d3d12_children_complete;
                    dst.evaluated = true;
                    dst.total += r.total;
                    for (auto& k : r.by_kind) {
                        dst.by_kind.push_back(std::move(k));
                    }
                }
            } catch (...) {
                // Out of memory copying the report: the status stays not evaluated.
            }
        }
    }
    s.attached.clear();
    rt.release_host_modules();
    if (s.shim) {
        s.shim->shutdown();
    }
    if (s.runtime_active) {
        detail::deactivate_runtime(&rt);
        s.runtime_active = false;
    }
    rt.writable_letter.store(0, std::memory_order_release);  // the mount ends with the guest process
    if (s.exit_event != nullptr) {
        (void)CloseHandle(s.exit_event);
        s.exit_event = nullptr;
        rt.exit_event = nullptr;
    }
}

}  // namespace pz::abi
