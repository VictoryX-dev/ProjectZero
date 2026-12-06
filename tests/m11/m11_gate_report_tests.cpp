// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <wincodec.h>
#include <wrl/client.h>

#include <cstring>

#include "m11_gate_test_support.hpp"

namespace {

using namespace pz::app;
using namespace m11gate;

std::span<const std::byte> bytes_of(std::string_view s) {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

// ---------------------------------------------------------------------------------------
// Primitives
// ---------------------------------------------------------------------------------------

TEST(GatePrimitives, Sha256KnownVectorsThroughCng) {
    EXPECT_EQ(*sha256_hex(bytes_of("")), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(*sha256_hex(bytes_of("abc")), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(*sha256_hex(bytes_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

TEST(GatePrimitives, Crc32AndAdler32KnownVectors) {
    EXPECT_EQ(crc32_ieee(bytes_of("123456789")), 0xCBF43926u);
    EXPECT_EQ(crc32_ieee(bytes_of("")), 0u);
    // Incremental update equals one-shot.
    const auto data = bytes_of("The quick brown fox jumps over the lazy dog");
    EXPECT_EQ(crc32_ieee_update(crc32_ieee(data.first(10)), data.subspan(10)), crc32_ieee(data));
    EXPECT_EQ(crc32_ieee(data), 0x414FA339u);
    EXPECT_EQ(adler32(bytes_of("Wikipedia")), 0x11E60398u);
    EXPECT_EQ(adler32(bytes_of("")), 1u);
    // Longer than the 5552-byte modulo interval.
    std::vector<std::byte> big(100000, std::byte{0xFF});
    std::uint64_t a = 1, b = 0;
    for (const std::byte v : big) {
        a = (a + static_cast<std::uint64_t>(v)) % 65521u;
        b = (b + a) % 65521u;
    }
    EXPECT_EQ(adler32(big), static_cast<std::uint32_t>((b << 16) | a));
}

TEST(GatePrimitives, BoundedFileReadEnforcesTheCap) {
    TempDir tmp;
    const auto file = tmp.path() / "f.bin";
    write_text(file, std::string(100, 'x'));
    EXPECT_TRUE(read_file_bounded(file, 100).has_value());
    const auto too_big = read_file_bounded(file, 99);
    ASSERT_FALSE(too_big.has_value());
    EXPECT_EQ(too_big.error().category, pz::core::ErrorCategory::OutOfBounds);
    EXPECT_FALSE(read_file_bounded(tmp.path() / "missing", 100).has_value());
    EXPECT_FALSE(read_file_bounded(tmp.path(), 100).has_value());  // a directory
}

// ---------------------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------------------

TEST(GateJson, AcceptsValidDocuments) {
    auto v = json::parse(" {\"a\": [1, -0.5e+10, true, false, null, \"x\"], \"b\": {\"c\": \"\\u00e9\\ud83d\\ude00\\n\"}} ");
    ASSERT_TRUE(v.has_value()) << v.error();
    ASSERT_NE(v->find("a"), nullptr);
    EXPECT_EQ(v->find("a")->items.size(), 6u);
    EXPECT_EQ(v->find("a")->items[1].text, "-0.5e+10");
    EXPECT_EQ(v->find("b")->find("c")->text, "\xC3\xA9\xF0\x9F\x98\x80\n");
    EXPECT_TRUE(json::parse("\xEF\xBB\xBF{}").has_value());  // BOM tolerated
    EXPECT_TRUE(json::parse("[]").has_value());
    EXPECT_TRUE(json::parse("0").has_value());
}

TEST(GateJson, RejectsMalformedDocumentsDeterministically) {
    const char* bad[] = {
        "", "   ", "{", "}", "[", "[1,]", "[,1]", "{\"a\":1,}", "{\"a\"}", "{\"a\":}", "{a:1}", "{'a':1}",
        "01", "1.", ".5", "-", "+1", "1e", "0x10", "nul", "truee", "[1] x", "{}{}", "{\"a\":1,\"a\":2}",
        "\"abc", "\"\\x\"", "\"\\u12\"", "\"\\ud800\"", "\"\\udc00\"", "\"\\ud800\\u0041\"", "\"\\u0000\"",
        "\"tab\there\"", "\"\xC3\x28\"", "\"\xC0\xAF\"", "\"\xED\xA0\x80\"", "\"\xF5\x80\x80\x80\"",
        "// c\n1", "/* c */ 1", "[1 2]", "{\"a\" 1}", "NaN", "Infinity",
    };
    for (const char* doc : bad) {
        const auto r = json::parse(doc);
        EXPECT_FALSE(r.has_value()) << "accepted: " << doc;
        if (!r.has_value()) {
            EXPECT_FALSE(r.error().empty());
            EXPECT_EQ(r.error(), json::parse(doc).error());  // deterministic diagnostics
        }
    }
    // Depth limit.
    std::string deep(json::kMaxDepth + 2, '[');
    deep += std::string(json::kMaxDepth + 2, ']');
    EXPECT_FALSE(json::parse(deep).has_value());
    std::string ok(json::kMaxDepth, '[');
    ok += std::string(json::kMaxDepth, ']');
    EXPECT_TRUE(json::parse(ok).has_value());
}

TEST(GateJson, QuoteEscapesAndSanitizes) {
    EXPECT_EQ(json::quote("a\"b\\c\n\t\x01"), "\"a\\\"b\\\\c\\n\\t\\u0001\"");
    EXPECT_EQ(json::quote("\xC3\xA9"), "\"\xC3\xA9\"");
    EXPECT_EQ(json::quote("bad\xFF" "x"), "\"bad\xEF\xBF\xBD" "x\"");  // invalid UTF-8 -> U+FFFD
    const auto round = json::parse(json::quote(std::string("ctl\x1F\x7F end\"\\/ \xE2\x82\xAC")));
    ASSERT_TRUE(round.has_value());
    EXPECT_EQ(round->text, std::string("ctl\x1F\x7F end\"\\/ \xE2\x82\xAC"));
}

TEST(GateJson, ManifestParsing) {
    const auto ok = parse_authorization_manifest(
        "{\"name\":\"n\",\"origin\":\"o\",\"license\":\"l\",\"sha256\":\"" + std::string(64, 'A') + "\",\"extra\":[1]}");
    ASSERT_TRUE(ok.has_value()) << ok.error();
    EXPECT_EQ(ok->sha256, std::string(64, 'a'));
    EXPECT_FALSE(parse_authorization_manifest("{\"name\":\"n\"}").has_value());
    EXPECT_FALSE(parse_authorization_manifest("{\"name\":\"n\",\"origin\":\"o\",\"license\":\"l\",\"sha256\":\"" +
                                              std::string(63, 'a') + "\"}").has_value());
    EXPECT_FALSE(parse_authorization_manifest("{\"name\":\"n\",\"origin\":\"o\",\"license\":\"l\",\"sha256\":\"" +
                                              std::string(63, 'a') + "g\"}").has_value());
}

// ---------------------------------------------------------------------------------------
// Report writer
// ---------------------------------------------------------------------------------------

AppGateReport sample_report() {
    AppGateReport report = AppGateReport::begin("C:\\games\\\"quoted\" app.exe", "deadbeef1234");
    report.manifest_path = "C:\\games\\app.manifest.json";
    GateResult g1;
    g1.id = GateId::G1;
    g1.state = GateState::Passed;
    g1.summary = "ok \xE2\x82\xAC";
    g1.add_evidence("file.sha256", std::string(64, 'a'));
    g1.add_evidence("weird", "line1\nline2\t\"q\" \\ \x01 end");
    g1.add_evidence("weird", "duplicate keys are allowed and ordered");
    report.record(g1);
    GateResult g2;
    g2.id = GateId::G2;
    g2.state = GateState::Failed;
    g2.summary = "2 unresolved";
    g2.add_diagnostic("G2_UNRESOLVED_IMPORT", "no binding", "MSVCP140.dll", "?_Xlength_error@std@@YAXPEBD@Z");
    g2.add_diagnostic("G2_MORE", "5 more", "", "");
    report.record(g2);
    AppCompatGate::complete_report(report, nullptr);
    return report;
}

TEST(GateReport, JsonContainsAllTenGatesAndRoundTripsThroughTheReader) {
    const AppGateReport report = sample_report();
    const std::string text = report_to_json(report);
    const auto parsed = json::parse(text);
    ASSERT_TRUE(parsed.has_value()) << parsed.error();

    EXPECT_EQ(parsed->find("schema")->text, "pz.app_gate_report/1");
    EXPECT_EQ(parsed->find("input_path")->text, report.input_path);
    EXPECT_EQ(parsed->find("manifest_path")->text, report.manifest_path);
    EXPECT_EQ(parsed->find("runtime_baseline_commit")->text, "deadbeef1234");
    EXPECT_EQ(parsed->find("started_utc")->text, report.started_utc);
    EXPECT_EQ(parsed->find("finished_utc")->text, report.finished_utc);
    EXPECT_EQ(report.started_utc.size(), 20u);  // YYYY-MM-DDTHH:MM:SSZ
    EXPECT_EQ(parsed->find("all_evaluated_gates_passed")->boolean, false);
    EXPECT_EQ(parsed->find("gates_passed")->text, "1");
    EXPECT_EQ(parsed->find("gates_failed")->text, "1");
    EXPECT_EQ(parsed->find("gates_not_reached")->text, "8");

    const json::Value* gates = parsed->find("gates");
    ASSERT_NE(gates, nullptr);
    ASSERT_EQ(gates->items.size(), 10u);
    const char* expected_ids[] = {"G1", "G2", "G3", "G4", "G5", "G6", "G7", "G8", "G9", "G10"};
    for (std::size_t i = 0; i < 10; ++i) {
        const json::Value& g = gates->items[i];
        EXPECT_EQ(g.find("id")->text, expected_ids[i]);
        EXPECT_EQ(g.find("state")->text, std::string(to_string(report.gates[i].state)));
        EXPECT_EQ(g.find("summary")->text, report.gates[i].summary);
        ASSERT_EQ(g.find("evidence")->items.size(), report.gates[i].evidence.size());
        ASSERT_EQ(g.find("diagnostics")->items.size(), report.gates[i].diagnostics.size());
    }
    const json::Value& g1 = gates->items[0];
    EXPECT_EQ(g1.find("evidence")->items[1].find("value")->text, report.gates[0].evidence[1].second);
    EXPECT_EQ(g1.find("evidence")->items[2].find("key")->text, "weird");
    const json::Value& d = gates->items[1].find("diagnostics")->items[0];
    EXPECT_EQ(d.find("code")->text, "G2_UNRESOLVED_IMPORT");
    EXPECT_EQ(d.find("module")->text, "MSVCP140.dll");
    EXPECT_EQ(d.find("symbol")->text, "?_Xlength_error@std@@YAXPEBD@Z");
    EXPECT_EQ(gates->items[7].find("summary")->text, "not part of M11-A");
    EXPECT_EQ(gates->items[2].find("state")->text, "NotReached");

    // Stable key order: the same report serializes identically, and top-level keys are ordered.
    EXPECT_EQ(report_to_json(report), text);
    EXPECT_LT(text.find("\"schema\""), text.find("\"input_path\""));
    EXPECT_LT(text.find("\"input_path\""), text.find("\"gates\""));
    EXPECT_LT(text.find("\"id\""), text.find("\"state\""));
    EXPECT_LT(text.find("\"state\""), text.find("\"evidence\""));
}

TEST(GateReport, JsonHighestPassedGateIsGateNameOrNull) {
    // sample_report(): G1 passed, G2 failed.
    {
        const auto parsed = json::parse(report_to_json(sample_report()));
        ASSERT_TRUE(parsed.has_value()) << parsed.error();
        const json::Value* h = parsed->find("highest_passed_gate");
        ASSERT_NE(h, nullptr);
        EXPECT_EQ(h->kind, json::Kind::String);
        EXPECT_EQ(h->text, "G1");
        const json::Value* f = parsed->find("fault_after_last_gate");
        ASSERT_NE(f, nullptr);
        EXPECT_EQ(f->kind, json::Kind::Null);
    }
    // G1 not passed: JSON null.
    {
        AppGateReport report = AppGateReport::begin("x.exe", "base");
        AppCompatGate::complete_report(report, nullptr);
        const auto parsed = json::parse(report_to_json(report));
        ASSERT_TRUE(parsed.has_value()) << parsed.error();
        const json::Value* h = parsed->find("highest_passed_gate");
        ASSERT_NE(h, nullptr);
        EXPECT_EQ(h->kind, json::Kind::Null);
    }
    // Higher gate name uses the same spelling as the gates array ("G10" style names).
    {
        AppGateReport report = AppGateReport::begin("x.exe", "base");
        for (std::size_t i = 0; i < 10; ++i) {
            report.gates[i].state = GateState::Passed;
        }
        const auto parsed = json::parse(report_to_json(report));
        ASSERT_TRUE(parsed.has_value()) << parsed.error();
        EXPECT_EQ(parsed->find("highest_passed_gate")->text, "G10");
    }
}

TEST(GateReport, WritesFileAndReadsBack) {
    TempDir tmp;
    const auto path = tmp.path() / "sub" / "report.json";
    ASSERT_TRUE(write_report_json(path, sample_report()).has_value());
    const auto bytes = read_all(path);
    ASSERT_FALSE(bytes.empty());
    EXPECT_TRUE(json::parse(std::string_view(bytes.data(), bytes.size())).has_value());
    EXPECT_FALSE(write_report_json(tmp.path(), sample_report()).has_value());  // a directory
}

TEST(GateReport, RealConformanceRunProducesAFailedG2ReportWithPhaseOneGates) {
    AppGateReport report = AppGateReport::begin(path_to_utf8(windowed_exe()), PZ_GATE_BASELINE_COMMIT);
    G1Output g1 = AppCompatGate::evaluate_g1(windowed_exe());
    ASSERT_TRUE(g1.image.has_value());
    report.record(std::move(g1.result));
    ShimRegistry shim;
    report.record(AppCompatGate::evaluate_g2(g1.image->pe, &shim.registry));
    AppCompatGate::complete_report(report, nullptr);
    EXPECT_EQ(report.gates[0].state, GateState::Passed);
    EXPECT_EQ(report.gates[1].state, GateState::Failed);
    for (std::size_t i = 2; i < kGateCount; ++i) {
        EXPECT_EQ(report.gates[i].state, GateState::NotReached) << i;
    }
    EXPECT_FALSE(report.all_evaluated_gates_passed());
    EXPECT_TRUE(json::parse(report_to_json(report)).has_value());
}

// ---------------------------------------------------------------------------------------
// Every failed check is reported (owner: "report all failed gate checks, rather than only the first failure")
// ---------------------------------------------------------------------------------------

TEST(GateFailedChecks, G1SummaryNamesTheCountAndEveryCodeAndTheEvidenceCountsTheTables) {
    TempDir tmp;
    const auto copy = tmp.path() / "renamed_app.exe";
    std::filesystem::copy_file(windowed_exe(), copy);
    // A manifest of another executable with another digest: two independent G1 failures in one image that parsed.
    write_text(default_manifest_path(copy),
               "{\"name\":\"other.exe\",\"origin\":\"o\",\"license\":\"l\",\"sha256\":\"" + std::string(64, '0') + "\"}");
    const G1Output out = AppCompatGate::evaluate_g1(copy);
    ASSERT_TRUE(out.image.has_value());
    EXPECT_EQ(out.result.state, GateState::Failed);
    ASSERT_EQ(out.result.diagnostics.size(), 2u);
    EXPECT_EQ(out.result.summary, "2 G1 check(s) failed: G1_MANIFEST_NAME_MISMATCH, G1_DIGEST_MISMATCH");
    EXPECT_EQ(out.result.summary.find("first"), std::string::npos);
    EXPECT_EQ(out.result.failed_checks(), 2u);
    // The function table and the relocation table of the image, as G1 parsed them.
    const std::string* functions = find_evidence(out.result, "pe.runtime_function_count");
    const std::string* relocations = find_evidence(out.result, "pe.relocation_count");
    ASSERT_NE(functions, nullptr);
    ASSERT_NE(relocations, nullptr);
    EXPECT_EQ(*functions, std::to_string(out.image->pe.runtime_functions.size()));
    EXPECT_EQ(*relocations, std::to_string(out.image->pe.relocations.size()));
}

TEST(GateFailedChecks, G1OfAFileThatIsNotAPeImageHasNoPeEvidence) {
    TempDir tmp;
    const auto file = tmp.path() / "notes.exe";
    write_text(file, "this is just text, not a program\n");
    const G1Output out = AppCompatGate::evaluate_g1(file);
    EXPECT_FALSE(out.image.has_value());
    EXPECT_EQ(find_evidence(out.result, "pe.runtime_function_count"), nullptr);
    EXPECT_EQ(find_evidence(out.result, "pe.relocation_count"), nullptr);
    EXPECT_EQ(out.result.summary, "2 G1 check(s) failed: G1_NOT_PE, G1_MANIFEST_MISSING");
}

TEST(GateFailedChecks, G3To7SummariesNameTheCountAndEveryCode) {
    // A default fact set fails two checks of G3.
    const GateResult g3 = AppCompatGate::evaluate_g3(EntryFacts{});
    ASSERT_EQ(g3.state, GateState::Failed);
    EXPECT_EQ(g3.summary, "2 check(s) failed: G3_ENTRY_NOT_INVOKED, G3_NO_PROGRESS");

    // G4: a record that stands for unlisted refusals counts all of them, and the cut lists say so.
    ServiceFacts services{};
    services.heap_calls = 1;
    services.rejections.push_back(ServiceRejection{"a.dll", "A", "refused A"});
    services.rejections.push_back(ServiceRejection{"", "", "5 more runtime refusal(s) not listed", 5});
    services.dynamic_lookup_misses = 12;
    for (int i = 0; i < 8; ++i) {
        services.dynamic_lookup_miss_names.push_back("kernel32.dll!Miss" + std::to_string(i));
    }
    services.list_totals.emplace_back("services.runtime_refusals", "6 total, 1 listed");
    const GateResult g4 = AppCompatGate::evaluate_g4(services);
    ASSERT_EQ(g4.state, GateState::Failed);
    EXPECT_EQ(g4.summary, "6 check(s) failed: G4_SERVICE_REJECTED x6");
    EXPECT_EQ(g4.failed_checks(), 6u);
    EXPECT_EQ(g4.diagnostics.size(), 2u);
    EXPECT_EQ(*find_evidence(g4, "services.dynamic_lookup_misses"), "12");
    EXPECT_EQ(*find_evidence(g4, "services.dynamic_lookup_miss_names_listed"), "8 of 12 (the list shows the first 8 only)");
    EXPECT_EQ(*find_evidence(g4, "services.runtime_refusals"), "6 total, 1 listed");
    services.dynamic_lookup_misses_lower_bound = true;
    EXPECT_EQ(*find_evidence(AppCompatGate::evaluate_g4(services), "services.dynamic_lookup_miss_names_listed"),
              "8 of at least 12 (the list shows the first 8 only)");
    // Nothing cut, nothing said.
    services.dynamic_lookup_misses = 8;
    EXPECT_EQ(find_evidence(AppCompatGate::evaluate_g4(services), "services.dynamic_lookup_miss_names_listed"), nullptr);
}

TEST(GateFailedChecks, TheStaticAuditOfG2IsRecordedBehindAFailedG1AndNothingElseIs) {
    AppGateReport report = AppGateReport::begin("x.exe", "base");
    GateResult g1;
    g1.id = GateId::G1;
    g1.state = GateState::Failed;
    g1.summary = "1 G1 check(s) failed: G1_MANIFEST_MISSING";
    g1.add_diagnostic("G1_MANIFEST_MISSING", "no manifest");
    report.record(g1);

    GateResult g2;
    g2.id = GateId::G2;
    g2.state = GateState::Failed;
    g2.add_diagnostic("G2_UNRESOLVED_IMPORT", "no binding", "a.dll", "A");
    g2.add_diagnostic("G2_MORE", "40 more unresolved, rejected or unclassified import(s) not listed", "", "", 40);
    // The sequencing rule of record() is unchanged: it still blocks G2 behind a failed G1.
    report.record(g2);
    EXPECT_EQ(report.gates[1].state, GateState::NotReached);
    EXPECT_EQ(report.gates[1].summary, "blocked by G1: Failed");
    report.record_static_audit_after_failed_g1(g2);
    EXPECT_EQ(report.gates[1].state, GateState::Failed);

    // Only G2: every other gate keeps the sequencing rule.
    GateResult g3;
    g3.id = GateId::G3;
    g3.state = GateState::Passed;
    report.record_static_audit_after_failed_g1(g3);
    EXPECT_EQ(report.gates[2].state, GateState::NotReached);
    EXPECT_EQ(report.gates[2].summary, "blocked by G1: Failed");

    AppCompatGate::complete_report(report, nullptr);
    for (std::size_t i = 2; i < 7; ++i) {
        EXPECT_EQ(report.gates[i].state, GateState::NotReached) << i;
        EXPECT_EQ(report.gates[i].summary, "blocked by G1: Failed") << i;
    }
    EXPECT_FALSE(report.passed_through(GateId::G2));
    EXPECT_FALSE(report.highest_passed_gate().has_value());
    EXPECT_FALSE(report.all_evaluated_gates_passed());

    // A G2 that PASSED behind a failed G1 never makes the report pass anything either.
    AppGateReport passed = AppGateReport::begin("x.exe", "base");
    passed.record(g1);
    GateResult ok;
    ok.id = GateId::G2;
    ok.state = GateState::Passed;
    passed.record_static_audit_after_failed_g1(ok);
    EXPECT_EQ(passed.gates[1].state, GateState::Passed);
    EXPECT_FALSE(passed.passed_through(GateId::G2));
    EXPECT_FALSE(passed.highest_passed_gate().has_value());
    EXPECT_EQ(passed.failed_check_total(), 1u);

    // With a passed G1 the method is record().
    AppGateReport normal = AppGateReport::begin("x.exe", "base");
    GateResult g1_ok;
    g1_ok.id = GateId::G1;
    g1_ok.state = GateState::Passed;
    normal.record(g1_ok);
    normal.record_static_audit_after_failed_g1(g2);
    EXPECT_EQ(normal.gates[1].state, GateState::Failed);
}

TEST(GateFailedChecks, FailedCheckCountsArePerGateAndCountWhatARecordStandsFor) {
    AppGateReport report = AppGateReport::begin("x.exe", "base");
    GateResult g1;
    g1.id = GateId::G1;
    g1.state = GateState::Failed;
    g1.add_diagnostic("G1_MANIFEST_MISSING", "a");
    g1.add_diagnostic("G1_DIGEST_MISMATCH", "b");
    report.record(g1);
    GateResult g2;
    g2.id = GateId::G2;
    g2.state = GateState::Failed;
    g2.add_diagnostic("G2_UNRESOLVED_IMPORT", "x", "a.dll", "A");
    g2.add_diagnostic("G2_MORE", "40 more", "", "", 40);
    report.record_static_audit_after_failed_g1(g2);
    AppCompatGate::complete_report(report, nullptr);

    EXPECT_EQ(report.failed_check_total(), 43u);
    const auto counts = report.failed_check_counts();
    ASSERT_EQ(counts.size(), 2u);
    EXPECT_EQ(counts[0].first, GateId::G1);
    EXPECT_EQ(counts[0].second, 2u);
    EXPECT_EQ(counts[1].first, GateId::G2);
    EXPECT_EQ(counts[1].second, 41u);

    const auto parsed = json::parse(report_to_json(report));
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    const json::Value* failed = parsed->find("failed_checks");
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(failed->find("total")->text, "43");
    const json::Value* per_gate = failed->find("per_gate");
    ASSERT_NE(per_gate, nullptr);
    EXPECT_EQ(per_gate->find("G1")->text, "2");
    EXPECT_EQ(per_gate->find("G2")->text, "41");
    EXPECT_EQ(per_gate->find("G3"), nullptr);
    // The fields the launcher reads are still there, with their meaning.
    EXPECT_EQ(parsed->find("all_evaluated_gates_passed")->boolean, false);
    EXPECT_EQ(parsed->find("run_classification")->text, "standard");
    EXPECT_EQ(parsed->find("gates_failed")->text, "2");

    // A report without a failure says so.
    AppGateReport clean = AppGateReport::begin("x.exe", "base");
    AppCompatGate::complete_report(clean, nullptr);
    const auto clean_json = json::parse(report_to_json(clean));
    ASSERT_TRUE(clean_json.has_value());
    EXPECT_EQ(clean_json->find("failed_checks")->find("total")->text, "0");
    EXPECT_TRUE(clean_json->find("failed_checks")->find("per_gate")->keys.empty());

    // A Failed gate without any diagnostic still failed once.
    GateResult bare;
    bare.id = GateId::G1;
    bare.state = GateState::Failed;
    EXPECT_EQ(bare.failed_checks(), 1u);
    bare.state = GateState::NotReached;
    EXPECT_EQ(bare.failed_checks(), 0u);
}

// ---------------------------------------------------------------------------------------
// The production run's counterpart of G1: a pinned digest instead of an authorization manifest
// ---------------------------------------------------------------------------------------

TEST(GatePinnedG1, ADigestThatEqualsTheFilePassesWithoutAnyManifestAndSaysWhatItIs) {
    TempDir tmp;
    const auto copy = tmp.path() / "guest.exe";
    std::filesystem::copy_file(windowed_exe(), copy);  // no manifest beside the copy
    const auto digest = sha256_hex(std::as_bytes(std::span<const char>(read_all(copy))));
    ASSERT_TRUE(digest.has_value());
    for (const std::string& expected : {*digest, [&] {
                                          std::string up = *digest;
                                          for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                                          return up;
                                      }()}) {
        const G1Output out = AppCompatGate::evaluate_g1_pinned(copy, expected);
        ASSERT_EQ(out.result.state, GateState::Passed) << out.result.summary;
        EXPECT_TRUE(out.image.has_value());
        EXPECT_EQ(*find_evidence(out.result, "authorization.source"), "pinned digest (--expect-sha256)");
        EXPECT_EQ(*find_evidence(out.result, "pinned.sha256"), *digest);  // reported lowercase
        EXPECT_EQ(*find_evidence(out.result, "pinned.digest_match"), "true");
        EXPECT_EQ(find_evidence(out.result, "manifest.path"), nullptr);
        EXPECT_EQ(out.result.summary.find("manifest"), std::string::npos) << out.result.summary;
        EXPECT_EQ(out.result.summary.find("authorized"), std::string::npos) << out.result.summary;
        EXPECT_NE(find_evidence(out.result, "pe.runtime_function_count"), nullptr);
    }
    EXPECT_FALSE(std::filesystem::exists(default_manifest_path(copy)));
}

TEST(GatePinnedG1, AWrongOrMalformedDigestAndEveryImageProblemAreDistinctDiagnostics) {
    TempDir tmp;
    const auto copy = tmp.path() / "guest.exe";
    std::filesystem::copy_file(windowed_exe(), copy);
    const G1Output wrong = AppCompatGate::evaluate_g1_pinned(copy, std::string(64, '0'));
    EXPECT_EQ(wrong.result.state, GateState::Failed);
    EXPECT_TRUE(has_diag(wrong.result, "G1_PINNED_DIGEST_MISMATCH"));
    EXPECT_FALSE(has_diag(wrong.result, "G1_DIGEST_MISMATCH"));  // the manifest's code is never used here
    EXPECT_EQ(*find_evidence(wrong.result, "pinned.digest_match"), "false");
    EXPECT_TRUE(wrong.image.has_value());  // parsed: a problem list can say more than one thing

    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g1_pinned(copy, "abc").result, "G1_PINNED_DIGEST_INVALID"));

    const auto text = tmp.path() / "notes.exe";
    write_text(text, "this is just text, not a program\n");
    const G1Output not_pe = AppCompatGate::evaluate_g1_pinned(text, std::string(64, '0'));
    EXPECT_TRUE(has_diag(not_pe.result, "G1_NOT_PE"));
    EXPECT_TRUE(has_diag(not_pe.result, "G1_PINNED_DIGEST_MISMATCH"));
    EXPECT_FALSE(not_pe.image.has_value());

    const G1Output missing = AppCompatGate::evaluate_g1_pinned(tmp.path() / "absent.exe", std::string(64, '0'));
    EXPECT_TRUE(has_diag(missing.result, "G1_UNREADABLE"));
    EXPECT_FALSE(has_diag(missing.result, "G1_PINNED_DIGEST_MISMATCH"));  // nothing was read to compare
}

TEST(GatePinnedG1, TheFileChecksAloneAreTheSharedPartOfG1) {
    const G1Output checked = AppCompatGate::evaluate_image_file(windowed_exe());
    EXPECT_EQ(checked.result.state, GateState::Passed) << checked.result.summary;
    // The gate's G1 (manifest) records the same evidence for the same file.
    const G1Output gate_g1 = AppCompatGate::evaluate_g1(windowed_exe());
    for (const char* key : {"file.sha256", "file.size_bytes", "pe.section_count", "pe.import_module_count",
                            "pe.runtime_function_count", "pe.relocation_count"}) {
        ASSERT_NE(find_evidence(checked.result, key), nullptr) << key;
        ASSERT_NE(find_evidence(gate_g1.result, key), nullptr) << key;
        EXPECT_EQ(*find_evidence(checked.result, key), *find_evidence(gate_g1.result, key)) << key;
    }
}

// ---------------------------------------------------------------------------------------
// PNG
// ---------------------------------------------------------------------------------------

RgbaImage gradient(std::uint32_t w, std::uint32_t h) {
    RgbaImage img;
    img.width = w;
    img.height = h;
    img.rgba.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t* p = img.rgba.data() + (static_cast<std::size_t>(y) * w + x) * 4;
            p[0] = static_cast<std::uint8_t>(x * 7 + y);
            p[1] = static_cast<std::uint8_t>(y * 3);
            p[2] = static_cast<std::uint8_t>(x ^ y);
            p[3] = static_cast<std::uint8_t>(255 - (x & 0x7F));
        }
    }
    return img;
}

std::uint32_t be32(const std::vector<std::byte>& d, std::size_t off) {
    return (static_cast<std::uint32_t>(d[off]) << 24) | (static_cast<std::uint32_t>(d[off + 1]) << 16) |
           (static_cast<std::uint32_t>(d[off + 2]) << 8) | static_cast<std::uint32_t>(d[off + 3]);
}

struct ChunkInfo {
    std::string type;
    std::size_t data_offset;
    std::uint32_t length;
};

std::vector<ChunkInfo> walk_chunks(const std::vector<std::byte>& png) {
    std::vector<ChunkInfo> chunks;
    std::size_t pos = 8;
    while (pos + 12 <= png.size()) {
        ChunkInfo c;
        c.length = be32(png, pos);
        c.type.assign(reinterpret_cast<const char*>(png.data() + pos + 4), 4);
        c.data_offset = pos + 8;
        chunks.push_back(c);
        pos += 12 + static_cast<std::size_t>(c.length);
    }
    return chunks;
}

TEST(GatePng, EncodedStructureAndChecksumsAreValid) {
    const RgbaImage img = gradient(300, 200);  // > 65535 raw bytes => several stored blocks
    const auto png = encode_png_rgba8(img);
    ASSERT_TRUE(png.has_value());
    const std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    ASSERT_GT(png->size(), 8u);
    EXPECT_EQ(std::memcmp(png->data(), sig, 8), 0);

    const auto chunks = walk_chunks(*png);
    ASSERT_EQ(chunks.size(), 3u);
    EXPECT_EQ(chunks[0].type, "IHDR");
    EXPECT_EQ(chunks[0].length, 13u);
    EXPECT_EQ(be32(*png, chunks[0].data_offset), 300u);
    EXPECT_EQ(be32(*png, chunks[0].data_offset + 4), 200u);
    EXPECT_EQ(static_cast<unsigned>((*png)[chunks[0].data_offset + 8]), 8u);   // bit depth
    EXPECT_EQ(static_cast<unsigned>((*png)[chunks[0].data_offset + 9]), 6u);   // RGBA
    EXPECT_EQ(chunks[1].type, "IDAT");
    EXPECT_EQ(chunks[2].type, "IEND");
    EXPECT_EQ(chunks[2].length, 0u);
    for (const auto& c : chunks) {
        const std::span<const std::byte> span(png->data() + c.data_offset - 4, 4u + c.length);
        EXPECT_EQ(crc32_ieee(span), be32(*png, c.data_offset + c.length)) << c.type;
    }
    // zlib framing: header, stored blocks, trailing Adler-32 of the filtered scanlines.
    const std::size_t idat = chunks[1].data_offset;
    EXPECT_EQ(static_cast<unsigned>((*png)[idat]), 0x78u);
    EXPECT_EQ(((static_cast<unsigned>((*png)[idat]) << 8) | static_cast<unsigned>((*png)[idat + 1])) % 31u, 0u);
    const std::size_t raw_size = (300u * 4u + 1u) * 200u;
    std::vector<std::byte> raw;
    for (std::uint32_t y = 0; y < 200; ++y) {
        raw.push_back(std::byte{0});
        const auto* row = reinterpret_cast<const std::byte*>(img.rgba.data()) + static_cast<std::size_t>(y) * 1200u;
        raw.insert(raw.end(), row, row + 1200);
    }
    ASSERT_EQ(raw.size(), raw_size);
    EXPECT_EQ(be32(*png, idat + chunks[1].length - 4), adler32(raw));
}

TEST(GatePng, DecoderRoundTripsPixelsExactly) {
    for (const auto& [w, h] : {std::pair{1u, 1u}, std::pair{5u, 3u}, std::pair{300u, 200u}, std::pair{1280u, 720u}}) {
        const RgbaImage img = gradient(w, h);
        const auto png = encode_png_rgba8(img);
        ASSERT_TRUE(png.has_value()) << w << "x" << h;
        const auto decoded = decode_png_rgba8_stored(*png);
        ASSERT_TRUE(decoded.has_value()) << w << "x" << h << ": " << decoded.error().message;
        EXPECT_EQ(decoded->width, w);
        EXPECT_EQ(decoded->height, h);
        EXPECT_EQ(decoded->rgba, img.rgba);
    }
}

TEST(GatePng, DecoderRejectsEveryKindOfCorruption) {
    const RgbaImage img = gradient(64, 40);
    const auto good = *encode_png_rgba8(img);
    ASSERT_TRUE(decode_png_rgba8_stored(good).has_value());
    const auto chunks = walk_chunks(good);
    ASSERT_EQ(chunks.size(), 3u);

    auto expect_rejected = [&](std::vector<std::byte> data, const char* what) {
        EXPECT_FALSE(decode_png_rgba8_stored(data).has_value()) << what;
    };
    {
        auto d = good;
        d[1] = std::byte{'X'};
        expect_rejected(d, "signature");
    }
    {
        auto d = good;
        d[chunks[0].data_offset + 2] ^= std::byte{0x01};  // IHDR width byte, CRC now wrong
        expect_rejected(d, "IHDR CRC");
    }
    {
        auto d = good;
        d[chunks[1].data_offset + 40] ^= std::byte{0x10};  // pixel data, IDAT CRC wrong
        expect_rejected(d, "IDAT CRC");
    }
    {
        auto d = good;
        d[chunks[2].data_offset + 1] ^= std::byte{0x01};  // IEND CRC
        expect_rejected(d, "IEND CRC");
    }
    {
        auto d = good;
        d.resize(d.size() - 5);
        expect_rejected(d, "truncated");
    }
    {
        auto d = good;
        d.push_back(std::byte{0});
        expect_rejected(d, "trailing data");
    }
    {
        // Corrupt the Adler-32 but keep the chunk CRC valid: only the Adler check can catch it.
        auto d = good;
        const std::size_t adler_off = chunks[1].data_offset + chunks[1].length - 1;
        d[adler_off] ^= std::byte{0x01};
        const std::uint32_t crc = crc32_ieee(std::span<const std::byte>(d.data() + chunks[1].data_offset - 4, 4u + chunks[1].length));
        const std::size_t crc_off = chunks[1].data_offset + chunks[1].length;
        d[crc_off] = static_cast<std::byte>(crc >> 24);
        d[crc_off + 1] = static_cast<std::byte>(crc >> 16);
        d[crc_off + 2] = static_cast<std::byte>(crc >> 8);
        d[crc_off + 3] = static_cast<std::byte>(crc);
        const auto r = decode_png_rgba8_stored(d);
        ASSERT_FALSE(r.has_value());
        EXPECT_NE(std::string(r.error().message).find("Adler"), std::string::npos) << r.error().message;
    }
    EXPECT_FALSE(decode_png_rgba8_stored(std::span<const std::byte>{}).has_value());
}

TEST(GatePng, EncoderRejectsInvalidImages) {
    RgbaImage bad;
    EXPECT_FALSE(encode_png_rgba8(bad).has_value());
    bad = gradient(4, 4);
    bad.rgba.resize(10);
    EXPECT_FALSE(encode_png_rgba8(bad).has_value());
}

TEST(GatePng, IndependentWindowsImagingComponentDecodesTheFile) {
    TempDir tmp;
    const RgbaImage img = gradient(129, 77);
    const auto path = tmp.path() / "frame.png";
    ASSERT_TRUE(write_png_rgba8(path, img).has_value());

    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ASSERT_TRUE(SUCCEEDED(co) || co == RPC_E_CHANGED_MODE);
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IWICImagingFactory> factory;
        ASSERT_TRUE(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))));
        ComPtr<IWICBitmapDecoder> decoder;
        ASSERT_TRUE(SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                                  WICDecodeMetadataCacheOnDemand, &decoder)));
        ComPtr<IWICBitmapFrameDecode> frame;
        ASSERT_TRUE(SUCCEEDED(decoder->GetFrame(0, &frame)));
        UINT w = 0, h = 0;
        ASSERT_TRUE(SUCCEEDED(frame->GetSize(&w, &h)));
        EXPECT_EQ(w, 129u);
        EXPECT_EQ(h, 77u);
        ComPtr<IWICFormatConverter> converter;
        ASSERT_TRUE(SUCCEEDED(factory->CreateFormatConverter(&converter)));
        ASSERT_TRUE(SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                                    nullptr, 0.0, WICBitmapPaletteTypeCustom)));
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(w) * h * 4);
        ASSERT_TRUE(SUCCEEDED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size()), pixels.data())));
        // WIC returns straight (non-premultiplied) RGBA for PNG: it must equal what we wrote.
        EXPECT_EQ(pixels, img.rgba);
    }
    if (SUCCEEDED(co)) {
        CoUninitialize();
    }
}

