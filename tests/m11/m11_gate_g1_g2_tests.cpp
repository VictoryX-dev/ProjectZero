// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstring>

#include "m11_gate_test_support.hpp"

namespace {

using namespace pz::app;
using namespace m11gate;

// Offsets into a PE32+ file used to build deliberately broken copies.
struct PeOffsets {
    std::size_t nt{0};
    std::size_t optional_header{0};
    std::size_t first_section{0};
};

PeOffsets locate(const std::vector<char>& file) {
    PeOffsets o;
    std::uint32_t lfanew = 0;
    std::memcpy(&lfanew, file.data() + 0x3C, sizeof(lfanew));
    o.nt = lfanew;
    std::uint16_t opt_size = 0;
    std::memcpy(&opt_size, file.data() + o.nt + 4 + 16, sizeof(opt_size));
    o.optional_header = o.nt + 24;
    o.first_section = o.optional_header + opt_size;
    return o;
}

class GateG1Test : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(std::filesystem::exists(windowed_exe())) << windowed_exe();
        ASSERT_TRUE(std::filesystem::exists(windowed_manifest())) << windowed_manifest();
    }
    TempDir tmp_;
};

TEST_F(GateG1Test, PassesOnConformanceAppWithGeneratedManifest) {
    const G1Output out = AppCompatGate::evaluate_g1(windowed_exe());
    EXPECT_EQ(out.result.state, GateState::Passed) << out.result.summary;
    EXPECT_TRUE(out.result.diagnostics.empty());
    ASSERT_TRUE(out.image.has_value());
    EXPECT_FALSE(out.image->pe.is_dll);
    EXPECT_EQ(*find_evidence(out.result, "manifest.digest_match"), "true");
    EXPECT_EQ(*find_evidence(out.result, "pe.machine"), "AMD64");
    EXPECT_EQ(*find_evidence(out.result, "manifest.origin"), "Project Zero in-tree conformance guest");
    EXPECT_EQ(*find_evidence(out.result, "manifest.license"), "GPL-3.0-or-later");
    EXPECT_EQ(*find_evidence(out.result, "file.sha256"), *find_evidence(out.result, "manifest.sha256"));
    EXPECT_TRUE(AppCompatGate::image_creates_windows(out.image->pe));
}

TEST_F(GateG1Test, PassesWithExplicitManifestAndIgnoresFileExtension) {
    const auto copy = tmp_.path() / "renamed.dat";  // content, not extension, decides
    std::filesystem::copy_file(windowed_exe(), copy);
    const auto manifest = tmp_.path() / "elsewhere.json";
    write_manifest_for(copy, manifest);
    const G1Output out = AppCompatGate::evaluate_g1(copy, manifest);
    EXPECT_EQ(out.result.state, GateState::Passed) << out.result.summary;
}

TEST_F(GateG1Test, FailsWhenManifestMissing) {
    const auto copy = tmp_.path() / "app.exe";
    std::filesystem::copy_file(windowed_exe(), copy);
    const G1Output out = AppCompatGate::evaluate_g1(copy);
    EXPECT_EQ(out.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(out.result, "G1_MANIFEST_MISSING"));
    EXPECT_TRUE(out.image.has_value());  // the PE itself is fine
}

TEST_F(GateG1Test, FailsOnDigestMismatchAfterAppendingAByte) {
    // Same file name as the manifest names (G1 checks the name since WP-G3 W2B-9a).
    const auto copy = tmp_.path() / windowed_exe().filename();
    std::filesystem::copy_file(windowed_exe(), copy);
    std::filesystem::copy_file(windowed_manifest(), pz::app::default_manifest_path(copy));
    ASSERT_EQ(AppCompatGate::evaluate_g1(copy).result.state, GateState::Passed);
    {
        std::ofstream out(copy, std::ios::binary | std::ios::app);
        out.put('\0');
    }
    const G1Output out = AppCompatGate::evaluate_g1(copy);
    EXPECT_EQ(out.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(out.result, "G1_DIGEST_MISMATCH"));
    EXPECT_EQ(*find_evidence(out.result, "manifest.digest_match"), "false");
}

