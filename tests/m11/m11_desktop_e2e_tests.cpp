// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-D end-to-end: the freestanding guest EXE m11_desktop_triangle_app.exe (zero pz headers,
// no CRT, plain Win32 + D3D12 + D3DCompile) is loaded by ModuleLoader with Win32ShimContext,
// WindowProvider and DxgiBridge, runs its own GetMessage loop and renders a vertex-coloured
// triangle from WM_PAINT. Frames are captured at the presentation boundary.

#include <gtest/gtest.h>

#include <windows.h>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include <cstddef>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "m11_desktop_test_support.hpp"
#include "pz/abi/dxgi_bridge.hpp"
#include "pz/abi/window_provider.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/exec/win32_shim_abi.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/system_services.hpp"

namespace pz::abi::test {
namespace {

constexpr std::uint64_t kFrames = 6;
constexpr std::uint32_t kSize = 256;

std::filesystem::path guest_exe() {
    return std::filesystem::path(PZ_PAYLOAD_DIR) / "m11_desktop_triangle_app.exe";
}

bool debug_layer_available() {
    Microsoft::WRL::ComPtr<ID3D12Debug> dbg;
    return SUCCEEDED(::D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)));
}

// Top-level windows of this process (ctest runs other test processes concurrently) with a class.
std::size_t own_windows_of_class(const wchar_t* cls) {
    struct Ctx {
        const wchar_t* cls;
        std::size_t n;
    } ctx{cls, 0};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            wchar_t name[128] = {};
            if (pid == GetCurrentProcessId() && GetClassNameW(h, name, 128) > 0 && std::wcscmp(name, c->cls) == 0) {
                ++c->n;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.n;
}

struct GuestRun {
    bool executed{false};
    std::string detail{};
    std::uint64_t rc{~0ull};
    std::vector<FrameCapture> captures{};
    InfoQueueSnapshot snapshot{};
    DxgiBridgeCounters counters{};
    WindowProviderStats window_stats{};
    std::vector<LedgerEntry> ledger{};
};

GuestRun run_guest(bool debug_layer, bool gpu_based_validation) {
    GuestRun out{};
    std::ifstream in(guest_exe(), std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        out.detail = "guest exe not found";
        return out;
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(in.tellg()));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));

    auto budget_cfg = memory::MemoryBudgetConfig::series_s_pressure_profile();
    memory::MemoryBudgetTracker budget(budget_cfg);
    memory::PhysicalMemoryManager phys{budget};
    memory::GuestVaConfig va_cfg{};
    va_cfg.mode = memory::AddressingMode::DirectIdentity;
    auto va = memory::GuestVaManager::create(va_cfg, budget, phys);
    if (!va.has_value()) {
        out.detail = "GuestVaManager::create failed";
        return out;
    }
    exec::UnwindRegistry unwind{};
    exec::ModuleLoader loader{**va, phys, unwind};
    exec::ExecutionEngine engine{loader, **va};

    auto process = TestProcess::create(WindowMode::Headless);
    kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = process->root();
    auto krt = kernel::KernelRuntime::create(kcfg, **va, loader, engine);
    if (!krt.has_value()) {
        out.detail = "KernelRuntime::create failed";
        return out;
    }
    services::SystemInfoService sys_info{services::SystemInfoConfig{
        .memory_profile = memory::ConsoleMemoryProfile::SeriesS_7_6GB,
        .title_budget_bytes = 7'600'000'000ULL,
    }};
    exec::Win32ShimDeps deps{};
    deps.va_manager = va->get();
    deps.physical_memory = &phys;
    deps.budget_tracker = &budget;
    deps.kernel_runtime = krt->get();
    deps.asset_fs = (*krt)->filesystem();
    deps.system_info = &sys_info;
    deps.enable_host_d3d12_com_bridge = true;  // Real OS events for fence waits.
    auto shim = exec::Win32ShimContext::create(deps);
    if (!shim.has_value()) {
        out.detail = "Win32ShimContext::create failed";
        return out;
    }
    exec::HostImportRegistry imports{};
    if (!(*shim)->register_into(imports).has_value()) {
        out.detail = "register_into failed";
        return out;
    }

    CaptureCollector captures;
    TestLedger ledger;
    auto windows = WindowProvider::create();
    DxgiBridgeConfig cfg{};
    cfg.enable_debug_layer = debug_layer;
    cfg.enable_gpu_based_validation = gpu_based_validation;
    cfg.capture.present_indices = {0, 3};
    cfg.capture_sink = &captures;
    if (!windows.has_value()) {
        out.detail = "WindowProvider::create failed";
        return out;
    }
    auto bridge = DxgiBridge::create(cfg, windows->get());
    if (!bridge.has_value()) {
        out.detail = "DxgiBridge::create failed";
        return out;
    }
    // Providers attach after the shim: the registry keeps the last registration.
    const AbiProviderContext ctx{&imports, &ledger, process.get()};
    if (!(*windows)->attach(ctx).has_value() || !(*bridge)->attach(ctx).has_value()) {
        out.detail = "provider attach failed";
        return out;
    }

    {
        exec::Win32ShimContext::ScopedActiveContext active{**shim};
        exec::ModuleLoadOptions mopt{};
        mopt.allow_ordinal_imports = true;  // d3d12.lib imports D3D12CreateDevice by ordinal 101.
        mopt.allow_delay_imports = true;
        mopt.allow_forwarded_exports = true;
        mopt.allow_static_tls = true;
        auto mod = loader.load_module(bytes, imports, mopt);
        if (!mod.has_value()) {
            out.detail = "load_module failed: " + std::string(mod.error().message);
        } else {
            if (auto info = loader.query_module(*mod); info.has_value()) {
                process->set_image_base(static_cast<std::uintptr_t>(info->actual_host_base.value()));
            }
            auto fn = loader.resolve_export(*mod, "M11DesktopTriangleRun");
            if (!fn.has_value()) {
                out.detail = "export not found";
            } else {
                auto r = engine.invoke<std::uint64_t>(*mod, core::GuestVirtAddr{fn->value()}, kFrames);
                if (r.has_value()) {
                    out.executed = true;
                    out.rc = *r;
                } else {
                    out.detail = "invoke failed: " + std::string(r.error().message);
                }
            }
        }
    }

    out.snapshot = (*bridge)->info_queue_snapshot();
    (*bridge)->on_guest_process_exit();
    (*windows)->on_guest_process_exit();
    out.counters = (*bridge)->counters();
    out.window_stats = (*windows)->stats();
    out.captures = captures.captures();
    out.ledger = ledger.entries();
    drain_thread_messages();
    return out;
}

