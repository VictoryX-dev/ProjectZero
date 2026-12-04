// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <thread>
#include <vector>

#include "child_process_harness.hpp"
#include "payloads/pz_payload_common.h"
#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/execution_context.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/security_policy.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/exec/win64_abi.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

namespace {

using pz::core::CapabilityState;
using pz::core::ErrorCategory;
using pz::core::GuestVirtAddr;
using pz::exec::AbiVerifiedCallResult;
using pz::exec::ExecutionContext;
using pz::exec::ExecutionEngine;
using pz::exec::GuestTlsSlot;
using pz::exec::HostImportRegistry;
using pz::exec::ModuleHandle;
using pz::exec::ModuleLoader;
using pz::exec::ProcessMitigationReport;
using pz::exec::SehCallResult;
using pz::exec::UnwindRegistry;
using pz::exec::query_process_mitigations;
using pz::exec::test::payload_path;
using pz::exec::test::read_binary_file;
using pz::exec::test::register_child_case;
using pz::exec::test::run_child_test_case;
using pz::memory::AddressingMode;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalMemoryManager;
using pz::memory::binary_mib;

// Synthetic host import implementations for Payload F & G
int64_t host_add_i64(int64_t a, int64_t b) {
    return a + b;
}

double host_mix_f64(double a, double b) {
    return a * 1.5 + b;
}

struct ReentryState {
    ExecutionEngine* engine{nullptr};
    ModuleHandle module{};
    GuestVirtAddr fn_addr{0};
    std::vector<std::uint32_t> steps{};
};

ReentryState& reentry_state() {
    static ReentryState s;
    return s;
}

void host_record_step(std::uint32_t step) {
    reentry_state().steps.push_back(step);
}

std::uint64_t host_reenter_guest(std::uint64_t depth, std::uint64_t val) {
    auto& st = reentry_state();
    if (st.engine == nullptr) {
        return 0;
    }
    auto res = st.engine->invoke<std::uint64_t, std::uint64_t, std::uint64_t>(
        st.module, st.fn_addr, depth, val);
    return res.has_value() ? *res : 0ULL;
}

std::uint64_t host_tls_get(std::uint32_t slot_val) {
    auto res = ExecutionContext::guest_tls().get_thread_value(GuestTlsSlot{slot_val});
    return res.has_value() ? *res : 0ULL;
}

void host_tls_set(std::uint32_t slot_val, std::uint64_t value) {
    (void)ExecutionContext::guest_tls().set_thread_value(GuestTlsSlot{slot_val}, value);
}

struct ExecEnv {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    std::unique_ptr<GuestVaManager> va;
    UnwindRegistry unwind;
    std::unique_ptr<ModuleLoader> loader;
    std::unique_ptr<ExecutionEngine> engine;

