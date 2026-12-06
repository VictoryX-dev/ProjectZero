// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>

#include "pz/core/error.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::exec {

inline constexpr std::uint32_t kStaticTlsDonorSlotCount = 8u;
inline constexpr std::uint64_t kStaticTlsMaxTemplateBytes = 65536ULL;
inline constexpr std::uint32_t kStaticTlsMaxAlignmentBytes = 64u;
inline constexpr std::size_t kStaticTlsMaxCallbacks = 64u;

struct StaticTlsSlotLease {
    std::uint32_t slot_index{0};
    std::uint32_t os_tls_index{0};
    std::uint64_t generation{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept { return generation != 0; }
};

struct TlsCallbackInvokeResult {
    bool faulted{false};
    std::uint32_t seh_exception_code{0};
    // The callback ended the thread under a guest-callback anchor (see below), or an earlier anchored
    // callback of the armed phase did and this one was not run.
    bool ended{false};
};

// ---- Guest-callback anchor (X4) ---------------------------------------------------------------------------------
// Guest callbacks the host runs on a guest thread outside its ADR-055 exit anchor's guest frames - the FLS
// callbacks, static-TLS DLL_THREAD_DETACH callbacks and DllMain(DLL_THREAD_DETACH) calls of a thread that ends on
// its own while another thread owns the guest's exit, and the static-TLS / DllMain attach calls of a starting
// thread - can end the thread from inside: a cancellation point once the guest's exit was signalled, ExitThread,
// an exit path. While the calling thread has anchoring armed, each such callback runs under an anchor of its own
// (RtlCaptureContext in a POD frame just below the guest frames); ending the thread restores that anchor
// (RtlRestoreContext without an exception record: no guest handler or destructor runs, as when Windows kills the
// thread) and the host code that invoked the callback sees it ended, runs its own clean-up (locks, leases,
// containers), and runs no further guest callback until anchoring is armed again. The thread itself then ends.
// Thread-local state only; nothing here allocates or locks.

// Arms (true) or disarms (false) anchoring on the calling thread. Arming clears the "ended" state.
void arm_guest_callback_anchor(bool armed) noexcept;
// True while a guest callback runs under an anchor on the calling thread.
[[nodiscard]] bool guest_callback_anchor_active() noexcept;
// X9: the stack pointer the running anchored callback's anchor captured (every frame at or above it belongs to the
// host code that invoked the callback); 0 when no anchored callback runs on the calling thread.
[[nodiscard]] std::uintptr_t guest_callback_anchor_stack_pointer() noexcept;
// Ends the running anchored callback (restores its anchor). Precondition: guest_callback_anchor_active().
[[noreturn]] void end_anchored_guest_callback(std::uint64_t exit_code) noexcept;
// True once an anchored callback was ended since anchoring was last armed; the code it ended with.
[[nodiscard]] bool guest_callback_ended() noexcept;
[[nodiscard]] std::uint64_t guest_callback_end_code() noexcept;
// Runs fn(arg): under an anchor when anchoring is armed (and no anchored callback is running: a nested call
// belongs to the outer one); plainly otherwise. Returns true when the call was ended - or, armed, not run at all
// because an earlier one was. `fn` must not let an exception escape (guard it).
bool run_anchored_guest_callback(void (*fn)(void*) noexcept, void* arg) noexcept;

// ---- Exit-owner callback phase (X8 follow-up) --------------------------------------------------------------------
// The thread that ends the guest process runs, after its FLS callbacks, the loader's static-TLS callbacks
// (DLL_PROCESS_DETACH of the EXE, DLL_THREAD_DETACH of the other static-TLS modules it attached). Natively every
// other thread is dead then; a lock one of them held can never be granted. The embedder installs a runner for
// those callbacks on the exiting thread (not armed: the X4 anchor is for threads that do not own the exit, and
// arming it would cancel the owner at its first cancellation point). While a runner is installed and anchoring is
// not armed, run_anchored_guest_callback calls runner(fn, arg) instead of fn(arg); the runner runs fn under the
// embedder's own anchor in a POD frame of its own and returns true when the call was abandoned - or not run because
// the guest already ended - so the invoking host code runs its own clean-up (leases, containers) and stops, exactly
// as for an ended anchored callback. nullptr removes it. Thread-local state only.
using ExitOwnerCallbackRunner = bool (*)(void (*fn)(void*) noexcept, void* arg) noexcept;
void set_exit_owner_callback_runner(ExitOwnerCallbackRunner runner) noexcept;

// OS-sanctioned host static-TLS donor bank (ADR-032).
// Loads and process-pins pz_tls_donor_0.dll .. pz_tls_donor_7.dll via LoadLibraryExW.
// ZERO undocumented TEB/GS intrinsics (__readgsqword / NtCurrentTeb) and ZERO .text patching!
class StaticTlsSlotBank {
public:
    static StaticTlsSlotBank& instance() noexcept;

