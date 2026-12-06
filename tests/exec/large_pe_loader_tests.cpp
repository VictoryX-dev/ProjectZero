// SPDX-License-Identifier: GPL-3.0-or-later
// PE32+ loader scalability: large valid function tables and relocation directories, synthesized
// (tests/exec/large_pe_synth.*), parsed, validated, loaded, executed, unwound through and unloaded;
// malformed variants of the same images rejected with the categories the parser always used.

#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

#include "child_process_harness.hpp"
#include "large_pe_synth.hpp"
#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

namespace {

using pz::core::ErrorCategory;
using pz::core::GuestVirtAddr;
using pz::exec::ExecutionEngine;
using pz::exec::HostImportRegistry;
using pz::exec::ModuleHandle;
using pz::exec::ModuleLoader;
using pz::exec::ParsedPeImage;
using pz::exec::UnwindRegistry;
using pz::exec::parse_pe_image;
using pz::exec::validate_unwind_metadata;
using pz::exec::test::LargePeDefect;
using pz::exec::test::LargePeImage;
using pz::exec::test::LargePeSpec;
using pz::exec::test::apply_defect;
using pz::exec::test::build_large_pe;
using pz::exec::test::map_image_flat;
using pz::exec::test::register_child_case;
using pz::exec::test::run_child_test_case;
using pz::memory::AddressingMode;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalMemoryManager;
using pz::memory::binary_mib;

// Just above the two former safety caps (262,144 RUNTIME_FUNCTIONs, 524,288 relocations).
constexpr std::uint32_t kFunctionsAboveOldCap = 262'144u + 3u;
constexpr std::uint32_t kRelocationsAboveOldCap = 524'288u + 3u;
// A million-entry table for the malformed variants (deep and middle positions).
constexpr std::uint32_t kMillion = 1'000'000u;

struct LargeExecEnv {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    std::unique_ptr<GuestVaManager> va;
    UnwindRegistry unwind;
    std::unique_ptr<ModuleLoader> loader;
    std::unique_ptr<ExecutionEngine> engine;

    explicit LargeExecEnv(std::uint64_t aperture_mib) {
        GuestVaConfig cfg;
        cfg.aperture_size = binary_mib(aperture_mib);
        cfg.mode = AddressingMode::DirectIdentity;
        cfg.partition_count = 1;
        va = *GuestVaManager::create(cfg, budget, phys);
        loader = std::make_unique<ModuleLoader>(*va, phys, unwind);
        engine = std::make_unique<ExecutionEngine>(*loader, *va);
    }
};

void expect_rejected(const LargePeImage& img, ErrorCategory category, std::string_view message) {
    const auto parsed = parse_pe_image(img.bytes);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().category, category) << parsed.error().message;
    EXPECT_EQ(std::string_view(parsed.error().message), message);
}

// ---- parsing ---------------------------------------------------------------------------------------------------

TEST(LargePeParserTest, SmallSynthesizedImageParsesWithEveryTableIntact) {
    const LargePeImage img = build_large_pe(LargePeSpec{.function_count = 16, .relocation_count = 1000});
    const auto parsed = parse_pe_image(img.bytes);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_TRUE(parsed->features.supported_for_execution);
    EXPECT_FALSE(parsed->is_dll);
    EXPECT_EQ(parsed->size_of_image, img.size_of_image);
    EXPECT_EQ(parsed->entry_point_rva.value, img.entry_point_rva());
    ASSERT_EQ(parsed->runtime_functions.size(), 16u);
    for (std::uint32_t i = 0; i < 16u; ++i) {
        EXPECT_EQ(parsed->runtime_functions[i].begin_rva.value, img.function_rva(i));
        EXPECT_EQ(parsed->runtime_functions[i].end_rva.value, img.function_end_rva(i));
    }
    ASSERT_EQ(parsed->relocations.size(), 1000u);
    for (std::uint32_t j = 0; j < 1000u; ++j) {
        EXPECT_EQ(parsed->relocations[j].target_rva.value, img.data_pointer_rva(j));
        EXPECT_EQ(parsed->relocations[j].type, 10u);
    }
    const auto mapped = map_image_flat(img);
    EXPECT_TRUE(validate_unwind_metadata(mapped, *parsed).has_value());

    const LargePeImage with_import =
        build_large_pe(LargePeSpec{.function_count = 16, .relocation_count = 3, .import_exit_process = true});
    const auto parsed_import = parse_pe_image(with_import.bytes);
    ASSERT_TRUE(parsed_import.has_value()) << parsed_import.error().message;
    ASSERT_EQ(parsed_import->imports.size(), 1u);
    EXPECT_EQ(parsed_import->imports[0].module_name, "KERNEL32.dll");
    ASSERT_EQ(parsed_import->imports[0].symbols.size(), 1u);
    EXPECT_EQ(parsed_import->imports[0].symbols[0].name, "ExitProcess");
}