TEST_F(GateG1Test, FailsOnNonPeBinaryFile) {
    const auto file = tmp_.path() / "blob.exe";
    std::vector<char> junk(4096);
    for (std::size_t i = 0; i < junk.size(); ++i) {
        junk[i] = static_cast<char>((i * 31u + 7u) & 0x7Fu);
    }
    junk[0] = 'X';
    write_all(file, junk);
    write_manifest_for(file, tmp_.path() / "blob.manifest.json");
    const G1Output out = AppCompatGate::evaluate_g1(file);
    EXPECT_EQ(out.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(out.result, "G1_NOT_PE"));
    EXPECT_FALSE(out.image.has_value());
}

TEST_F(GateG1Test, FailsOnTextFileRenamedExe) {
    const auto file = tmp_.path() / "notes.exe";
    write_text(file, "this is just text, not a program\n");
    write_manifest_for(file, tmp_.path() / "notes.manifest.json");
    const G1Output out = AppCompatGate::evaluate_g1(file);
    EXPECT_EQ(out.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(out.result, "G1_NOT_PE"));
}

TEST_F(GateG1Test, FailsOnEmptyAndMissingFiles) {
    const auto empty = tmp_.path() / "empty.exe";
    write_text(empty, "");
    EXPECT_EQ(AppCompatGate::evaluate_g1(empty).result.state, GateState::Failed);
    const G1Output missing = AppCompatGate::evaluate_g1(tmp_.path() / "nope.exe");
    EXPECT_EQ(missing.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(missing.result, "G1_UNREADABLE"));
}

TEST_F(GateG1Test, FailsOnPackageContainersDetectedByContent) {
    const auto zip = tmp_.path() / "game.exe";  // a ZIP/MSIX container pretending to be an exe
    std::vector<char> bytes = {'P', 'K', 0x03, 0x04};
    bytes.resize(2048, 0);
    write_all(zip, bytes);
    write_manifest_for(zip, tmp_.path() / "game.manifest.json");
    const G1Output out = AppCompatGate::evaluate_g1(zip);
    EXPECT_EQ(out.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(out.result, "G1_PACKAGED_CONTAINER"));

    const auto xvd = tmp_.path() / "title.xvc";
    std::vector<char> x(0x400, 0);
    std::memcpy(x.data() + 0x200, "msft-xvd", 8);
    write_all(xvd, x);
    write_manifest_for(xvd, tmp_.path() / "title.manifest.json");
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g1(xvd).result, "G1_PACKAGED_CONTAINER"));
}

TEST_F(GateG1Test, FailsOnTruncatedPe) {
    auto bytes = read_all(windowed_exe());
    ASSERT_GT(bytes.size(), 1024u);
    for (const std::size_t keep : {std::size_t{2}, std::size_t{64}, std::size_t{300}, std::size_t{1024}}) {
        const auto file = tmp_.path() / ("trunc" + std::to_string(keep) + ".exe");
        write_all(file, bytes.data(), keep);
        write_manifest_for(file, tmp_.path() / ("trunc" + std::to_string(keep) + ".manifest.json"));
        const G1Output out = AppCompatGate::evaluate_g1(file);
        EXPECT_EQ(out.result.state, GateState::Failed) << keep;
        EXPECT_TRUE(has_diag(out.result, "G1_PE_PARSE")) << keep;
    }
}

TEST_F(GateG1Test, FailsOnWriteExecuteSection) {
    auto bytes = read_all(windowed_exe());
    const PeOffsets o = locate(bytes);
    std::uint32_t ch = 0;
    std::memcpy(&ch, bytes.data() + o.first_section + 36, sizeof(ch));
    ASSERT_NE(ch & 0x20000000u, 0u) << "first section is expected to be executable";
    ch |= 0x80000000u;  // IMAGE_SCN_MEM_WRITE
    std::memcpy(bytes.data() + o.first_section + 36, &ch, sizeof(ch));
    const auto file = tmp_.path() / "wx.exe";
    write_all(file, bytes);
    write_manifest_for(file, tmp_.path() / "wx.manifest.json");
    const G1Output out = AppCompatGate::evaluate_g1(file);
    EXPECT_EQ(out.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(out.result, "G1_WX_SECTION") || has_diag(out.result, "G1_PE_PARSE"));
}