// ---------------------------------------------------------------------------------------
// Native run of the windowed conformance application
// ---------------------------------------------------------------------------------------

TEST(GateWindowedApp, StagedWithShadersAndManifest) {
    EXPECT_TRUE(std::filesystem::exists(windowed_exe()));
    EXPECT_TRUE(std::filesystem::exists(windowed_dir() / "shaders.hlsl"));
    const auto text = read_all(windowed_manifest());
    const auto manifest = parse_authorization_manifest(std::string_view(text.data(), text.size()));
    ASSERT_TRUE(manifest.has_value()) << manifest.error();
    EXPECT_EQ(manifest->name, "m11_md_windowed_d3d12_app.exe");
    EXPECT_EQ(manifest->origin, "Project Zero in-tree conformance guest");
    EXPECT_EQ(manifest->license, "GPL-3.0-or-later");
}

TEST(GateWindowedApp, UsesTheDynamicReleaseRuntimeInEveryConfiguration) {
    const G1Output g1 = AppCompatGate::evaluate_g1(windowed_exe());
    ASSERT_TRUE(g1.image.has_value());
    bool vcruntime = false;
    bool msvcp = false;
    for (const auto& mod : g1.image->pe.imports) {
        std::string lower = mod.module_name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        EXPECT_EQ(lower.find("ucrtbased"), std::string::npos) << mod.module_name;
        EXPECT_EQ(lower.find("vcruntime140d"), std::string::npos) << mod.module_name;
        EXPECT_EQ(lower.find("msvcp140d"), std::string::npos) << mod.module_name;
        vcruntime = vcruntime || lower == "vcruntime140.dll";
        msvcp = msvcp || lower == "msvcp140.dll";
    }
    EXPECT_TRUE(vcruntime);
    EXPECT_TRUE(msvcp);
    EXPECT_EQ(g1.image->pe.subsystem, 2u);  // IMAGE_SUBSYSTEM_WINDOWS_GUI
}

