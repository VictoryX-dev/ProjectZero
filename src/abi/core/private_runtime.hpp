// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Private runtime instance (ADR-062; the only runtime mode of every guest): the guest gets its
// own private instance of the Microsoft C/C++ runtime DLLs (ucrtbase, vcruntime140(_1), msvcp140*,
// concrt140), mapped by the project's ModuleLoader as guest modules (app-local copy first, else the
// host's System32 copy, read from disk at run time; never copied into the repository). The guest's
// runtime imports bind to those private modules; the private modules' own KERNEL32 / api-set / ntdll
// imports resolve through the same registry, so the existing pz_kernel32 interposers apply to them,
// plus the private-mode overrides installed here. This is the "private runtime instance" alternative
// that ADR-061 deferred. Not part of the public API.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "guest_runtime.hpp"

namespace pz::abi::detail {

inline constexpr std::string_view kProviderPrivate = "pz_private_runtime";
// Gate G3 instrumentation: the guest EXE's own imports of _initterm / _initterm_e are the one exception
// to "the EXE's runtime imports bind to the private modules" (private_runtime_prepare); recorded in the
// import ledger under this provider with kGateG3Reason.
inline constexpr std::string_view kProviderGateG3 = "pz_gate_g3_instrumentation";
inline constexpr std::string_view kGateG3Reason = "gate G3 instrumentation: counts initializer tables; no runtime state";

// A read-only view of a runtime DLL file (not copied to the host heap: the files are large and
// read once per guest process). Unmapped on destruction.
class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile();
    MappedFile(MappedFile&& o) noexcept;
    MappedFile& operator=(MappedFile&& o) noexcept;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    // Maps `path`; false if it cannot be opened or mapped (or is empty).
    [[nodiscard]] bool open(const std::filesystem::path& path) noexcept;
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
        return {static_cast<const std::byte*>(view_), size_};
    }

private:
    void* view_{nullptr};
    std::size_t size_{0};
};

struct PrivateModule {
    std::string name;       // normalized ("ucrtbase")
    std::string file_name;  // "ucrtbase.dll"
    std::string origin;     // "app-local" or "system32"
    MappedFile file;
    exec::ModuleHandle handle{};
    std::uintptr_t base{0};
    std::uint64_t size{0};
    std::uintptr_t entry{0};
    std::vector<std::string> deps;  // normalized names of private dependencies
    std::wstring guest_path;
    bool thread_calls{true};  // false after DisableThreadLibraryCalls
    bool process_attached{false};
};

struct InventoryRow {
    std::string importer;
    std::string module;
    std::string symbol;
    std::string resolution;
};

struct PzTpWork;