TEST_F(GateG1Test, FailsOnClrRuntimeHeader) {
    auto bytes = read_all(windowed_exe());
    const PeOffsets o = locate(bytes);
    std::uint32_t section_rva = 0;
    std::memcpy(&section_rva, bytes.data() + o.first_section + 12, sizeof(section_rva));
    const std::size_t dir14 = o.optional_header + 112 + 14 * 8;
    const std::uint32_t size = 72;
    std::memcpy(bytes.data() + dir14, &section_rva, 4);
    std::memcpy(bytes.data() + dir14 + 4, &size, 4);
    const auto file = tmp_.path() / "clr.exe";
    write_all(file, bytes);
    write_manifest_for(file, tmp_.path() / "clr.manifest.json");
    const G1Output out = AppCompatGate::evaluate_g1(file);
    EXPECT_EQ(out.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(out.result, "G1_CLR_IMAGE") || has_diag(out.result, "G1_PE_PARSE"));
}

TEST_F(GateG1Test, ManifestProblemsFailDeterministically) {
    const auto copy = tmp_.path() / "app.exe";
    std::filesystem::copy_file(windowed_exe(), copy);
    const auto manifest = tmp_.path() / "app.manifest.json";
    const std::string good_digest = *find_evidence(AppCompatGate::evaluate_g1(copy, windowed_manifest()).result, "file.sha256");
    auto check = [&](const std::string& body, const char* what) {
        write_text(manifest, body);
        const G1Output out = AppCompatGate::evaluate_g1(copy);
        EXPECT_EQ(out.result.state, GateState::Failed) << what;
        EXPECT_TRUE(has_diag(out.result, "G1_MANIFEST_INVALID")) << what;
    };
    check("", "empty");
    check("{", "truncated");
    check("[1,2]", "not an object");
    check("{\"name\":\"a\",\"origin\":\"b\",\"license\":\"c\"}", "missing sha256");
    check("{\"name\":\"\",\"origin\":\"b\",\"license\":\"c\",\"sha256\":\"" + good_digest + "\"}", "empty name");
    check("{\"name\":\"a\",\"origin\":\"  \",\"license\":\"c\",\"sha256\":\"" + good_digest + "\"}", "blank origin");
    check("{\"name\":\"a\",\"origin\":\"b\",\"license\":1,\"sha256\":\"" + good_digest + "\"}", "non-string license");
    check("{\"name\":\"a\",\"origin\":\"b\",\"license\":\"c\",\"sha256\":\"abc\"}", "short digest");
    check("{\"name\":\"a\",\"name\":\"b\",\"origin\":\"b\",\"license\":\"c\",\"sha256\":\"" + good_digest + "\"}", "duplicate key");
    check("{\"name\":\"a\",\"origin\":\"b\",\"license\":\"c\",\"sha256\":\"" + good_digest + "\",}", "trailing comma");

    // Upper-case digests are accepted.
    std::string upper = good_digest;
    for (char& c : upper) {
        if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
    }
    write_text(manifest, "{\"name\":\"app.exe\",\"origin\":\"b\",\"license\":\"c\",\"sha256\":\"" + upper + "\"}");
    EXPECT_EQ(AppCompatGate::evaluate_g1(copy).result.state, GateState::Passed);
}

// WP-G3 W2B-9a: the manifest authorizes one executable by file name (case-insensitive).
TEST_F(GateG1Test, ManifestForAnotherExecutableNameFails) {
    const auto copy = tmp_.path() / "other_name.exe";
    std::filesystem::copy_file(windowed_exe(), copy);
    // The windowed app's own manifest: correct digest, but it names m11_md_windowed_d3d12_app.exe.
    const G1Output out = AppCompatGate::evaluate_g1(copy, windowed_manifest());
    EXPECT_EQ(out.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(out.result, "G1_MANIFEST_NAME_MISMATCH")) << out.result.summary;
    EXPECT_EQ(*find_evidence(out.result, "manifest.digest_match"), "true");
    EXPECT_EQ(*find_evidence(out.result, "manifest.name_match"), "false");

    // Case differences are not a mismatch (Windows file names are case-insensitive).
    const auto upper = tmp_.path() / "M11_MD_WINDOWED_D3D12_APP.EXE";
    std::filesystem::copy_file(windowed_exe(), upper);
    const G1Output ok = AppCompatGate::evaluate_g1(upper, windowed_manifest());
    EXPECT_EQ(ok.result.state, GateState::Passed) << ok.result.summary;
    EXPECT_EQ(*find_evidence(ok.result, "manifest.name_match"), "true");
}

