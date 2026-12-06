// SPDX-License-Identifier: GPL-3.0-or-later
// The gate between the core's guest-memory observation and the coherency of title textures
// (console_memory_gate.hpp).

#include "console_memory_gate.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace pz::abi::console_gpu {

namespace {

constexpr std::uint64_t kHostViewPage = 64u * 1024u;  // a console physical page: the unit views are mapped in

}  // namespace

ConsoleMemoryGate::ConsoleMemoryGate(GuestProcessServices* process) noexcept : process_(process) {}

ConsoleMemoryGate::~ConsoleMemoryGate() {
    attach(nullptr);
    std::lock_guard lk{mu_};
    for (auto& [key, v] : views_) {
        if (process_ != nullptr) {
            (void)process_->unmap_guest_host_view(v.base);
        }
        ++stats_.host_views_unmapped;
    }
    views_.clear();
}

// A notification pins the component (in_flight_) before it reads it; attach(nullptr) clears it before it waits
// for the pins to go (both sequentially consistent: either the notification sees null, or attach sees the pin).
ConsoleCoherency* ConsoleMemoryGate::enter() noexcept {
    in_flight_.fetch_add(1, std::memory_order_seq_cst);
    ConsoleCoherency* const t = target_.load(std::memory_order_seq_cst);
    if (t == nullptr) {
        leave();
    }
    return t;
}

void ConsoleMemoryGate::leave() noexcept {
    in_flight_.fetch_sub(1, std::memory_order_seq_cst);
}

void ConsoleMemoryGate::attach(ConsoleCoherency* target) noexcept {
    target_.store(target, std::memory_order_seq_cst);
    if (target == nullptr) {
        while (in_flight_.load(std::memory_order_seq_cst) != 0u) {
            Sleep(0);
        }
    }
}

bool ConsoleMemoryGate::prepare_cpu_access(std::uintptr_t address, std::uint64_t size, GuestMemoryAccess access) noexcept {
    ConsoleCoherency* const t = enter();
    if (t == nullptr) {
        return true;
    }
    prepared_.fetch_add(1, std::memory_order_relaxed);
    const bool ok =
        t->prepare_cpu_access(address, size, access == GuestMemoryAccess::Write ? CpuAccess::Write : CpuAccess::Read);
    leave();
    return ok;
}

void ConsoleMemoryGate::memory_released(std::uintptr_t address, std::uint64_t size) noexcept {
    ConsoleCoherency* const t = enter();
    if (t == nullptr) {
        return;
    }
    released_.fetch_add(1, std::memory_order_relaxed);
    try {
        t->memory_released(address, size);
    } catch (...) {
    }
    leave();
}

void ConsoleMemoryGate::memory_mapped(std::uintptr_t address, std::uint64_t size) noexcept {
    ConsoleCoherency* const t = enter();
    if (t == nullptr) {
        return;
    }
    mapped_.fetch_add(1, std::memory_order_relaxed);
    try {
        t->memory_mapped(address, size);
    } catch (...) {
    }
    leave();
}

BackingResolver ConsoleMemoryGate::resolver() {
    BackingResolver r;
    r.backing_of = [this](std::uintptr_t page, BackingPage& out) { return backing_of(page, out); };
    r.views_of = [this](const BackingPage& page, std::vector<std::uintptr_t>& views) { views_of(page, views); };
    r.host_view = [this](const BackingPage& page) { return host_view(page); };
    r.release_host_view = [this](const BackingPage& page, std::uint8_t* view) { release_host_view(page, view); };
    r.claim = [this](std::uintptr_t address, std::uint64_t size) { return claim(address, size); };
    r.unclaim = [this](std::uintptr_t address, std::uint64_t size) { return unclaim(address, size); };
    return r;
}

// Private memory: {allocation base, offset}; a physical page: {kGuestPhysicalBacking | section, offset}; both are
// BackingPage values of their own (a section identity has bit 63 set, an allocation base never has). Anything
// else: unknown (the component treats it as private memory of its own).
bool ConsoleMemoryGate::backing_of(std::uintptr_t page, BackingPage& out) {
    if (process_ == nullptr) {
        return false;
    }
    thread_local std::vector<GuestBackingPage> pages;
    if (!process_->guest_memory_backing(page, kGuestMemoryPage, pages).has_value() || pages.size() != 1u ||
        pages.front().backing == 0u) {
        return false;
    }
    out = BackingPage{pages.front().backing, pages.front().offset};
    return true;
}

