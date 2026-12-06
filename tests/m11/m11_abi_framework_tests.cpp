// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-E1: provider framework unit tests (module-level resolver hook, import ledger).

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/import_ledger.hpp"
#include "pz/exec/host_imports.hpp"

namespace {

using pz::abi::ImportDisposition;
using pz::abi::ImportLedger;
using pz::abi::ImportRecord;
using pz::core::HostVirtAddr;
using pz::exec::HostImportRegistry;
using pz::exec::ModuleImportRequest;
using pz::exec::ModuleResolverMatch;

int dummy_a() { return 1; }
int dummy_b() { return 2; }
int dummy_c() { return 3; }

HostVirtAddr addr_of(int (*fn)()) {
    return HostVirtAddr{reinterpret_cast<std::uintptr_t>(fn)};
}

std::vector<std::byte> read_binary(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) {
        return {};
    }
    const auto size = static_cast<std::size_t>(in.tellg());
    std::vector<std::byte> bytes(size);
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
    return bytes;
}

TEST(M11AbiRegistry, ResolverIsConsultedOnlyAfterExactSymbolsAndForwarders) {
    HostImportRegistry reg;
    ASSERT_TRUE(reg.register_typed("ucrtbase.dll", "exact_one", &dummy_a).has_value());
    ASSERT_TRUE(reg.register_forwarder("api-ms-win-crt-test-l1-1-0.dll", "fwd_one", "ucrtbase.dll", "exact_one")
                    .has_value());
    std::atomic<int> calls{0};
    ASSERT_TRUE(reg.register_module_resolver(
                       "ucrtbase.dll",
                       ModuleResolverMatch::ExactName,
                       [&](const ModuleImportRequest& req) -> pz::core::Result<HostVirtAddr> {
                           ++calls;
                           EXPECT_TRUE(req.module_name == "ucrtbase.dll" || req.module_name == "ucrtbase");
                           if (req.symbol_name == "via_resolver") {
                               return addr_of(&dummy_b);
                           }
                           return std::unexpected(pz::core::Error::make(
                               pz::core::ErrorCategory::PermissionDenied, "rejected by test policy"));
                       })
                    .has_value());
    EXPECT_EQ(reg.registered_module_resolver_count(), 1u);

    auto exact = reg.resolve("UCRTBASE.DLL", "exact_one");
    ASSERT_TRUE(exact.has_value());
    EXPECT_EQ(exact->value(), addr_of(&dummy_a).value());
    EXPECT_EQ(calls.load(), 0);

    auto fwd = reg.resolve("api-ms-win-crt-test-l1-1-0.dll", "fwd_one");
    ASSERT_TRUE(fwd.has_value());
    EXPECT_EQ(fwd->value(), addr_of(&dummy_a).value());
    EXPECT_EQ(calls.load(), 0);

    auto via = reg.resolve("ucrtbase", "via_resolver");
    ASSERT_TRUE(via.has_value());
    EXPECT_EQ(via->value(), addr_of(&dummy_b).value());
    EXPECT_EQ(calls.load(), 1);

    auto rejected = reg.resolve("ucrtbase.dll", "unknown_symbol");
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().category, pz::core::ErrorCategory::PermissionDenied);
    EXPECT_EQ(calls.load(), 2);
}

TEST(M11AbiRegistry, ForwarderChainEndsInModuleResolver) {
    HostImportRegistry reg;
    ASSERT_TRUE(reg.register_forwarder("api-ms-win-crt-heap-l1-1-0.dll", "calloc", "ucrtbase.dll", "calloc")
                    .has_value());
    ASSERT_TRUE(reg.register_module_resolver(
                       "ucrtbase.dll",
                       ModuleResolverMatch::ExactName,
                       [](const ModuleImportRequest& req) -> pz::core::Result<HostVirtAddr> {
                           if (req.symbol_name == "calloc") {
                               return addr_of(&dummy_c);
                           }
                           return std::unexpected(pz::core::Error::make(
                               pz::core::ErrorCategory::PermissionDenied, "no"));
                       })
                    .has_value());
    auto r = reg.resolve("api-ms-win-crt-heap-l1-1-0.dll", "calloc");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->value(), addr_of(&dummy_c).value());
}

