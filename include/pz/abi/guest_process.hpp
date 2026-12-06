// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Subsystem 12 (ADR-055): one guest EXE running in the host process with its own CRT startup
// state, guest threads, import ledger and ABI providers (spec section 2.2).
//
// Lifecycle: create() -> load() -> run() -> teardown() (also performed by the destructor).
// Only one GuestProcess may be loaded/running per host process at a time: the interposed C
// entry points carry no context argument and reach the active guest through a process binding.
// Sequential guest processes in the same host process are supported and start clean.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/import_ledger.hpp"
#include "pz/core/error.hpp"

namespace pz::abi {

namespace detail {
class GuestRuntime;
}  // namespace detail

struct GuestProcessConfig {
    // Host directory that is the guest package (becomes the read-only SandboxedFileSystem root).
    std::filesystem::path host_package_root{};
    // EXE path relative to host_package_root.
    std::filesystem::path exe_relative_path{};
    // Guest-visible package root (drive root form, e.g. L"G:\\").
    std::wstring guest_package_root{L"G:\\"};
    // argv[1..] (argv[0] is the guest EXE path under guest_package_root).
    std::vector<std::wstring> arguments{};
    // Guest environment (empty unless configured; the host environment is never exposed).
    std::vector<std::pair<std::wstring, std::wstring>> environment{};
    WindowMode window_mode{WindowMode::Headless};
    // Additional providers, attached after the built-in KERNEL32 provider.
    // Not owned; must outlive the GuestProcess (or its teardown()).
    std::vector<AbiProvider*> providers{};
    // Wall-clock limit for run(); on expiry the guest is cancelled and the reason is Timeout.
    // std::chrono::milliseconds::max() means no limit: run() waits until the guest ends.
    std::chrono::milliseconds timeout{std::chrono::seconds{60}};
    // Time guest threads get to stop after the guest process exit was requested.
    std::chrono::milliseconds drain_timeout{std::chrono::seconds{2}};
    // Verified EXE bytes (e.g. the bytes an authorization gate hashed). When set, resolve_imports()
    // and load() use exactly these bytes and never read exe_relative_path again; the path still
    // names the guest EXE (argv[0], GetModuleFileName) and must lie inside the package.
    std::optional<std::vector<std::byte>> image_bytes{};
    // Every guest gets its own private instance of the Microsoft C/C++ runtime DLLs it imports
    // (ucrtbase, vcruntime140(_1), msvcp140*, concrt140), mapped by the project loader from the
    // guest package directory or the host's System32 at run time (ADR-062). There is no other
    // runtime mode and nothing to select here.
    // When non-empty, the import inventory of the private runtime modules
    // (one disposition per import, plus the DllMain lifecycle counters) is written here as TSV at
    // teardown.
    std::filesystem::path private_runtime_inventory{};
    // Resource limit (V3A-23): how many real host handles issued to the guest (threads, semaphores,
    // mutexes, find handles) it may hold open at once. 0: the default and maximum, 1,048,576. An
    // embedder may lower it (a larger value is treated as the maximum); reaching it is a recorded
    // refusal, and the issuing function fails with ERROR_NOT_ENOUGH_MEMORY.
    std::size_t issued_handle_limit{0};
};

enum class GuestExitReason : std::uint8_t {
    ReturnedFromEntry,     // The entry point returned on the guest main thread.
    ExitRequested,         // exit/_exit/_Exit/quick_exit/ExitProcess/ExitThread(main).
    AbortOrTerminate,      // abort/terminate/TerminateProcess(self)/CRT fatal-error paths.
    UnhandledFault,        // An SEH exception left a guest thread unhandled.
    RejectedImportCalled,  // Reserved: Rejected imports fail load() in M11-A and are never bound.
    Timeout,               // config.timeout elapsed; the guest was cancelled.
};

[[nodiscard]] constexpr std::string_view to_string(GuestExitReason r) noexcept {
    switch (r) {
        case GuestExitReason::ReturnedFromEntry:
            return "ReturnedFromEntry";
        case GuestExitReason::ExitRequested:
            return "ExitRequested";
        case GuestExitReason::AbortOrTerminate:
            return "AbortOrTerminate";
        case GuestExitReason::UnhandledFault:
            return "UnhandledFault";
        case GuestExitReason::RejectedImportCalled:
            return "RejectedImportCalled";
        case GuestExitReason::Timeout:
            return "Timeout";
    }
    return "Unknown";
}

struct GuestFault {
    // SEH exception code that ended the guest. (Not named `exception_code`: <excpt.h>, included
    // by <Windows.h>, defines that identifier as a macro.)
    std::uint32_t code{0};
    // Faulting instruction (EXCEPTION_RECORD::ExceptionAddress); 0 when the fault was not raised
    // by an SEH exception (e.g. the guest thread could not start).
    std::uint64_t address{0};
    // e.g. "EXCEPTION_ACCESS_VIOLATION: write of address 0x0000000000000000 at
    // m11_app.exe+0x1234 on the guest main thread". Names modules only, never host paths.
    std::string description{};
};

// V3B-17: host objects that a provider created for the guest or handed to it and that are still alive
// once the guest process was torn down, because the dead guest still held references to them. Natively
// the operating system reclaims them when the process ends; in-process the runtime reclaims only what
// it can prove that nobody else references (its own proxies, its own references) and reports the rest.
struct UnreleasedHostObjects {
    std::string kind{};  // COM interface of the object kind, e.g. "ID3D12Device", "IDXGISwapChain", "ID3D12Resource"
    std::uint32_t count{0};
};

struct HostObjectRetention {
    // A provider that hands host objects to the guest (the DXGI/D3D12 bridge) was attached and
    // reported at teardown. false: nothing was evaluated (no such provider, or the guest process was
    // quarantined - then nothing is released at all, see GuestExitStatus::quarantined).
    bool evaluated{false};
    // Sum of by_kind; 0 after a guest that released every object it received (e.g. a normal end).
    std::uint64_t total{0};
    // Non-zero kinds only, in a fixed order. Kinds:
    //   ID3D12Device    - a device this guest's run created (not one D3D12 returned that already
    //                     existed in the host process: the per-adapter singleton cannot be attributed);
    //   IDXGIFactory, IDXGISwapChain - host objects behind the bridge's proxies;
    //   ID3D12CommandQueue, ID3D12CommandAllocator, ID3D12PipelineState, ID3D12GraphicsCommandList,
    //   ID3D12Resource, ID3D12DescriptorHeap, ID3D12RootSignature, ID3D12PipelineLibrary, ID3D12Heap,
    //   ID3D12Fence, ID3D12QueryHeap, ID3D12CommandSignature - D3D12 device children (see below);
    //   DXGI proxy shell - bridge proxies the guest still referenced (they hold no host object).
    std::vector<UnreleasedHostObjects> by_kind{};
    // true: the D3D12 device children are counted completely - every child created while the guest
    // ran and not destroyed by teardown, from the D3D12 debug layer's object creation/destruction
    // messages (requires the debug layer and the bridge's info-queue observation). false: only the
    // children the bridge itself saw are counted (command queues passed to swapchain creation and
    // swapchain buffers returned by GetBuffer); others may be alive and are not counted.
    bool d3d12_children_complete{false};
};

// Implemented by a provider that can report HostObjectRetention (the DXGI/D3D12 bridge). Queried by
// GuestProcess::teardown() right after the provider's on_guest_process_exit() returned.
class HostObjectRetentionReporter {
public:
    virtual ~HostObjectRetentionReporter() = default;
    [[nodiscard]] virtual HostObjectRetention unreleased_host_objects() const = 0;
};

struct GuestExitStatus {
    GuestExitReason reason{GuestExitReason::ReturnedFromEntry};
    std::uint32_t exit_code{0};
    std::optional<GuestFault> fault{};
    std::size_t stranded_threads{0};
    // WP-E3 (W2A-3): stranded_threads != 0, so teardown() quarantines the guest process: nothing a
    // stranded thread can reach is released, providers are not told the process exited, and no
    // further GuestProcess can be created or loaded in this host process.
    bool quarantined{false};
    // ADR-062 item 6 (private runtime): a fast-fail cannot be intercepted in-process, so the guest
    // modules take the runtime's documented fallback and the guest ends with the status the
    // fast-fail would have produced (AbortOrTerminate, 0xC0000409). The original condition the
    // fallback reported is kept here: e.g. 0x40000015 (STATUS_FATAL_APP_EXIT: abort, terminate,
    // purecall), 0xC0000417 (STATUS_INVALID_CRUNTIME_PARAMETER), 0xC0000409 (/GS cookie check).
    // 0 = the guest did not end through a fast-fail emulation.
    std::uint32_t fast_fail_condition{0};
    // Where it was raised, when known: "<module>+0x<offset> via <fallback>" (innermost guest-module
    // frame, a return address; module base names only), or "via <fallback>"; empty when 0 above.
    std::string fast_fail_site{};
    // V3B-17: host objects the dead guest still kept alive. Filled by teardown() (run() returns it
    // not evaluated); read it from run_facts().exit after teardown(). Every non-zero result is also
    // recorded as one CompatibilityDiagnostics line (subsystem "abi.dxgi").
    HostObjectRetention unreleased_host_objects{};
};

// Structured load failure: names the import (module + symbol) when one was the cause.
struct GuestLoadError {
    core::Error error{};
    std::string module{};
    std::string symbol{};
    std::string detail{};
};

struct GuestProcessMetrics {
    std::uint64_t shim_heap_live_bytes{0};
    std::size_t shim_open_handles{0};
    std::size_t issued_host_handles{0};
    // Real host handles the guest opened through its private runtime and has not closed: files,
    // devices (NUL), duplicates (_dup, DuplicateHandle) - the handles behind its C streams and
    // descriptors. The guest's three standard-handle duplicates are not counted. Every one is closed
    // at teardown. SIZE_MAX when a stranded guest thread held the runtime state lock.
    std::size_t open_guest_handles{0};
    std::size_t loaded_modules{0};
    std::size_t active_threads{0};
    std::size_t stranded_threads{0};
    std::uint64_t threads_created{0};
    std::uint64_t runtime_rejections{0};
};

// A service request the runtime refused while the guest ran (gate G4 evidence).
struct GuestRuntimeRefusal {
    std::string module{};    // e.g. "KERNEL32.dll", "ucrtbase.dll", "MSVCP140.dll"
    std::string function{};  // entry point or operation that was refused
    std::string detail{};
};

// Read-only snapshot of what the guest process actually did (ADR-059 gate evidence). Every field
// is derived from a runtime event; nothing is inferred from the image alone except where named.
struct GuestRunFacts {
    // ---- Entry (G3) -----------------------------------------------------------------------------
    bool main_thread_started{false};          // the dedicated guest main thread reached its start hook
    std::uint32_t main_thread_host_id{0};     // host thread id of the guest main thread
    std::uint32_t embedder_thread_host_id{0};  // thread that called run()
    // The entry point ran on the guest main thread: an interposed import or initializer table was
    // reached on it, an SEH exception reached its filter, or it finished by returning from the
    // entry point / the exit path (a start failure before the entry point counts as not invoked).
    bool entry_invoked{false};
    // From the loader's module record (query_module).
    bool image_has_static_tls{false};
    std::int32_t static_tls_slot{-1};
    std::uint64_t static_tls_bytes{0};
    // The guest thread manager initializes the main thread's static-TLS block before it calls the
    // entry point, so this is true iff the image has static TLS and entry_invoked.
    bool static_tls_initialized{false};
    // _initterm / _initterm_e tables entered and completed, and non-null entries called.
    std::uint32_t initializer_tables_started{0};
    std::uint32_t initializer_tables_completed{0};
    std::uint64_t initializer_entries_run{0};
    // ---- Services (G4) ----------------------------------------------------------------------------
    bool first_service_event_reached{false};
    std::uint64_t heap_calls{0};
    std::uint64_t file_calls{0};
    std::uint64_t thread_calls{0};
    std::uint64_t other_service_calls{0};
    std::vector<GuestRuntimeRefusal> refusals{};  // bounded (first 64)
    std::uint64_t refusals_total{0};
    // ---- End ---------------------------------------------------------------------------------------
    bool finished{false};                       // run() returned an exit status
    std::optional<GuestExitStatus> exit{};
    bool exited_normally{false};                // ReturnedFromEntry or ExitRequested, no fault
    std::optional<GuestFault> fault{};          // first unhandled fault (also in exit->fault)
    // ---- Static-TLS callbacks (G3, WP-E3 W2A-6) ---------------------------------------------------
    // The loader never runs the image's TLS callbacks on the embedder thread: DLL_PROCESS_ATTACH
    // runs on the guest main thread before the entry point, DLL_PROCESS_DETACH on the thread that
    // ends the guest process normally (none after a fatal end). From the loader's module record.
    bool tls_callbacks_observable{false};              // the record was available
    std::uint32_t tls_callbacks_in_image{0};           // entries in the image's TLS callback array
    std::uint32_t tls_process_attach_callbacks_run{0};
    std::uint32_t tls_process_attach_host_thread_id{0};  // == main_thread_host_id
    std::uint32_t tls_process_detach_callbacks_run{0};
    std::uint32_t tls_process_detach_host_thread_id{0};  // the thread that ended the process
    // Faults inside DLL_THREAD_DETACH / DLL_PROCESS_DETACH callbacks (e.g. a thread_local
    // destructor). The Windows loader swallows them and the process carries on (measured), so the
    // runtime does too; they are only counted here.
    std::uint32_t tls_detach_callback_faults{0};
    std::uint32_t first_tls_detach_callback_fault_code{0};
    // ---- Quarantine (WP-E3 W2A-3) ----------------------------------------------------------------
    std::size_t stranded_threads{0};
    bool quarantined{false};  // stranded_threads != 0 (see GuestExitStatus::quarantined)
};

class GuestProcess final : public GuestProcessServices {
public:
    // Fails with InvalidState, naming the cause, once a guest process of this host process was
    // quarantined (host_quarantine_stranded_threads() != 0).
    [[nodiscard]] static core::Result<std::unique_ptr<GuestProcess>> create(GuestProcessConfig config) noexcept;

