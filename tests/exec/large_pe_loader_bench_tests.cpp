// SPDX-License-Identifier: GPL-3.0-or-later
// PE32+ loader scalability measurements (skipped unless PZ_LOADER_BENCH=1).
//
// For synthesized images of 300,000 / 1,600,000 / 4,000,000 functions (relocations 0.9 per function,
// the proportion measured in a large installed AMD64 DLL), prints: file size, parse_pe_image time, the
// former per-entry parse loops (replicated below) on the same bytes, validate_unwind_metadata,
// UnwindRegistry::register_table / unregister_table, RtlAddFunctionTable alone (and
// RtlAddGrowableFunctionTable, for comparison), RtlLookupFunctionEntry for the first / middle / last
// entry (median), the whole ModuleLoader load and unload, and the working-set / private-bytes deltas of a
// load. Times are the best of 5. PZ_LOADER_BENCH_COUNTS="n1,n2,..." replaces the function counts.

#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "large_pe_synth.hpp"
#include "pz/core/checked_math.hpp"
#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

namespace {

using pz::exec::ParsedPeImage;
using pz::exec::PeRelocationEntry;
using pz::exec::PeRuntimeFunction;
using pz::exec::Rva;
using pz::exec::test::LargePeImage;
using pz::exec::test::LargePeSpec;
using pz::exec::test::build_large_pe;
using pz::exec::test::map_image_flat;

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

double best_of(int runs, const std::function<void()>& fn) {
    double best = 1e300;
    for (int i = 0; i < runs; ++i) {
        const auto t0 = Clock::now();
        fn();
        best = std::min(best, ms_since(t0));
    }
    return best;
}

// Median over 21 samples of the time of one call, each sample timing 2,000 calls (nanoseconds).
double median_call_ns(const std::function<void()>& fn) {
    constexpr int kSamples = 21;
    constexpr int kCalls = 2000;
    std::vector<double> ns;
    for (int s = 0; s < kSamples; ++s) {
        const auto t0 = Clock::now();
        for (int c = 0; c < kCalls; ++c) {
            fn();
        }
        ns.push_back(std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kCalls);
    }
    std::sort(ns.begin(), ns.end());
    return ns[kSamples / 2];
}

// ---- the former per-entry parse loops, replicated (three bounds-checked reads per RUNTIME_FUNCTION, one
// bounds-checked read and one push_back per relocation entry, no reserve), on the same directories ----------

template <typename T>
pz::core::Result<T> legacy_read_pod(std::span<const std::byte> buf, std::uint64_t offset) noexcept {
    if (const auto st = pz::core::validate_subrange(buf.size(), offset, sizeof(T)); !st.has_value()) {
        return std::unexpected(pz::core::Error::make(pz::core::ErrorCategory::OutOfBounds, "read"));
    }
    T v{};
    std::memcpy(&v, buf.data() + static_cast<std::size_t>(offset), sizeof(T));
    return v;
}

bool legacy_parse_tables(const LargePeImage& img, std::vector<PeRuntimeFunction>& functions,
                         std::vector<PeRelocationEntry>& relocations) {
    const std::span<const std::byte> file(img.bytes);
    functions.clear();
    relocations.clear();
    const std::uint32_t count = img.pdata_size / 12u;
    functions.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint64_t at = img.pdata_file_offset + static_cast<std::uint64_t>(i) * 12u;
        const auto begin = legacy_read_pod<std::uint32_t>(file, at);
        const auto end = legacy_read_pod<std::uint32_t>(file, at + 4u);
        const auto unwind = legacy_read_pod<std::uint32_t>(file, at + 8u);
        if (!begin || !end || !unwind) {
            return false;
        }
        if (*begin == 0u && *end == 0u && *unwind == 0u) {
            continue;
        }
        if (*begin >= *end || *end > img.size_of_image || *unwind >= img.size_of_image) {
            return false;
        }
        functions.push_back(PeRuntimeFunction{Rva{*begin}, Rva{*end}, Rva{*unwind}});
    }
    std::uint32_t cursor = 0;
    while (cursor < img.reloc_size) {
        const auto page = legacy_read_pod<std::uint32_t>(file, img.reloc_file_offset + cursor);
        const auto size = legacy_read_pod<std::uint32_t>(file, img.reloc_file_offset + cursor + 4u);
        if (!page || !size || *size < 8u || *size > img.reloc_size - cursor) {
            return false;
        }
        for (std::uint32_t k = 0; k < (*size - 8u) / 2u; ++k) {
            const auto e = legacy_read_pod<std::uint16_t>(file, img.reloc_file_offset + cursor + 8u + 2ULL * k);
            if (!e) {
                return false;
            }
            const auto type = static_cast<std::uint8_t>(*e >> 12u);
            if (type == 0u) {
                continue;
            }
            const std::uint64_t target = std::uint64_t{*page} + (*e & 0x0FFFu);
            if (type != 10u || !pz::core::validate_subrange(img.size_of_image, target, 8ULL).has_value()) {
                return false;
            }
            relocations.push_back(PeRelocationEntry{Rva{static_cast<std::uint32_t>(target)}, type});
        }
        cursor += *size;
    }
    return true;
}

