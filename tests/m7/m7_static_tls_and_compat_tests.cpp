// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <vector>

#include "pz/core/compatibility_matrix.hpp"
#include "pz/core/error.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/kernel/guest_thread.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

namespace pz::m7::tests {
namespace {

[[nodiscard]] std::vector<std::byte> read_binary_file(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return {};
    }
    const auto sz = static_cast<std::size_t>(ifs.tellg());
    std::vector<std::byte> out(sz);
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz));
    return out;
}

TEST(M7StaticTlsAndCompatTest, CompatibilityMatrixCoversAllSevenDomainsAndRejections) {
    const auto entries = core::query_compatibility_matrix();
    ASSERT_FALSE(entries.empty());

    std::set<core::CompatibilityDomain> domains;
    std::uint32_t rejected_count = 0;
    std::uint32_t deferred_count = 0;

    for (const auto& e : entries) {
        EXPECT_FALSE(e.id.empty());
        EXPECT_FALSE(e.feature_name.empty());
        EXPECT_FALSE(e.notes.empty());
        domains.insert(e.domain);
        if (e.support_level == core::CompatibilitySupportLevel::DeterministicallyRejected) {
            ++rejected_count;
            EXPECT_NE(e.rejection_category, core::ErrorCategory::None) << e.id;
            EXPECT_FALSE(e.verified_by_test.empty()) << e.id;
        }
        if (e.support_level == core::CompatibilitySupportLevel::DeferredToFutureMilestone) {
            ++deferred_count;
            EXPECT_NE(e.rejection_category, core::ErrorCategory::None) << e.id;
        }
    }

    EXPECT_EQ(domains.size(), 7u);
    EXPECT_GE(rejected_count, 5u);
    EXPECT_GE(deferred_count, 1u);
    EXPECT_NE(core::find_compatibility_feature(entries.front().id), nullptr);
    EXPECT_EQ(core::find_compatibility_feature("non_existent_feature_id_xyz"), nullptr);
}

