// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Subsystem 12 (ADR-054): shared seam between the guest process runtime (pz_abi) and every
// ABI provider (C/C++ runtime, window, DXGI bridge, later GDK). This header is interface-only
// on purpose: providers in different libraries depend on it and on nothing else in pz::abi.

#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"

namespace pz::exec {
class HostImportRegistry;
}  // namespace pz::exec

namespace pz::kernel {
class SandboxedFileSystem;
}  // namespace pz::kernel

namespace pz::abi {

// Every import a provider offers has exactly one disposition (spec section 2.1).
enum class ImportDisposition : std::uint8_t {
    Interposed,     // Implemented by Project Zero.
    HostForwarded,  // Bound to an allow-listed Microsoft runtime DLL installed on the host.
    Rejected,       // Deliberately not bound; reported with a diagnostic.
};

[[nodiscard]] constexpr std::string_view to_string(ImportDisposition d) noexcept {
    switch (d) {
        case ImportDisposition::Interposed:
            return "Interposed";
        case ImportDisposition::HostForwarded:
            return "HostForwarded";
        case ImportDisposition::Rejected:
            return "Rejected";
    }
    return "Unknown";
}

struct ImportRecord {
    std::string_view provider{};
    std::string_view module_name{};
    std::string_view symbol_name{};  // Empty when the import is by ordinal.
    std::uint16_t ordinal{0};
    bool by_ordinal{false};
    ImportDisposition disposition{ImportDisposition::Rejected};
    // Why the provider binds the import this way, when it states it (e.g. instrumentation that is an
    // exception to the provider's general rule). Empty otherwise.
    std::string_view reason{};
};

// Receives one record per (module, symbol) a provider offers or deliberately rejects.
// Implementations copy the strings; callers may pass temporaries. Thread-safe.
class ImportLedgerSink {
public:
    virtual ~ImportLedgerSink() = default;
    virtual void record(const ImportRecord& rec) noexcept = 0;
};

// ---- Observation of the guest's memory ---------------------------------------------------------------
// A provider that keeps host-side copies of title memory coherent with it (and may make title pages
// no-access for that purpose) registers one observer per guest process
// (GuestProcessServices::set_guest_memory_observer). The runtime calls it on the title's behalf; every
// range is an address range of the guest's memory. No observer registered: nothing is called (one null
// check). The runtime never holds a lock of its own while it calls the observer, so the observer may call
// the GuestProcessServices below from inside a notification.
enum class GuestMemoryAccess : std::uint8_t { Read, Write };

class GuestMemoryObserver {
public:
    virtual ~GuestMemoryObserver() = default;
    // Before the runtime reads (Read) or writes (Write) [address, address + size) on the title's behalf in a
    // host call - a host kernel call fails on no-access memory instead of faulting (a file read into a title
    // buffer, a write from one) - or copies to or from it. The observer makes the range accessible and current.
    // False: it could not; the host call then runs and fails as it does on inaccessible memory.
    virtual bool prepare_cpu_access(std::uintptr_t address, std::uint64_t size, GuestMemoryAccess access) noexcept = 0;
    // Before memory is taken away from [address, address + size): a title VirtualFree (release: the whole
    // reservation; decommit) or a physical-page unmap or replacement at that address. Claims there
    // (claim_guest_memory) end with the memory. Called before the change is made; the change may still fail.
    virtual void memory_released(std::uintptr_t address, std::uint64_t size) noexcept = 0;
    // After physical pages were mapped at [address, address + size): a backing page may have a new view.
    virtual void memory_mapped(std::uintptr_t address, std::uint64_t size) noexcept {
        (void)address;
        (void)size;
    }
    // The title changed the protection of [address, address + size) to `protect` (its VirtualProtect), and
    // some of those pages are claimed: the runtime remembers `protect` for the claimed pages (the title's
    // VirtualQuery reports it) and leaves their host protection as the observer set it.
    virtual void claimed_protection_changed(std::uintptr_t address, std::uint64_t size, std::uint32_t protect) noexcept {
        (void)address;
        (void)size;
        (void)protect;
    }
};

// One 4 KiB page of the memory behind guest addresses (GuestProcessServices::guest_memory_backing).
struct GuestBackingPage {
    // The backing: for the title's private memory (a guest VirtualAlloc reservation) its allocation base;
    // for a console physical page the identity of the section it is a slice of, with bit 63 set. 0: no
    // backing the runtime knows (other guest memory: a stack, an image, the heap).
    std::uint64_t backing{0};
    std::uint64_t offset{0};  // of the page in the backing
    friend constexpr bool operator==(const GuestBackingPage&, const GuestBackingPage&) = default;
};
inline constexpr std::uint64_t kGuestPhysicalBacking = std::uint64_t{1} << 63u;
inline constexpr std::uint64_t kGuestMemoryPage = 4096u;

// How guest windows relate to the user's desktop (ADR-057).
enum class WindowMode : std::uint8_t {
    Headless,  // Real host windows that are never shown or focused; paint is synthesized.
    Visible,   // Presentation state is forwarded to the desktop (opt-in).
};

// Services of the owning guest process that providers may use. Implemented by GuestProcess;
// provider unit tests supply a small test double.
class GuestProcessServices {
public:
    virtual ~GuestProcessServices() = default;