    ExecEnv() {
        GuestVaConfig cfg;
        cfg.aperture_size = binary_mib(16);
        cfg.mode = AddressingMode::DirectIdentity;
        cfg.partition_count = 4;
        va = *GuestVaManager::create(cfg, budget, phys);
        loader = std::make_unique<ModuleLoader>(*va, phys, unwind);
        engine = std::make_unique<ExecutionEngine>(*loader, *va);
    }
};

int child_case_differential_a_to_e() {
    ExecEnv env;
    HostImportRegistry imports;

    // A: minimal arithmetic + ABI verification
    {
        auto mod = *env.loader->load_module(read_binary_file(payload_path("payload_a_minimal.dll")), imports);
        auto fn_add = *env.loader->resolve_export(mod, "pz_a_add_u64");
        auto fn_mul = *env.loader->resolve_export(mod, "pz_a_mul_add_i64");

        const std::uint64_t args[2]{123456789ULL, 987654321ULL};
        auto abi_res = env.engine->invoke_abi_verified(mod, fn_add, args);
        if (!abi_res.has_value() || !abi_res->is_clean() ||
            abi_res->rax != pz_ref_a_add_u64(args[0], args[1])) {
            return 10;
        }
        auto mul_res = env.engine->invoke<std::int64_t, std::int64_t, std::int64_t, std::int64_t>(
            mod, fn_mul, 17, -23, 99);
        if (!mul_res.has_value() || *mul_res != pz_ref_a_mul_add_i64(17, -23, 99)) {
            return 11;
        }
        (void)env.loader->unload_module(mod);
    }

    // B: many int args, SIMD doubles, 1/2/4/8/24B structs
    {
        auto mod = *env.loader->load_module(read_binary_file(payload_path("payload_b_args_simd.dll")), imports);
        auto fn_ints = *env.loader->resolve_export(mod, "pz_b_many_int_args");
        auto fn_simd = *env.loader->resolve_export(mod, "pz_b_simd_mix_f64");
        auto fn_str = *env.loader->resolve_export(mod, "pz_b_structs");

        const std::uint64_t iargs[10]{1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        auto abi_res = env.engine->invoke_abi_verified(mod, fn_ints, iargs);
        if (!abi_res.has_value() || !abi_res->is_clean() ||
            abi_res->rax != pz_ref_b_many_int_args(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)) {
            return 12;
        }

        auto simd_res = env.engine->invoke<double, double, double, double, double, double, double, double, double>(
            mod, fn_simd, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0);
        const double ref_simd = pz_ref_b_simd_mix_f64(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0);
        if (!simd_res.has_value() || std::abs(*simd_res - ref_simd) > 1e-12) {
            return 13;
        }

        const PzSmallStruct1 s1{0x12};
        const PzSmallStruct2 s2{0x1234};
        const PzSmallStruct4 s4{0x55, 0x66};
        const PzSmallStruct8 s8{0x11223344U, 0x55667788U};
        const PzLargeStruct24 s24{10ULL, 20ULL, 30ULL};
        auto str_res = env.engine->invoke<std::uint64_t, PzSmallStruct1, PzSmallStruct2, PzSmallStruct4, PzSmallStruct8, PzLargeStruct24>(
            mod, fn_str, s1, s2, s4, s8, s24);
        if (!str_res.has_value() || *str_res != pz_ref_b_structs(s1, s2, s4, s8, s24)) {
            return 14;
        }
        (void)env.loader->unload_module(mod);
    }

    // C: .rdata, .data, .bss
    {
        auto mod = *env.loader->load_module(read_binary_file(payload_path("payload_c_globals_bss.dll")), imports);
        auto fn_rdata = *env.loader->resolve_export(mod, "pz_c_read_rdata");
        auto fn_bss = *env.loader->resolve_export(mod, "pz_c_accumulate_bss");
        auto fn_read_bss = *env.loader->resolve_export(mod, "pz_c_read_bss");

        for (std::uint32_t i = 0; i < 8; ++i) {
            auto r = env.engine->invoke<std::uint64_t, std::uint32_t>(mod, fn_rdata, i);
            if (!r.has_value() || *r != pz_ref_c_read_rdata(i)) {
                return 15;
            }
        }
        auto z = env.engine->invoke<std::uint64_t, std::uint32_t>(mod, fn_read_bss, 17U);
        if (!z.has_value() || *z != 0ULL) {
            return 16;
        }
        auto a1 = env.engine->invoke<std::uint64_t, std::uint32_t, std::uint64_t>(mod, fn_bss, 17U, 50ULL);
        auto a2 = env.engine->invoke<std::uint64_t, std::uint32_t, std::uint64_t>(mod, fn_bss, 17U, 25ULL);
        if (!a1.has_value() || !a2.has_value() || *a1 != 50ULL || *a2 != 75ULL) {
            return 17;
        }
        (void)env.loader->unload_module(mod);
    }

    // D: relocated DIR64 pointers
    {
        auto mod = *env.loader->load_module(read_binary_file(payload_path("payload_d_reloc.dll")), imports);
        auto fn_reloc = *env.loader->resolve_export(mod, "pz_d_reloc_eval");
        auto r = env.engine->invoke<std::uint64_t, std::uint64_t>(mod, fn_reloc, 100ULL);
        if (!r.has_value() || *r != pz_ref_d_reloc_eval(100ULL)) {
            return 18;
        }
        (void)env.loader->unload_module(mod);
    }

    // E: deep nested non-leaf calls
    {
        auto mod = *env.loader->load_module(read_binary_file(payload_path("payload_e_nested.dll")), imports);
        auto fn_fib = *env.loader->resolve_export(mod, "pz_e_nested_fib");
        auto r = env.engine->invoke<std::uint64_t, std::uint32_t>(mod, fn_fib, 12U);
        if (!r.has_value() || *r != pz_ref_e_nested_fib(12U)) {
            return 19;
        }
        (void)env.loader->unload_module(mod);
    }

    return 0;
}

int child_case_imports_reentry_and_tls() {
    ExecEnv env;
    HostImportRegistry imports;
    (void)imports.register_typed("pz_guest_imports.dll", "pz_host_add_i64", &host_add_i64);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_host_mix_f64", &host_mix_f64);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_host_reenter_guest", &host_reenter_guest);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_host_record_step", &host_record_step);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_host_tls_get", &host_tls_get);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_host_tls_set", &host_tls_set);

