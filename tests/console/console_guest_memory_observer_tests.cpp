// SPDX-License-Identifier: GPL-3.0-or-later
// Targeted tests of the guest memory observer and the guest-memory services of GuestProcessServices
// (include/pz/abi/abi_provider.hpp; src/abi/core/private_win32.cpp), with a FAKE observer: a test provider
// registers it and serves pzmemobs.dll to the guest console_memobs_app (tests/exec/payloads/console_physmem),
// which checks every notification it causes (PzObsExpect) and drives the services through the provider. The
// provider also hands the guest the routines of the guest's console physical pages that xmem.dll calls
// (guest_physical_memory.hpp), so no console provider is needed.

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../../src/abi/core/guest_physical_memory.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/exec/host_imports.hpp"

namespace {

using namespace pz::abi;

// Notification kinds (console_memobs_app.c OBS_*).
enum Kind : DWORD { kNone = 0, kRead = 1, kWrite = 2, kReleased = 3, kMapped = 4, kProtect = 5 };

struct Event {
    DWORD kind{kNone};
    std::uintptr_t address{0};
    std::uint64_t size{0};
    DWORD extra{0};
};

std::string describe(const Event& e) {
    char text[128];
    (void)std::snprintf(text, sizeof(text), "{kind %lu, 0x%llX, 0x%llX, 0x%lX}", static_cast<unsigned long>(e.kind),
                        static_cast<unsigned long long>(e.address), static_cast<unsigned long long>(e.size),
                        static_cast<unsigned long>(e.extra));
    return text;
}

// The fake observer: records every notification, in order.
class FakeObserver final : public GuestMemoryObserver {
public:
    bool prepare_cpu_access(std::uintptr_t address, std::uint64_t size, GuestMemoryAccess access) noexcept override {
        push(Event{access == GuestMemoryAccess::Read ? DWORD{kRead} : DWORD{kWrite}, address, size, 0u});
        return true;
    }
    void memory_released(std::uintptr_t address, std::uint64_t size) noexcept override {
        push(Event{kReleased, address, size, 0u});
    }
    void memory_mapped(std::uintptr_t address, std::uint64_t size) noexcept override {
        push(Event{kMapped, address, size, 0u});
    }
    void claimed_protection_changed(std::uintptr_t address, std::uint64_t size, std::uint32_t protect) noexcept override {
        push(Event{kProtect, address, size, protect});
    }

    // PzObsExpect: the oldest event against the expected one (kNone: none left).
    bool expect(const Event& want) noexcept {
        std::lock_guard lk{mu_};
        try {
            if (want.kind == kNone) {
                if (events_.empty()) {
                    return true;
                }
                mismatches_.push_back("expected nothing, got " + describe(events_.front()));
                return false;
            }
            if (events_.empty()) {
                mismatches_.push_back("expected " + describe(want) + ", got nothing");
                return false;
            }
            const Event got = events_.front();
            events_.pop_front();
            if (got.kind != want.kind || got.address != want.address || got.size != want.size ||
                got.extra != want.extra) {
                mismatches_.push_back("expected " + describe(want) + ", got " + describe(got));
                return false;
            }
        } catch (...) {
            return false;
        }
        return true;
    }
    void clear() noexcept {
        std::lock_guard lk{mu_};
        events_.clear();
    }
    std::vector<std::string> mismatches() const {
        std::lock_guard lk{mu_};
        return mismatches_;
    }

private:
    void push(const Event& e) noexcept {
        std::lock_guard lk{mu_};
        try {
            events_.push_back(e);
        } catch (...) {
        }
    }