    // Maps a guest path (absolute under the guest package root, or relative to it) to a path
    // relative to the read-only sandbox root. Fails with PermissionDenied for anything outside
    // the guest package root; the implementation records the diagnostic.
    [[nodiscard]] virtual core::Result<std::filesystem::path> resolve_guest_read_path(
        std::wstring_view guest_path) const noexcept = 0;

    // Read-only asset file system rooted at the guest package (never null while attached).
    [[nodiscard]] virtual kernel::SandboxedFileSystem* asset_filesystem() noexcept = 0;

    // ---- The writable mounted drive (a title's persistent storage) -------------------------------
    // Gives the existing host directory `host_dir` a guest drive letter and returns it (upper case).
    // From then on guest paths on that letter resolve into `host_dir` - with the same Win32 path
    // normalization and escape checks as the package drive - and the guest may read, write, create,
    // delete, rename (within that drive) and enumerate files and directories there; nothing leads out of
    // it (reparse points and links are refused, see the implementation). The guest only ever sees
    // "<letter>:\..." paths. The letter is the highest of D..Z that is not the package's (normally Z):
    // the guest sees no host drive, so no letter is taken from it (ReVIctory's storage mount also takes
    // the highest free letter). Mounting the same directory again returns the same letter. At most one
    // mount per guest process: another directory fails with InvalidState. `host_dir` must exist, be a
    // directory, and neither lie inside the package root nor contain it (InvalidArgument /
    // PermissionDenied). The mount ends with the guest process. Callable from the embedder, a provider's
    // attach() or a guest thread while the process exists. The default (test doubles) fails with
    // UnsupportedFeature.
    [[nodiscard]] virtual core::Result<wchar_t> mount_writable_drive(const std::filesystem::path& host_dir) noexcept {
        (void)host_dir;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation mounts no writable drive"));
    }

    // ---- The title's memory budget ------------------------------------------------------------
    // Sets the guest's virtual-memory limit - the address space its VirtualAlloc reservations may hold
    // together - to `bytes`, the title-accessible budget of the console the guest runs as (ADR-033). Without
    // a call the limit is the Series S budget. Callable from a provider's attach() only, before guest code
    // runs (InvalidState afterwards); 0 is InvalidArgument. The default (test doubles) fails with
    // UnsupportedFeature.
    [[nodiscard]] virtual core::Status set_title_memory_limit(std::uint64_t bytes) noexcept {
        (void)bytes;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation has no title memory limit"));
    }

