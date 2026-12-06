// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/kernel/guest_thread.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/kernel/kernel_object.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/kernel/sync_primitives.hpp"
#include "pz/kernel/timer_and_timeline.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace {

using pz::core::Duration;
using pz::core::ErrorCategory;
using pz::exec::ExecutionEngine;
using pz::exec::HostImportRegistry;
using pz::exec::ModuleHandle;
using pz::exec::ModuleLoader;
using pz::exec::UnwindRegistry;
using pz::exec::parse_pe_image;
using pz::kernel::CpuCompletionTimeline;
using pz::kernel::GuestHandle;
using pz::kernel::GuestHandleTable;
using pz::kernel::GuestThread;
using pz::kernel::GuestThreadDesc;
using pz::kernel::GuestThreadManager;
using pz::kernel::KernelMutex;
using pz::kernel::KernelObjectRef;
using pz::kernel::KernelTimer;
using pz::kernel::MultiDomainTimelineHost;
using pz::kernel::TimerMode;
using pz::kernel::WaitService;
using pz::kernel::WaitStatus;
using pz::kernel::kAccessAll;
using pz::kernel::kAccessSynchronize;
using pz::memory::AddressingMode;
using pz::memory::CompletionDomainType;
using pz::memory::FenceDependency;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalMemoryManager;
using pz::memory::RetirementManager;
using pz::memory::binary_mib;

std::vector<std::byte> read_payload(const char* name) {
    const auto path = std::filesystem::path(PZ_PAYLOAD_DIR) / name;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return {};
    }
    const auto len = file.tellg();
    if (len <= 0) {
        return {};
    }
    std::vector<std::byte> buf(static_cast<std::size_t>(len));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    return buf;
}

// Until ADR-060 this test was StaticTlsPayloadDeterministicallyRejected and asserted the opposite:
// the payload keeps its template in the middle of .rdata, which ADR-032 clause 2 rejected. ADR-060
// accepts that layout, so the payload (whose file name is historical) now parses as supported and
// loads. The rejection rules that remain are covered by pz_m11_tls_tests: M11TlsRules.*.
TEST(ThreadAndTlsTest, MidSectionStaticTlsPayloadAcceptedSinceAdr060) {
    const auto bytes = read_payload("payload_tls_static_rejected.dll");
    ASSERT_FALSE(bytes.empty());

    auto parsed = parse_pe_image(bytes);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->features.has_static_tls);
    EXPECT_TRUE(parsed->features.supported_for_execution);

    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;
    auto va = *GuestVaManager::create(cfg, budget, phys);
    UnwindRegistry unwind;
    ModuleLoader loader{*va, phys, unwind};
    HostImportRegistry imports;

    auto load_res = loader.load_module(bytes, imports);
    ASSERT_TRUE(load_res.has_value()) << load_res.error().message;
    EXPECT_TRUE(loader.unload_module(*load_res).has_value());
}