    // Optional search directory override before first initialization (useful if tests place
    // donor DLLs outside the executable directory).
    void set_donor_search_directory(const std::filesystem::path& dir) noexcept;

    [[nodiscard]] core::Status ensure_initialized() noexcept;

    [[nodiscard]] core::Result<StaticTlsSlotLease> acquire_slot() noexcept;
    void release_slot(const StaticTlsSlotLease& lease) noexcept;

    // Returns the calling OS thread's 64-byte-aligned base pointer (offset 0 of the donor's
    // .tls block) for the given donor slot index [0, kStaticTlsDonorSlotCount).
    [[nodiscard]] void* current_thread_block(std::uint32_t slot_index) const noexcept;

    // Size in bytes of every thread's donor block for the given slot, as the Windows loader
    // allocates it from the donor's own TLS directory (>= kStaticTlsMaxTemplateBytes once
    // initialized; 0 for an unloaded or out-of-range slot). When a guest module's block is
    // initialized on a thread, every byte of [module total, slot_block_bytes) is zeroed (ADR-060).
    [[nodiscard]] std::uint64_t slot_block_bytes(std::uint32_t slot_index) const noexcept;

    // Slot whose donor owns the given OS TLS index (as written to a guest's *AddressOfIndex and
    // reported by LoadedModuleInfo::assigned_tls_index), or nullopt.
    [[nodiscard]] std::optional<std::uint32_t> slot_index_for_os_tls_index(
        std::uint32_t os_tls_index) const noexcept;

    [[nodiscard]] std::uint32_t leased_slot_count() const noexcept;
    [[nodiscard]] std::uint32_t loaded_donor_count() const noexcept;
    [[nodiscard]] memory::LockContentionSnapshot contention_stats() const noexcept;

    // Invokes a guest PIMAGE_TLS_CALLBACK(dll_handle, reason, nullptr) under an SEH guard.
    [[nodiscard]] static TlsCallbackInvokeResult invoke_callback_seh_guarded(
        void* callback_fn,
        void* dll_handle,
        std::uint32_t reason) noexcept;

private:
    StaticTlsSlotBank() noexcept = default;
    ~StaticTlsSlotBank() noexcept = default;

    StaticTlsSlotBank(const StaticTlsSlotBank&) = delete;
    StaticTlsSlotBank& operator=(const StaticTlsSlotBank&) = delete;

    using FnGetTlsIndex = std::uint32_t (*)();
    using FnGetThreadBlock = void* (*)();

    struct SlotEntry {
        void* hmodule{nullptr};  // Process-lifetime pinned HMODULE (never FreeLibrary'd)
        FnGetTlsIndex get_index{nullptr};
        FnGetThreadBlock get_block{nullptr};
        std::uint32_t os_tls_index{0};
        std::uint64_t generation{0};
        std::uint64_t block_bytes{0};  // Per-thread donor block size (immutable once loaded)
        bool leased{false};
    };

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    // Lock Level 1.60 (ADR-032): acquired under ModuleLoader (1.50) or standalone.
    mutable memory::ContentionMutex mutex_{};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    std::filesystem::path custom_search_dir_{};
    bool initialized_{false};
    std::uint32_t loaded_donors_{0};
    std::array<SlotEntry, kStaticTlsDonorSlotCount> slots_{};
};

}  // namespace pz::exec
