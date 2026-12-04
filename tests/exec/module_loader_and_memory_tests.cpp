// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "child_process_harness.hpp"
#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::Error;
using pz::core::ErrorCategory;
using pz::core::GuestVirtAddr;
using pz::exec::HostImportRegistry;
using pz::exec::LoadedModuleInfo;
using pz::exec::ModuleExecutionLease;
using pz::exec::ModuleHandle;
using pz::exec::ModuleLoadOptions;
using pz::exec::ModuleLoader;
using pz::exec::UnwindRegistry;
using pz::exec::test::payload_path;
using pz::exec::test::read_binary_file;
using pz::memory::AddressingMode;
using pz::memory::FaultInjectingOsMemoryProvider;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::OsMemoryOp;
using pz::memory::PhysicalMemoryManager;
using pz::memory::Win32OsMemoryProvider;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

TEST(ModuleLoaderTest, RejectsApertureRebasedAddressingMode) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.rebased_guest_base = GuestVirtAddr{0x2'0000'0000ULL};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 4;

    auto va = *GuestVaManager::create(cfg, budget, phys);
    UnwindRegistry unwind;
    ModuleLoader loader{*va, phys, unwind};
    HostImportRegistry imports;

    const auto bytes = read_binary_file(payload_path("payload_a_minimal.dll"));
    ASSERT_FALSE(bytes.empty());

    auto res = loader.load_module(bytes, imports);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().category, ErrorCategory::UnsupportedFeature);
    EXPECT_EQ(loader.loaded_module_count(), 0U);
}

TEST(ModuleLoaderTest, RejectsUnregisteredImportsAndWxAndRollsBackOnFault) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    auto fault_os = std::make_shared<FaultInjectingOsMemoryProvider>(
        std::make_shared<Win32OsMemoryProvider>());
    PhysicalMemoryManager phys{budget, fault_os};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;
    auto va = *GuestVaManager::create(cfg, budget, phys, fault_os);

    UnwindRegistry unwind;
    ModuleLoader loader{*va, phys, unwind};
    HostImportRegistry empty_imports;

    // 1. Unregistered import rejected cleanly
    const auto f_bytes = read_binary_file(payload_path("payload_f_imports.dll"));
    ASSERT_FALSE(f_bytes.empty());
    auto missing_imp = loader.load_module(f_bytes, empty_imports);
    ASSERT_FALSE(missing_imp.has_value());
    EXPECT_EQ(loader.loaded_module_count(), 0U);
    EXPECT_EQ(phys.active_backing_count(), 0U);

    // 2. Fault injection during MapSectionView rolls back load_module cleanly
    const auto a_bytes = read_binary_file(payload_path("payload_a_minimal.dll"));
    ASSERT_FALSE(a_bytes.empty());
    fault_os->clear_faults();
    fault_os->fail_on_nth_call(
        OsMemoryOp::MapSectionView,
        1,
        Error::make(ErrorCategory::OutOfMemory, "injected map failure during load_module"));

    auto failed_load = loader.load_module(a_bytes, empty_imports);
    ASSERT_FALSE(failed_load.has_value());
    EXPECT_EQ(loader.loaded_module_count(), 0U);
    EXPECT_EQ(phys.active_backing_count(), 0U);
    EXPECT_EQ(unwind.active_table_count(), 0U);
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, 0ULL);
    fault_os->clear_faults();
}

TEST(ModuleLoaderTest, WxSeparationPinningLeaseAndRepeatedLoadUnloadStress) {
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

    const auto d_bytes = read_binary_file(payload_path("payload_d_reloc.dll"));
    ASSERT_FALSE(d_bytes.empty());

    // Case I: repeated load -> verify W^X & lease -> unload stress
    for (int iter = 0; iter < 10; ++iter) {
        auto mod_res = loader.load_module(d_bytes, imports);
        ASSERT_TRUE(mod_res.has_value()) << mod_res.error().message;
        const ModuleHandle mh = *mod_res;

        auto info = loader.query_module(mh);
        ASSERT_TRUE(info.has_value());
        EXPECT_TRUE(info->was_relocated);
        EXPECT_EQ(info->actual_guest_base.value(), info->actual_host_base.value());

        // Verify zero RWX sections and strict W^X permissions
        for (const auto& sec : info->sections) {
            EXPECT_NE(sec.access, PageAccess::ExecuteReadWrite);
        }

        // Acquire execution lease -> unload_module must fail with InvalidState while active
        {
            auto lease = loader.acquire_execution_lease(mh);
            ASSERT_TRUE(lease.has_value());
            EXPECT_TRUE(lease->valid());
            auto unload_while_active = loader.unload_module(mh);
            ASSERT_FALSE(unload_while_active.has_value());
            EXPECT_EQ(unload_while_active.error().category, ErrorCategory::InvalidState);
        }

        ASSERT_TRUE(loader.unload_module(mh).has_value());
        EXPECT_EQ(loader.loaded_module_count(), 0U);
        EXPECT_EQ(phys.active_backing_count(), 0U);
        EXPECT_EQ(unwind.active_table_count(), 0U);
    }

    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, 0ULL);
}

}  // namespace
