// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/error.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/exec/win32_shim_abi.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/input_service.hpp"
#include "pz/services/save_container.hpp"
#include "pz/services/system_services.hpp"

namespace pz::m9::tests {
namespace {

[[nodiscard]] std::vector<std::byte> read_binary_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const auto sz = in.tellg();
    if (sz <= 0) return {};
    in.seekg(0, std::ios::beg);
    std::vector<std::byte> out(static_cast<std::size_t>(sz));
    in.read(reinterpret_cast<char*>(out.data()), sz);
    return out;
}

TEST(M9PeDelayForwardWin32Test, ForwarderCycleDetectionAndDelayLoadWithWin32Shim) {
    exec::StaticTlsSlotBank::instance().set_donor_search_directory(PZ_TLS_DONOR_DIR);
    core::CompatibilityDiagnostics::instance().clear();

    // 1. Forwarder cycle detection (depth > 8 or cycle -> InvalidArgument + UnsupportedPeFeature)
    {
        exec::HostImportRegistry cyc{};
        ASSERT_TRUE(cyc.register_forwarder("a.dll", "FnA", "b.dll", "FnB").has_value());
        ASSERT_TRUE(cyc.register_forwarder("b.dll", "FnB", "a.dll", "FnA").has_value());
        const auto r = cyc.resolve("a.dll", "FnA");
        ASSERT_FALSE(r.has_value());
        EXPECT_EQ(r.error().category, core::ErrorCategory::InvalidArgument);
    }

    // 2. Load external_render_bridge.dll -> external_forwarder_api.dll -> external_untailored_app.exe
    const auto scratch = std::filesystem::temp_directory_path() / "pz_m9_pe_shim_test";
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(scratch / "assets" / "shaders", ec);
    std::filesystem::create_directories(scratch / "saves", ec);

    // Put dummy shader files into sandboxed assets/shaders for ext_read_dxil_asset test
    {
        std::ofstream f(scratch / "assets" / "shaders" / "m9_external_bindless_sm66_vs.dxil", std::ios::binary);
        f.write("DXBC_DUMMY_VS", 13);
    }

    const auto bridge_bytes = read_binary_file(std::filesystem::path(PZ_PAYLOAD_DIR) / "external_render_bridge.dll");
    const auto fwd_bytes = read_binary_file(std::filesystem::path(PZ_PAYLOAD_DIR) / "external_forwarder_api.dll");
    const auto exe_bytes = read_binary_file(std::filesystem::path(PZ_PAYLOAD_DIR) / "external_untailored_app.exe");
    ASSERT_FALSE(bridge_bytes.empty());
    ASSERT_FALSE(fwd_bytes.empty());
    ASSERT_FALSE(exe_bytes.empty());

    const auto fwd_pe = exec::parse_pe_image(fwd_bytes);
    const auto exe_pe = exec::parse_pe_image(exe_bytes);
    ASSERT_TRUE(fwd_pe.has_value());
    ASSERT_TRUE(exe_pe.has_value());
    EXPECT_TRUE(fwd_pe->features.has_forwarded_exports);
    EXPECT_TRUE(exe_pe->features.has_delay_imports);
    EXPECT_FALSE(exe_pe->features.supported_for_execution);  // M3 regression guard preserved!
    EXPECT_TRUE(exe_pe->features.supported_with_extended_loader);

    memory::MemoryBudgetTracker budget{memory::MemoryBudgetConfig::series_x_pressure_profile()};
    memory::PhysicalMemoryManager phys{budget};
    memory::GuestVaConfig va_cfg{};
    va_cfg.aperture_size = memory::binary_mib(64);
    va_cfg.mode = memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *memory::GuestVaManager::create(va_cfg, budget, phys);
    exec::UnwindRegistry unwind{};
    exec::ModuleLoader loader{*va, phys, unwind};
    exec::ExecutionEngine engine{loader, *va};

    kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = scratch / "assets";
    auto krt = *kernel::KernelRuntime::create(kcfg, *va, loader, engine);
    auto save_svc = *services::SaveContainerService::create(scratch / "saves");
    services::SystemInfoService sys_info{};
    auto input_svc = *services::InputService::create(services::InputServiceConfig{
        .backend = services::InputBackendMode::SyntheticScripted,
    });

    exec::Win32ShimDeps deps{};
    deps.va_manager = va.get();
    deps.physical_memory = &phys;
    deps.budget_tracker = &budget;
    deps.kernel_runtime = krt.get();
    deps.asset_fs = krt->filesystem();
    deps.save_service = save_svc.get();
    deps.system_info = &sys_info;
    deps.input_service = input_svc.get();

    auto shim = *exec::Win32ShimContext::create(deps);
    exec::HostImportRegistry imports{};
    ASSERT_TRUE(shim->register_into(imports).has_value());
    exec::Win32ShimContext::ScopedActiveContext active_shim{*shim};

    const auto bridge_mod = *loader.load_module(bridge_bytes, imports);
    ASSERT_TRUE(loader.export_module_symbols_to_registry(
        bridge_mod, "external_render_bridge.dll", imports).has_value());

    exec::ModuleLoadOptions fwd_opt{};
    fwd_opt.allow_forwarded_exports = true;
    fwd_opt.required_guest_modules = {bridge_mod};
    const auto fwd_mod = *loader.load_module(fwd_bytes, imports, fwd_opt);
    ASSERT_TRUE(loader.export_module_symbols_to_registry(
        fwd_mod, "external_forwarder_api.dll", imports).has_value());

    // Without allow_delay_imports=true, .exe must fail deterministically
    {
        exec::ModuleLoadOptions no_delay{};
        no_delay.allow_delay_imports = false;
        EXPECT_FALSE(loader.load_module(exe_bytes, imports, no_delay).has_value());
    }

    exec::ModuleLoadOptions exe_opt{};
    exe_opt.allow_delay_imports = true;
    exe_opt.allow_forwarded_exports = true;
    exe_opt.allow_static_tls = true;
    exe_opt.required_guest_modules = {fwd_mod};
    const auto exe_mod = *loader.load_module(exe_bytes, imports, exe_opt);

    // Execute entry point -> exercises HeapAlloc, VirtualAlloc, SRWLock, Event, QPC, delay-IAT ExtApiInit!
    const auto backing = *phys.allocate(memory::PhysicalBackingDesc{
        .size = memory::binary_kib(256), .max_access = platform::vm::PageAccess::ReadWrite});
    const auto va_h = *va->reserve(memory::VaReserveParams{memory::binary_kib(256), core::GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(va_h, core::ByteSize{0}, memory::binary_kib(256), backing,
        core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value());
    auto* arena = static_cast<std::byte*>(va->query_allocation(va_h)->host_base.as_ptr());

    struct ExtAppContext {
        std::uint64_t magic;
        std::uint32_t bridge_magic;
        std::uint32_t tls_attach_count;
        std::uint64_t heap_alloc_ptr;
        std::uint64_t vm_alloc_ptr;
        std::uint64_t qpc_freq;
        std::uint64_t qpc_start;
        std::uint64_t tick_fn_addr;
        std::uint64_t build_assets_fn_addr;
        std::uint64_t save_roundtrip_fn_addr;
        std::uint64_t read_dxil_fn_addr;
    };
    auto* ctx = reinterpret_cast<ExtAppContext*>(arena);
    const auto seh = engine.invoke_entry_point_seh_guarded(
        exe_mod, reinterpret_cast<std::uintptr_t>(ctx), 0);
    ASSERT_TRUE(seh.has_value());
    EXPECT_FALSE(seh->faulted);
    EXPECT_EQ(ctx->magic, 0x4558543941505031ULL);
    EXPECT_EQ(ctx->bridge_magic, 0x45585439u);  // Forwarded + Delay-Loaded!
    EXPECT_GT(ctx->qpc_freq, 0u);
    EXPECT_NE(ctx->heap_alloc_ptr, 0u);
    EXPECT_NE(ctx->vm_alloc_ptr, 0u);

    // Sandboxed CreateFileW + ReadFile (assets/) and WriteFile + ReadFile (saves/)
    auto* io_buf = reinterpret_cast<std::uint8_t*>(arena + 4096u);
    const auto dxil_bytes_read = *engine.invoke<std::uint32_t>(
        exe_mod, core::GuestVirtAddr{ctx->read_dxil_fn_addr}, 0u, io_buf, 4096u);
    EXPECT_EQ(dxil_bytes_read, 13u);

    const auto save_crc = *engine.invoke<std::uint64_t>(
        exe_mod, core::GuestVirtAddr{ctx->save_roundtrip_fn_addr}, 0xCAFEBABE12345678ULL, 42ULL);
    EXPECT_NE(save_crc, 0ULL);

    const auto sm = shim->metrics();
    EXPECT_GE(sm.heap_alloc_calls, 1u);
    EXPECT_GE(sm.virtual_alloc_calls, 1u);
    EXPECT_GE(sm.sync_calls, 1u);
    EXPECT_GE(sm.file_open_calls, 2u);
    EXPECT_EQ(sm.heap_live_bytes, 0u);
    EXPECT_EQ(sm.virtual_live_bytes, 0u);

    // Dependency DAG unload enforcement
    EXPECT_FALSE(loader.unload_module(fwd_mod).has_value());
    EXPECT_TRUE(loader.unload_module(exe_mod).has_value());
    EXPECT_TRUE(loader.unload_module(fwd_mod).has_value());
    EXPECT_TRUE(loader.unload_module(bridge_mod).has_value());

    shim->shutdown();
    EXPECT_TRUE(va->unmap_range(va_h, core::ByteSize{0}, memory::binary_kib(256)).has_value());
    EXPECT_TRUE(va->release(va_h).has_value());
    EXPECT_TRUE(phys.release(backing).has_value());
    EXPECT_TRUE(krt->shutdown().has_value());
    std::filesystem::remove_all(scratch, ec);
}

}  // namespace
}  // namespace pz::m9::tests