TEST(GateWindowedApp, RunsNativelyForThreeFramesAndExitsZero) {
    TempDir elsewhere;  // working directory differs from the EXE directory on purpose
    const long code = run_process(windowed_exe(), L"--frames 3", 120000, elsewhere.path());
    EXPECT_EQ(code, 0) << "exit code " << code << " (-1 launch failure, -2 timeout)";
}

TEST(GateWindowedApp, RejectsBadArgumentsWithExitCodeTwo) {
    EXPECT_EQ(run_process(windowed_exe(), L"--frames 0", 30000), 2);
    EXPECT_EQ(run_process(windowed_exe(), L"--frames", 30000), 2);
    EXPECT_EQ(run_process(windowed_exe(), L"--frames abc", 30000), 2);
    EXPECT_EQ(run_process(windowed_exe(), L"--bogus", 30000), 2);
}

TEST(GateWindowedApp, FailsWithNonZeroExitWhenTheShaderFileIsMissing) {
    TempDir tmp;
    const auto exe = tmp.path() / "m11_md_windowed_d3d12_app.exe";
    std::filesystem::copy_file(windowed_exe(), exe);  // no shaders.hlsl next to this copy
    EXPECT_EQ(run_process(exe, L"--frames 1", 60000), 1);
}

// ---------------------------------------------------------------------------------------
// pz_app_gate_runner --require-gate (real runner binary on the real conformance guest, audit
// only: G1 passes, G2 passes from the real GuestProcess import ledger (WP-G2), G3..G7 are
// NotReached because the guest is not executed)
// ---------------------------------------------------------------------------------------