TEST(M11AbiRegistry, PrefixResolverLongestMatchAndExactNameWin) {
    HostImportRegistry reg;
    auto make = [](int (*fn)()) {
        return [fn](const ModuleImportRequest&) -> pz::core::Result<HostVirtAddr> { return addr_of(fn); };
    };
    ASSERT_TRUE(reg.register_module_resolver("api-ms-win-", ModuleResolverMatch::NamePrefix, make(&dummy_a))
                    .has_value());
    ASSERT_TRUE(reg.register_module_resolver("api-ms-win-crt-", ModuleResolverMatch::NamePrefix, make(&dummy_b))
                    .has_value());
    ASSERT_TRUE(reg.register_module_resolver(
                       "api-ms-win-crt-math-l1-1-0.dll", ModuleResolverMatch::ExactName, make(&dummy_c))
                    .has_value());

    EXPECT_EQ(reg.resolve("api-ms-win-core-synch-l1-2-0.dll", "x")->value(), addr_of(&dummy_a).value());
    EXPECT_EQ(reg.resolve("API-MS-WIN-CRT-STDIO-L1-1-0.dll", "x")->value(), addr_of(&dummy_b).value());
    EXPECT_EQ(reg.resolve("api-ms-win-crt-math-l1-1-0", "x")->value(), addr_of(&dummy_c).value());
    EXPECT_TRUE(reg.knows_module("api-ms-win-crt-utility-l1-1-0.dll"));
    EXPECT_FALSE(reg.knows_module("user32.dll"));

    // Re-registering the same key replaces the resolver instead of growing the table.
    ASSERT_TRUE(reg.register_module_resolver("api-ms-win-", ModuleResolverMatch::NamePrefix, make(&dummy_c))
                    .has_value());
    EXPECT_EQ(reg.registered_module_resolver_count(), 3u);
    EXPECT_EQ(reg.resolve("api-ms-win-core-file-l1-1-0.dll", "x")->value(), addr_of(&dummy_c).value());
}

TEST(M11AbiRegistry, OrdinalImportsReachResolverAndExistingBehaviourIsUnchanged) {
    HostImportRegistry reg;
    // Without resolvers: unchanged M3-M10 error categories.
    auto name_miss = reg.resolve("KERNEL32.dll", "Nope");
    ASSERT_FALSE(name_miss.has_value());
    EXPECT_EQ(name_miss.error().category, pz::core::ErrorCategory::PermissionDenied);
    auto ord_miss = reg.resolve_ordinal("d3d12.dll", 101u);
    ASSERT_FALSE(ord_miss.has_value());
    EXPECT_EQ(ord_miss.error().category, pz::core::ErrorCategory::UnsupportedFeature);

    ASSERT_TRUE(reg.register_module_resolver(
                       "d3d12.dll",
                       ModuleResolverMatch::ExactName,
                       [](const ModuleImportRequest& req) -> pz::core::Result<HostVirtAddr> {
                           if (req.by_ordinal && req.ordinal == 101u && req.symbol_name.empty()) {
                               return addr_of(&dummy_a);
                           }
                           return std::unexpected(pz::core::Error::make(
                               pz::core::ErrorCategory::UnsupportedFeature, "no"));
                       })
                    .has_value());
    auto ord = reg.resolve_ordinal("D3D12.dll", 101u);
    ASSERT_TRUE(ord.has_value());
    EXPECT_EQ(ord->value(), addr_of(&dummy_a).value());
}

TEST(M11AbiRegistry, ResolverMayReenterRegistryWithoutDeadlock) {
    HostImportRegistry reg;
    ASSERT_TRUE(reg.register_typed("KERNEL32.dll", "GetTickCount", &dummy_a).has_value());
    ASSERT_TRUE(reg.register_module_resolver(
                       "api-ms-win-core-",
                       ModuleResolverMatch::NamePrefix,
                       [&reg](const ModuleImportRequest& req) -> pz::core::Result<HostVirtAddr> {
                           return reg.resolve("KERNEL32.dll", req.symbol_name);
                       })
                    .has_value());
    auto r = reg.resolve("api-ms-win-core-sysinfo-l1-1-0.dll", "GetTickCount");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->value(), addr_of(&dummy_a).value());
}

TEST(M11AbiRegistry, EnumeratesExactRegistrations) {
    HostImportRegistry reg;
    ASSERT_TRUE(reg.register_typed("KERNEL32.dll", "A", &dummy_a).has_value());
    ASSERT_TRUE(reg.register_typed("KERNEL32.dll", "B", &dummy_b).has_value());
    ASSERT_TRUE(reg.register_typed_ordinal("d3d12.dll", 101u, &dummy_c).has_value());
    ASSERT_TRUE(reg.register_forwarder("api-ms-x.dll", "A", "KERNEL32.dll", "A").has_value());
    int syms = 0;
    int ords = 0;
    int fwds = 0;
    reg.for_each_symbol([&](std::string_view, std::string_view) { ++syms; });
    reg.for_each_ordinal([&](std::string_view, std::uint16_t) { ++ords; });
    reg.for_each_forwarder([&](std::string_view, std::string_view, std::uint16_t) { ++fwds; });
    EXPECT_EQ(syms, 2);
    EXPECT_EQ(ords, 1);
    EXPECT_EQ(fwds, 1);
}