    // ---- Observation of the guest's memory (GuestMemoryObserver above) --------------------------------
    // Registers `observer` for this guest process (nullptr: none). One at a time: another one while one is
    // registered fails with InvalidState. The observer must outlive the guest process or be unregistered
    // first; the registration ends with the guest process. The default (test doubles) fails with
    // UnsupportedFeature.
    [[nodiscard]] virtual core::Status set_guest_memory_observer(GuestMemoryObserver* observer) noexcept {
        (void)observer;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation observes no guest memory"));
    }
    // Claims the 4 KiB pages of [address, address + size) (rounded out to whole pages) for the observer: from
    // now on the observer sets their host protection (e.g. PAGE_NOACCESS, with ::VirtualProtect on every view of
    // them) and the title keeps seeing its own - the protection each page had when it was claimed, then what the
    // title's VirtualProtect sets there: its VirtualQuery reports it, its VirtualProtect changes only the
    // remembered protection (the observer is told, claimed_protection_changed) and never the host's. Every page
    // must be a committed page of a guest VirtualAlloc reservation or a mapped physical page (PermissionDenied /
    // InvalidArgument otherwise, nothing claimed). Pages already claimed stay as they are. Claims end with
    // unclaim_guest_memory, or without a protection change when the memory is released, decommitted, unmapped or
    // replaced (memory_released is told first) or committed again by the title (prepare_cpu_access is told first).
    // Takes a lock of the runtime's own; call it from a provider thread or a guest thread, never while that
    // thread holds a lock an observer's fault path takes. The default (test doubles) fails with
    // UnsupportedFeature.
    [[nodiscard]] virtual core::Status claim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept {
        (void)address;
        (void)size;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation observes no guest memory"));
    }
    // Ends the claims over [address, address + size): each claimed page's host protection becomes the one the
    // title sees there. Pages not claimed are left alone. Takes one leaf lock and calls only ::VirtualQuery /
    // ::VirtualProtect: callable from an observer's fault path. OutOfMemory (nothing changed) only when a claimed
    // run must be cut and cannot be.
    [[nodiscard]] virtual core::Status unclaim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept {
        (void)address;
        (void)size;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation observes no guest memory"));
    }
    // The backing of each 4 KiB page of [address, address + size) (rounded out to whole pages), in address order,
    // into `pages` (replaced): see GuestBackingPage. A page of a guest VirtualAlloc reservation: {its base, the
    // page's offset in it}. A mapped physical page: {kGuestPhysicalBacking | section, offset in the section} - the
    // same for every address it is mapped at, and it stays so while views of it are mapped and unmapped (a section
    // identity is never reused within the guest process). Anything else (an unmapped physical-page address, other
    // memory): {0, 0}. Takes the runtime's memory lock; not callable from an observer's fault path.
    [[nodiscard]] virtual core::Status guest_memory_backing(std::uintptr_t address, std::uint64_t size,
                                                            std::vector<GuestBackingPage>& pages) noexcept {
        (void)address;
        (void)size;
        (void)pages;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation observes no guest memory"));
    }
    // Every guest address at which the byte `page.offset` of backing `page.backing` is mapped now, ascending, into
    // `addresses` (replaced; empty: mapped nowhere). Private memory: the one address while the reservation exists.
    // A physical page: one per view of its 64 KiB page (aliases included); a map or unmap of a view is told to
    // the observer first (memory_released / memory_mapped). For a physical backing it takes one leaf lock and
    // calls nothing of the host: callable from an observer's fault path.
    [[nodiscard]] virtual core::Status guest_memory_views(const GuestBackingPage& page,
                                                          std::vector<std::uintptr_t>& addresses) noexcept {
        (void)page;
        (void)addresses;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation observes no guest memory"));
    }
    // Maps a host-only read/write view of [page.offset, page.offset + size) of the physical backing `page.backing`
    // and returns the address of byte page.offset in it: writes there are seen through every guest view of those
    // pages, whatever their host protection (claimed pages stay closed to the title). Not a guest address: the title
    // cannot reach it, the observer is told nothing about it. The section must still have pages not freed and the
    // range must lie inside it (InvalidArgument otherwise); private memory has no host view (InvalidArgument). The
    // view stays valid when the pages are freed or unmapped, until unmap_guest_host_view or the end of the guest
    // process.
    [[nodiscard]] virtual core::Result<std::uint8_t*> map_guest_host_view(const GuestBackingPage& page,
                                                                          std::uint64_t size) noexcept {
        (void)page;
        (void)size;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation observes no guest memory"));
    }
    // Unmaps a view map_guest_host_view returned (InvalidArgument for anything else).
    [[nodiscard]] virtual core::Status unmap_guest_host_view(std::uint8_t* view) noexcept {
        (void)view;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation observes no guest memory"));
    }
    // The 4 KiB pages of [address, address + size) (rounded out to whole pages) written since the last harvest
    // (or since the reservation was made), ascending, into `written` (replaced), and resets them to unwritten:
    // ::GetWriteWatch with WRITE_WATCH_FLAG_RESET. The range must lie inside one guest reservation made with
    // MEM_WRITE_WATCH - the console provider's XMemVirtualAlloc reservations are; physical pages (section views)
    // cannot be watched - else InvalidArgument. It may report more than was written, never less: the host's first
    // touch of a page never used, even a read, can count as a write. Takes the runtime's memory lock; not callable from an
    // observer's fault path. The title cannot read or reset the watch itself (GetWriteWatch / ResetWriteWatch are
    // not imports the runtime serves).
    [[nodiscard]] virtual core::Status harvest_guest_written_pages(std::uintptr_t address, std::uint64_t size,
                                                                   std::vector<std::uintptr_t>& written) noexcept {
        (void)address;
        (void)size;
        (void)written;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation observes no guest memory"));
    }