    // Stranded threads left by the guest process that quarantined this host process (0 = none).
    // Once non-zero it stays so for the life of the host process.
    [[nodiscard]] static std::size_t host_quarantine_stranded_threads() noexcept;

    ~GuestProcess() override;
    GuestProcess(const GuestProcess&) = delete;
    GuestProcess& operator=(const GuestProcess&) = delete;

    // Reads the EXE, builds the guest stack, attaches every provider and resolves every import of
    // the EXE through the registry (each one recorded in the ledger) WITHOUT mapping the image:
    // no guest code (static-TLS callbacks, initializers, entry point) runs. Returns the import
    // table joined with the ledger, including Rejected rows; the error channel is reserved for
    // failures of the runtime itself. May be called once; load() calls it when it was not called.
    [[nodiscard]] std::expected<ImageImportReport, GuestLoadError> resolve_imports() noexcept;

    // resolve_imports() (if not done yet), then maps the image. Any Rejected or unresolvable
    // import fails with the module and symbol named, before the image is mapped.
    [[nodiscard]] std::expected<void, GuestLoadError> load() noexcept;

    // Runs the entry point on a dedicated guest main thread and waits for the guest process to
    // end (or config.timeout). May be called once per load().
    [[nodiscard]] core::Result<GuestExitStatus> run() noexcept;