struct MemorySnapshot {
    std::uint64_t working_set{0};
    std::uint64_t private_bytes{0};
};

MemorySnapshot memory_now() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    return {pmc.WorkingSetSize, pmc.PrivateUsage};
}

double mib(std::uint64_t bytes) {
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}
double mib_delta(std::uint64_t after, std::uint64_t before) {
    return after >= before ? mib(after - before) : -mib(before - after);
}

using AddGrowableFn = DWORD(NTAPI*)(PVOID*, PRUNTIME_FUNCTION, DWORD, DWORD, ULONG_PTR, ULONG_PTR);
using DeleteGrowableFn = void(NTAPI*)(PVOID);

std::string env_text(const char* name) {
    char buf[256]{};
    const DWORD n = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
    return (n == 0u || n >= sizeof(buf)) ? std::string{} : std::string(buf, n);
}

std::vector<std::uint32_t> bench_counts() {
    std::vector<std::uint32_t> counts{300'000u, 1'600'000u, 4'000'000u};
    if (const std::string s = env_text("PZ_LOADER_BENCH_COUNTS"); !s.empty()) {
        counts.clear();
        std::size_t pos = 0;
        while (pos < s.size()) {
            const std::size_t comma = s.find(',', pos);
            counts.push_back(static_cast<std::uint32_t>(std::stoul(s.substr(pos, comma - pos))));
            pos = comma == std::string::npos ? s.size() : comma + 1;
        }
    }
    return counts;
}

TEST(LargePeLoaderBench, ParseValidateRegisterLookupLoadScaling) {
    if (env_text("PZ_LOADER_BENCH") != "1") {
        GTEST_SKIP() << "loader scalability measurements run only with PZ_LOADER_BENCH=1";
    }
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto add_growable =
        reinterpret_cast<AddGrowableFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlAddGrowableFunctionTable")));
    const auto delete_growable = reinterpret_cast<DeleteGrowableFn>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlDeleteGrowableFunctionTable")));

    for (const std::uint32_t n : bench_counts()) {
        const std::uint32_t r = static_cast<std::uint32_t>((std::uint64_t{n} * 9u) / 10u);
        std::printf("\n=== functions %u, relocations %u ===\n", n, r);

        auto t0 = Clock::now();
        const LargePeImage img = build_large_pe(LargePeSpec{.function_count = n, .relocation_count = r});
        std::printf("synthesize                      %10.2f ms  file %.1f MiB, SizeOfImage %.1f MiB, .pdata %.1f MiB, .reloc %.2f MiB\n",
                    ms_since(t0), mib(img.bytes.size()), mib(img.size_of_image), mib(img.pdata_size),
                    mib(img.reloc_size));

        pz::core::Result<ParsedPeImage> parsed = std::unexpected(pz::core::Error::make(pz::core::ErrorCategory::None, ""));
        const double parse_ms = best_of(5, [&] { parsed = pz::exec::parse_pe_image(img.bytes); });
        if (!parsed.has_value()) {
            std::printf("parse_pe_image                  FAILED: %.*s\n", static_cast<int>(parsed.error().message.size()),
                        parsed.error().message.data());
            ADD_FAILURE() << "parse failed for " << n;
            continue;
        }
        std::printf("parse_pe_image                  %10.2f ms\n", parse_ms);

        std::vector<PeRuntimeFunction> legacy_functions;
        std::vector<PeRelocationEntry> legacy_relocations;
        bool legacy_ok = true;
        const double legacy_ms =
            best_of(5, [&] { legacy_ok = legacy_parse_tables(img, legacy_functions, legacy_relocations); });
        std::printf("former per-entry loops (replica)%10.2f ms  (%s; .pdata + .reloc loops only)\n", legacy_ms,
                    legacy_ok ? "ok" : "FAILED");

        const auto mapped = map_image_flat(img);
        pz::core::Status valid{};
        const double validate_ms = best_of(5, [&] { valid = pz::exec::validate_unwind_metadata(mapped, *parsed); });
        std::printf("validate_unwind_metadata        %10.2f ms  (%s)\n", validate_ms, valid.has_value() ? "ok" : "FAILED");

        // UnwindRegistry over the flat mapping (its address serves as the image base).
        {
            pz::exec::UnwindRegistry registry;
            double reg_best = 1e300;
            double unreg_best = 1e300;
            for (int i = 0; i < 5; ++i) {
                t0 = Clock::now();
                const auto h = registry.register_table(
                    pz::core::HostVirtAddr{reinterpret_cast<std::uint64_t>(mapped.data())},
                    pz::core::ByteSize{mapped.size()}, parsed->runtime_functions);
                reg_best = std::min(reg_best, ms_since(t0));
                if (!h.has_value()) {
                    ADD_FAILURE() << "register_table failed";
                    break;
                }
                t0 = Clock::now();
                (void)registry.unregister_table(*h);
                unreg_best = std::min(unreg_best, ms_since(t0));
            }
            std::printf("UnwindRegistry::register_table  %10.2f ms\n", reg_best);
            std::printf("UnwindRegistry::unregister_table%10.2f ms\n", unreg_best);
        }

        // RtlAddFunctionTable / RtlAddGrowableFunctionTable alone, and lookups in each.
        std::vector<RUNTIME_FUNCTION> raw(parsed->runtime_functions.size());
        for (std::size_t i = 0; i < raw.size(); ++i) {
            raw[i].BeginAddress = parsed->runtime_functions[i].begin_rva.value;
            raw[i].EndAddress = parsed->runtime_functions[i].end_rva.value;
            raw[i].UnwindData = parsed->runtime_functions[i].unwind_info_rva.value;
        }
        const auto base = reinterpret_cast<DWORD64>(mapped.data());
        const std::uint32_t middle = n / 2u;
        const std::uint32_t last = n - 1u;
        auto lookup_ns = [&](std::uint32_t index) {
            const DWORD64 pc = base + img.function_rva(index) + 1u;
            DWORD64 image_base = 0;
            PRUNTIME_FUNCTION found = RtlLookupFunctionEntry(pc, &image_base, nullptr);
            if (found == nullptr || found->BeginAddress != img.function_rva(index)) {
                ADD_FAILURE() << "lookup of entry " << index << " failed";
            }
            return median_call_ns([&] {
                DWORD64 ib = 0;
                (void)RtlLookupFunctionEntry(pc, &ib, nullptr);
            });
        };
        {
            double add_best = 1e300;
            double del_best = 1e300;
            for (int i = 0; i < 5; ++i) {
                t0 = Clock::now();
                const BOOLEAN ok = RtlAddFunctionTable(raw.data(), static_cast<DWORD>(raw.size()), base);
                add_best = std::min(add_best, ms_since(t0));
                if (!ok) {
                    ADD_FAILURE() << "RtlAddFunctionTable failed";
                    break;
                }
                if (i == 4) {
                    std::printf("RtlLookupFunctionEntry (RtlAddFunctionTable)  first %8.1f ns  middle %8.1f ns  last %8.1f ns\n",
                                lookup_ns(0), lookup_ns(middle), lookup_ns(last));
                }
                t0 = Clock::now();
                (void)RtlDeleteFunctionTable(raw.data());
                del_best = std::min(del_best, ms_since(t0));
            }
            std::printf("RtlAddFunctionTable             %10.2f ms\n", add_best);
            std::printf("RtlDeleteFunctionTable          %10.2f ms\n", del_best);
        }
        if (add_growable != nullptr && delete_growable != nullptr) {
            double add_best = 1e300;
            double del_best = 1e300;
            for (int i = 0; i < 5; ++i) {
                PVOID table = nullptr;
                t0 = Clock::now();
                const DWORD status = add_growable(&table, raw.data(), static_cast<DWORD>(raw.size()),
                                                  static_cast<DWORD>(raw.size()), static_cast<ULONG_PTR>(base),
                                                  static_cast<ULONG_PTR>(base + mapped.size()));
                add_best = std::min(add_best, ms_since(t0));
                if (status != 0u) {
                    ADD_FAILURE() << "RtlAddGrowableFunctionTable failed";
                    break;
                }
                if (i == 4) {
                    std::printf("RtlLookupFunctionEntry (growable)             first %8.1f ns  middle %8.1f ns  last %8.1f ns\n",
                                lookup_ns(0), lookup_ns(middle), lookup_ns(last));
                }
                t0 = Clock::now();
                delete_growable(table);
                del_best = std::min(del_best, ms_since(t0));
            }
            std::printf("RtlAddGrowableFunctionTable     %10.2f ms\n", add_best);
            std::printf("RtlDeleteGrowableFunctionTable  %10.2f ms\n", del_best);
        }

        // The whole ModuleLoader load and unload.
        {
            pz::memory::MemoryBudgetTracker budget{pz::memory::MemoryBudgetConfig::series_x_configurable()};
            pz::memory::PhysicalMemoryManager phys{budget};
            pz::memory::GuestVaConfig cfg;
            cfg.aperture_size = pz::memory::binary_mib(1024);
            cfg.mode = pz::memory::AddressingMode::DirectIdentity;
            cfg.partition_count = 1;
            auto va = *pz::memory::GuestVaManager::create(cfg, budget, phys);
            pz::exec::UnwindRegistry unwind;
            pz::exec::ModuleLoader loader{*va, phys, unwind};
            pz::exec::HostImportRegistry imports;
            double load_best = 1e300;
            double unload_best = 1e300;
            double ws_delta = 0;
            double private_delta = 0;
            for (int i = 0; i < 5; ++i) {
                const MemorySnapshot before = memory_now();
                t0 = Clock::now();
                const auto mod = loader.load_module(img.bytes, imports);
                load_best = std::min(load_best, ms_since(t0));
                if (!mod.has_value()) {
                    ADD_FAILURE() << "load failed: " << mod.error().message;
                    break;
                }
                const MemorySnapshot after = memory_now();
                ws_delta = std::max(ws_delta, mib_delta(after.working_set, before.working_set));
                private_delta = std::max(private_delta, mib_delta(after.private_bytes, before.private_bytes));
                if (i == 4) {
                    const auto info = loader.query_module(*mod);
                    const DWORD64 mbase = info->actual_host_base.value();
                    auto loaded_lookup_ns = [&](std::uint32_t index) {
                        const DWORD64 pc = mbase + img.function_rva(index) + 1u;
                        return median_call_ns([&] {
                            DWORD64 ib = 0;
                            (void)RtlLookupFunctionEntry(pc, &ib, nullptr);
                        });
                    };
                    std::printf("RtlLookupFunctionEntry (loaded module)        first %8.1f ns  middle %8.1f ns  last %8.1f ns\n",
                                loaded_lookup_ns(0), loaded_lookup_ns(middle), loaded_lookup_ns(last));
                }
                t0 = Clock::now();
                (void)loader.unload_module(*mod);
                unload_best = std::min(unload_best, ms_since(t0));
            }
            std::printf("ModuleLoader::load_module       %10.2f ms  (working set +%.1f MiB, private bytes +%.1f MiB while loaded)\n",
                        load_best, ws_delta, private_delta);
            std::printf("ModuleLoader::unload_module     %10.2f ms\n", unload_best);
        }
    }
}

}  // namespace