// Reproduces the G1 failure "PE .pdata entry count exceeds safety cap": one entry past the former cap.
TEST(LargePeParserTest, FunctionTableAboveTheFormerCapParses) {
    const LargePeImage img = build_large_pe(LargePeSpec{.function_count = kFunctionsAboveOldCap});
    const auto parsed = parse_pe_image(img.bytes);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_EQ(parsed->runtime_functions.size(), kFunctionsAboveOldCap);
    for (const std::uint32_t i : {0u, kFunctionsAboveOldCap / 2u, kFunctionsAboveOldCap - 1u}) {
        EXPECT_EQ(parsed->runtime_functions[i].begin_rva.value, img.function_rva(i)) << i;
        EXPECT_EQ(parsed->runtime_functions[i].end_rva.value, img.function_end_rva(i)) << i;
    }
    EXPECT_TRUE(parsed->features.has_exceptions);
}

// Reproduces "PE relocation count exceeds safety cap": three relocations past the former cap.
TEST(LargePeParserTest, RelocationDirectoryAboveTheFormerCapParses) {
    const LargePeImage img =
        build_large_pe(LargePeSpec{.function_count = 64, .relocation_count = kRelocationsAboveOldCap});
    const auto parsed = parse_pe_image(img.bytes);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_EQ(parsed->relocations.size(), kRelocationsAboveOldCap);
    for (const std::uint32_t j : {0u, kRelocationsAboveOldCap / 2u, kRelocationsAboveOldCap - 1u}) {
        EXPECT_EQ(parsed->relocations[j].target_rva.value, img.data_pointer_rva(j)) << j;
    }
    EXPECT_TRUE(parsed->features.has_relocations);
}

TEST(LargePeParserTest, MillionEntryTableAndRelocationsParseAndValidate) {
    const LargePeImage img = build_large_pe(LargePeSpec{.function_count = kMillion, .relocation_count = kMillion});
    const auto parsed = parse_pe_image(img.bytes);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_EQ(parsed->runtime_functions.size(), kMillion);
    EXPECT_EQ(parsed->relocations.size(), kMillion);
    const auto mapped = map_image_flat(img);
    const auto st = validate_unwind_metadata(mapped, *parsed);
    EXPECT_TRUE(st.has_value()) << st.error().message;
}

// ---- malformed variants at scale (every rejection keeps its category and message) --------------------------

TEST(LargePeMalformedTest, ExceptionDirectoryNotAMultipleOf12) {
    LargePeImage img = build_large_pe(LargePeSpec{.function_count = kFunctionsAboveOldCap});
    apply_defect(img, LargePeDefect::PdataSizeNotMultipleOf12, 0);
    expect_rejected(img, ErrorCategory::AlignmentViolation,
                    "PE .pdata exception directory size must be a multiple of 12");
}

TEST(LargePeMalformedTest, ExceptionDirectoryRunsPastItsSection) {
    LargePeImage img = build_large_pe(LargePeSpec{.function_count = kFunctionsAboveOldCap});
    apply_defect(img, LargePeDefect::PdataPastSection, 0);
    expect_rejected(img, ErrorCategory::OutOfBounds, "PE RVA range extends past section raw data");
}

TEST(LargePeMalformedTest, ExceptionDirectoryRunsPastTheFile) {
    LargePeImage img = build_large_pe(LargePeSpec{.function_count = kFunctionsAboveOldCap});
    apply_defect(img, LargePeDefect::PdataPastFile, 0);
    expect_rejected(img, ErrorCategory::OutOfBounds, "PE section raw data exceeds file bounds");
}

TEST(LargePeMalformedTest, ExceptionDirectorySizeWrapping32Bits) {
    LargePeImage img = build_large_pe(LargePeSpec{.function_count = kFunctionsAboveOldCap});
    apply_defect(img, LargePeDefect::PdataSizeOverflows32, 0);
    expect_rejected(img, ErrorCategory::OutOfBounds, "PE data directory extends beyond SizeOfImage");
}

TEST(LargePeMalformedTest, EndBeyondSizeOfImageInTheMiddleOfAMillionEntries) {
    LargePeImage img = build_large_pe(LargePeSpec{.function_count = kMillion});
    apply_defect(img, LargePeDefect::PdataEndBeyondImage, kMillion / 2u);
    expect_rejected(img, ErrorCategory::OutOfBounds, "invalid RUNTIME_FUNCTION RVA bounds");
}

