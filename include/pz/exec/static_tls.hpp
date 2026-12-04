// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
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
};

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