    // Case F: imports + reentrancy
    {
        auto mod = *env.loader->load_module(read_binary_file(payload_path("payload_f_imports.dll")), imports);
        auto fn_imp = *env.loader->resolve_export(mod, "pz_f_call_imports");
        auto fn_re = *env.loader->resolve_export(mod, "pz_f_reentrant");

        reentry_state().engine = env.engine.get();
        reentry_state().module = mod;
        reentry_state().fn_addr = fn_re;
        reentry_state().steps.clear();

        auto sum2 = env.engine->invoke<std::int64_t, std::int64_t, std::int64_t>(mod, fn_imp, 15, 27);
        if (!sum2.has_value() || *sum2 != 84) {
            return 20;
        }

        auto re_res = env.engine->invoke<std::uint64_t, std::uint64_t, std::uint64_t>(mod, fn_re, 2ULL, 5ULL);
        // depth=2 -> 1 -> 0 => 5 + 10 + 10 + 7 = 32
        if (!re_res.has_value() || *re_res != 32ULL) {
            return 21;
        }
        reentry_state().engine = nullptr;
        (void)env.loader->unload_module(mod);
    }

    // Case G: multi-threaded concurrent GuestTlsManager isolation
    {
        auto mod = *env.loader->load_module(read_binary_file(payload_path("payload_g_multithread_tls.dll")), imports);
        auto fn_tls = *env.loader->resolve_export(mod, "pz_g_tls_roundtrip");
        auto slot_res = ExecutionContext::guest_tls().allocate_slot();
        if (!slot_res.has_value()) {
            return 22;
        }
        const GuestTlsSlot slot = *slot_res;

        constexpr int kThreads = 8;
        std::atomic<int> failures{0};
        std::vector<std::jthread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([t, slot, mod, fn_tls, &env, &failures]() {
                for (int i = 0; i < 16; ++i) {
                    const std::uint64_t val = static_cast<std::uint64_t>(t * 1000 + i);
                    auto r = env.engine->invoke<std::uint64_t, std::uint32_t, std::uint64_t>(
                        mod, fn_tls, slot.value(), val);
                    if (!r.has_value() || *r != (val ^ 0x55AA55AA55AA55AAULL)) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
            });
        }
        threads.clear();
        (void)ExecutionContext::guest_tls().free_slot(slot);
        (void)env.loader->unload_module(mod);
        if (failures.load() != 0) {
            return 23;
        }
    }

    return 0;
}

