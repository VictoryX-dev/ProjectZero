// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/error.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/save_container.hpp"
#include "pz/services/system_services.hpp"

namespace pz::m8::tests {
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

TEST(M8ExeImportsSaveDiagTest, SaveContainerAtomicCommitCorruptionQuotaAndPathTraversal) {
    const auto save_root = std::filesystem::temp_directory_path() / "pz_m8_save_test";
    std::error_code ec;
    std::filesystem::remove_all(save_root, ec);

    services::SaveQuotaConfig quota{};
    quota.max_container_bytes = 4096ULL;
    quota.max_blobs_per_container = 4u;
    quota.max_blob_bytes = 2048ULL;
    auto svc_res = services::SaveContainerService::create(save_root, quota);
    ASSERT_TRUE(svc_res.has_value()) << svc_res.error().message;
    auto svc = std::move(*svc_res);

    const std::vector<std::byte> payload{
        std::byte{0x50}, std::byte{0x5A}, std::byte{0x4D}, std::byte{0x38},
        std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE}, std::byte{0xEF},
    };
    ASSERT_TRUE(svc->write_blob("slot0", "checkpoint.bin", payload).has_value());

    const auto read_back = svc->read_blob("slot0", "checkpoint.bin");
    ASSERT_TRUE(read_back.has_value()) << read_back.error().message;
    EXPECT_EQ(*read_back, payload);

    // Path traversal / ADS rejections
    EXPECT_FALSE(svc->write_blob("../escape", "a.bin", payload).has_value());
    EXPECT_FALSE(svc->write_blob("slot0", "bad:stream", payload).has_value());

    // Quota enforcement (> max_blob_bytes)
    std::vector<std::byte> too_big(4096u, std::byte{0xAA});
    EXPECT_FALSE(svc->write_blob("slot0", "big.bin", too_big).has_value());