TEST(ThreadAndTlsTest, GuestThreadCreateJoinAndMutexAbandonment) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;
    auto va = *GuestVaManager::create(cfg, budget, phys);
    UnwindRegistry unwind;
    ModuleLoader loader{*va, phys, unwind};
    ExecutionEngine engine{loader, *va};
    GuestHandleTable handles;
    GuestThreadManager threads{loader, engine, handles};

    HostImportRegistry imports;
    auto mod = *loader.load_module(read_payload("payload_a_minimal.dll"), imports);
    auto fn_add = *loader.resolve_export(mod, "pz_a_add_u64");

    std::vector<GuestHandle> spawned;
    for (int i = 0; i < 8; ++i) {
        GuestThreadDesc desc;
        desc.module = mod;
        desc.entry_point = fn_add;
        desc.arg0 = static_cast<std::uint64_t>(i);
        desc.arg1 = 100ULL;
        auto res = threads.create_thread(desc);
        ASSERT_TRUE(res.has_value());
        spawned.push_back(res->first);
    }

    for (std::size_t i = 0; i < spawned.size(); ++i) {
        auto jr = threads.join_thread(spawned[i], Duration{2'000'000'000ULL});
        ASSERT_TRUE(jr.has_value());
        EXPECT_EQ(jr->status, WaitStatus::Signaled);
        auto thr = handles.resolve_as<GuestThread>(spawned[i], pz::kernel::KernelObjectType::Thread, kAccessAll);
        ASSERT_TRUE(thr.has_value());
        EXPECT_EQ((*thr)->info().exit_code, 100ULL + i);
        ASSERT_TRUE(handles.close(spawned[i]).has_value());
    }

    ASSERT_TRUE(threads.shutdown_and_drain(Duration{1'000'000'000ULL}).has_value());
    ASSERT_TRUE(loader.unload_module(mod).has_value());
}

TEST(TimelineAndTimerTest, OutOfOrderCpuTicketsPreserveContiguousWatermarkAndOtherDomains) {
    MultiDomainTimelineHost host;
    const auto cpu_dom = host.cpu_domain();
    const auto gfx_dom = host.graphics_domain();
    const auto cmp_dom = host.compute_domain();
    const auto cpy_dom = host.copy_domain();
    ASSERT_TRUE(host.advance_domain(gfx_dom, 5).has_value());
    ASSERT_TRUE(host.advance_domain(cmp_dom, 10).has_value());
    ASSERT_TRUE(host.advance_domain(cpy_dom, 20).has_value());

    CpuCompletionTimeline cpu_tl{host};
    RetirementManager retirement{std::shared_ptr<pz::memory::ITimelineProvider>(&host, [](auto*) {})};

    const std::uint64_t t1 = cpu_tl.allocate_work_ticket();
    const std::uint64_t t2 = cpu_tl.allocate_work_ticket();
    const std::uint64_t t3 = cpu_tl.allocate_work_ticket();
    EXPECT_EQ(t1, 1ULL);
    EXPECT_EQ(t2, 2ULL);
    EXPECT_EQ(t3, 3ULL);

    bool reclaimed_2 = false;
    bool reclaimed_3 = false;
    const std::array<FenceDependency, 1> dep2{{{cpu_dom, 2}}};
    const std::array<FenceDependency, 1> dep3{{{cpu_dom, 3}}};
    ASSERT_TRUE(retirement.retire(200ULL, dep2, [&]() { reclaimed_2 = true; }).has_value());
    ASSERT_TRUE(retirement.retire(300ULL, dep3, [&]() { reclaimed_3 = true; }).has_value());

    // Complete ticket 1 -> watermark advances to 1
    ASSERT_TRUE(cpu_tl.complete_work_ticket(t1).has_value());
    EXPECT_EQ(cpu_tl.contiguous_completed_epoch(), 1ULL);
    EXPECT_EQ(retirement.poll(), 0U);

    // Complete ticket 3 BEFORE ticket 2 -> watermark MUST stay at 1!
    ASSERT_TRUE(cpu_tl.complete_work_ticket(t3).has_value());
    EXPECT_TRUE(cpu_tl.is_ticket_complete(t3));
    EXPECT_FALSE(cpu_tl.is_ticket_complete(t2));
    EXPECT_EQ(cpu_tl.contiguous_completed_epoch(), 1ULL);
    EXPECT_EQ(retirement.poll(), 0U);
    EXPECT_FALSE(reclaimed_2);
    EXPECT_FALSE(reclaimed_3);

    // GPU/Compute/Copy domains must remain untouched
    EXPECT_EQ(*host.completed_epoch(gfx_dom), 5ULL);
    EXPECT_EQ(*host.completed_epoch(cmp_dom), 10ULL);
    EXPECT_EQ(*host.completed_epoch(cpy_dom), 20ULL);

    // Complete ticket 2 -> watermark sweeps 1 -> 3, reclaiming both 2 and 3
    ASSERT_TRUE(cpu_tl.complete_work_ticket(t2).has_value());
    EXPECT_EQ(cpu_tl.contiguous_completed_epoch(), 3ULL);
    EXPECT_EQ(retirement.poll(), 2U);
    EXPECT_TRUE(reclaimed_2);
    EXPECT_TRUE(reclaimed_3);
}

TEST(TimelineAndTimerTest, HighResKernelTimerSignalsAndCancels) {
    KernelTimer timer{TimerMode::ManualReset};
    ASSERT_TRUE(timer.set_relative(Duration{15'000'000ULL}).has_value());

    auto wr = WaitService::wait_single(timer, 1ULL, Duration{2'000'000'000ULL});
    ASSERT_TRUE(wr.has_value());
    EXPECT_EQ(wr->status, WaitStatus::Signaled);

    timer.cancel();
}

}  // namespace