TEST(GateSequencingTest, FailedGateMakesEveryLaterGateNotReached) {
    AppGateReport report = AppGateReport::begin("x.exe", "abc123");
    GateResult g1;
    g1.id = GateId::G1;
    g1.state = GateState::Failed;
    g1.summary = "boom";
    report.record(g1);
    for (const GateId id : {GateId::G2, GateId::G3, GateId::G5, GateId::G10}) {
        GateResult later;
        later.id = id;
        later.state = GateState::Passed;
        later.summary = "should be coerced";
        later.add_evidence("k", "v");
        report.record(later);
        const GateResult& stored = report.gates[static_cast<std::size_t>(id)];
        EXPECT_EQ(stored.state, GateState::NotReached) << to_string(id);
        EXPECT_TRUE(stored.evidence.empty());
        EXPECT_NE(stored.summary.find("blocked by G1"), std::string::npos) << stored.summary;
    }
    EXPECT_FALSE(report.all_evaluated_gates_passed());
    EXPECT_EQ(report.count(GateState::Failed), 1u);
}

TEST(GateSequencingTest, GateCannotPassAfterANotReachedPredecessor) {
    AppGateReport report = AppGateReport::begin("x.exe", "abc123");
    GateResult g1;
    g1.id = GateId::G1;
    g1.state = GateState::Passed;
    report.record(g1);
    GateResult g3;
    g3.id = GateId::G3;
    g3.state = GateState::Passed;  // G2 was never evaluated
    report.record(g3);
    EXPECT_EQ(report.gates[2].state, GateState::NotReached);
    EXPECT_NE(report.gates[2].summary.find("blocked by G2"), std::string::npos);
    EXPECT_TRUE(report.all_evaluated_gates_passed());
}

TEST(GateSequencingTest, PhaseOneNeverPassesG3ToG7WithoutObservedFacts) {
    AppGateReport report = AppGateReport::begin("x.exe", "abc123");
    for (const GateId id : {GateId::G1, GateId::G2}) {
        GateResult g;
        g.id = id;
        g.state = GateState::Passed;
        report.record(g);
    }
    AppCompatGate::complete_report(report, nullptr);
    for (std::size_t i = 2; i < kGateCount; ++i) {
        EXPECT_EQ(report.gates[i].state, GateState::NotReached) << i;
    }
    EXPECT_EQ(report.gates[7].summary, "not part of M11-A");
    EXPECT_EQ(report.gates[8].summary, "not part of M11-A");
    EXPECT_EQ(report.gates[9].summary, "not part of M11-A");
    EXPECT_FALSE(report.finished_utc.empty());
}

class GateG2Test : public ::testing::Test {
protected:
    static pz::exec::PeImportSymbol named(const char* name) {
        pz::exec::PeImportSymbol s;
        s.name = name;
        return s;
    }
    static pz::exec::PeImportSymbol ordinal(std::uint16_t value) {
        pz::exec::PeImportSymbol s;
        s.by_ordinal = true;
        s.ordinal = value;
        return s;
    }
};