std::wstring runner_args(const std::wstring& extra) {
    return L"--audit-only --exe \"" + windowed_exe().wstring() + L"\" --manifest \"" + windowed_manifest().wstring() +
           L"\" " + extra;
}

TEST(GateRunnerRequireGate, ExitCodeFollowsPassedThroughTheRequiredGate) {
    const auto runner = gate_runner_exe();
    ASSERT_TRUE(std::filesystem::exists(runner)) << "build the pz_app_gate_runner target: " << runner.string();

    // Without the option: G1 and G2 passed, nothing failed (G3.. NotReached) -> 0.
    EXPECT_EQ(run_process(runner, runner_args(L""), 120000), 0);
    // G1 passed -> requirement met.
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate G1"), 120000), 0);
    // G2 passed -> requirement met; G3 and above were not reached -> not met.
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate G2"), 120000), 0);
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate G3"), 120000), 1);
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate G7"), 120000), 1);
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate G10"), 120000), 1);
}

TEST(GateRunnerRequireGate, RequiredGateFailsWhenG1DoesNotPass) {
    const auto runner = gate_runner_exe();
    ASSERT_TRUE(std::filesystem::exists(runner)) << runner.string();
    TempDir tmp;
    const auto missing_manifest = tmp.path() / "absent.manifest.json";
    const std::wstring args = L"--exe \"" + windowed_exe().wstring() + L"\" --manifest \"" +
                              missing_manifest.wstring() + L"\" --require-gate G1";
    EXPECT_EQ(run_process(runner, args, 120000), 1);
}

