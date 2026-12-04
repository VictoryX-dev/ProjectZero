// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/exec/static_tls.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace pz::exec {

namespace {

using FnGuestTlsCallback = void(WINAPI*)(PVOID dll_handle, DWORD reason, PVOID reserved);

// Pure SEH wrapper with ZERO C++ unwindable objects on its stack frame.
TlsCallbackInvokeResult invoke_tls_callback_seh_raw(
    void* callback_fn,
    void* dll_handle,
    std::uint32_t reason) noexcept {
    TlsCallbackInvokeResult result{};
    if (callback_fn == nullptr) {
        return result;
    }
    FnGuestTlsCallback fn = nullptr;
    std::memcpy(&fn, &callback_fn, sizeof(fn));

    __try {
        fn(dll_handle, static_cast<DWORD>(reason), nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result.faulted = true;
        result.seh_exception_code = static_cast<std::uint32_t>(GetExceptionCode());
    }
    return result;
}

[[nodiscard]] std::filesystem::path current_executable_directory() noexcept {
    try {
        std::wstring buf(512, L'\0');
        for (;;) {
            const DWORD copied = GetModuleFileNameW(
                nullptr, buf.data(), static_cast<DWORD>(buf.size()));
            if (copied == 0) {
                return {};
            }
            if (copied < buf.size() - 1) {
                buf.resize(copied);
                return std::filesystem::path(buf).parent_path();
            }
            if (buf.size() >= 32768) {
                return {};
            }
            buf.resize(buf.size() * 2);
        }
    } catch (...) {
        return {};
    }
}

template <typename FnPtr>
[[nodiscard]] bool resolve_donor_export(HMODULE mod, const char* name, FnPtr& out) noexcept {
    const FARPROC proc = GetProcAddress(mod, name);
    if (proc == nullptr) {
        return false;
    }
    std::memcpy(&out, &proc, sizeof(out));
    return out != nullptr;
}

}  // namespace

StaticTlsSlotBank& StaticTlsSlotBank::instance() noexcept {
    static StaticTlsSlotBank bank{};
    return bank;
}

void StaticTlsSlotBank::set_donor_search_directory(const std::filesystem::path& dir) noexcept {
    std::scoped_lock lock(mutex_);
    try {
        custom_search_dir_ = dir;
    } catch (...) {
    }
}

core::Status StaticTlsSlotBank::ensure_initialized() noexcept {
    std::scoped_lock lock(mutex_);
    if (initialized_ && loaded_donors_ == kStaticTlsDonorSlotCount) {
        return core::Status{};
    }

    std::vector<std::filesystem::path> search_dirs{};
    try {
        if (!custom_search_dir_.empty()) {
            search_dirs.push_back(custom_search_dir_);
        }
#if defined(PZ_TLS_DONOR_DIR)
        {
            const std::filesystem::path build_donor_dir{PZ_TLS_DONOR_DIR};
            if (!build_donor_dir.empty()) {
                search_dirs.push_back(build_donor_dir);
                search_dirs.push_back(build_donor_dir / "tls_donors");
            }
        }
#endif
        const auto exe_dir = current_executable_directory();
        if (!exe_dir.empty()) {
            search_dirs.push_back(exe_dir);
            search_dirs.push_back(exe_dir / "tls_donors");
            if (exe_dir.has_parent_path()) {
                search_dirs.push_back(exe_dir.parent_path());
                search_dirs.push_back(exe_dir.parent_path() / "tls_donors");
            }
        }
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to build TLS donor search path list"));
    }

    DWORD last_err = ERROR_MOD_NOT_FOUND;
    for (std::uint32_t i = 0; i < kStaticTlsDonorSlotCount; ++i) {
        if (slots_[i].hmodule != nullptr) {
            continue;
        }

        const std::wstring dll_name = L"pz_tls_donor_" + std::to_wstring(i) + L".dll";
        HMODULE mod = nullptr;

        for (const auto& dir : search_dirs) {
            std::filesystem::path candidate{};
            try {
                candidate = dir / dll_name;
            } catch (...) {
                continue;
            }
            std::error_code ec;
            if (!std::filesystem::exists(candidate, ec)) {
                continue;
            }
            mod = LoadLibraryExW(candidate.c_str(), nullptr, 0);
            if (mod != nullptr) {
                break;
            }
            last_err = GetLastError();
        }

        if (mod == nullptr) {
            mod = LoadLibraryExW(dll_name.c_str(), nullptr, 0);
            if (mod == nullptr) {
                last_err = GetLastError();
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "failed to load host static-TLS donor DLL (pz_tls_donor_N.dll)",
                    static_cast<std::uint32_t>(last_err)));
            }
        }