    // Manual-reset host event (HANDLE) signalled once guest process exit or cancellation has
    // been requested. Blocking provider calls must wait on it alongside their own handles.
    [[nodiscard]] virtual void* exit_requested_event() const noexcept = 0;

    // Image base of the guest EXE (the guest's HINSTANCE / GetModuleHandleW(nullptr)).
    [[nodiscard]] virtual std::uintptr_t guest_image_base() const noexcept = 0;

    [[nodiscard]] virtual WindowMode window_mode() const noexcept = 0;

    // ---- Guest faults that must not cross a user-mode callback boundary (D-5, W2B-14) ----------
    // A provider trampoline that calls guest code from a host callback (a window procedure entered
    // through ntdll!KiUserCallbackDispatcher) uses these from its SEH filter, on the faulting thread,
    // holding no provider lock. Natively such a fault ends the process with
    // STATUS_FATAL_USER_CALLBACK_EXCEPTION after the process's unhandled-exception filter was
    // consulted with the original exception.
    //
    // Applies the guest's fault filter exactly as the guest thread's base frame does (the filter the
    // guest installed with SetUnhandledExceptionFilter, then the first-fault capture with the
    // ORIGINAL exception record). Takes no lock and allocates nothing. Returns the filter's verdict
    // (an EXCEPTION_* value); returns EXCEPTION_CONTINUE_SEARCH (0) and does nothing when the
    // calling thread is not an anchored guest thread of this process.
    [[nodiscard]] virtual std::int32_t filter_guest_fault(void* exception_pointers) noexcept {
        (void)exception_pointers;
        return 0;
    }
    // Ends the calling guest thread - and the guest process - because of an unhandled fault: the
    // exit is recorded as UnhandledFault with `exit_status` as the exit code and `fault_code` as the
    // fault (the fault record keeps the original code and address captured by filter_guest_fault),
    // and the thread leaves through the ADR-055 anchored exit path (frames above the base frame are
    // abandoned). Never returns when the calling thread is an anchored guest thread of this process;
    // otherwise does nothing and returns false.
    virtual bool end_guest_thread_for_fault(std::uint32_t exit_status, std::uint32_t fault_code) noexcept {
        (void)exit_status;
        (void)fault_code;
        return false;
    }

