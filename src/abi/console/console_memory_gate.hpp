// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The gate between the core's guest-memory observation (abi_provider.hpp GuestMemoryObserver and the
// GuestProcessServices memory services) and the coherency of title textures (console_coherency.hpp).
//   - As the process's GuestMemoryObserver it passes host-API accesses (prepare_cpu_access), frees and unmaps
//     (memory_released) and new physical-page views (memory_mapped) to the component attach() set, and nothing
//     while none is set. attach(nullptr) returns once no notification uses the component any more, so the
//     component may then be destroyed while guest threads still run.
//   - resolver() is a BackingResolver over the services: the backing and views of a guest page
//     (guest_memory_backing / guest_memory_views), host views of physical pages (map_guest_host_view, cached
//     per section and 64 KiB page, reference-counted, unmapped when the last user releases it and at the latest
//     when the gate goes), and the claims that keep the title's own protection visible to it
//     (claim_guest_memory / unclaim_guest_memory).
// One gate per guest process (console_runtime.cpp: made in attach(), the observer unregistered and the gate
// destroyed in on_guest_process_exit() after the graphics objects that use it). Locking: the cache lock (G in
// console_coherency.cpp's LOCK ORDER) guards the cache and the unmapping only; mapping is done without it.

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "console_coherency.hpp"
#include "pz/abi/abi_provider.hpp"

namespace pz::abi::console_gpu {

struct MemoryGateStats {
    std::uint64_t accesses_prepared{0};   // prepare_cpu_access notifications passed to the component
    std::uint64_t releases{0};            // memory_released notifications passed on
    std::uint64_t maps{0};                // memory_mapped notifications passed on
    std::uint64_t host_views_mapped{0};   // 64 KiB host views mapped (map_guest_host_view)
    std::uint64_t host_views_unmapped{0};
    std::uint64_t host_views_live{0};     // mapped and not unmapped yet
};

class ConsoleMemoryGate final : public GuestMemoryObserver {
public:
    explicit ConsoleMemoryGate(GuestProcessServices* process) noexcept;
    ~ConsoleMemoryGate() override;  // unmaps the host views still mapped
    ConsoleMemoryGate(const ConsoleMemoryGate&) = delete;
    ConsoleMemoryGate& operator=(const ConsoleMemoryGate&) = delete;

    // The component the notifications go to; nullptr: none (returns once no notification is inside the old one).
    void attach(ConsoleCoherency* target) noexcept;
    [[nodiscard]] BackingResolver resolver();
    [[nodiscard]] MemoryGateStats stats() const noexcept;

    bool prepare_cpu_access(std::uintptr_t address, std::uint64_t size, GuestMemoryAccess access) noexcept override;
    void memory_released(std::uintptr_t address, std::uint64_t size) noexcept override;
    void memory_mapped(std::uintptr_t address, std::uint64_t size) noexcept override;
    // Nothing to do: the runtime keeps the title's protection of claimed pages and gives it back on unclaim.
    void claimed_protection_changed(std::uintptr_t, std::uint64_t, std::uint32_t) noexcept override {}

private:
    ConsoleCoherency* enter() noexcept;
    void leave() noexcept;
    bool backing_of(std::uintptr_t page, BackingPage& out);
    void views_of(const BackingPage& page, std::vector<std::uintptr_t>& views);
    std::uint8_t* host_view(const BackingPage& page);
    void release_host_view(const BackingPage& page, std::uint8_t* view) noexcept;
    bool claim(std::uintptr_t address, std::uint64_t size) noexcept;
    bool unclaim(std::uintptr_t address, std::uint64_t size) noexcept;

    struct HostView {
        std::uint8_t* base{nullptr};  // byte 0 of the 64 KiB page
        std::uint64_t refs{0};
    };
    GuestProcessServices* process_;
    std::atomic<ConsoleCoherency*> target_{nullptr};
    std::atomic<std::uint32_t> in_flight_{0};
    std::atomic<bool> claims_unsupported_{false};
    mutable std::mutex mu_;  // G: views_ and the counts
    std::map<std::pair<std::uint64_t, std::uint64_t>, HostView> views_;  // (section backing, 64 KiB index)
    MemoryGateStats stats_{};
    std::atomic<std::uint64_t> prepared_{0};
    std::atomic<std::uint64_t> released_{0};
    std::atomic<std::uint64_t> mapped_{0};
};

}  // namespace pz::abi::console_gpu