TEST_F(GateG2Test, ConformanceAppReportsHonestUnresolvedImportsPerDll) {
    const G1Output g1 = AppCompatGate::evaluate_g1(windowed_exe());
    ASSERT_TRUE(g1.image.has_value());
    ShimRegistry shim;
    const GateResult g2 = AppCompatGate::evaluate_g2(g1.image->pe, &shim.registry);

    // Today's registry cannot satisfy a stock /MD application: the gate must fail, honestly.
    EXPECT_EQ(g2.state, GateState::Failed) << g2.summary;
    const std::string* total = find_evidence(g2, "imports.total");
    const std::string* resolved = find_evidence(g2, "imports.resolved");
    const std::string* unresolved = find_evidence(g2, "imports.unresolved");
    ASSERT_TRUE(total && resolved && unresolved);
    EXPECT_GT(std::stoull(*unresolved), 0u);
    EXPECT_EQ(std::stoull(*total), std::stoull(*resolved) + std::stoull(*unresolved));

    bool saw_msvcp = false;
    bool saw_user32 = false;
    std::uint64_t sum_total = 0;
    std::uint64_t sum_unresolved = 0;
    for (const auto& [key, value] : g2.evidence) {
        if (key.rfind("dll.", 0) != 0) continue;
        std::string lower = key.substr(4);
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        saw_msvcp = saw_msvcp || lower == "msvcp140.dll";
        saw_user32 = saw_user32 || lower == "user32.dll";
        unsigned long long t = 0, r = 0, u = 0;
        ASSERT_EQ(sscanf_s(value.c_str(), "total=%llu resolved=%llu unresolved=%llu", &t, &r, &u), 3) << value;
        EXPECT_EQ(t, r + u);
        sum_total += t;
        sum_unresolved += u;
    }
    EXPECT_TRUE(saw_msvcp);
    EXPECT_TRUE(saw_user32);
    EXPECT_EQ(sum_total, std::stoull(*total));
    EXPECT_EQ(sum_unresolved, std::stoull(*unresolved));

    // Diagnostics: one per unresolved import up to the cap, then one explicit "N more" record.
    std::size_t listed = 0;
    bool saw_more = false;
    for (const auto& d : g2.diagnostics) {
        if (d.code == "G2_UNRESOLVED_IMPORT") {
            ++listed;
            EXPECT_FALSE(d.module.empty());
            EXPECT_FALSE(d.symbol.empty());
        } else if (d.code == "G2_MORE") {
            saw_more = true;
        }
    }
    EXPECT_EQ(listed, std::min<std::uint64_t>(64u, std::stoull(*unresolved)));
    EXPECT_EQ(saw_more, std::stoull(*unresolved) > 64u);

    GateResult small = AppCompatGate::evaluate_g2(g1.image->pe, &shim.registry, {}, G2Options{.max_listed_diagnostics = 3});
    ASSERT_EQ(small.diagnostics.size(), 4u);
    EXPECT_EQ(small.diagnostics.back().code, "G2_MORE");
    EXPECT_NE(small.diagnostics.back().message.find(std::to_string(std::stoull(*unresolved) - 3)), std::string::npos);
}

TEST_F(GateG2Test, PassesWhenEveryImportResolvesAndReportsDispositions) {
    pz::exec::HostImportRegistry registry;
    ASSERT_TRUE(registry.register_symbol("a.dll", "Alpha", pz::core::HostVirtAddr{0x1000}));
    ASSERT_TRUE(registry.register_symbol("A.DLL", "Beta", pz::core::HostVirtAddr{0x2000}));
    ASSERT_TRUE(registry.register_ordinal("b.dll", 7, pz::core::HostVirtAddr{0x3000}));
    ASSERT_TRUE(registry.register_symbol("delay.dll", "Late", pz::core::HostVirtAddr{0x4000}));
    pz::exec::ParsedPeImage image;
    image.imports.push_back({"a.dll", {named("Alpha"), named("Beta")}});
    image.imports.push_back({"b.dll", {ordinal(7)}});
    pz::exec::PeDelayImportModule delay;
    delay.module_name = "delay.dll";
    delay.symbols = {named("Late")};
    image.delay_imports.push_back(delay);

    const GateResult plain = AppCompatGate::evaluate_g2(image, &registry);
    EXPECT_EQ(plain.state, GateState::Passed) << plain.summary;
    EXPECT_EQ(*find_evidence(plain, "imports.total"), "4");
    EXPECT_EQ(*find_evidence(plain, "imports.unresolved"), "0");
    EXPECT_EQ(find_evidence(plain, "disposition.Interposed"), nullptr);

    int calls = 0;
    const ImportClassifier classifier = [&](std::string_view module, std::string_view symbol, std::uint16_t ord,
                                            bool by_ordinal) -> std::optional<pz::abi::ImportDisposition> {
        ++calls;
        if (by_ordinal) {
            EXPECT_EQ(module, "b.dll");
            EXPECT_EQ(ord, 7u);
            EXPECT_TRUE(symbol.empty());
            return pz::abi::ImportDisposition::HostForwarded;
        }
        return symbol == "Late" ? pz::abi::ImportDisposition::HostForwarded : pz::abi::ImportDisposition::Interposed;
    };
    const GateResult classified = AppCompatGate::evaluate_g2(image, &registry, classifier);
    EXPECT_EQ(classified.state, GateState::Passed) << classified.summary;
    EXPECT_EQ(calls, 4);
    EXPECT_EQ(*find_evidence(classified, "disposition.Interposed"), "2");
    EXPECT_EQ(*find_evidence(classified, "disposition.HostForwarded"), "2");
    EXPECT_EQ(*find_evidence(classified, "disposition.Rejected"), "0");
    EXPECT_EQ(*find_evidence(classified, "disposition.Unclassified"), "0");
}