    // ---- Ending the guest on the user's behalf ---------------------------------------------------
    // Ends the guest process because the user asked for it outside the guest (the window a provider
    // owns for the guest was closed): the exit is recorded as ExitRequested with `exit_code`,
    // exit_requested_event() is signalled, and the run ends as it does at its time-out - guest
    // threads end at their next cancellation point, no guest exit callback runs. Callable from any
    // thread while the provider is attached; takes no lock and never blocks. Returns false, changing
    // nothing, when the process is already exiting. The default (test doubles) returns false.
    virtual bool request_exit(std::uint32_t exit_code) noexcept {
        (void)exit_code;
        return false;
    }

    // ---- Runtime threads for providers (ADR-064: thread-pool style work of a console runtime) ----
    // Creates a guest thread that runs `entry(context)`, a host function of the provider. It is a
    // guest thread in every respect (bound to the guest runtime, own TLS, the guest's fault filter,
    // the ADR-055 exit protocol), so `entry` may call guest callbacks. The guest cannot join it; the
    // runtime owns it. Contract for `entry`:
    //  * it returns promptly once exit_requested_event() is signalled (wait on that event alongside
    //    its own handles; never wait without it);
    //  * while it is inside a guest callback the exit path may end the thread by abandoning its
    //    frames (no destructors run): it holds no lock and owns nothing with a destructor across a
    //    call into guest code.
    // Callable from a guest thread or a provider thread while the guest process runs. Fails with
    // InvalidState when no guest is loaded or the process is exiting, with OutOfMemory at the
    // handle / memory limit. The default (test doubles) fails with UnsupportedFeature.
    using ProviderThreadEntry = void (*)(void* context);
    [[nodiscard]] virtual core::Status create_provider_thread(ProviderThreadEntry entry, void* context,
                                                              std::string_view debug_name) noexcept {
        (void)entry;
        (void)context;
        (void)debug_name;
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                                 "this process implementation creates no provider threads"));
    }
};

struct AbiProviderContext {
    exec::HostImportRegistry* registry{nullptr};
    ImportLedgerSink* ledger{nullptr};
    GuestProcessServices* process{nullptr};
};

// One ABI family with its own per-guest state.
class AbiProvider {
public:
    virtual ~AbiProvider() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;

    // Registers this provider's imports into ctx.registry and reports each one to ctx.ledger.
    // Called once per guest process, on the embedder thread, before the guest image is loaded.
    // The pointers in ctx stay valid until on_guest_process_exit() returns.
    [[nodiscard]] virtual core::Status attach(const AbiProviderContext& ctx) noexcept = 0;

    // Releases every per-guest resource the provider holds (windows, classes, proxies, tables).
    // Called on the embedder thread after all guest threads have stopped. NOT called when the guest
    // process is quarantined because threads were stranded (WP-E3, W2A-3): a stranded thread may
    // still call into the provider, so it stays attached and must be kept alive by the embedder
    // for the life of the host process. Must be idempotent and must leave the provider reusable
    // for a new attach().
    virtual void on_guest_process_exit() noexcept = 0;

    // Called on a guest thread, in its host base frame, once no guest frame of that thread is left:
    // the thread returned from its entry, faulted, or was ended through the ADR-055 exit path,
    // which abandons every frame above the base frame (provider frames included) without running
    // destructors. The provider releases what it tied to the calling thread (for the window
    // provider: the thread's windows and the bookkeeping of its abandoned calls). Must not run
    // guest code. Not called for a thread declared stranded after the guest process was torn down.
    virtual void on_guest_thread_exit() noexcept {}

    // Called once per guest process, on the guest thread that won the process exit (exit,
    // quick_exit, ExitProcess, abort, ...), after the exit was claimed and BEFORE the runtime runs
    // the guest's exit callbacks (atexit handlers, static and thread_local destructors). Guest code
    // still runs after this returns, on this and on other guest threads. A provider uses it to put
    // host state into a condition in which the guest's destructors are safe - for the DXGI bridge:
    // wait for the GPU work the guest submitted, because the host process, unlike a native
    // process, survives the guest's releases. Bounded: must not wait without a timeout. Not called
    // when the guest ends by an unhandled fault or by a timeout (no guest destructor runs then).
    virtual void on_guest_exit_begin() noexcept {}
};

}  // namespace pz::abi