TEST(M11AbiLedger, RecordsFindsAndTotalsPerModule) {
    ImportLedger ledger;
    ledger.record(ImportRecord{.provider = "p1", .module_name = "KERNEL32.dll", .symbol_name = "ExitProcess",
                               .disposition = ImportDisposition::Interposed});
    ledger.record(ImportRecord{.provider = "p1", .module_name = "kernel32", .symbol_name = "RtlCaptureContext",
                               .disposition = ImportDisposition::HostForwarded});
    ledger.record(ImportRecord{.provider = "p2", .module_name = "ucrtbase.dll", .symbol_name = "system",
                               .disposition = ImportDisposition::Rejected});
    ledger.record(ImportRecord{.provider = "p3", .module_name = "d3d12.dll", .ordinal = 101u, .by_ordinal = true,
                               .disposition = ImportDisposition::HostForwarded});
    // Same key again with the same disposition: replaced, no conflict.
    ledger.record(ImportRecord{.provider = "p1b", .module_name = "Kernel32.DLL", .symbol_name = "ExitProcess",
                               .disposition = ImportDisposition::Interposed});
    EXPECT_EQ(ledger.size(), 4u);
    EXPECT_EQ(ledger.disposition_conflicts(), 0u);

    const auto e = ledger.find("KERNEL32.DLL", "ExitProcess");
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->provider, "p1b");
    EXPECT_EQ(e->disposition, ImportDisposition::Interposed);
    EXPECT_FALSE(ledger.find("KERNEL32.dll", "exitprocess").has_value());  // symbols are case-sensitive
    ASSERT_TRUE(ledger.find_ordinal("D3D12", 101u).has_value());

    const auto per_module = ledger.totals_per_module();
    ASSERT_EQ(per_module.count("kernel32"), 1u);
    EXPECT_EQ(per_module.at("kernel32").interposed, 1u);
    EXPECT_EQ(per_module.at("kernel32").host_forwarded, 1u);
    EXPECT_EQ(per_module.at("ucrtbase").rejected, 1u);
    const auto t = ledger.totals();
    EXPECT_EQ(t.total(), 4u);

    // A second, different disposition for the same symbol is a conflict (last one kept).
    ledger.record(ImportRecord{.provider = "p9", .module_name = "ucrtbase.dll", .symbol_name = "system",
                               .disposition = ImportDisposition::Interposed});
    EXPECT_EQ(ledger.disposition_conflicts(), 1u);
    EXPECT_EQ(ledger.find("ucrtbase.dll", "system")->disposition, ImportDisposition::Interposed);

    ledger.clear();
    EXPECT_EQ(ledger.size(), 0u);
}

TEST(M11AbiLedger, ConcurrentRecordingIsSafe) {
    ImportLedger ledger;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&ledger, t] {
            for (int i = 0; i < 500; ++i) {
                const std::string sym = "sym" + std::to_string(i);
                ledger.record(ImportRecord{.provider = "p", .module_name = (t % 2 == 0) ? "a.dll" : "b.dll",
                                           .symbol_name = sym, .disposition = ImportDisposition::HostForwarded});
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    EXPECT_EQ(ledger.size(), 1000u);
    EXPECT_EQ(ledger.disposition_conflicts(), 0u);
}

TEST(M11AbiLedger, JoinsAgainstARealImageImportTable) {
    const auto bytes = read_binary(std::filesystem::path{PZ_PAYLOAD_DIR} / "payload_f_imports.dll");
    ASSERT_FALSE(bytes.empty());
    ImportLedger ledger;
    auto empty_join = ledger.join_image_imports(bytes);
    ASSERT_TRUE(empty_join.has_value());
    ASSERT_FALSE(empty_join->rows.empty());
    EXPECT_EQ(empty_join->unrecorded, empty_join->rows.size());

    // Record the first import and join again.
    const auto& first = empty_join->rows.front();
    ledger.record(ImportRecord{.provider = "test", .module_name = first.module_name,
                               .symbol_name = first.symbol_name, .ordinal = first.ordinal,
                               .by_ordinal = first.by_ordinal, .disposition = ImportDisposition::Interposed});
    auto joined = ledger.join_image_imports(bytes);
    ASSERT_TRUE(joined.has_value());
    EXPECT_EQ(joined->unrecorded, empty_join->rows.size() - 1u);
    EXPECT_TRUE(joined->rows.front().recorded);
    EXPECT_EQ(joined->rows.front().provider, "test");
    EXPECT_EQ(joined->totals.interposed, 1u);
    EXPECT_EQ(joined->per_module.at(first.module_name).interposed, 1u);

    const std::vector<std::byte> garbage(64, std::byte{0x42});
    EXPECT_FALSE(ledger.join_image_imports(garbage).has_value());
}

}  // namespace
