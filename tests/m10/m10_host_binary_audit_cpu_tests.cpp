// SPDX-License-Identifier: GPL-3.0-or-later
// CPU-only coverage of IndependentBinaryAuditor (ADR-052). No graphics device is created here.
//
// The combined M10 test ReadOnlyAuditOfHostD3d12BinariesAndStandaloneComparison also audits the
// installed host tools, but only when they exist and without saying so when they do not, and it
// then needs a D3D12 adapter for its second half. These tests make the audit visible on its own:
// one input that every build has, and an explicit skip when the optional host tools are absent.

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string_view>

#include "pz/app/independent_app_audit.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/exec/win32_shim_abi.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/system_services.hpp"

namespace {

class M10HostBinaryAuditTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto va_res = pz::memory::GuestVaManager::create(pz::memory::GuestVaConfig{}, budget_, phys_);
        ASSERT_TRUE(va_res.has_value());
        va_ = std::move(*va_res);
        loader_ = std::make_unique<pz::exec::ModuleLoader>(*va_, phys_, unwind_);
        engine_ = std::make_unique<pz::exec::ExecutionEngine>(*loader_, *va_);

        pz::kernel::KernelRuntimeConfig kcfg{};
        kcfg.sandbox_root = std::filesystem::path(PZ_PAYLOAD_DIR);
        auto krt_res = pz::kernel::KernelRuntime::create(kcfg, *va_, *loader_, *engine_);
        ASSERT_TRUE(krt_res.has_value());
        kernel_ = std::move(*krt_res);

        pz::exec::Win32ShimDeps deps{};
        deps.va_manager = va_.get();
        deps.physical_memory = &phys_;
        deps.budget_tracker = &budget_;
        deps.kernel_runtime = kernel_.get();
        deps.asset_fs = kernel_->filesystem();
        deps.system_info = &sys_info_;
        deps.enable_host_d3d12_com_bridge = true;
        auto shim_res = pz::exec::Win32ShimContext::create(deps);
        ASSERT_TRUE(shim_res.has_value());
        shim_ = std::move(*shim_res);
    }

    // Internal consistency every audit report must satisfy, whatever the binary.
    static void expect_consistent(const pz::app::PeAuditReport& rep) {
        EXPECT_TRUE(rep.readable);
        EXPECT_TRUE(rep.pe_parsed);
        EXPECT_GT(rep.file_size_bytes, 0u);
        EXPECT_GT(rep.total_import_modules, 0u);
        EXPECT_EQ(rep.import_modules.size(), rep.total_import_modules);
        EXPECT_EQ(rep.resolved_symbol_count + rep.unresolved_symbol_count, rep.total_import_symbols);
        std::uint64_t per_module_total = 0;
        for (const auto& mod : rep.import_modules) {
            EXPECT_EQ(mod.resolved_symbols + mod.unresolved_symbols, mod.total_symbols);
            per_module_total += mod.total_symbols;
        }
        EXPECT_EQ(per_module_total, rep.total_import_symbols);
    }

    static bool imports_module(const pz::app::PeAuditReport& rep, std::string_view name) {
        return std::any_of(rep.import_modules.begin(), rep.import_modules.end(), [name](const auto& mod) {
            return std::equal(mod.module_name.begin(), mod.module_name.end(), name.begin(), name.end(),
                              [](char a, char b) {
                                  const auto lower = [](char c) {
                                      return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
                                  };
                                  return lower(a) == lower(b);
                              });
        });
    }

    pz::memory::MemoryBudgetTracker budget_{pz::memory::MemoryBudgetConfig::series_s_pressure_profile()};
    pz::memory::PhysicalMemoryManager phys_{budget_};
    pz::exec::UnwindRegistry unwind_{};
    pz::services::SystemInfoService sys_info_{pz::services::SystemInfoConfig{
        .memory_profile = pz::memory::ConsoleMemoryProfile::SeriesS_7_6GB,
        .title_budget_bytes = 7'600'000'000ULL,
    }};
    std::unique_ptr<pz::memory::GuestVaManager> va_{};
    std::unique_ptr<pz::exec::ModuleLoader> loader_{};
    std::unique_ptr<pz::exec::ExecutionEngine> engine_{};
    std::unique_ptr<pz::kernel::KernelRuntime> kernel_{};
    std::unique_ptr<pz::exec::Win32ShimContext> shim_{};
};

// Always runs: the in-tree standalone D3D12 sample is built with every test build.
TEST_F(M10HostBinaryAuditTest, AuditsInTreeStandaloneSampleWithoutExecutingIt) {
    const auto exe = std::filesystem::path(PZ_PAYLOAD_DIR) / "standalone_win32_d3d12_app.exe";
    ASSERT_TRUE(std::filesystem::exists(exe));
    const auto size_before = std::filesystem::file_size(exe);
    const auto time_before = std::filesystem::last_write_time(exe);

    const auto rep = pz::app::IndependentBinaryAuditor::audit_host_binary_readonly(exe, *shim_, false);
    ASSERT_TRUE(rep.has_value()) << rep.error().message;
    expect_consistent(*rep);
    EXPECT_EQ(rep->file_size_bytes, size_before);
    EXPECT_TRUE(imports_module(*rep, "d3d12.dll"));
    EXPECT_TRUE(imports_module(*rep, "dxgi.dll"));
    EXPECT_GT(rep->resolved_symbol_count, 0u);

    // Read-only: the audited file is untouched.
    EXPECT_EQ(std::filesystem::file_size(exe), size_before);
    EXPECT_EQ(std::filesystem::last_write_time(exe), time_before);
}

TEST_F(M10HostBinaryAuditTest, MissingBinaryIsAnErrorNotAnEmptyReport) {
    const auto missing = std::filesystem::path(PZ_PAYLOAD_DIR) / "no_such_binary_for_audit.exe";
    ASSERT_FALSE(std::filesystem::exists(missing));
    const auto rep = pz::app::IndependentBinaryAuditor::audit_host_binary_readonly(missing, *shim_, false);
    EXPECT_FALSE(rep.has_value());
}

// The two Microsoft tools named by ADR-052 are optional host software. When neither is installed
// this test reports SKIPPED; it never passes without having audited something.
TEST_F(M10HostBinaryAuditTest, AuditsInstalledHostD3d12ToolsOrSkipsExplicitly) {
    const std::filesystem::path candidates[] = {
        std::filesystem::path(R"(C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\dxcapsviewer.exe)"),
        std::filesystem::path(R"(C:\Windows\System32\d3dconfig.exe)"),
    };
    std::size_t audited = 0;
    for (const auto& tool : candidates) {
        std::error_code ec;
        if (!std::filesystem::exists(tool, ec)) {
            continue;
        }
        const auto rep = pz::app::IndependentBinaryAuditor::audit_host_binary_readonly(tool, *shim_, false);
        ASSERT_TRUE(rep.has_value()) << tool.string() << ": " << rep.error().message;
        expect_consistent(*rep);
        ++audited;
    }
    if (audited == 0) {
        GTEST_SKIP() << "neither dxcapsviewer.exe nor d3dconfig.exe is installed on this host";
    }
    RecordProperty("audited_host_tools", static_cast<int>(audited));
}

}  // namespace