int child_case_unwind_seh_and_bad_abi() {
    ExecEnv env;
    HostImportRegistry imports;

    // Case H: nested non-leaf unwind & SEH-guarded controlled fault
    {
        auto mod_res = env.loader->load_module(read_binary_file(payload_path("payload_h_unwind_seh.dll")), imports);
        if (!mod_res.has_value()) {
            return 28;
        }
        auto mod = *mod_res;
        auto fn_res = env.loader->resolve_export(mod, "pz_h_unwind_or_fault");
        if (!fn_res.has_value()) {
            return 29;
        }
        auto fn_seh = *fn_res;

        auto ok_res = env.engine->invoke_seh_guarded(mod, fn_seh, 4ULL, 100ULL);
        if (!ok_res.has_value() || ok_res->faulted || ok_res->return_value != 146ULL) {
            return 30;
        }

        // Trigger controlled AV at depth 4 inside guest frame (arg1 == 0)
        auto fault_res = env.engine->invoke_seh_guarded(mod, fn_seh, 4ULL, 0ULL);
        if (!fault_res.has_value() || !fault_res->faulted ||
            fault_res->exception_code != 0xC0000005u ||
            !fault_res->guest_frame_observed_in_walk) {
            return 31;
        }

        auto host_ptr = env.va->translate(fn_seh, pz::core::ByteSize{1}, pz::platform::vm::PageAccess::ExecuteRead);
        if (!host_ptr.has_value() || !env.unwind.verify_os_lookup(*host_ptr)) {
            return 32;
        }
        (void)env.loader->unload_module(mod);
    }

    // Negative ABI verification: payload_bad_abi.dll clobbers R13 and XMM8
    {
        auto mod_res = env.loader->load_module(read_binary_file(payload_path("payload_bad_abi.dll")), imports);
        if (!mod_res.has_value()) {
            return 35;
        }
        auto mod = *mod_res;
        auto fn_res = env.loader->resolve_export(mod, "pz_bad_abi_clobber");
        if (!fn_res.has_value()) {
            return 36;
        }
        auto fn_bad = *fn_res;
        auto bad_res = env.engine->invoke_abi_verified(mod, fn_bad, {});
        if (!bad_res.has_value() || bad_res->is_clean()) {
            return 33;
        }
        if ((bad_res->violations & pz::exec::kAbiClobberedR13) == 0 ||
            (bad_res->violations & pz::exec::kAbiClobberedXmm) == 0) {
            return 34;
        }
        (void)env.loader->unload_module(mod);
    }

    return 0;
}

struct ChildRegistration {
    ChildRegistration() {
        register_child_case("diff_a_to_e", &child_case_differential_a_to_e);
        register_child_case("imports_tls", &child_case_imports_reentry_and_tls);
        register_child_case("unwind_bad_abi", &child_case_unwind_seh_and_bad_abi);
    }
};
const ChildRegistration g_reg{};

TEST(ExecChildProcessTest, ProcessMitigationReportIsHonest) {
    const ProcessMitigationReport rep = query_process_mitigations();
    EXPECT_TRUE(
        rep.vbs_state == CapabilityState::Disabled ||
        rep.vbs_state == CapabilityState::Enabled ||
        rep.vbs_state == CapabilityState::Unknown);
}

TEST(ExecChildProcessTest, DifferentialPayloadsAToEInChildProcess) {
    const auto res = run_child_test_case("diff_a_to_e");
    ASSERT_TRUE(res.launched);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.exit_code, 0U) << res.stdout_text << res.stderr_text;
}

TEST(ExecChildProcessTest, ImportsReentrancyAndMultiThreadTlsInChildProcess) {
    const auto res = run_child_test_case("imports_tls");
    ASSERT_TRUE(res.launched);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.exit_code, 0U) << res.stdout_text << res.stderr_text;
}

TEST(ExecChildProcessTest, UnwindLookupAndBadAbiDetectionInChildProcess) {
    const auto res = run_child_test_case("unwind_bad_abi");
    ASSERT_TRUE(res.launched);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.exit_code, 0U) << res.stdout_text << res.stderr_text;
}

}  // namespace