struct PrivateRuntimeState {
    std::vector<PrivateModule> modules;  // load order == initialization order (dependencies first)
    void* heap{nullptr};                 // per-guest heap returned by GetProcessHeap
    std::mutex heap_mutex;               // guards live_blocks (leaf)
    std::unordered_set<void*> live_blocks;  // blocks of `heap` handed to the guest
    std::mutex mutex;                    // guards everything below (leaf)
    std::unordered_set<void*> owned_handles;  // real host handles owned by the guest (std dups, _dup)
    // The subset of owned_handles opened on the writable mounted drive (and their duplicates): the only
    // handles whose file may be changed through a handle (SetEndOfFile, SetFileTime, SetFileInformationByHandle).
    std::unordered_set<void*> writable_handles;
    void* std_handles[3]{};
    std::vector<void*> ctrl_handlers;
    // Set (under `mutex`) when the guest process is quarantined (stranded threads): its console
    // control handlers were removed from the host process; none may be added again.
    std::atomic<bool> quarantined{false};
    std::uint32_t error_mode{0};
    std::string loading;  // importer being bound (embedder thread, load phase only)
    bool collect_inventory{false};  // GuestProcessConfig::private_runtime_inventory was given
    std::vector<InventoryRow> inventory;  // static imports (only when collect_inventory)
    std::vector<InventoryRow> dynamic;  // run-time LoadLibrary/GetProcAddress made by private modules
    std::unordered_map<std::uintptr_t, std::string> override_names;
    std::unordered_set<PzTpWork*> tp_works;
    std::atomic<std::uint32_t> init_failure{0};
    std::atomic<std::uint64_t> tp_items{0};
    std::atomic<std::uint64_t> contended_lock_waits{0};
    std::atomic<bool> detach_skipped{false};  // the exiting thread found other guest threads still running
    // DllMain deliveries to the private modules, counted per thread (not per module) and written to
    // the inventory: threads that received DLL_THREAD_ATTACH / DLL_THREAD_DETACH, and whether
    // DLL_PROCESS_DETACH was delivered.
    std::atomic<std::uint32_t> thread_attaches{0};
    std::atomic<std::uint32_t> thread_detaches{0};
    std::atomic<bool> process_detached{false};
    std::uint64_t private_bytes_mapped{0};
    // Bindings the overrides delegate to (pz_kernel32 / win32_shim), resolved for this guest when
    // the overrides are installed; indexed by priv::PrevFn (private_internal.hpp).
    std::array<std::uintptr_t, 15> prev_bindings{};
    // Fast-fail emulation (PF_FASTFAIL_AVAILABLE is reported absent to guest modules): the
    // condition the runtime's fallback reported (its exception or exit code) and where.
    std::atomic<std::uint32_t> fastfail_condition{0};
    std::atomic<const char*> fastfail_via{nullptr};
    // The private ucrtbase's exit, quick_exit, abort and terminate. Every import of those (by the
    // EXE, guest DLLs and the other private modules) is bound to an interposer that signals the
    // exit begin (or notes the abort) and then calls these. Set once by prepare.
    std::array<std::uintptr_t, 4> exit_family{};
    // Gate G3 instrumentation: registry entries bound to the initializer-counting interposers while
    // the guest EXE is resolved and mapped (its own _initterm / _initterm_e imports only), with the
    // private ucrtbase export each replaces; private_runtime_exe_mapped binds them back. Set by prepare.
    struct ExeOnlyBinding {
        std::string module;
        std::string symbol;
        std::uintptr_t real{0};
    };
    std::vector<ExeOnlyBinding> exe_only_bindings;
    // V3A-22 (c): the gate G3 initializer loops, generated for this guest as code of its private ucrtbase - one
    // block (kInitLoopsBlockSize) placed within 4 GB above the image, with unwind data registered relative to the
    // image base - so every address-to-module answer about the EXE's _initterm / _initterm_e names the private
    // ucrtbase. 0: not generated (the host-code loops are bound instead). Set by prepare, released by every
    // teardown that unloads (after a load failure, for a guest never run, after a run); kept by quarantine.
    std::uintptr_t init_loops{0};
    std::uintptr_t init_loops_owner{0};  // the private ucrtbase's base
    std::uintptr_t init_loops_table{0};  // the RUNTIME_FUNCTION table registered for the block (inside it)
    // Why the block could not be placed (static text; nullptr: placed or not needed). Written to the debug log
    // and the inventory.
    const char* init_loops_fallback{nullptr};
};

inline constexpr std::size_t kInitLoopsBlockSize = 4096u;

struct PrivateLoadFailure {
    std::string module;
    std::string symbol;
    std::string detail;
};

// Installs the private-mode KERNEL32/KERNELBASE/ntdll overrides and the api-ms-win-crt resolver,
// then loads the runtime closure of `exe_bytes` (dependencies first) and binds every import of each
// runtime DLL name to that private module's exports. Finally binds the EXE's own _initterm /
// _initterm_e imports (only those, under the names the EXE imports them by) to the gate G3
// counting interposers. No guest code runs.
[[nodiscard]] bool private_runtime_prepare(GuestRuntime& rt, PrivateRuntimeState& st, exec::HostImportRegistry& reg,
                                           exec::ModuleLoader& loader, std::span<const std::byte> exe_bytes,
                                           const std::filesystem::path& exe_dir, PrivateLoadFailure& failure) noexcept;

// Call once the guest EXE is mapped (its imports are bound): the registry entries that bound only the
// EXE's _initterm / _initterm_e to the gate G3 counting interposers are bound back to the private
// ucrtbase's exports, so no image mapped later (a guest DLL) binds to the instrumentation.
void private_runtime_exe_mapped(PrivateRuntimeState& st, exec::HostImportRegistry& reg) noexcept;