    // Simulate bit-rot inside committed file -> FNV-1a64 CRC check must fail deterministically
    const auto blob_path = svc->canonical_save_root() / "slot0" / "checkpoint.bin.pzsv";
    {
        std::fstream f(blob_path, std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(f.is_open());
        f.seekp(-1, std::ios::end);
        char last = 0;
        f.read(&last, 1);
        f.seekp(-1, std::ios::end);
        last ^= 0x55;
        f.write(&last, 1);
    }
    const auto corrupted = svc->read_blob("slot0", "checkpoint.bin");
    ASSERT_FALSE(corrupted.has_value());
    EXPECT_EQ(corrupted.error().category, core::ErrorCategory::InvalidState);
    EXPECT_GE(svc->metrics().corruptions_detected, 1u);

    // SystemInfoService sanity
    services::SystemInfoService sys_info{};
    const auto snap = sys_info.query();
    EXPECT_EQ(snap.memory_profile, memory::ConsoleMemoryProfile::SeriesX_13_5GB);
    EXPECT_EQ(snap.title_budget_bytes, 13'500'000'000ULL);
    EXPECT_EQ(snap.locale, "en-US");
    EXPECT_GT(snap.qpc_frequency, 0u);

    svc.reset();
    std::filesystem::remove_all(save_root, ec);
}

TEST(M8ExeImportsSaveDiagTest, IllegalInstructionUd2CapturedIntoCompatibilityDiagnostics) {
    auto& diag = core::CompatibilityDiagnostics::instance();
    diag.clear();

    const auto dll_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m8_illegal_insn.dll";
    const auto bytes = read_binary_file(dll_path);
    ASSERT_FALSE(bytes.empty()) << "Missing payload: " << dll_path;

    memory::MemoryBudgetTracker budget{memory::MemoryBudgetConfig::series_x_pressure_profile()};
    memory::PhysicalMemoryManager phys{budget};
    memory::GuestVaConfig va_cfg{};
    va_cfg.aperture_size = memory::binary_mib(32);
    va_cfg.mode = memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *memory::GuestVaManager::create(va_cfg, budget, phys);
    exec::UnwindRegistry unwind{};
    exec::ModuleLoader loader{*va, phys, unwind};
    exec::ExecutionEngine engine{loader, *va};

    exec::HostImportRegistry imports{};
    auto mod = *loader.load_module(bytes, imports);
    auto fn = *loader.resolve_export(mod, "pz_m8_trigger_ud2");

    const auto seh = engine.invoke_seh_guarded(mod, fn, 0, 0);
    ASSERT_TRUE(seh.has_value()) << seh.error().message;
    EXPECT_TRUE(seh->faulted);
    EXPECT_EQ(seh->exception_code, 0xC000001Du);  // EXCEPTION_ILLEGAL_INSTRUCTION
    EXPECT_TRUE(seh->is_unsupported_cpu_instruction);
    EXPECT_GT(seh->faulting_rva, 0u);
    ASSERT_GE(seh->faulting_instruction_byte_count, 2u);
    EXPECT_EQ(seh->faulting_instruction_bytes[0], 0x0Fu);
    EXPECT_EQ(seh->faulting_instruction_bytes[1], 0x0Bu);

    EXPECT_GE(diag.category_count(core::DiagnosticCategory::UnsupportedCpuInstruction), 1u);
    const std::string json = diag.export_diagnostics_json();
    EXPECT_NE(json.find("UnsupportedCpuInstruction"), std::string::npos);

    EXPECT_TRUE(loader.unload_module(mod).has_value());
}

TEST(M8ExeImportsSaveDiagTest, ExeAndGuestDllOrdinalImportsAndDependencyPinning) {
    exec::StaticTlsSlotBank::instance().set_donor_search_directory(PZ_TLS_DONOR_DIR);
    auto& diag = core::CompatibilityDiagnostics::instance();
    diag.clear();

    const auto eng_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m8_engine_lib.dll";
    const auto exe_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m8_complex_app.exe";
    const auto eng_bytes = read_binary_file(eng_path);
    const auto exe_bytes = read_binary_file(exe_path);
    ASSERT_FALSE(eng_bytes.empty()) << "Missing: " << eng_path;
    ASSERT_FALSE(exe_bytes.empty()) << "Missing: " << exe_path;

    const auto eng_pe = exec::parse_pe_image(eng_bytes);
    const auto exe_pe = exec::parse_pe_image(exe_bytes);
    ASSERT_TRUE(eng_pe.has_value());
    ASSERT_TRUE(exe_pe.has_value());
    EXPECT_TRUE(eng_pe->is_dll);
    EXPECT_FALSE(exe_pe->is_dll);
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

    exec::HostImportRegistry imports{};
    // Register minimal pz_guest_imports stubs for linking
    auto noop_u64 = +[]() -> std::uint64_t { return 0ULL; };
    for (const char* sym : {
             "pz_guest_poll_gamepad",
             "pz_guest_submit_audio_frames",
             "pz_k_report_checksum",
         }) {
        ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", sym, noop_u64).has_value());
    }

    const auto eng_mod = *loader.load_module(eng_bytes, imports);
    const auto exported = loader.export_module_symbols_to_registry(
        eng_mod, "payload_m8_engine_lib.dll", imports);
    ASSERT_TRUE(exported.has_value()) << exported.error().message;
    EXPECT_GE(*exported, 6u);

    // Direct ordinal resolution on provider DLL
    const auto ord1 = loader.resolve_export_by_ordinal(eng_mod, 1u);
    ASSERT_TRUE(ord1.has_value());

    // Loading .exe with allow_ordinal_imports = false must fail deterministically
    {
        exec::ModuleLoadOptions bad_opt{};
        bad_opt.allow_ordinal_imports = false;
        EXPECT_FALSE(loader.load_module(exe_bytes, imports, bad_opt).has_value());
    }

    // Loading .exe with allow_ordinal_imports = true and dependency pinning succeeds
    exec::ModuleLoadOptions exe_opt{};
    exe_opt.allow_ordinal_imports = true;
    exe_opt.allow_static_tls = true;
    exe_opt.required_guest_modules = {eng_mod};
    const auto exe_mod_res = loader.load_module(exe_bytes, imports, exe_opt);
    ASSERT_TRUE(exe_mod_res.has_value()) << exe_mod_res.error().message;
    const auto exe_mod = *exe_mod_res;

    // Provider DLL cannot be unloaded while dependent .exe is loaded
    const auto pin_err = loader.unload_module(eng_mod);
    ASSERT_FALSE(pin_err.has_value());
    EXPECT_EQ(pin_err.error().category, core::ErrorCategory::InvalidState);

    // Unload .exe first, then provider DLL succeeds
    ASSERT_TRUE(loader.unload_module(exe_mod).has_value());
    ASSERT_TRUE(loader.unload_module(eng_mod).has_value());
}

}  // namespace
}  // namespace pz::m8::tests