TEST_F(GateG2Test, ClassifierMarkingOneImportRejectedFailsTheGate) {
    pz::exec::HostImportRegistry registry;
    ASSERT_TRUE(registry.register_symbol("a.dll", "Alpha", pz::core::HostVirtAddr{0x1000}));
    ASSERT_TRUE(registry.register_symbol("a.dll", "Beta", pz::core::HostVirtAddr{0x2000}));
    pz::exec::ParsedPeImage image;
    image.imports.push_back({"a.dll", {named("Alpha"), named("Beta")}});

    const ImportClassifier classifier = [](std::string_view, std::string_view symbol, std::uint16_t, bool)
        -> std::optional<pz::abi::ImportDisposition> {
        return symbol == "Beta" ? pz::abi::ImportDisposition::Rejected : pz::abi::ImportDisposition::Interposed;
    };
    const GateResult g2 = AppCompatGate::evaluate_g2(image, &registry, classifier);
    EXPECT_EQ(g2.state, GateState::Failed);
    ASSERT_EQ(g2.diagnostics.size(), 1u);
    EXPECT_EQ(g2.diagnostics[0].code, "G2_REJECTED_IMPORT");
    EXPECT_EQ(g2.diagnostics[0].module, "a.dll");
    EXPECT_EQ(g2.diagnostics[0].symbol, "Beta");
    EXPECT_EQ(*find_evidence(g2, "imports.rejected"), "1");
    EXPECT_EQ(*find_evidence(g2, "disposition.Rejected"), "1");
}

TEST_F(GateG2Test, UnresolvedOrdinalAndDelayImportsAreReported) {
    pz::exec::HostImportRegistry registry;
    pz::exec::ParsedPeImage image;
    image.imports.push_back({"x.dll", {ordinal(101)}});
    pz::exec::PeDelayImportModule delay;
    delay.module_name = "y.dll";
    delay.symbols = {named("Gone")};
    image.delay_imports.push_back(delay);
    const GateResult g2 = AppCompatGate::evaluate_g2(image, &registry);
    EXPECT_EQ(g2.state, GateState::Failed);
    ASSERT_EQ(g2.diagnostics.size(), 2u);
    EXPECT_EQ(g2.diagnostics[0].symbol, "#101");
    EXPECT_EQ(g2.diagnostics[1].module, "y.dll");
}

TEST_F(GateG2Test, ClassifierOnlyModeAndMissingResolver) {
    pz::exec::ParsedPeImage image;
    image.imports.push_back({"a.dll", {named("Alpha"), named("Beta")}});
    EXPECT_EQ(AppCompatGate::evaluate_g2(image, nullptr).state, GateState::Failed);

    const ImportClassifier only_alpha = [](std::string_view, std::string_view symbol, std::uint16_t, bool)
        -> std::optional<pz::abi::ImportDisposition> {
        if (symbol == "Alpha") return pz::abi::ImportDisposition::Interposed;
        return std::nullopt;  // unclassified => unresolved without a registry
    };
    const GateResult g2 = AppCompatGate::evaluate_g2(image, nullptr, only_alpha);
    EXPECT_EQ(g2.state, GateState::Failed);
    EXPECT_EQ(*find_evidence(g2, "disposition.Unclassified"), "1");
    ASSERT_EQ(g2.diagnostics.size(), 1u);
    EXPECT_EQ(g2.diagnostics[0].symbol, "Beta");
}

