// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <filesystem>

#include "pz/app/independent_app_audit.hpp"
#include "pz/app/m10_integrated_app.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/system_services.hpp"

namespace {

TEST(M10IndependentBinaryAndFlagshipTest, ReadOnlyAuditOfHostD3d12BinariesAndStandaloneComparison) {
    auto budget_cfg = pz::memory::MemoryBudgetConfig::series_s_pressure_profile();
    pz::memory::MemoryBudgetTracker budget(budget_cfg);
    pz::memory::PhysicalMemoryManager phys{budget};
    pz::memory::GuestVaConfig va_cfg{};
    auto va = *pz::memory::GuestVaManager::create(va_cfg, budget, phys);
    pz::exec::UnwindRegistry unwind{};
    pz::exec::ModuleLoader loader{*va, phys, unwind};
    pz::exec::ExecutionEngine engine{loader, *va};
    pz::kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = std::filesystem::path(PZ_PAYLOAD_DIR);
    auto krt = *pz::kernel::KernelRuntime::create(kcfg, *va, loader, engine);
    pz::services::SystemInfoService sys_info{pz::services::SystemInfoConfig{
        .memory_profile = pz::memory::ConsoleMemoryProfile::SeriesS_7_6GB,
        .title_budget_bytes = 7'600'000'000ULL,
    }};

    pz::exec::Win32ShimDeps deps{};
    deps.va_manager = va.get();
    deps.physical_memory = &phys;
    deps.budget_tracker = &budget;
    deps.kernel_runtime = krt.get();
    deps.asset_fs = krt->filesystem();
    deps.system_info = &sys_info;
    auto shim = *pz::exec::Win32ShimContext::create(deps);

    const std::filesystem::path dxcaps(R"(C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\dxcapsviewer.exe)");
    const std::filesystem::path d3dcfg(R"(C:\Windows\System32\d3dconfig.exe)");
    if (std::filesystem::exists(dxcaps)) {
        const auto rep = pz::app::IndependentBinaryAuditor::audit_host_binary_readonly(dxcaps, *shim, true);
        ASSERT_TRUE(rep.has_value());
        EXPECT_TRUE(rep->pe_parsed);
        EXPECT_GT(rep->total_import_modules, 0u);
        EXPECT_GT(rep->unresolved_symbol_count, 0u);
    }
    if (std::filesystem::exists(d3dcfg)) {
        const auto rep = pz::app::IndependentBinaryAuditor::audit_host_binary_readonly(d3dcfg, *shim, true);
        ASSERT_TRUE(rep.has_value());
        EXPECT_TRUE(rep->pe_parsed);
        EXPECT_GT(rep->total_import_modules, 0u);
    }

    const auto standalone_exe = std::filesystem::path(PZ_PAYLOAD_DIR) / "standalone_win32_d3d12_app.exe";
    ASSERT_TRUE(std::filesystem::exists(standalone_exe));
    const auto cmp = pz::app::IndependentBinaryAuditor::run_standalone_d3d12_comparison(standalone_exe);
    ASSERT_TRUE(cmp.has_value()) << cmp.error().message;
    EXPECT_TRUE(cmp->native_succeeded);
    EXPECT_TRUE(cmp->pz_succeeded) << cmp->detail;
    EXPECT_TRUE(cmp->checksums_match) << cmp->detail;
    EXPECT_NE(cmp->native_checksum, 0ULL);
    EXPECT_EQ(cmp->native_checksum, cmp->pz_checksum);
    // The sample imports D3D12CreateDevice (by ordinal) and a DXGI factory entry point.
    EXPECT_GE(cmp->d3d12_dxgi_resolved_imports, 2u);
}

TEST(M10IndependentBinaryAndFlagshipTest, IntegratedFlagshipSmokeWithDebugLayerAndGbvClean) {
    pz::app::M10FlagshipConfig cfg{};
    cfg.profile = "series_s";
    cfg.width = 512u;
    cfg.height = 512u;
    cfg.memory_target_mib = 512u;
    cfg.residency_cap_mib = 256u;
    cfg.headless_frames = 8u;
    cfg.enable_debug_layer = true;
    cfg.enable_gpu_validation = true;

    const auto summary = pz::app::M10IntegratedApp::run(cfg);
    EXPECT_TRUE(summary.passed) << summary.detail;
    EXPECT_EQ(summary.fallback_pso_substitutions, 0u);
    EXPECT_EQ(summary.d3d12_info_queue_errors, 0u);
    EXPECT_EQ(summary.device_lost_count, 0u);
    EXPECT_EQ(summary.audio_underruns, 0u);
    EXPECT_GT(summary.first_frame_non_black_pixels, 0u);
    EXPECT_GT(summary.raytracing_metrics.tlas_updates, 0u);
    EXPECT_GT(summary.raytracing_metrics.blas_compactions, 0u);
    EXPECT_GT(summary.raytracing_metrics.dispatch_rays_calls, 0u);
}

}  // namespace