void expect_triangle(const FrameCapture& cap) {
    ASSERT_EQ(cap.width, kSize);
    ASSERT_EQ(cap.height, kSize);
    ASSERT_EQ(cap.dxgi_format, static_cast<std::uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM));
    ASSERT_EQ(cap.rgba8.size(), std::size_t{kSize} * kSize * 4u);
    EXPECT_EQ(cap.fnv1a64, fnv1a64(cap.rgba8));
    // Clear colour (0, 0.2, 0.4, 1) at the corners.
    for (const auto [x, y] : {std::pair{0u, 0u}, std::pair{kSize - 1u, 0u}, std::pair{0u, kSize - 1u},
                              std::pair{kSize - 1u, kSize - 1u}}) {
        const Rgba p = pixel(cap, x, y);
        EXPECT_EQ(p.r, 0) << x << "," << y;
        EXPECT_EQ(p.g, 51) << x << "," << y;
        EXPECT_EQ(p.b, 102) << x << "," << y;
        EXPECT_EQ(p.a, 255) << x << "," << y;
    }
    // Centroid: the three vertex colours blend to roughly equal thirds.
    const Rgba c = pixel(cap, 128, 149);
    EXPECT_NEAR(c.r, 85, 20);
    EXPECT_NEAR(c.g, 85, 20);
    EXPECT_NEAR(c.b, 85, 20);
    EXPECT_EQ(c.a, 255);
    // Near each vertex its own colour dominates.
    const Rgba top = pixel(cap, 128, 80);
    EXPECT_GT(top.r, 180);
    EXPECT_LT(top.g, 60);
    EXPECT_LT(top.b, 60);
    const Rgba right = pixel(cap, 180, 186);
    EXPECT_GT(right.g, 180);
    EXPECT_LT(right.r, 60);
    EXPECT_LT(right.b, 60);
    const Rgba left = pixel(cap, 76, 186);
    EXPECT_GT(left.b, 180);
    EXPECT_LT(left.r, 60);
    EXPECT_LT(left.g, 60);
}

