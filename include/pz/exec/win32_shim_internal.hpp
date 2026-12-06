// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Narrow internal interface of Win32ShimContext for Subsystem 12 ABI providers (ADR-054,
// spec section 2.1). Win32ShimContext stays the single owner of the budgeted guest heap,
// sandboxed file handles, events and guest TLS; providers reach that state only through these
// functions instead of duplicating it. Not part of the M9/M10 embedder API.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "pz/core/error.hpp"

namespace pz::exec {

class Win32ShimContext;

namespace shim_internal {

// --- Active context ------------------------------------------------------------------------
// Explicit (non-RAII) per-thread binding used by guest threads, whose exit path cannot rely on
// host destructors (ADR-055). Passing nullptr clears the binding.
void set_thread_active_context(Win32ShimContext* ctx) noexcept;
[[nodiscard]] Win32ShimContext* active_context() noexcept;

// --- Budgeted guest heap (Lock Level 1.80) ---------------------------------------------------
// Blocks are 64-byte aligned; blocks above 256 KiB are 64 KiB aligned.
[[nodiscard]] void* heap_alloc(Win32ShimContext& ctx, std::size_t size, bool zero) noexcept;
// Returns false (and leaves the block untouched) when `p` is not a live guest heap block.
[[nodiscard]] bool heap_free(Win32ShimContext& ctx, void* p) noexcept;
// Requested size of a live guest heap block, or nullopt when `p` is not owned by the guest heap.
[[nodiscard]] std::optional<std::size_t> heap_block_size(Win32ShimContext& ctx, const void* p) noexcept;
// Reallocates an owned block (nullptr on failure, original block untouched).
[[nodiscard]] void* heap_realloc(Win32ShimContext& ctx, void* p, std::size_t new_size) noexcept;
inline constexpr std::size_t kHeapBlockAlignment = 64u;

// --- Sandboxed asset files ------------------------------------------------------------------
// Opens `relative_utf8_path` (relative to the asset SandboxedFileSystem root) read-only and
// returns a shim file handle usable with the shim's ReadFile/SetFilePointerEx/GetFileSizeEx/
// CloseHandle thunks.
[[nodiscard]] core::Result<void*> open_asset_handle(
    Win32ShimContext& ctx, std::string_view relative_utf8_path) noexcept;
// True if `h` is a live shim asset/save file handle.
[[nodiscard]] bool is_file_handle(Win32ShimContext& ctx, const void* h) noexcept;
// Real host event HANDLE for a shim event created in host-event mode, or nullptr.
[[nodiscard]] void* host_event_for(Win32ShimContext& ctx, const void* h) noexcept;
// Number of live shim handles (events and files).
[[nodiscard]] std::size_t open_handle_count(Win32ShimContext& ctx) noexcept;

// --- Guest last error -------------------------------------------------------------------------
// Sets the guest-visible last error of the calling thread (mirrored to the host thread's last
// error when the active context enables mirror_last_error_to_host).
void set_guest_last_error(std::uint32_t code) noexcept;

}  // namespace shim_internal

}  // namespace pz::exec