TEST(LargePeMalformedTest, UnwindInfoOutOfImageDeepInTheTable) {
    LargePeImage img = build_large_pe(LargePeSpec{.function_count = kMillion});
    apply_defect(img, LargePeDefect::PdataUnwindOutOfImage, kMillion - 2u);
    expect_rejected(img, ErrorCategory::OutOfBounds, "invalid RUNTIME_FUNCTION RVA bounds");
}

TEST(LargePeMalformedTest, UnsortedAndOverlappingTablesFailUnwindValidation) {
    for (const LargePeDefect defect : {LargePeDefect::PdataUnsorted, LargePeDefect::PdataOverlapping}) {
        LargePeImage img = build_large_pe(LargePeSpec{.function_count = kMillion});
        apply_defect(img, defect, kMillion - 10u);
        const auto parsed = parse_pe_image(img.bytes);
        ASSERT_TRUE(parsed.has_value()) << parsed.error().message;  // the parser does not order entries
        const auto mapped = map_image_flat(img);
        const auto st = validate_unwind_metadata(mapped, *parsed);
        ASSERT_FALSE(st.has_value());
        EXPECT_EQ(st.error().category, ErrorCategory::InvalidArgument);
        EXPECT_EQ(std::string_view(st.error().message), "RUNTIME_FUNCTION table must be sorted and non-overlapping");
    }
}

TEST(LargePeMalformedTest, UnsortedTableIsRejectedAtLoadWithNothingLeftBehind) {
    LargeExecEnv env{64};
    HostImportRegistry imports;
    for (const LargePeDefect defect : {LargePeDefect::PdataUnsorted, LargePeDefect::PdataOverlapping}) {
        LargePeImage img = build_large_pe(
            LargePeSpec{.function_count = kFunctionsAboveOldCap, .relocation_count = kRelocationsAboveOldCap});
        apply_defect(img, defect, kFunctionsAboveOldCap - 10u);
        const auto res = env.loader->load_module(img.bytes, imports);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, ErrorCategory::InvalidArgument);
        EXPECT_EQ(std::string_view(res.error().message), "RUNTIME_FUNCTION table must be sorted and non-overlapping");
        EXPECT_EQ(env.loader->loaded_module_count(), 0u);
        EXPECT_EQ(env.phys.active_backing_count(), 0u);
        EXPECT_EQ(env.unwind.active_table_count(), 0u);
    }
}

TEST(LargePeMalformedTest, RelocationBlockRunningPastTheDirectory) {
    LargePeImage img =
        build_large_pe(LargePeSpec{.function_count = 64, .relocation_count = kRelocationsAboveOldCap});
    apply_defect(img, LargePeDefect::RelocBlockPastDirectory, 900u);
    expect_rejected(img, ErrorCategory::InvalidArgument, "invalid PE base relocation block size");
}

TEST(LargePeMalformedTest, RelocationBlockSizeWrapping32Bits) {
    LargePeImage img =
        build_large_pe(LargePeSpec{.function_count = 64, .relocation_count = kRelocationsAboveOldCap});
    apply_defect(img, LargePeDefect::RelocBlockSizeOverflows32, 1000u);
    expect_rejected(img, ErrorCategory::InvalidArgument, "invalid PE base relocation block size");
}

TEST(LargePeMalformedTest, RelocationTargetOutOfTheImage) {
    LargePeImage img =
        build_large_pe(LargePeSpec{.function_count = 64, .relocation_count = kRelocationsAboveOldCap});
    apply_defect(img, LargePeDefect::RelocTargetOutOfImage, 1000u);
    expect_rejected(img, ErrorCategory::OutOfBounds, "PE DIR64 relocation target out of image bounds");
}

// ---- load, execute, unwind, unload (in a child process, like the other guest-code tests) ------------------------

