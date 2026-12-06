// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The guest memory observer (pz/abi/abi_provider.hpp GuestMemoryObserver) and the guest-memory services a
// provider reaches through GuestProcessServices, implemented with the guest's memory in private_win32.cpp.
// GuestProcess forwards its services here. Generic: nothing here knows what an observer keeps.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/core/error.hpp"

namespace pz::abi::detail {

// ---- Registration (GuestProcessServices::set_guest_memory_observer) ---------------------------------------
[[nodiscard]] core::Status set_guest_memory_observer(GuestMemoryObserver* observer) noexcept;

// ---- Notifications the runtime makes on the title's behalf (no-ops without an observer: one atomic load) ----
// prepare_cpu_access over [p, p + n) before a host call reads or writes it for the title. Returns the
// observer's answer (true without an observer or for n == 0). Call with no runtime lock held.
bool prepare_guest_access(const void* p, std::size_t n, GuestMemoryAccess access) noexcept;

// ---- Claimed pages (GuestProcessServices::claim_guest_memory / unclaim_guest_memory) ----------------------------
[[nodiscard]] core::Status claim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept;
[[nodiscard]] core::Status unclaim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept;

// ---- Backing (GuestProcessServices::guest_memory_backing / guest_memory_views) ---------------------------------
[[nodiscard]] core::Status guest_memory_backing(std::uintptr_t address, std::uint64_t size,
                                                std::vector<GuestBackingPage>& pages) noexcept;
[[nodiscard]] core::Status guest_memory_views(const GuestBackingPage& page, std::vector<std::uintptr_t>& addresses) noexcept;

// ---- Host-only views of physical pages (GuestProcessServices::map_guest_host_view / unmap_guest_host_view) ------
[[nodiscard]] core::Result<std::uint8_t*> map_guest_host_view(const GuestBackingPage& page, std::uint64_t size) noexcept;
[[nodiscard]] core::Status unmap_guest_host_view(std::uint8_t* view) noexcept;

// ---- Written pages (GuestProcessServices::harvest_guest_written_pages) ------------------------------------------
[[nodiscard]] core::Status harvest_guest_written_pages(std::uintptr_t address, std::uint64_t size,
                                                       std::vector<std::uintptr_t>& written) noexcept;

}  // namespace pz::abi::detail
