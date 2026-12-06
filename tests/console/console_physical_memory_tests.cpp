// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: targeted tests of the console physical pages - xmem.dll's physical-page calls served by the
// guest's own pages (src/abi/core/private_win32.cpp, guest_physical_memory.hpp). The guest
// console_physmem_app runs through GuestProcess with the console runtime provider, as the console memory
// guest does in console_runtime_tests.cpp.

#include <gtest/gtest.h>

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/console_runtime.hpp"
#include "pz/abi/guest_process.hpp"

namespace {

using namespace pz::abi;

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& e : v) {
        s += e;
        s += '\n';
    }
    return s;
}

struct PhysRun {
    std::string why;  // empty: ran
    GuestExitReason reason{};
    std::uint32_t exit_code{0};
    ConsoleRuntimeCounters c{};
    std::vector<std::string> gaps;
    std::vector<std::string> refusals;  // "<function>: <detail>"
};

PhysRun run_physmem_guest(pz::core::TargetConsoleProfile profile) {
    PhysRun r;
    ConsoleRuntimeConfig cfg{};
    cfg.hidden_window = true;
    cfg.profile = profile;
    auto console = ConsoleRuntimeProvider::create(cfg);
    if (!console.has_value()) {
        r.why = "the console provider was not created";
        return r;
    }
    GuestProcessConfig gc{};
    gc.host_package_root = std::filesystem::path{PZ_CONSOLE_PHYSMEM_PAYLOAD_DIR};
    gc.exe_relative_path = L"console_physmem_app.exe";
    gc.providers = {console->get()};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    if (!gp.has_value()) {
        r.why = "the guest process was not created: " + std::string{gp.error().message};
        return r;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        r.why = "the guest was not loaded: " + std::string{loaded.error().detail};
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
    r.c = (*console)->counters();
    r.gaps = (*console)->unimplemented_memory_calls();
    return r;
}

std::size_t count_starting(const std::vector<std::string>& v, const std::string& prefix) {
    std::size_t n = 0u;
    for (const auto& e : v) {
        if (e.rfind(prefix, 0) == 0u) {
            ++n;
        }
    }
    return n;
}

// console_physmem_app.c: two reservations of 64 KiB pages take three physical pages; a page mapped in both
// is one memory; the guest's VirtualQuery sees one reservation; its VirtualProtect / VirtualAlloc /
// VirtualFree inside are refused (recorded) and a release of the whole works; unmapped pages keep their
// contents; unknown pages, unaligned addresses and ranges past a reservation are refused; a scattered
// mapping maps and unmaps in one call, all or nothing on a bad address; freed pages
// stay readable where mapped; Series S: 7 GB of 64 KiB-page reservation fits the limit, 1 GiB of pages
// more is refused (0x8xx names the guest's step that failed). Teardown releases what it leaves.
TEST(ConsolePhysicalMemory, PagesAliasAndAreChargedAgainstTheSeriesSLimit) {
    const PhysRun r = run_physmem_guest(pz::core::TargetConsoleProfile::SeriesS);
    ASSERT_TRUE(r.why.empty()) << r.why;
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << "0x8xx names the guest's step that failed\n" << joined(r.refusals);
    // Three 64 KiB-page reservations (a, b, the 7 GB one).
    EXPECT_EQ(r.c.memory_virtual_allocations, 3u);
    EXPECT_EQ(r.c.memory_virtual_refused, 0u);
    EXPECT_EQ(r.c.memory_method_gap_calls, 0u);
    EXPECT_TRUE(r.gaps.empty()) << joined(r.gaps);
    EXPECT_EQ(count_starting(r.refusals, "VirtualProtect: a reservation of 64 KiB pages"), 1u) << joined(r.refusals);
    EXPECT_EQ(count_starting(r.refusals, "VirtualAlloc: a commit inside a reservation of 64 KiB pages"), 1u)
        << joined(r.refusals);
    EXPECT_EQ(count_starting(r.refusals, "VirtualFree: a decommit, a partial release or a split"), 2u)
        << joined(r.refusals);
    ASSERT_EQ(count_starting(r.refusals, "XMemAllocatePhysicalPages: allocation of physical pages of 1073741824 bytes "
                                         "would exceed the guest's virtual-memory limit of 7600000000 bytes"),
              1u)
        << joined(r.refusals);
}

}  // namespace
