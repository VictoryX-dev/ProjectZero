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

#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
extern "C" void __asan_handle_no_return(void);
#endif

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

// ---- Guest-callback anchor (X4; see static_tls.hpp) ------------------------------------------------------------
struct alignas(16) CallbackAnchor {
    CONTEXT context;
    volatile LONG taken;
};

thread_local CallbackAnchor* t_callback_anchor = nullptr;
thread_local bool t_callback_armed = false;
thread_local bool t_callback_ended = false;
thread_local std::uint64_t t_callback_end_code = 0u;
thread_local ExitOwnerCallbackRunner t_exit_owner_runner = nullptr;  // X8 follow-up (see static_tls.hpp)

// Pure POD function (C2712-safe). After RtlCaptureContext returns a second time (restored by
// end_anchored_guest_callback), only thread-local state is read.
__declspec(noinline) bool run_callback_anchor_pod(void (*fn)(void*) noexcept, void* arg, CallbackAnchor* anchor) noexcept {
    anchor->taken = 0;
    t_callback_anchor = anchor;
    RtlCaptureContext(&t_callback_anchor->context);
    CallbackAnchor* const resumed = t_callback_anchor;
    if (resumed != nullptr && resumed->taken != 0) {
        t_callback_anchor = nullptr;
        return true;
    }
    fn(arg);
    t_callback_anchor = nullptr;
    return false;
}

struct TlsCallbackCall {
    void* callback_fn;
    void* dll_handle;
    std::uint32_t reason;
    TlsCallbackInvokeResult result;
};

void tls_callback_call(void* p) noexcept {
    auto* const c = static_cast<TlsCallbackCall*>(p);
    c->result = invoke_tls_callback_seh_raw(c->callback_fn, c->dll_handle, c->reason);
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

// Per-thread TLS block size of a loaded donor DLL, read from the donor's own IMAGE_TLS_DIRECTORY64
// exactly as the Windows loader sizes the block: (EndAddressOfRawData - StartAddressOfRawData) +
// SizeOfZeroFill. Reads only the donor's mapped PE headers (documented structures, no TEB access).
// Returns 0 when the headers or the directory are malformed.
[[nodiscard]] std::uint64_t donor_tls_block_bytes(HMODULE mod) noexcept {
    const auto* const base = reinterpret_cast<const unsigned char*>(mod);
    if (base == nullptr) {
        return 0;
    }
    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, base, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
        return 0;
    }
    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, base + dos.e_lfanew, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_TLS) {
        return 0;
    }
    const IMAGE_DATA_DIRECTORY dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    const std::uint64_t image_size = nt.OptionalHeader.SizeOfImage;
    if (dir.VirtualAddress == 0u || dir.Size < sizeof(IMAGE_TLS_DIRECTORY64) ||
        static_cast<std::uint64_t>(dir.VirtualAddress) + sizeof(IMAGE_TLS_DIRECTORY64) > image_size) {
        return 0;
    }
    IMAGE_TLS_DIRECTORY64 tls{};
    std::memcpy(&tls, base + dir.VirtualAddress, sizeof(tls));
    if (tls.EndAddressOfRawData < tls.StartAddressOfRawData) {
        return 0;
    }
    const std::uint64_t raw = tls.EndAddressOfRawData - tls.StartAddressOfRawData;
    if (raw > image_size) {
        return 0;
    }
    return raw + static_cast<std::uint64_t>(tls.SizeOfZeroFill);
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

        // ADR-060 item 2: the host zeroes the donor block beyond each guest module's own block, so
        // it must know the block's exact size. It must hold the 64 KiB storage array in full.
        const std::uint64_t block_bytes = donor_tls_block_bytes(mod);
        if (block_bytes < static_cast<std::uint64_t>(storage_off) + kStaticTlsMaxTemplateBytes ||
            block_bytes < kStaticTlsMaxTemplateBytes ||
            block_bytes > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "host static-TLS donor TLS directory does not describe a >= 64 KiB per-thread block"));
        }

        slots_[i].hmodule = static_cast<void*>(mod);
        slots_[i].get_index = fn_idx;
        slots_[i].get_block = fn_blk;
        slots_[i].block_bytes = block_bytes;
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

std::uint64_t StaticTlsSlotBank::slot_block_bytes(std::uint32_t slot_index) const noexcept {
    if (slot_index >= kStaticTlsDonorSlotCount) {
        return 0;
    }
    // Immutable once initialized (written before the slot can be leased, under mutex_).
    return slots_[slot_index].block_bytes;
}

std::optional<std::uint32_t> StaticTlsSlotBank::slot_index_for_os_tls_index(
    std::uint32_t os_tls_index) const noexcept {
    std::scoped_lock lock(mutex_);
    for (std::uint32_t i = 0; i < kStaticTlsDonorSlotCount; ++i) {
        if (slots_[i].hmodule != nullptr && slots_[i].os_tls_index == os_tls_index) {
            return i;
        }
    }
    return std::nullopt;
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
    TlsCallbackCall call{callback_fn, dll_handle, reason, {}};
    if (run_anchored_guest_callback(&tls_callback_call, &call)) {
        TlsCallbackInvokeResult ended{};
        ended.ended = true;
        return ended;
    }
    return call.result;
}

void arm_guest_callback_anchor(bool armed) noexcept {
    t_callback_armed = armed;
    if (armed) {
        t_callback_ended = false;
        t_callback_end_code = 0u;
    }
}

bool guest_callback_anchor_active() noexcept {
    return t_callback_anchor != nullptr;
}

std::uintptr_t guest_callback_anchor_stack_pointer() noexcept {
    return t_callback_anchor != nullptr ? static_cast<std::uintptr_t>(t_callback_anchor->context.Rsp) : 0u;
}

void end_anchored_guest_callback(std::uint64_t exit_code) noexcept {
    CallbackAnchor* const anchor = t_callback_anchor;
    if (anchor == nullptr) {
        std::abort();  // precondition violated: no anchored callback runs on this thread
    }
    t_callback_ended = true;
    t_callback_end_code = exit_code;
    anchor->taken = 1;
#if defined(__SANITIZE_ADDRESS__)
    // As for the ADR-055 anchor: the abandoned frames' redzones are unpoisoned before the jump.
    __asan_handle_no_return();
#endif
    RtlRestoreContext(&anchor->context, nullptr);
    std::abort();  // unreachable
}

bool guest_callback_ended() noexcept {
    return t_callback_ended;
}

std::uint64_t guest_callback_end_code() noexcept {
    return t_callback_end_code;
}

void set_exit_owner_callback_runner(ExitOwnerCallbackRunner runner) noexcept {
    t_exit_owner_runner = runner;
}

bool run_anchored_guest_callback(void (*fn)(void*) noexcept, void* arg) noexcept {
    if (!t_callback_armed && t_exit_owner_runner != nullptr) {
        return t_exit_owner_runner(fn, arg);  // the exit owner's callback phase (the runner's anchor applies)
    }
    if (!t_callback_armed || t_callback_anchor != nullptr) {
        fn(arg);  // not armed, or nested inside an anchored callback (whose anchor applies)
        return false;
    }
    if (t_callback_ended) {
        return true;  // the armed phase was cut short: no further guest callback runs in it
    }
    CallbackAnchor anchor{};
    return run_callback_anchor_pod(fn, arg, &anchor);
}

}  // namespace pz::exec