    mutable std::mutex mu_;
    std::deque<Event> events_;
    std::vector<std::string> mismatches_;
};

FakeObserver* g_observer = nullptr;
GuestProcessServices* g_services = nullptr;
pz::exec::HostImportRegistry* g_registry = nullptr;
wchar_t g_drive = L'?';

namespace gpm = pz::abi::guest_physical_memory;

// The guest's physical-page routine `name` (registered by the private runtime), as xmem.dll finds it.
template <typename Fn>
Fn phys(std::string_view name) noexcept {
    auto a = g_registry->resolve(gpm::kModule, name);
    return a.has_value() ? reinterpret_cast<Fn>(a->as_ptr()) : nullptr;
}

// A reservation of 64 KiB pages at a free stretch of address space.
void* WINAPI obs_phys_reserve(SIZE_T size) noexcept {
    const auto reserve = phys<gpm::ReserveFn>(gpm::kReserve);
    for (int attempt = 0; reserve != nullptr && attempt < 8; ++attempt) {
        void* const at = ::VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
        if (at == nullptr) {
            return nullptr;
        }
        (void)::VirtualFree(at, 0, MEM_RELEASE);
        if (void* const r = reserve(at, size, PAGE_READWRITE); r != nullptr) {
            return r;
        }
    }
    return nullptr;
}

BOOL WINAPI obs_phys_allocate(SIZE_T* count, SIZE_T* pages) noexcept {
    const auto allocate = phys<gpm::AllocateFn>(gpm::kAllocate);
    return (allocate != nullptr && allocate(*count, reinterpret_cast<std::uint64_t*>(pages))) ? TRUE : FALSE;
}

BOOL WINAPI obs_phys_free(SIZE_T count, const SIZE_T* pages) noexcept {
    const auto free = phys<gpm::FreeFn>(gpm::kFree);
    return (free != nullptr && free(count, reinterpret_cast<const std::uint64_t*>(pages))) ? TRUE : FALSE;
}

void* WINAPI obs_phys_map(void* at, SIZE_T count, const SIZE_T* pages) noexcept {
    const auto map = phys<gpm::MapFn>(gpm::kMap);
    return (map != nullptr && map(reinterpret_cast<std::uintptr_t>(at), count, reinterpret_cast<const std::uint64_t*>(pages)))
               ? at
               : nullptr;
}

BOOL WINAPI obs_phys_scatter(void* const* at, SIZE_T count, const SIZE_T* pages) noexcept {
    const auto scatter = phys<gpm::MapScatterFn>(gpm::kMapScatter);
    return (scatter != nullptr && scatter(reinterpret_cast<const std::uintptr_t*>(at), count,
                                          reinterpret_cast<const std::uint64_t*>(pages)))
               ? TRUE
               : FALSE;
}

BOOL WINAPI obs_expect(DWORD kind, const void* address, SIZE_T size, DWORD extra) noexcept {
    return g_observer->expect(Event{kind, reinterpret_cast<std::uintptr_t>(address), size, extra}) ? TRUE : FALSE;
}

void WINAPI obs_clear() noexcept {
    g_observer->clear();
}

wchar_t WINAPI obs_drive() noexcept {
    return g_drive;
}

// Claims the pages and makes them no-access on the host, one host region at a time, as an observer does.
BOOL WINAPI obs_claim(void* p, SIZE_T n) noexcept {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    if (!g_services->claim_guest_memory(a, n).has_value()) {
        return FALSE;
    }
    const std::uintptr_t end = (a + n + 4095u) & ~std::uintptr_t{4095u};
    for (std::uintptr_t cur = a & ~std::uintptr_t{4095u}; cur < end;) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(reinterpret_cast<void*>(cur), &q, sizeof(q)) < sizeof(q)) {
            return FALSE;
        }
        const std::uintptr_t stop = std::min(end, reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize);
        DWORD old = 0u;
        if (::VirtualProtect(reinterpret_cast<void*>(cur), stop - cur, PAGE_NOACCESS, &old) == FALSE) {
            return FALSE;
        }
        cur = stop;
    }
    return TRUE;
}

BOOL WINAPI obs_unclaim(void* p, SIZE_T n) noexcept {
    return g_services->unclaim_guest_memory(reinterpret_cast<std::uintptr_t>(p), n).has_value() ? TRUE : FALSE;
}

DWORD WINAPI obs_host_protect(const void* p) noexcept {
    MEMORY_BASIC_INFORMATION q{};
    return ::VirtualQuery(p, &q, sizeof(q)) >= sizeof(q) ? q.Protect : 0xFFFFFFFFu;
}

BOOL WINAPI obs_backing(const void* p, ULONGLONG* backing, ULONGLONG* offset) noexcept {
    std::vector<GuestBackingPage> pages;
    if (!g_services->guest_memory_backing(reinterpret_cast<std::uintptr_t>(p), 1u, pages).has_value() ||
        pages.size() != 1u) {
        return FALSE;
    }
    *backing = pages[0].backing;
    *offset = pages[0].offset;
    return TRUE;
}

SIZE_T WINAPI obs_views(ULONGLONG backing, ULONGLONG offset, void** out, SIZE_T capacity) noexcept {
    std::vector<std::uintptr_t> at;
    if (!g_services->guest_memory_views(GuestBackingPage{backing, offset}, at).has_value()) {
        return static_cast<SIZE_T>(-1);
    }
    for (std::size_t i = 0; i < at.size() && i < capacity; ++i) {
        out[i] = reinterpret_cast<void*>(at[i]);
    }
    return at.size();
}