void ConsoleMemoryGate::views_of(const BackingPage& page, std::vector<std::uintptr_t>& views) {
    views.clear();
    if (process_ == nullptr || page.backing == 0u) {
        return;
    }
    if (!process_->guest_memory_views(GuestBackingPage{page.backing, page.offset}, views).has_value()) {
        views.clear();
    }
}

// One host view per 64 KiB physical page, shared by every backing page in it. Mapped with the cache lock
// released (the runtime takes its memory lock); a second mapper of the same page unmaps its own again.
std::uint8_t* ConsoleMemoryGate::host_view(const BackingPage& page) {
    if (process_ == nullptr || (page.backing & kGuestPhysicalBacking) == 0u) {
        return nullptr;
    }
    const std::pair<std::uint64_t, std::uint64_t> key{page.backing, page.offset / kHostViewPage};
    const std::uint64_t within = page.offset % kHostViewPage;
    {
        std::lock_guard lk{mu_};
        if (const auto it = views_.find(key); it != views_.end()) {
            ++it->second.refs;
            return it->second.base + within;
        }
    }
    const auto mapped = process_->map_guest_host_view(GuestBackingPage{page.backing, key.second * kHostViewPage},
                                                      kHostViewPage);
    if (!mapped.has_value() || *mapped == nullptr) {
        return nullptr;
    }
    std::uint8_t* base = *mapped;
    std::uint8_t* extra = nullptr;
    {
        std::lock_guard lk{mu_};
        auto [it, inserted] = views_.try_emplace(key, HostView{base, 0u});
        if (inserted) {
            ++stats_.host_views_mapped;
        } else {
            extra = base;
            base = it->second.base;
        }
        ++it->second.refs;
    }
    if (extra != nullptr) {
        (void)process_->unmap_guest_host_view(extra);
    }
    return base + within;
}

void ConsoleMemoryGate::release_host_view(const BackingPage& page, std::uint8_t* view) noexcept {
    if (process_ == nullptr || view == nullptr || (page.backing & kGuestPhysicalBacking) == 0u) {
        return;
    }
    std::lock_guard lk{mu_};
    const auto it = views_.find({page.backing, page.offset / kHostViewPage});
    if (it == views_.end() || it->second.base + page.offset % kHostViewPage != view) {
        return;
    }
    if (--it->second.refs == 0u) {
        // G -> cm (unmap_guest_host_view takes only the runtime's leaf lock): allowed under the component's lock.
        (void)process_->unmap_guest_host_view(it->second.base);
        views_.erase(it);
        ++stats_.host_views_unmapped;
    }
}

bool ConsoleMemoryGate::claim(std::uintptr_t address, std::uint64_t size) noexcept {
    if (process_ == nullptr || claims_unsupported_.load(std::memory_order_relaxed)) {
        return false;
    }
    const auto st = process_->claim_guest_memory(address, size);
    if (st.has_value()) {
        return true;
    }
    if (st.error().category == core::ErrorCategory::UnsupportedFeature) {
        claims_unsupported_.store(true, std::memory_order_relaxed);
    } else if (st.error().category == core::ErrorCategory::OutOfMemory) {
        // Some pages may be claimed: end them again (the component then protects the run itself).
        (void)process_->unclaim_guest_memory(address, size);
    }
    return false;
}

bool ConsoleMemoryGate::unclaim(std::uintptr_t address, std::uint64_t size) noexcept {
    return process_ != nullptr && process_->unclaim_guest_memory(address, size).has_value();
}

MemoryGateStats ConsoleMemoryGate::stats() const noexcept {
    std::lock_guard lk{mu_};
    MemoryGateStats s = stats_;
    s.accesses_prepared = prepared_.load(std::memory_order_relaxed);
    s.releases = released_.load(std::memory_order_relaxed);
    s.maps = mapped_.load(std::memory_order_relaxed);
    s.host_views_live = views_.size();
    return s;
}

}  // namespace pz::abi::console_gpu