        // Pin HMODULE for the process lifetime so FreeLibrary can never race active threads.
        HMODULE pinned_ref = nullptr;
        (void)GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(mod),
            &pinned_ref);

        FnGetTlsIndex fn_idx = nullptr;
        FnGetThreadBlock fn_blk = nullptr;
        using FnGetStorageOffset = std::uint32_t (*)();
        FnGetStorageOffset fn_off = nullptr;
        if (!resolve_donor_export(mod, "pz_donor_get_tls_index", fn_idx) ||
            !resolve_donor_export(mod, "pz_donor_get_thread_block", fn_blk) ||
            !resolve_donor_export(mod, "pz_donor_get_storage_offset", fn_off)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "host static-TLS donor DLL missing required exports"));
        }

        // Runtime mathematical proof: verify donor's thread block starts at offset 0 of .tls
        // (64-byte aligned, and block + storage_offset matches the 16-byte PZTLSDONOR sentinel).
        void* const probe_block = fn_blk();
        if (probe_block == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "host static-TLS donor returned null thread block"));
        }
        const std::uint32_t storage_off = fn_off();
        const auto* probe_bytes = static_cast<const unsigned char*>(probe_block);
        const auto probe_addr = reinterpret_cast<std::uintptr_t>(probe_block);
        static constexpr unsigned char kExpectedSentinel[16] = {
            0xC3u, 0x3Cu, 0x50u, 0x5Au, 0x54u, 0x4Cu, 0x53u, 0x44u,
            0x4Fu, 0x4Eu, 0x4Fu, 0x52u, 0x01u, 0x02u, 0x03u, 0x04u,
        };
        if ((probe_addr & 63u) != 0u ||
            (storage_off & 63u) != 0u ||
            storage_off > 4096u ||
            std::memcmp(probe_bytes + storage_off, kExpectedSentinel, sizeof(kExpectedSentinel)) != 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "host static-TLS donor .tls offset-0 alignment/sentinel verification failed"));
        }

        slots_[i].hmodule = static_cast<void*>(mod);
        slots_[i].get_index = fn_idx;
        slots_[i].get_block = fn_blk;
        slots_[i].os_tls_index = fn_idx();
        slots_[i].generation = 1ULL;
        slots_[i].leased = false;
        ++loaded_donors_;
    }

    initialized_ = (loaded_donors_ == kStaticTlsDonorSlotCount);
    return core::Status{};
}

core::Result<StaticTlsSlotLease> StaticTlsSlotBank::acquire_slot() noexcept {
    if (const auto init_st = ensure_initialized(); !init_st.has_value()) {
        return std::unexpected(init_st.error());
    }

    std::scoped_lock lock(mutex_);
    for (std::uint32_t i = 0; i < kStaticTlsDonorSlotCount; ++i) {
        if (!slots_[i].leased && slots_[i].hmodule != nullptr) {
            slots_[i].leased = true;
            ++slots_[i].generation;
            if (slots_[i].generation == 0) {
                slots_[i].generation = 1ULL;
            }
            return StaticTlsSlotLease{
                .slot_index = i,
                .os_tls_index = slots_[i].os_tls_index,
                .generation = slots_[i].generation,
            };
        }
    }

    return std::unexpected(core::Error::make(
        core::ErrorCategory::OutOfMemory,
        "all 8 static-TLS donor slots are currently leased"));
}

void StaticTlsSlotBank::release_slot(const StaticTlsSlotLease& lease) noexcept {
    if (!lease.is_valid() || lease.slot_index >= kStaticTlsDonorSlotCount) {
        return;
    }
    std::scoped_lock lock(mutex_);
    SlotEntry& s = slots_[lease.slot_index];
    if (s.leased && s.generation == lease.generation) {
        s.leased = false;
        ++s.generation;
        if (s.generation == 0) {
            s.generation = 1ULL;
        }
    }
}

void* StaticTlsSlotBank::current_thread_block(std::uint32_t slot_index) const noexcept {
    if (slot_index >= kStaticTlsDonorSlotCount) {
        return nullptr;
    }
    // get_block is immutable once initialized (donor HMODULEs are process-lifetime pinned).
    const FnGetThreadBlock fn = slots_[slot_index].get_block;
    return (fn != nullptr) ? fn() : nullptr;
}

std::uint32_t StaticTlsSlotBank::leased_slot_count() const noexcept {
    std::scoped_lock lock(mutex_);
    std::uint32_t count = 0;
    for (const auto& s : slots_) {
        if (s.leased) {
            ++count;
        }
    }
    return count;
}

std::uint32_t StaticTlsSlotBank::loaded_donor_count() const noexcept {
    std::scoped_lock lock(mutex_);
    return loaded_donors_;
}

memory::LockContentionSnapshot StaticTlsSlotBank::contention_stats() const noexcept {
    return mutex_.snapshot();
}

TlsCallbackInvokeResult StaticTlsSlotBank::invoke_callback_seh_guarded(
    void* callback_fn,
    void* dll_handle,
    std::uint32_t reason) noexcept {
    return invoke_tls_callback_seh_raw(callback_fn, dll_handle, reason);
}

}  // namespace pz::exec