// Child exit codes name the failing step.
int child_case_large_image_load_run_unwind() {
    const LargePeImage img = build_large_pe(
        LargePeSpec{.function_count = kFunctionsAboveOldCap, .relocation_count = kRelocationsAboveOldCap});
    LargeExecEnv env{64};
    HostImportRegistry imports;

    const auto mod_res = env.loader->load_module(img.bytes, imports);
    if (!mod_res.has_value()) {
        std::fprintf(stderr, "load failed: %.*s\n", static_cast<int>(mod_res.error().message.size()),
                     mod_res.error().message.data());
        return 10;
    }
    const ModuleHandle mod = *mod_res;
    const auto info = env.loader->query_module(mod);
    if (!info.has_value() || !info->was_relocated || !info->has_registered_unwind ||
        env.unwind.active_table_count() != 1u) {
        return 11;
    }
    const std::uint64_t base = info->actual_guest_base.value();
    auto addr = [&](std::uint32_t rva) { return GuestVirtAddr{base + rva}; };

    // DIR64 relocations applied: the first, a middle and the last pointer are rebased.
    for (const std::uint32_t j : {0u, kRelocationsAboveOldCap / 2u, kRelocationsAboveOldCap - 1u}) {
        std::uint64_t value = 0;
        std::memcpy(&value, reinterpret_cast<const void*>(base + img.data_pointer_rva(j)), sizeof(value));
        if (value != base + img.data_pointer_target_rva(j)) {
            return 12;
        }
    }

    // The first, a middle and the last function: the right code is mapped.
    const std::uint32_t middle = kFunctionsAboveOldCap / 2u;
    const std::uint32_t last = img.last_index();
    for (const std::uint32_t i : {0u, middle}) {
        const auto r = env.engine->invoke<std::uint32_t>(mod, addr(img.function_rva(i)));
        if (!r.has_value() || *r != LargePeImage::value_of(i)) {
            return 13;
        }
    }
    const auto r_last = env.engine->invoke<std::uint32_t, std::uint64_t>(mod, addr(img.function_rva(last)), 1ULL);
    if (!r_last.has_value() || *r_last != LargePeImage::value_of(last)) {
        return 14;
    }
    const auto r_caller = env.engine->invoke<std::uint32_t, std::uint64_t>(
        mod, addr(img.function_rva(LargePeImage::kCallerIndex)), 1ULL);
    if (!r_caller.has_value() || *r_caller != img.caller_value()) {
        return 15;
    }
    const auto r_entry = env.engine->invoke<std::uint32_t>(mod, addr(img.entry_point_rva()));
    if (!r_entry.has_value() || *r_entry != img.entry_exit_code()) {
        return 16;
    }

    // The OS finds the first, middle and last RUNTIME_FUNCTION of the registered table.
    for (const std::uint32_t i : {0u, middle, last}) {
        DWORD64 image_base = 0;
        const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(base + img.function_rva(i) + 1u, &image_base, nullptr);
        if (rf == nullptr || image_base != base || rf->BeginAddress != img.function_rva(i) ||
            rf->EndAddress != img.function_end_rva(i)) {
            return 17;
        }
    }

    // A fault in the last function, called by the non-leaf caller, is contained by the SEH guard:
    // the dispatcher unwinds last -> caller (UWOP_ALLOC_SMALL, UWOP_PUSH_NONVOL) -> host.
    const auto fault = env.engine->invoke_seh_guarded(mod, addr(img.function_rva(LargePeImage::kCallerIndex)), 0ULL);
    if (!fault.has_value() || !fault->faulted || fault->exception_code != 0xC0000005u ||
        !fault->guest_frame_observed_in_walk) {
        return 18;
    }
    if (fault->faulting_rva != img.function_rva(last) + 10u || fault->unwound_frame_count < 3u) {
        std::fprintf(stderr, "faulting_rva=0x%llx frames=%u\n", static_cast<unsigned long long>(fault->faulting_rva),
                     fault->unwound_frame_count);
        return 19;
    }
    // The guest still runs after the contained fault.
    const auto again = env.engine->invoke_seh_guarded(mod, addr(img.function_rva(LargePeImage::kCallerIndex)), 1ULL);
    if (!again.has_value() || again->faulted || static_cast<std::uint32_t>(again->return_value) != img.caller_value()) {
        return 20;
    }

    // Unload deregisters the table: the OS no longer finds any entry of the image.
    const std::uint64_t first_code = base + img.function_rva(0) + 1u;
    const std::uint64_t last_code = base + img.function_rva(last) + 1u;
    if (!env.loader->unload_module(mod).has_value()) {
        return 21;
    }
    if (env.unwind.active_table_count() != 0u || env.loader->loaded_module_count() != 0u ||
        env.phys.active_backing_count() != 0u) {
        return 22;
    }
    DWORD64 image_base = 0;
    if (RtlLookupFunctionEntry(first_code, &image_base, nullptr) != nullptr ||
        RtlLookupFunctionEntry(last_code, &image_base, nullptr) != nullptr) {
        return 23;
    }
    return 0;
}

struct LargePeChildRegistration {
    LargePeChildRegistration() {
        register_child_case("large_pe_load_run_unwind", &child_case_large_image_load_run_unwind);
    }
};
const LargePeChildRegistration g_large_pe_reg{};

TEST(LargePeLoaderTest, LoadRunUnwindThroughDeepEntriesAndUnloadInChildProcess) {
    const auto res = run_child_test_case("large_pe_load_run_unwind", 30000);
    ASSERT_TRUE(res.launched);
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.exit_code, 0U) << res.stdout_text << res.stderr_text;
}

}  // namespace