// Appends the guest EXE's static imports to the inventory (call while st.loading names the EXE).
void private_runtime_inventory_exe(GuestRuntime& rt, PrivateRuntimeState& st, exec::HostImportRegistry& reg,
                                   std::span<const std::byte> exe_bytes, std::string_view importer) noexcept;

// Writes the import inventory (static imports of every private module + run-time lookups, the
// DllMain lifecycle counters and the fast-fail condition) as TSV. Reads state only: it is also
// written for a quarantined guest, with a row naming the quarantine and `stranded_threads`.
void private_runtime_write_inventory(PrivateRuntimeState& st, const std::filesystem::path& path,
                                     std::size_t stranded_threads) noexcept;

// Quarantine (stranded guest threads, spec 9.2): severs the paths by which the host process could
// enter guest code through a registration the private runtime made on the guest's behalf (console
// control handlers), and nothing else - guest memory, modules, the heap and handles stay, since a
// stranded thread may still use them. Bounded: does not wait on a lock a stranded thread holds
// for longer than `wait_ms`. False if the registrations could not be removed in that time.
[[nodiscard]] bool private_runtime_quarantine(PrivateRuntimeState& st, std::uint32_t wait_ms) noexcept;

// DllMain lifecycle, driven by the guest thread hooks (guest_runtime.cpp). No private module entry
// point runs after a fatal end of the guest or while the host is quarantined.
// - Guest main thread, before the EXE's TLS callbacks and entry point: DLL_PROCESS_ATTACH of every
//   private module in initialization order. Returns nonzero (the status the guest ends with) when
//   one fails: natively the process does not start.
// - Every other guest thread, at the same point: DLL_THREAD_ATTACH. Returns 0.
[[nodiscard]] std::uint32_t private_on_thread_init(GuestRuntime& rt, bool is_main) noexcept;
// A thread that receives DLL_THREAD_DETACH (after its FLS callbacks and the EXE's TLS callbacks).
void private_on_thread_detach(GuestRuntime& rt) noexcept;
// The thread that ends the guest process normally (exit owner, or the guest main thread returning),
// after the exit was signalled: DLL_PROCESS_DETACH in reverse initialization order once the other
// guest threads have ended (bounded wait; skipped, and recorded, if one is still running).
void private_on_process_exit(GuestRuntime& rt) noexcept;

namespace priv {
// V3B-9: true when `ret` (a return address) lies in a guest module of the active guest: its EXE
// image or one of its private runtime modules. The fast-fail emulation recognises the runtime's
// documented fallback by this (the /GS check and __scrt_fastfail are compiled into the EXE).
[[nodiscard]] bool caller_is_guest_module(const void* ret) noexcept;
}  // namespace priv

// Private module containing `p`, or nullptr.
[[nodiscard]] const PrivateModule* private_module_for(const GuestRuntime& rt, const void* p) noexcept;
// The private ucrtbase when `p` lies in the guest's generated initializer loops (V3A-22 (c)), else nullptr.
// Only the address-to-module answers given to the guest use this (RtlPcToFileHeader, GetModuleHandleEx
// FROM_ADDRESS, VirtualQuery); private_module_for and guest_module_base_for do not include the loops.
[[nodiscard]] const PrivateModule* initializer_loops_owner(const GuestRuntime& rt, const void* p) noexcept;
// True when `dll` (any case, with or without ".dll") names one of the guest's private modules.
[[nodiscard]] bool private_module_named(const PrivateRuntimeState& st, std::string_view dll) noexcept;

// Releases every private-runtime resource after all guest threads have stopped (remove console
// control handlers, unload in reverse initialization order, destroy the guest heap, close
// guest-owned handles). `unload` false: only host-visible registrations are removed. A quarantined
// guest is never torn down (private_runtime_quarantine instead).
void private_runtime_teardown(GuestRuntime& rt, PrivateRuntimeState& st, bool unload) noexcept;

}  // namespace pz::abi::detail