// Until ADR-060 this test was MalformedTlsRejectedAndWellFormedMultiThreadStaticTlsWorks: the Milestone 4
// payload (template in the middle of .rdata) had to be rejected. ADR-060 accepts that layout. What is
// still rejected is covered by pz_m11_tls_tests: M11TlsRules.*; the opt-out rejection stays below.
TEST(M7StaticTlsAndCompatTest, MidSectionTlsAcceptedAndWellFormedMultiThreadStaticTlsWorks) {
    exec::StaticTlsSlotBank::instance().set_donor_search_directory(PZ_TLS_DONOR_DIR);

    const auto good_bytes = read_binary_file(std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m7_static_tls.dll");
    ASSERT_FALSE(good_bytes.empty());
    const auto bad_bytes = read_binary_file(std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_tls_static_rejected.dll");
    ASSERT_FALSE(bad_bytes.empty());

    // 1. PeParser accepts a dedicated .tls section and, since ADR-060, a template merged into .rdata
    const auto good_pe = exec::parse_pe_image(good_bytes);
    ASSERT_TRUE(good_pe.has_value()) << good_pe.error().message;
    EXPECT_TRUE(good_pe->tls.present);
    EXPECT_TRUE(good_pe->tls.well_formed_for_static_tls) << good_pe->tls.tls_rejection_reason;
    EXPECT_TRUE(good_pe->features.supported_for_execution);

    const auto bad_pe = exec::parse_pe_image(bad_bytes);
    ASSERT_TRUE(bad_pe.has_value()) << bad_pe.error().message;
    EXPECT_TRUE(bad_pe->tls.present);
    EXPECT_TRUE(bad_pe->tls.well_formed_for_static_tls);
    EXPECT_TRUE(bad_pe->features.supported_for_execution);

    // 2. Setup execution + kernel runtime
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

    kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = std::filesystem::temp_directory_path();
    auto krt = *kernel::KernelRuntime::create(kcfg, *va, loader, engine);

    exec::HostImportRegistry imports{};

    // The Milestone 4 payload (mid-section template; file name is historical) loads since ADR-060
    {
        auto bad_mod = loader.load_module(bad_bytes, imports);
        ASSERT_TRUE(bad_mod.has_value()) << bad_mod.error().message;
        EXPECT_TRUE(loader.unload_module(*bad_mod).has_value());
    }

    // Opt-out allow_static_tls = false must also reject well-formed static TLS
    {
        exec::ModuleLoadOptions opt{};
        opt.allow_static_tls = false;
        auto opt_mod = loader.load_module(good_bytes, imports, opt);
        ASSERT_FALSE(opt_mod.has_value());
        EXPECT_EQ(opt_mod.error().category, core::ErrorCategory::UnsupportedFeature);
    }

    // Load well-formed static-TLS module with forced relocation
    exec::ModuleLoadOptions reloc_opt{};
    reloc_opt.prefer_preferred_base = false;
    reloc_opt.allow_relocation = true;
    auto mod_res = loader.load_module(good_bytes, imports, reloc_opt);
    ASSERT_TRUE(mod_res.has_value()) << mod_res.error().message;
    const exec::ModuleHandle mod = *mod_res;

    const auto mod_info = loader.query_module(mod);
    ASSERT_TRUE(mod_info.has_value());
    EXPECT_TRUE(mod_info->has_static_tls);
    EXPECT_GT(mod_info->total_tls_bytes, 0u);

    auto entry_fn = loader.resolve_export(mod, "pz_m7_tls_exercise");
    ASSERT_TRUE(entry_fn.has_value());
    auto counts_fn = loader.resolve_export(mod, "pz_m7_tls_get_callback_counts");
    ASSERT_TRUE(counts_fn.has_value());

    struct PzM7TlsExerciseResult {
        std::uint64_t initial_scalar;
        std::uint64_t mutated_scalar;
        std::uint64_t simd_addr_mod64;
        std::uint64_t simd_xor_sum;
        std::uint64_t zero_tail_nonzero_count;
        std::uint32_t tls_index_value;
        std::uint32_t proc_attach_count;
        std::uint32_t thread_attach_count;
        std::uint32_t thread_detach_count;
        std::uint32_t proc_detach_count;
        std::uint32_t reserved;
        std::uint64_t last_callback_base;
    };

    auto backing = *phys.allocate(memory::PhysicalBackingDesc{
        .size = memory::binary_kib(64),
        .max_access = platform::vm::PageAccess::ReadWrite,
    });
    auto va_h = *va->reserve(memory::VaReserveParams{memory::binary_kib(64), core::GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(va_h, core::ByteSize{0}, memory::binary_kib(64), backing,
        core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value());
    auto* results = static_cast<PzM7TlsExerciseResult*>(va->query_allocation(va_h)->host_base.as_ptr());

    // Run 4 concurrent GuestThreads and verify isolated per-thread static TLS + callbacks
    constexpr std::uint32_t kThreads = 4;
    std::vector<kernel::GuestHandle> handles;
    for (std::uint32_t i = 0; i < kThreads; ++i) {
        kernel::GuestThreadDesc td{};
        td.module = mod;
        td.entry_point = *entry_fn;
        td.arg0 = static_cast<std::uint64_t>(i + 1u);
        td.arg1 = reinterpret_cast<std::uintptr_t>(&results[i]);
        auto thr = *krt->threads().create_thread(td);
        handles.push_back(thr.first);
    }
    for (std::uint32_t i = 0; i < kThreads; ++i) {
        ASSERT_EQ(krt->threads().join_thread(handles[i], core::Duration{5'000'000'000ULL})->status,
            kernel::WaitStatus::Signaled);
        auto thr_obj = *krt->handles().resolve_as<kernel::GuestThread>(
            handles[i], kernel::KernelObjectType::Thread, kernel::kAccessAll);
        EXPECT_EQ(thr_obj->info().exit_code, 0ULL);
        EXPECT_TRUE(krt->handles().close(handles[i]).has_value());
    }

    for (std::uint32_t i = 0; i < kThreads; ++i) {
        EXPECT_EQ(results[i].initial_scalar, 0x1122334455667788ULL);
        EXPECT_EQ(results[i].mutated_scalar,
            0x1122334455667788ULL ^ (static_cast<std::uint64_t>(i + 1u) * 0x9E3779B97F4A7C15ULL));
        EXPECT_EQ(results[i].simd_addr_mod64, 0ULL);
        EXPECT_EQ(results[i].zero_tail_nonzero_count, 0ULL);
        EXPECT_EQ(results[i].proc_attach_count, 1u);
        if (i > 0) {
            EXPECT_NE(results[i].mutated_scalar, results[i - 1].mutated_scalar);
        }
    }

    std::array<std::uint32_t, 4> cb_counts{};
    auto cnt_call = engine.invoke_seh_guarded(
        mod, *counts_fn, reinterpret_cast<std::uintptr_t>(cb_counts.data()), 0);
    ASSERT_TRUE(cnt_call.has_value());
    EXPECT_EQ(cb_counts[0], 1u);             // DLL_PROCESS_ATTACH
    EXPECT_GE(cb_counts[1], kThreads);       // DLL_THREAD_ATTACH
    EXPECT_GE(cb_counts[2], kThreads);       // DLL_THREAD_DETACH

    EXPECT_TRUE(loader.unload_module(mod).has_value());

    // Verify slot bank exhaustion (> 8 simultaneous static-TLS modules) -> OutOfMemory
    std::vector<exec::ModuleHandle> loaded_mods;
    for (std::uint32_t i = 0; i < exec::kStaticTlsDonorSlotCount; ++i) {
        auto r = loader.load_module(good_bytes, imports);
        ASSERT_TRUE(r.has_value()) << "slot " << i << ": " << r.error().message;
        loaded_mods.push_back(*r);
    }
    auto overflow_res = loader.load_module(good_bytes, imports);
    ASSERT_FALSE(overflow_res.has_value());
    EXPECT_EQ(overflow_res.error().category, core::ErrorCategory::OutOfMemory);

    for (const auto h : loaded_mods) {
        EXPECT_TRUE(loader.unload_module(h).has_value());
    }

    EXPECT_TRUE(va->release(va_h).has_value());
    EXPECT_TRUE(phys.release(backing).has_value());
    EXPECT_TRUE(krt->shutdown().has_value());
}

}  // namespace
}  // namespace pz::m7::tests