// One byte through a host-only view of the physical page holding `p` (FALSE: it has none).
BOOL WINAPI obs_host_write(const void* p, DWORD value) noexcept {
    std::vector<GuestBackingPage> pages;
    if (!g_services->guest_memory_backing(reinterpret_cast<std::uintptr_t>(p), 1u, pages).has_value() ||
        pages.size() != 1u) {
        return FALSE;
    }
    const std::uint64_t within = reinterpret_cast<std::uintptr_t>(p) & 4095u;
    const GuestBackingPage at{pages[0].backing, pages[0].offset + within};
    auto view = g_services->map_guest_host_view(at, 1u);
    if (!view.has_value()) {
        return FALSE;
    }
    **view = static_cast<std::uint8_t>(value);
    return g_services->unmap_guest_host_view(*view).has_value() ? TRUE : FALSE;
}

SIZE_T WINAPI obs_harvest(const void* p, SIZE_T n, void** out, SIZE_T capacity) noexcept {
    std::vector<std::uintptr_t> written;
    if (!g_services->harvest_guest_written_pages(reinterpret_cast<std::uintptr_t>(p), n, written).has_value()) {
        return static_cast<SIZE_T>(-1);
    }
    for (std::size_t i = 0; i < written.size() && i < capacity; ++i) {
        out[i] = reinterpret_cast<void*>(written[i]);
    }
    return written.size();
}

// Registers the fake observer and serves pzmemobs.dll.
class ObserverTestProvider final : public AbiProvider {
public:
    ObserverTestProvider(FakeObserver& observer, std::filesystem::path writable)
        : observer_{observer}, writable_{std::move(writable)} {}
    [[nodiscard]] std::string_view name() const noexcept override { return "test_guest_memory_observer"; }
    [[nodiscard]] pz::core::Status attach(const AbiProviderContext& ctx) noexcept override {
        g_observer = &observer_;
        g_services = ctx.process;
        g_registry = ctx.registry;
        if (auto st = ctx.process->set_guest_memory_observer(&observer_); !st.has_value()) {
            return st;
        }
        auto letter = ctx.process->mount_writable_drive(writable_);
        if (!letter.has_value()) {
            return std::unexpected(letter.error());
        }
        g_drive = *letter;
        const std::pair<std::string_view, std::uintptr_t> exports[] = {
            {"PzObsExpect", reinterpret_cast<std::uintptr_t>(&obs_expect)},
            {"PzObsClear", reinterpret_cast<std::uintptr_t>(&obs_clear)},
            {"PzObsDrive", reinterpret_cast<std::uintptr_t>(&obs_drive)},
            {"PzObsPhysReserve", reinterpret_cast<std::uintptr_t>(&obs_phys_reserve)},
            {"PzObsPhysAllocate", reinterpret_cast<std::uintptr_t>(&obs_phys_allocate)},
            {"PzObsPhysFree", reinterpret_cast<std::uintptr_t>(&obs_phys_free)},
            {"PzObsPhysMap", reinterpret_cast<std::uintptr_t>(&obs_phys_map)},
            {"PzObsPhysScatter", reinterpret_cast<std::uintptr_t>(&obs_phys_scatter)},
            {"PzObsClaim", reinterpret_cast<std::uintptr_t>(&obs_claim)},
            {"PzObsUnclaim", reinterpret_cast<std::uintptr_t>(&obs_unclaim)},
            {"PzObsHostProtect", reinterpret_cast<std::uintptr_t>(&obs_host_protect)},
            {"PzObsBacking", reinterpret_cast<std::uintptr_t>(&obs_backing)},
            {"PzObsViews", reinterpret_cast<std::uintptr_t>(&obs_views)},
            {"PzObsHostWrite", reinterpret_cast<std::uintptr_t>(&obs_host_write)},
            {"PzObsHarvest", reinterpret_cast<std::uintptr_t>(&obs_harvest)},
        };
        for (const auto& [n, a] : exports) {
            if (auto st = ctx.registry->register_symbol("pzmemobs.dll", n, pz::core::HostVirtAddr{a}); !st.has_value()) {
                return st;
            }
            ctx.ledger->record(ImportRecord{.provider = name(),
                                            .module_name = "pzmemobs.dll",
                                            .symbol_name = n,
                                            .disposition = ImportDisposition::Interposed});
        }
        return {};
    }
    void on_guest_process_exit() noexcept override {}

private:
    FakeObserver& observer_;
    std::filesystem::path writable_;
};

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& e : v) {
        s += e;
        s += '\n';
    }
    return s;
}