TEST(GateRunnerRequireGate, InvalidGateNameIsABadArgument) {
    const auto runner = gate_runner_exe();
    ASSERT_TRUE(std::filesystem::exists(runner)) << runner.string();
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate G0"), 60000), 2);
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate G11"), 60000), 2);
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate g1"), 60000), 2);
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate banana"), 60000), 2);
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate \"\""), 60000), 2);
    EXPECT_EQ(run_process(runner, runner_args(L"--require-gate"), 60000), 2);  // missing value
}

// diagnostics.textureSwizzle supplied (the values here are arbitrary valid ones, not a console's): the gates are judged
// as usual, but the run is classified DIAGNOSTIC - exit 6, never 0 - and the report says so; without the setting the
// same run is exit 0 and "standard". A gate condition that is not met stays exit 1, diagnostic or not.
TEST(GateRunnerRequireGate, DiagnosticParametersMakeTheRunDiagnosticNeverAPlainPass) {
    const auto runner = gate_runner_exe();
    ASSERT_TRUE(std::filesystem::exists(runner)) << runner.string();
    TempDir tmp;
    const auto write_config = [&](const char* name, const std::string& swizzle) {
        const auto path = tmp.path() / name;
        std::ofstream f(path, std::ios::binary);
        f << R"({"schemaVersion":1,"runtime":{},"launcher":{},"selectedGameId":null,"global":{"settings":{"diagnostics":)"
          << swizzle << R"(}},"profiles":[],"games":[]})";
        return path;
    };
    const auto report_of = [&](const std::filesystem::path& p) {
        const auto bytes = read_all(p);
        return std::string(bytes.data(), bytes.size());
    };
    const auto diagnostic = write_config("on.json", R"({"textureSwizzle":{"pipesLog2":2,"packersLog2":1,"pipeBankXor":3}})");
    const auto off = write_config("off.json", R"({"textureSwizzle":{}})");

    const auto on_report = tmp.path() / "on_report.json";
    EXPECT_EQ(run_process(runner,
                          runner_args(L"--config \"" + diagnostic.wstring() + L"\" --report \"" + on_report.wstring() + L"\""),
                          120000),
              6);
    const std::string on_json = report_of(on_report);
    EXPECT_NE(on_json.find("\"run_classification\": \"diagnostic\""), std::string::npos) << on_json;
    EXPECT_NE(on_json.find("not verified against console hardware"), std::string::npos) << on_json;
    EXPECT_NE(on_json.find("\"all_evaluated_gates_passed\": true"), std::string::npos) << on_json;  // gates as measured

    const auto off_report = tmp.path() / "off_report.json";
    EXPECT_EQ(run_process(runner,
                          runner_args(L"--config \"" + off.wstring() + L"\" --report \"" + off_report.wstring() + L"\""),
                          120000),
              0);
    const std::string off_json = report_of(off_report);
    EXPECT_NE(off_json.find("\"run_classification\": \"standard\""), std::string::npos) << off_json;
    EXPECT_NE(off_json.find("\"diagnostic_marker\": null"), std::string::npos) << off_json;

    // Not met stays a failure (G3 is not reached in an audit): exit 1, not 6.
    EXPECT_EQ(run_process(runner,
                          runner_args(L"--config \"" + diagnostic.wstring() + L"\" --require-gate G3"), 120000),
              1);
}

TEST(GateRunnerRequireGate, ReportCarriesHighestPassedGate) {
    const auto runner = gate_runner_exe();
    ASSERT_TRUE(std::filesystem::exists(runner)) << runner.string();
    TempDir tmp;
    const auto report_path = tmp.path() / "report.json";
    const long code = run_process(
        runner, runner_args(L"--report \"" + report_path.wstring() + L"\" --require-gate G1"), 120000);
    EXPECT_EQ(code, 0);
    const auto bytes = read_all(report_path);
    ASSERT_FALSE(bytes.empty());
    const auto parsed = json::parse(std::string_view(bytes.data(), bytes.size()));
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    ASSERT_NE(parsed->find("highest_passed_gate"), nullptr);
    EXPECT_EQ(parsed->find("highest_passed_gate")->text, "G2");
}

}  // namespace