void expect_clean_run(const GuestRun& run, bool debug_layer) {
    ASSERT_TRUE(run.executed) << run.detail;
    ASSERT_EQ(run.rc, 0u) << "guest failed at stage " << run.rc;

    ASSERT_EQ(run.captures.size(), 2u);
    EXPECT_EQ(run.captures[0].present_index, 0u);
    EXPECT_EQ(run.captures[1].present_index, 3u);
    for (const auto& cap : run.captures) {
        expect_triangle(cap);
    }
    EXPECT_EQ(run.captures[0].fnv1a64, run.captures[1].fnv1a64);

    const auto& c = run.counters;
    EXPECT_EQ(c.factories_created, 1u);
    EXPECT_EQ(c.devices_created, 1u);
    EXPECT_EQ(c.swapchains_created, 1u);
    EXPECT_EQ(c.shader_compiles_succeeded, 2u);
    EXPECT_EQ(c.shader_compiles_failed, 0u);
    EXPECT_EQ(c.presents, kFrames);
    EXPECT_EQ(c.present_failures, 0u);
    EXPECT_EQ(c.captures_delivered, 2u);
    EXPECT_EQ(c.captures_skipped, 0u);
    EXPECT_EQ(c.sandbox_rejections, 0u);
    // Nothing left behind.
    EXPECT_EQ(c.live_factory_proxies, 0u);
    EXPECT_EQ(c.live_swapchain_proxies, 0u);
    EXPECT_EQ(c.detached_proxy_shells, 0u);

    const auto& w = run.window_stats;
    EXPECT_EQ(w.windows_created, 1u);
    EXPECT_EQ(w.windows_destroyed, 1u);
    EXPECT_EQ(w.classes_registered, 1u);
    EXPECT_EQ(w.classes_unregistered, 1u);
    EXPECT_EQ(w.live_windows, 0u);
    EXPECT_EQ(w.live_classes, 0u);
    EXPECT_EQ(w.leaked_at_exit, 0u);
    EXPECT_GE(w.synthesized_paints, kFrames);  // Every frame was driven by WM_PAINT.
    EXPECT_EQ(w.rejected_calls, 1u);           // LoadIconW(guest hInstance) - deliberate.
    EXPECT_EQ(own_windows_of_class(L"ProjectZeroM11DesktopTriangle"), 0u);

    if (debug_layer) {
        const auto& s = run.snapshot;
        EXPECT_TRUE(s.available);
        EXPECT_EQ(s.error, 0u) << (s.first_errors.empty() ? std::string() : s.first_errors.front());
        EXPECT_EQ(s.corruption, 0u);
        EXPECT_GE(s.pipeline_state_creations, 1u);
    }

    // The guest's imports were all served by the providers' ledgers.
    bool ordinal_101 = false;
    for (const auto& e : run.ledger) {
        if (e.by_ordinal && e.ordinal == 101u) {
            ordinal_101 = e.disposition == ImportDisposition::Interposed;
        }
    }
    EXPECT_TRUE(ordinal_101);
}

TEST(M11DesktopEndToEnd, GuestTriangleIsDeterministicUnderTheDebugLayer) {
    ASSERT_TRUE(std::filesystem::exists(guest_exe())) << guest_exe().string();
    if (!debug_layer_available()) {
        GTEST_SKIP() << "D3D12 debug layer (Graphics Tools) not installed";
    }
    const GuestRun first = run_guest(true, false);
    expect_clean_run(first, true);
    const GuestRun second = run_guest(true, false);
    expect_clean_run(second, true);
    ASSERT_FALSE(first.captures.empty());
    ASSERT_FALSE(second.captures.empty());
    EXPECT_EQ(first.captures[0].fnv1a64, second.captures[0].fnv1a64);
    EXPECT_EQ(first.captures[1].fnv1a64, second.captures[1].fnv1a64);
}

TEST(M11DesktopEndToEnd, GuestTriangleRendersUnderGpuBasedValidation) {
    ASSERT_TRUE(std::filesystem::exists(guest_exe())) << guest_exe().string();
    if (!debug_layer_available()) {
        GTEST_SKIP() << "D3D12 debug layer (Graphics Tools) not installed";
    }
    const GuestRun run = run_guest(true, true);
    expect_clean_run(run, true);
}

TEST(M11DesktopEndToEnd, GuestTriangleRendersWithoutTheDebugLayer) {
    ASSERT_TRUE(std::filesystem::exists(guest_exe())) << guest_exe().string();
    const GuestRun run = run_guest(false, false);
    expect_clean_run(run, false);
}

}  // namespace
}  // namespace pz::abi::test
