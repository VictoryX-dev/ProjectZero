// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-064: the guest's console physical pages (private_win32.cpp), reached by xmem.dll
// (src/abi/console/console_memory.cpp) through the guest's import registry: the private runtime registers
// the routines below under kModule, a registry-only name (no DLL has it), and console_memory.cpp resolves
// them there, as it resolves the guest's kernel32 memory calls. Header-only: no link dependency.
//
// The routines run on a guest thread and act for the current guest (current_runtime()); every one sets the
// guest's last error when it fails. The page numbers and address ranges are the title's; the arrays are the
// caller's own host copies (never title memory).
//
// - Reserve: a reservation of 64 KiB pages that takes physical pages later, exactly at `at` (64 KiB
//   aligned; `size` is rounded up to 64 KiB), charged against the guest's virtual-memory limit like any
//   reservation, released by the guest's VirtualFree(at, 0, MEM_RELEASE) or at guest exit. `protect` is
//   the protection its mapped pages get: PAGE_READWRITE or PAGE_READONLY. Returns `at` or nullptr
//   (ERROR_INVALID_ADDRESS: the range is not free).
// - Allocate: `n` physical pages (64 KiB each, zero-filled), all or none; their numbers into `numbers`.
//   Charged against the guest's virtual-memory limit until freed.
// - Free: the pages `numbers` (all known, none twice; else nothing is freed). A page still mapped stays
//   readable where it is mapped until that address is unmapped or released.
// - Map: the pages `numbers` (nullptr: none, i.e. unmap) at `n` consecutive 64 KiB pages from `at`, inside
//   one reservation of Reserve, in place of what is mapped there. A page mapped at two addresses is one
//   memory: a write through either is read through the other.
// - MapScatter: page `numbers[i]` (0 or `numbers` nullptr: none) at `at[i]`, each inside a reservation of
//   Reserve. Every address and page is checked before anything changes.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace pz::abi::guest_physical_memory {

inline constexpr std::string_view kModule = "pz-guest-physical-memory";

inline constexpr std::string_view kReserve = "Reserve";
inline constexpr std::string_view kAllocate = "Allocate";
inline constexpr std::string_view kFree = "Free";
inline constexpr std::string_view kMap = "Map";
inline constexpr std::string_view kMapScatter = "MapScatter";

inline constexpr std::size_t kPageSize = 0x10000u;

using ReserveFn = void* (*)(void* at, std::size_t size, std::uint32_t protect) noexcept;
using AllocateFn = bool (*)(std::size_t n, std::uint64_t* numbers) noexcept;
using FreeFn = bool (*)(std::size_t n, const std::uint64_t* numbers) noexcept;
using MapFn = bool (*)(std::uintptr_t at, std::size_t n, const std::uint64_t* numbers) noexcept;
using MapScatterFn = bool (*)(const std::uintptr_t* at, std::size_t n, const std::uint64_t* numbers) noexcept;

}  // namespace pz::abi::guest_physical_memory