struct ObsRun {
    std::string why;  // empty: ran
    GuestExitReason reason{};
    std::uint32_t exit_code{0};
    std::vector<std::string> mismatches;
    std::vector<std::string> refusals;
};

ObsRun run_memobs_guest() {
    ObsRun r;
    FakeObserver observer;
    std::error_code ec;
    const std::filesystem::path writable =
        std::filesystem::temp_directory_path(ec) / ("pz_memobs_" + std::to_string(::GetCurrentProcessId()));
    std::filesystem::remove_all(writable, ec);
    std::filesystem::create_directories(writable, ec);
    ObserverTestProvider provider{observer, writable};
    struct RemoveDir {
        std::filesystem::path dir;
        ~RemoveDir() {
            std::error_code e;
            std::filesystem::remove_all(dir, e);
        }
    } remove_dir{writable};
    GuestProcessConfig gc{};
    gc.host_package_root = std::filesystem::path{PZ_CONSOLE_PHYSMEM_PAYLOAD_DIR};
    gc.exe_relative_path = L"console_memobs_app.exe";
    gc.providers = {&provider};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    if (!gp.has_value()) {
        r.why = "the guest process was not created: " + std::string{gp.error().message};
        return r;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        r.why = "the guest was not loaded: " + std::string{loaded.error().detail} + " (" +
                std::string{loaded.error().module} + "!" + std::string{loaded.error().symbol} + ")";
        return r;
    }
    auto status = (*gp)->run();
    if (!status.has_value()) {
        r.why = "the guest did not run: " + std::string{status.error().message};
        return r;
    }
    for (const auto& f : (*gp)->run_facts().refusals) {
        r.refusals.push_back(std::string{f.function} + ": " + std::string{f.detail});
    }
    (*gp)->teardown();
    r.reason = status->reason;
    r.exit_code = status->exit_code;
    r.mismatches = observer.mismatches();
    g_observer = nullptr;
    g_services = nullptr;
    g_registry = nullptr;
    return r;
}

// console_memobs_app.c: (1) a title VirtualFree tells the observer what it takes away before it does (a
// decommit: the pages named, the whole reservation for size 0 at the base; a release: the whole reservation;
// nothing for a release that fails), a physical-page map tells the replaced range before and the mapped range
// after, an unmap the range before, a scattered mapping each address; freeing pages tells nothing.
// (2) the runtime tells it before a host call reads or writes a title buffer: a file read on the package drive
// and on the writable drive (Write), a file write (Read), VirtualQuery's and VirtualProtect's out-parameters
// (Write) - exactly once each, with the buffer's range.
// (3) claimed pages (claim_guest_memory / unclaim_guest_memory) stay as the observer set them on the host (no
// access) while the title's VirtualQuery reports, and its VirtualProtect changes, the title's own protection
// (claimed and unclaimed pages in one call, an invalid protection failing as natively, the observer told of each
// change); unclaimed, the title's protection is the host's again; a commit over claimed pages is prepared and ends
// the claims, a decommit or release ends them; the stack and decommitted pages are not claimed; a claimed
// physical page shows the protection of its reservation.
// (4) guest_memory_backing / guest_memory_views: private memory is {reservation base, offset} with one view (none
// once released) and no host view; a physical page is {section, offset}, the same through an alias, with every view
// listed - an alias unmapped (told first) and mapped again changes the views, not the backing; a host-only view
// (map_guest_host_view) writes what both title views see while they are claimed and no-access.
// (5) harvest_guest_written_pages on a MEM_WRITE_WATCH reservation: the pages written (not read) since the last
// harvest, then none; the range rounded out to pages; an ordinary reservation, a range past the reservation and a
// reservation of physical pages are refused.
// 0x9xx names the guest's step that failed.
TEST(GuestMemoryObserver, FakeObserverSeesTheTitlesMemoryChangesAndHostAccesses) {
    const ObsRun r = run_memobs_guest();
    ASSERT_TRUE(r.why.empty()) << r.why;
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << std::hex << r.exit_code << "\n" << joined(r.mismatches) << joined(r.refusals);
    EXPECT_TRUE(r.mismatches.empty()) << joined(r.mismatches);
}

}  // namespace