TEST_F(GateG2Test, RegistryResolvableImportWithoutDispositionFailsWhenClassifierSupplied) {
    pz::exec::HostImportRegistry registry;
    ASSERT_TRUE(registry.register_symbol("a.dll", "Alpha", pz::core::HostVirtAddr{0x1000}));
    ASSERT_TRUE(registry.register_symbol("a.dll", "Beta", pz::core::HostVirtAddr{0x2000}));
    ASSERT_TRUE(registry.register_ordinal("b.dll", 9, pz::core::HostVirtAddr{0x3000}));
    pz::exec::ParsedPeImage image;
    image.imports.push_back({"a.dll", {named("Alpha"), named("Beta")}});
    image.imports.push_back({"b.dll", {ordinal(9)}});

    // Registry resolves all three; the classifier has no disposition for Beta.
    const ImportClassifier classifier = [](std::string_view, std::string_view symbol, std::uint16_t, bool)
        -> std::optional<pz::abi::ImportDisposition> {
        if (symbol == "Beta") return std::nullopt;
        return pz::abi::ImportDisposition::Interposed;
    };
    const GateResult g2 = AppCompatGate::evaluate_g2(image, &registry, classifier);
    EXPECT_EQ(g2.state, GateState::Failed) << g2.summary;
    ASSERT_EQ(g2.diagnostics.size(), 1u);
    EXPECT_EQ(g2.diagnostics[0].code, "G2_UNCLASSIFIED");
    EXPECT_EQ(g2.diagnostics[0].module, "a.dll");
    EXPECT_EQ(g2.diagnostics[0].symbol, "Beta");
    EXPECT_EQ(*find_evidence(g2, "imports.total"), "3");
    EXPECT_EQ(*find_evidence(g2, "imports.resolved"), "2");
    EXPECT_EQ(*find_evidence(g2, "imports.unresolved"), "1");
    EXPECT_EQ(*find_evidence(g2, "imports.rejected"), "0");
    EXPECT_EQ(*find_evidence(g2, "disposition.Interposed"), "2");
    EXPECT_EQ(*find_evidence(g2, "disposition.Unclassified"), "1");

    // Ordinal imports are listed as "#<ordinal>"; the listing cap applies to this code too.
    const ImportClassifier none = [](std::string_view, std::string_view, std::uint16_t, bool)
        -> std::optional<pz::abi::ImportDisposition> { return std::nullopt; };
    const GateResult all_unclassified = AppCompatGate::evaluate_g2(image, &registry, none);
    EXPECT_EQ(all_unclassified.state, GateState::Failed);
    ASSERT_EQ(all_unclassified.diagnostics.size(), 3u);
    EXPECT_EQ(all_unclassified.diagnostics[2].code, "G2_UNCLASSIFIED");
    EXPECT_EQ(all_unclassified.diagnostics[2].module, "b.dll");
    EXPECT_EQ(all_unclassified.diagnostics[2].symbol, "#9");
    const GateResult capped = AppCompatGate::evaluate_g2(image, &registry, none, G2Options{.max_listed_diagnostics = 1});
    ASSERT_EQ(capped.diagnostics.size(), 2u);
    EXPECT_EQ(capped.diagnostics[0].code, "G2_UNCLASSIFIED");
    EXPECT_EQ(capped.diagnostics[1].code, "G2_MORE");
}

TEST_F(GateG2Test, AllClassifiedStillPassesAndRegistryOnlyBehaviourIsUnchanged) {
    pz::exec::HostImportRegistry registry;
    ASSERT_TRUE(registry.register_symbol("a.dll", "Alpha", pz::core::HostVirtAddr{0x1000}));
    ASSERT_TRUE(registry.register_symbol("a.dll", "Beta", pz::core::HostVirtAddr{0x2000}));
    pz::exec::ParsedPeImage image;
    image.imports.push_back({"a.dll", {named("Alpha"), named("Beta")}});

    const ImportClassifier all = [](std::string_view, std::string_view symbol, std::uint16_t, bool)
        -> std::optional<pz::abi::ImportDisposition> {
        return symbol == "Alpha" ? pz::abi::ImportDisposition::Interposed : pz::abi::ImportDisposition::HostForwarded;
    };
    const GateResult classified = AppCompatGate::evaluate_g2(image, &registry, all);
    EXPECT_EQ(classified.state, GateState::Passed) << classified.summary;
    EXPECT_TRUE(classified.diagnostics.empty());
    EXPECT_EQ(*find_evidence(classified, "disposition.Unclassified"), "0");

    // No classifier: nothing is "unclassified"; a registry-resolvable import passes as before.
    const GateResult registry_only = AppCompatGate::evaluate_g2(image, &registry);
    EXPECT_EQ(registry_only.state, GateState::Passed) << registry_only.summary;
    EXPECT_EQ(find_evidence(registry_only, "disposition.Unclassified"), nullptr);

    // Registry-only with an unresolvable import still reports G2_UNRESOLVED_IMPORT.
    image.imports.push_back({"c.dll", {named("Gone")}});
    const GateResult unresolved = AppCompatGate::evaluate_g2(image, &registry);
    EXPECT_EQ(unresolved.state, GateState::Failed);
    ASSERT_EQ(unresolved.diagnostics.size(), 1u);
    EXPECT_EQ(unresolved.diagnostics[0].code, "G2_UNRESOLVED_IMPORT");
}

}  // namespace
