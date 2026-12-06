// SPDX-License-Identifier: GPL-3.0-or-later
// G1 at scale: an independently synthesized PE32+ AMD64 executable above the former parser caps
// (262,144 RUNTIME_FUNCTIONs, 524,288 relocations) is authorized by G1, and a malformed large variant
// fails G1 with a G1_PE_PARSE diagnostic. The image comes from tests/exec/large_pe_synth.*.

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <vector>

#include "../exec/large_pe_synth.hpp"
#include "m11_gate_test_support.hpp"

namespace {

using namespace pz::app;
using namespace m11gate;
using pz::exec::test::LargePeDefect;
using pz::exec::test::LargePeImage;
using pz::exec::test::LargePeSpec;
using pz::exec::test::apply_defect;
using pz::exec::test::build_large_pe;

constexpr std::uint32_t kFunctions = 262'144u + 3u;
constexpr std::uint32_t kRelocations = 524'288u + 3u;

LargePeImage large_image() {
    return build_large_pe(
        LargePeSpec{.function_count = kFunctions, .relocation_count = kRelocations, .import_exit_process = true});
}

void write_image_and_manifest(const LargePeImage& img, const std::filesystem::path& exe,
                              const std::filesystem::path& manifest) {
    write_all(exe, img.bytes.data(), img.bytes.size());
    write_manifest_for(exe, manifest);
}

TEST(GateLargeImage, G1AuthorizesAnImageAboveTheFormerParserCaps) {
    TempDir tmp;
    const LargePeImage img = large_image();
    const auto exe = tmp.path() / "pz_large_pe_app.exe";
    const auto manifest = tmp.path() / "pz_large_pe_app.manifest.json";
    write_image_and_manifest(img, exe, manifest);

    const G1Output g1 = AppCompatGate::evaluate_g1(exe, manifest);
    EXPECT_EQ(g1.result.state, GateState::Passed) << g1.result.summary;
    EXPECT_TRUE(g1.result.diagnostics.empty()) << g1.result.summary;
    ASSERT_TRUE(g1.image.has_value());
    EXPECT_EQ(g1.image->pe.runtime_functions.size(), kFunctions);
    EXPECT_EQ(g1.image->pe.relocations.size(), kRelocations);
    EXPECT_FALSE(g1.image->pe.is_dll);
    const std::string* size_of_image = find_evidence(g1.result, "pe.size_of_image");
    ASSERT_NE(size_of_image, nullptr);
    EXPECT_EQ(*size_of_image, std::to_string(img.size_of_image));
    const std::string* imports = find_evidence(g1.result, "pe.import_module_count");
    ASSERT_NE(imports, nullptr);
    EXPECT_EQ(*imports, "1");
}

TEST(GateLargeImage, G1RejectsAMalformedLargeImageWithPeParse) {
    TempDir tmp;
    LargePeImage img = large_image();
    apply_defect(img, LargePeDefect::PdataEndBeyondImage, kFunctions / 2u);
    const auto exe = tmp.path() / "pz_large_pe_bad.exe";
    const auto manifest = tmp.path() / "pz_large_pe_bad.manifest.json";
    write_image_and_manifest(img, exe, manifest);

    const G1Output g1 = AppCompatGate::evaluate_g1(exe, manifest);
    EXPECT_EQ(g1.result.state, GateState::Failed);
    ASSERT_TRUE(has_diag(g1.result, "G1_PE_PARSE")) << g1.result.summary;
    for (const auto& d : g1.result.diagnostics) {
        if (d.code == "G1_PE_PARSE") {
            EXPECT_NE(d.message.find("invalid RUNTIME_FUNCTION RVA bounds"), std::string::npos) << d.message;
        }
    }
    EXPECT_FALSE(g1.image.has_value());
}

// The whole gate run of the large image through pz_app_gate_runner: its entry point calls the last
// function of the table and passes a value derived from it to KERNEL32.dll!ExitProcess.
TEST(GateLargeImage, RunnerTakesTheLargeImageThroughTheGates) {
    const auto runner = gate_runner_exe();
    ASSERT_TRUE(std::filesystem::exists(runner)) << "build the pz_app_gate_runner target: " << runner.string();
    TempDir tmp;
    const LargePeImage img = large_image();
    const auto exe = tmp.path() / "pz_large_pe_app.exe";
    const auto manifest = tmp.path() / "pz_large_pe_app.manifest.json";
    const auto report_path = tmp.path() / "report.json";
    write_image_and_manifest(img, exe, manifest);

    const long code = run_process(runner,
                                  L"--exe \"" + exe.wstring() + L"\" --manifest \"" + manifest.wstring() +
                                      L"\" --report \"" + report_path.wstring() + L"\" --require-gate G1",
                                  120000, tmp.path());
    const auto bytes = read_all(report_path);
    ASSERT_FALSE(bytes.empty()) << "runner exit code " << code;
    const std::string text(bytes.data(), bytes.size());
    const auto parsed = json::parse(text);
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    const json::Value* highest = parsed->find("highest_passed_gate");
    ASSERT_NE(highest, nullptr);
    std::printf("runner exit code %ld, highest_passed_gate %s, expected guest exit code %u\n", code,
                highest->text.c_str(), img.entry_exit_code());
    // Loader-dependent gates: G1 (parse, authorization), G2 (imports), G3 (load, relocation, unwind
    // registration, entry point run to ExitProcess with the code computed by the last function).
    std::string exit_code_evidence;
    std::vector<std::string> passed;
    const json::Value* gates = parsed->find("gates");
    ASSERT_NE(gates, nullptr);
    for (const json::Value& g : gates->items) {
        const json::Value* id = g.find("id");
        const json::Value* state = g.find("state");
        const json::Value* summary = g.find("summary");
        ASSERT_TRUE(id != nullptr && state != nullptr && summary != nullptr);
        std::printf("  %s %s: %s\n", id->text.c_str(), state->text.c_str(), summary->text.c_str());
        if (state->text == "Passed") {
            passed.push_back(id->text);
        }
        if (const json::Value* evidence = g.find("evidence"); evidence != nullptr) {
            for (const json::Value& kv : evidence->items) {
                const json::Value* key = kv.find("key");
                const json::Value* value = kv.find("value");
                if (key != nullptr && value != nullptr && key->text == "exit.code") {
                    exit_code_evidence = value->text;
                }
            }
        }
    }
    ASSERT_GE(passed.size(), 3u) << text;
    EXPECT_EQ(passed[0], "G1");
    EXPECT_EQ(passed[1], "G2");
    EXPECT_EQ(passed[2], "G3");
    EXPECT_EQ(exit_code_evidence, std::to_string(img.entry_exit_code())) << text;
    EXPECT_EQ(code, 0) << text;
    EXPECT_FALSE(highest->text.empty()) << text;
    EXPECT_EQ(text.find("G1_PE_PARSE"), std::string::npos) << text;
    if (::testing::Test::HasFailure()) {
        std::printf("%s\n", text.c_str());
    }
}

}  // namespace