    // Cancels and drains guest threads, closes guest handles and files, unloads the image, calls
    // on_guest_process_exit() on every attached provider and releases host DLL references.
    // Idempotent. With stranded threads (WP-E3, W2A-3) it quarantines instead: it only stops
    // provider notifications from guest threads and releases nothing (see
    // GuestExitStatus::quarantined); the embedder must then keep its providers alive.
    void teardown() noexcept;

    [[nodiscard]] const ImportLedger& ledger() const noexcept;
    // Ledger joined with the EXE's import table (available after load()).
    [[nodiscard]] std::optional<ImageImportReport> import_report() const;
    [[nodiscard]] GuestProcessMetrics metrics() const noexcept;
    // Lines the guest wrote with OutputDebugStringA/W (bounded).
    [[nodiscard]] std::vector<std::string> debug_output() const;
    // Gate evidence of this guest process (valid at any time; complete after run() returned).
    [[nodiscard]] GuestRunFacts run_facts() const;
    // The EXE bytes resolve_imports() read (empty before). Lets an embedder verify that the image
    // it validated is the image that was resolved and loaded.
    [[nodiscard]] std::span<const std::byte> image_bytes() const noexcept;

    // GuestProcessServices.
    [[nodiscard]] core::Result<std::filesystem::path> resolve_guest_read_path(
        std::wstring_view guest_path) const noexcept override;
    [[nodiscard]] kernel::SandboxedFileSystem* asset_filesystem() noexcept override;
    [[nodiscard]] void* exit_requested_event() const noexcept override;
    [[nodiscard]] std::uintptr_t guest_image_base() const noexcept override;
    [[nodiscard]] WindowMode window_mode() const noexcept override;
    [[nodiscard]] std::int32_t filter_guest_fault(void* exception_pointers) noexcept override;
    bool end_guest_thread_for_fault(std::uint32_t exit_status, std::uint32_t fault_code) noexcept override;
    bool request_exit(std::uint32_t exit_code) noexcept override;
    [[nodiscard]] core::Status create_provider_thread(ProviderThreadEntry entry, void* context,
                                                      std::string_view debug_name) noexcept override;
    [[nodiscard]] core::Result<wchar_t> mount_writable_drive(const std::filesystem::path& host_dir) noexcept override;
    [[nodiscard]] core::Status set_title_memory_limit(std::uint64_t bytes) noexcept override;
    [[nodiscard]] core::Status set_guest_memory_observer(GuestMemoryObserver* observer) noexcept override;
    [[nodiscard]] core::Status claim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept override;
    [[nodiscard]] core::Status unclaim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept override;
    [[nodiscard]] core::Status guest_memory_backing(std::uintptr_t address, std::uint64_t size,
                                                    std::vector<GuestBackingPage>& pages) noexcept override;
    [[nodiscard]] core::Status guest_memory_views(const GuestBackingPage& page,
                                                  std::vector<std::uintptr_t>& addresses) noexcept override;
    [[nodiscard]] core::Result<std::uint8_t*> map_guest_host_view(const GuestBackingPage& page,
                                                                  std::uint64_t size) noexcept override;
    [[nodiscard]] core::Status unmap_guest_host_view(std::uint8_t* view) noexcept override;
    [[nodiscard]] core::Status harvest_guest_written_pages(std::uintptr_t address, std::uint64_t size,
                                                           std::vector<std::uintptr_t>& written) noexcept override;

    // Internal (pz_abi providers only).
    [[nodiscard]] detail::GuestRuntime* runtime_internal() noexcept;

private:
    struct Impl;
    explicit GuestProcess(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pz::abi
