// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-G2: application gates G1..G7 from real guest runs (run_application_gates) and the gate
// defects fixed with them.
//
// The stock guests are ordinary /MD programs built by cmake/m11_gate.cmake (tests/exec/payloads/
// m11/gate), the WP-E console guest and the in-tree windowed D3D12 guest. Guests that must NOT run
// are driven through pz_app_gate_runner out of process, so their stdout can be checked for the
// marker line "PZ_GATE_GUEST_RAN".

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "m11_gate_test_support.hpp"
#include "pz/app/app_compat_gate.hpp"
#include "pz/app/app_gate_guest_run.hpp"
#include "pz/app/app_play.hpp"

namespace {

using pz::app::AppCompatGate;
using pz::app::AppGateReport;
using pz::app::GateId;
using pz::app::GateResult;
using pz::app::GateState;
using pz::app::GuestGateRunOptions;
using pz::app::GuestGateRunOutcome;
using m11gate::find_evidence;
using m11gate::has_diag;

constexpr const char* kMarker = "PZ_GATE_GUEST_RAN";

const std::filesystem::path kGateDir{PZ_M11_GATE_DIR};
const std::filesystem::path kConsoleDir{PZ_M11_CONSOLE_DIR};
const std::filesystem::path kWindowedDir{PZ_M11_WINDOWED_DIR};
const std::filesystem::path kRunner{PZ_APP_GATE_RUNNER};

const GateResult& gate(const AppGateReport& r, GateId id) {
    return r.gates[static_cast<std::size_t>(id)];
}

std::string evidence_or(const GateResult& g, const std::string& key, const std::string& fallback = "<absent>") {
    const std::string* v = find_evidence(g, key);
    return v != nullptr ? *v : fallback;
}

std::string describe(const AppGateReport& r) {
    std::string s;
    for (const auto& g : r.gates) {
        s += std::string(pz::app::to_string(g.id)) + " " + std::string(pz::app::to_string(g.state)) + ": " + g.summary + "\n";
        for (const auto& d : g.diagnostics) {
            s += "    [" + d.code + "] " + d.module + "!" + d.symbol + " " + d.message + "\n";
        }
    }
    return s;
}

struct Captured {
    bool started{false};
    DWORD exit_code{0};
    std::string out{};
};

// Runs `exe args` with stdout+stderr captured (no console window).
Captured run_captured(const std::filesystem::path& exe, const std::wstring& args, DWORD timeout_ms = 180000) {
    Captured r{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return r;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
    const std::wstring cwd = exe.parent_path().wstring();
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return r;
    }
    CloseHandle(wr);
    r.started = true;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got != 0) {
        r.out.append(buf, got);
    }
    CloseHandle(rd);
    if (WaitForSingleObject(pi.hProcess, timeout_ms) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 0xDEAD);
        (void)WaitForSingleObject(pi.hProcess, 5000);
    }
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return r;
}

// The runner's stdout as text (a console stream turns LF into CR LF).
std::string without_cr(std::string text) {
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    return text;
}

GuestGateRunOptions options_for(const std::filesystem::path& exe, std::vector<std::wstring> args = {}) {
    GuestGateRunOptions o{};
    o.exe = exe;
    o.guest_arguments = std::move(args);
    o.timeout = std::chrono::seconds{60};
    o.runtime_baseline_commit = "test";
    return o;
}

// ---- G2 from the ledger (evaluator) --------------------------------------------------------------------

pz::abi::ImageImportRow row(std::string module, std::string symbol, bool recorded, pz::abi::ImportDisposition d,
                            std::string provider) {
    pz::abi::ImageImportRow r{};
    r.module_name = std::move(module);
    r.symbol_name = std::move(symbol);
    r.recorded = recorded;
    r.disposition = d;
    r.provider = std::move(provider);
    return r;
}

TEST(M11GateLedgerG2, PassesOnlyWhenEveryImportIsInterposedOrHostForwarded) {
    pz::abi::ImageImportReport rep{};
    rep.rows.push_back(row("KERNEL32.dll", "GetLastError", true, pz::abi::ImportDisposition::Interposed, "pz.abi.kernel32"));
    rep.rows.push_back(row("VCRUNTIME140.dll", "memcpy", true, pz::abi::ImportDisposition::HostForwarded, "pz.abi.crt"));
    const GateResult g = AppCompatGate::evaluate_g2_ledger(rep, 0u, "aa", "aa");
    EXPECT_EQ(g.state, GateState::Passed) << g.summary;
    EXPECT_EQ(evidence_or(g, "disposition.Interposed"), "1");
    EXPECT_EQ(evidence_or(g, "disposition.HostForwarded"), "1");
    EXPECT_EQ(evidence_or(g, "dll.KERNEL32.dll"), "total=1 interposed=1 forwarded=0 rejected=0 unresolved=0 unclassified=0");
    EXPECT_EQ(evidence_or(g, "image.resolved_sha256"), "aa");
}

TEST(M11GateLedgerG2, FailsOnRejectedUnresolvedUnclassifiedConflictsAndChangedImage) {
    using D = pz::abi::ImportDisposition;
    {
        pz::abi::ImageImportReport rep{};
        rep.rows.push_back(row("KERNEL32.dll", "GetComputerNameW", true, D::Rejected, "pz_abi"));
        const GateResult g = AppCompatGate::evaluate_g2_ledger(rep, 0u);
        EXPECT_EQ(g.state, GateState::Failed);
        ASSERT_TRUE(has_diag(g, "G2_UNRESOLVED_IMPORT"));
        EXPECT_EQ(g.diagnostics.front().module, "KERNEL32.dll");
        EXPECT_EQ(g.diagnostics.front().symbol, "GetComputerNameW");
    }
    {
        pz::abi::ImageImportReport rep{};
        rep.rows.push_back(row("ucrtbase.dll", "_dupenv_s", true, D::Rejected, "pz.abi.crt"));
        const GateResult g = AppCompatGate::evaluate_g2_ledger(rep, 0u);
        EXPECT_EQ(g.state, GateState::Failed);
        EXPECT_TRUE(has_diag(g, "G2_REJECTED_IMPORT"));
    }
    {
        pz::abi::ImageImportReport rep{};
        rep.rows.push_back(row("foo.dll", "Bar", false, D::Rejected, ""));
        const GateResult g = AppCompatGate::evaluate_g2_ledger(rep, 0u);
        EXPECT_EQ(g.state, GateState::Failed);
        EXPECT_TRUE(has_diag(g, "G2_UNCLASSIFIED"));
        EXPECT_EQ(evidence_or(g, "disposition.Unclassified"), "1");
    }
    {
        pz::abi::ImageImportReport rep{};
        rep.rows.push_back(row("KERNEL32.dll", "GetLastError", true, D::Interposed, "pz.abi.kernel32"));
        const GateResult g = AppCompatGate::evaluate_g2_ledger(rep, 2u);
        EXPECT_EQ(g.state, GateState::Failed);
        EXPECT_TRUE(has_diag(g, "G2_DISPOSITION_CONFLICTS"));
    }
    {
        pz::abi::ImageImportReport rep{};
        rep.rows.push_back(row("KERNEL32.dll", "GetLastError", true, D::Interposed, "pz.abi.kernel32"));
        const GateResult g = AppCompatGate::evaluate_g2_ledger(rep, 0u, "aaaa", "bbbb");
        EXPECT_EQ(g.state, GateState::Failed);
        EXPECT_TRUE(has_diag(g, "G2_IMAGE_CHANGED"));
    }
}

// Defect: the G2_MORE record must name every failing class, including unclassified imports.
TEST(M11GateLedgerG2, MoreRecordMentionsUnclassifiedImports) {
    pz::abi::ImageImportReport rep{};
    for (int i = 0; i < 5; ++i) {
        rep.rows.push_back(row("foo.dll", "F" + std::to_string(i), false, pz::abi::ImportDisposition::Rejected, ""));
    }
    pz::app::G2Options opt{};
    opt.max_listed_diagnostics = 2;
    const GateResult g = AppCompatGate::evaluate_g2_ledger(rep, 0u, {}, {}, opt);
    ASSERT_TRUE(has_diag(g, "G2_MORE"));
    for (const auto& d : g.diagnostics) {
        if (d.code == "G2_MORE") {
            EXPECT_EQ(d.message, "3 more unresolved, rejected or unclassified import(s) not listed");
        }
    }
}

// The G2 summary names the count and every code, and the cut list states the true total next to itself.
TEST(M11GateLedgerG2, SummaryNamesEveryCodeAndTheCapStatesTheTrueTotal) {
    using D = pz::abi::ImportDisposition;
    pz::abi::ImageImportReport rep{};
    for (int i = 0; i < 5; ++i) {
        rep.rows.push_back(row("foo.dll", "F" + std::to_string(i), true, D::Rejected, "pz.abi.crt"));
    }
    rep.rows.push_back(row("bar.dll", "Hidden", false, D::Rejected, ""));
    pz::app::G2Options opt{};
    opt.max_listed_diagnostics = 2;
    const GateResult g = AppCompatGate::evaluate_g2_ledger(rep, 1u, "aaaa", "bbbb", opt);
    ASSERT_EQ(g.state, GateState::Failed);
    // 6 failing imports, 2 of them listed one by one (G2_REJECTED_IMPORT x2), 4 behind G2_MORE, 1 conflict record,
    // 1 changed image: every code is named, none only by "first".
    EXPECT_EQ(g.summary,
              "6 of 6 import(s) rejected, unresolved or unclassified; 1 disposition conflict(s); failed checks: "
              "G2_REJECTED_IMPORT x2, G2_MORE x4, G2_DISPOSITION_CONFLICTS, G2_IMAGE_CHANGED");
    EXPECT_EQ(evidence_or(g, "imports.failing_total"), "6");
    EXPECT_EQ(evidence_or(g, "imports.failing_listed"), "2");
    EXPECT_EQ(g.diagnostics.size(), 5u);
    EXPECT_EQ(g.failed_checks(), 8u);  // 2 listed + 4 not listed + 1 conflicts + 1 changed image
}

// ---- Report defects ---------------------------------------------------------------------------------------

AppGateReport report_with_g1_g2(GateState g2_state) {
    AppGateReport r = AppGateReport::begin("x.exe", "test");
    GateResult g1;
    g1.id = GateId::G1;
    g1.state = GateState::Passed;
    g1.summary = "ok";
    r.record(g1);
    GateResult g2;
    g2.id = GateId::G2;
    g2.state = g2_state;
    g2.summary = g2_state == GateState::Passed ? "ok" : "failed";
    if (g2_state == GateState::Failed) {
        g2.add_diagnostic("G2_UNRESOLVED_IMPORT", "x", "a.dll", "B");
    }
    r.record(g2);
    return r;
}

// Defect: a fault observed while G1/G2 did not pass was dropped.
TEST(M11GateReportDefects, FaultWhileG2FailedIsKeptInTheReport) {
    AppGateReport r = report_with_g1_g2(GateState::Failed);
    pz::app::GuestRunObserver obs{};
    obs.fault = pz::app::GuestFaultFacts{0xC0000005u, 0x1234u, "EXCEPTION_ACCESS_VIOLATION at app.exe+0x1234"};
    AppCompatGate::complete_report(r, &obs);
    ASSERT_TRUE(r.guest_fault.has_value());
    EXPECT_EQ(r.guest_fault->address, 0x1234u);
    EXPECT_EQ(r.guest_fault_gate, "unattributed (blocked by G2: Failed)");
    for (GateId id : {GateId::G3, GateId::G4, GateId::G5, GateId::G6, GateId::G7}) {
        EXPECT_EQ(gate(r, id).state, GateState::NotReached);
    }
    const std::string json = pz::app::report_to_json(r);
    EXPECT_NE(json.find("\"guest_fault\": {\"code\": \"0xC0000005\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"attributed_to\": \"unattributed (blocked by G2: Failed)\""), std::string::npos) << json;
}

// Defect: a gate without facts after an earlier failure said "no guest run observed".
TEST(M11GateReportDefects, GatesBehindAFailureNameTheBlockingGate) {
    {
        AppGateReport r = report_with_g1_g2(GateState::Failed);
        AppCompatGate::complete_report(r, nullptr);
        for (GateId id : {GateId::G3, GateId::G4, GateId::G5, GateId::G6, GateId::G7}) {
            EXPECT_EQ(gate(r, id).state, GateState::NotReached);
            EXPECT_EQ(gate(r, id).summary, "blocked by G2: Failed");
        }
    }
    {
        AppGateReport r = report_with_g1_g2(GateState::Passed);
        pz::app::GuestRunObserver obs{};
        pz::app::EntryFacts e{};
        e.entry_invoked = false;  // G3 fails
        obs.entry = e;
        AppCompatGate::complete_report(r, &obs);
        EXPECT_EQ(gate(r, GateId::G3).state, GateState::Failed);
        for (GateId id : {GateId::G4, GateId::G5, GateId::G6, GateId::G7}) {
            EXPECT_EQ(gate(r, id).summary, "blocked by G3: Failed") << pz::app::to_string(id);
            EXPECT_EQ(gate(r, id).summary.find("no guest run observed"), std::string::npos);
        }
    }
}

// WP-G3 (W2B-6): stranded threads are attributed like a fault and always visible in the report.
TEST(M11GateReportDefects, StrandedThreadsAreRecordedOnTheEarliestGateNotPassed) {
    {
        AppGateReport r = report_with_g1_g2(GateState::Passed);
        pz::app::GuestRunObserver obs{};
        pz::app::EntryFacts e{};
        e.entry_invoked = true;
        e.on_guest_main_thread = true;
        e.first_service_event_reached = true;
        e.exited_normally = true;
        obs.entry = e;
        pz::app::ServiceFacts s{};
        s.heap_calls = 1;
        obs.services = s;
        // A graphics application whose graphics facts never arrived (timed out before them).
        obs.stranded_threads = 2;
        obs.providers_leaked = true;
        obs.exit_reason = "Timeout";
        AppCompatGate::complete_report(r, &obs);
        EXPECT_TRUE(r.passed_through(GateId::G4)) << describe(r);
        EXPECT_EQ(r.stranded_threads, 2u);
        EXPECT_TRUE(r.providers_leaked);
        EXPECT_EQ(r.stranded_threads_gate, "G5");
        const GateResult& g5 = gate(r, GateId::G5);
        EXPECT_EQ(g5.state, GateState::Failed);
        ASSERT_TRUE(has_diag(g5, "GUEST_THREADS_STRANDED"));
        EXPECT_NE(g5.diagnostics.front().message.find("(exit reason Timeout)"), std::string::npos)
            << g5.diagnostics.front().message;
        EXPECT_EQ(evidence_or(g5, "run.stranded_threads"), "2");
        EXPECT_EQ(gate(r, GateId::G6).summary, "blocked by G5: Failed");

        // The same run of a guest that is not a graphics application: G5..G7 do not apply (W2B-12).
        AppGateReport console = report_with_g1_g2(GateState::Passed);
        obs.graphics_absent_reason = "not a graphics application";
        AppCompatGate::complete_report(console, &obs);
        EXPECT_EQ(console.count(GateState::Failed), 0u) << describe(console);
        EXPECT_EQ(console.stranded_threads, 2u);
        EXPECT_EQ(console.stranded_threads_gate, "after_last_applicable_gate");
        EXPECT_EQ(gate(console, GateId::G5).state, GateState::NotReached);
    }
    {
        AppGateReport r = report_with_g1_g2(GateState::Failed);
        pz::app::GuestRunObserver obs{};
        obs.stranded_threads = 1;
        AppCompatGate::complete_report(r, &obs);
        EXPECT_EQ(r.stranded_threads, 1u);
        EXPECT_EQ(r.stranded_threads_gate, "unattributed (blocked by G2: Failed)");
        EXPECT_NE(pz::app::report_to_json(r).find("\"stranded_threads_attributed_to\": \"unattributed (blocked by G2: Failed)\""),
                  std::string::npos);
    }
    {
        AppGateReport r = report_with_g1_g2(GateState::Passed);
        AppCompatGate::complete_report(r, nullptr);
        const std::string json = pz::app::report_to_json(r);
        EXPECT_NE(json.find("\"stranded_threads\": 0"), std::string::npos) << json;
        EXPECT_NE(json.find("\"providers_leaked\": false"), std::string::npos) << json;
        EXPECT_NE(json.find("\"stranded_threads_attributed_to\": null"), std::string::npos) << json;
    }
}

TEST(M11GateReportDefects, JsonCarriesExecutionAndAdapterFlags) {
    AppGateReport r = report_with_g1_g2(GateState::Passed);
    r.guest_executed = true;
    r.software_rasterized = true;
    AppCompatGate::complete_report(r, nullptr);
    const std::string json = pz::app::report_to_json(r);
    EXPECT_NE(json.find("\"guest_executed\": true"), std::string::npos);
    EXPECT_NE(json.find("\"software_rasterized\": true"), std::string::npos);
    EXPECT_NE(json.find("\"guest_fault\": null"), std::string::npos);
    EXPECT_TRUE(pz::app::json::parse(json).has_value());
}

// ---- Addendum E: crafted PNG --------------------------------------------------------------------------------

void put_be32(std::vector<std::byte>& v, std::uint32_t x) {
    v.push_back(static_cast<std::byte>(x >> 24));
    v.push_back(static_cast<std::byte>(x >> 16));
    v.push_back(static_cast<std::byte>(x >> 8));
    v.push_back(static_cast<std::byte>(x));
}

void put_chunk(std::vector<std::byte>& png, const char* type, const std::vector<std::byte>& body) {
    put_be32(png, static_cast<std::uint32_t>(body.size()));
    std::vector<std::byte> crc_input;
    for (int i = 0; i < 4; ++i) {
        crc_input.push_back(static_cast<std::byte>(type[i]));
    }
    crc_input.insert(crc_input.end(), body.begin(), body.end());
    png.insert(png.end(), crc_input.begin(), crc_input.end());
    put_be32(png, pz::app::crc32_ieee(crc_input));
}

std::vector<std::byte> crafted_png(std::uint32_t width, std::uint32_t height) {
    constexpr std::uint8_t kSignature[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    constexpr std::uint8_t kFormat[] = {8, 6, 0, 0, 0};  // 8-bit RGBA, deflate, filter 0, no interlace
    // A tiny, well-formed zlib stream: one final stored block of 5 bytes (one filter byte + 1 pixel).
    constexpr std::uint8_t kRaw[] = {0x00, 0x10, 0x20, 0x30, 0x40};
    constexpr std::uint8_t kZlibAndBlockHeader[] = {0x78, 0x01, 0x01, 0x05, 0x00, 0xFA, 0xFF};
    std::vector<std::byte> png;
    for (const std::uint8_t b : kSignature) {
        png.push_back(static_cast<std::byte>(b));
    }
    std::vector<std::byte> ihdr;
    put_be32(ihdr, width);
    put_be32(ihdr, height);
    for (const std::uint8_t b : kFormat) {
        ihdr.push_back(static_cast<std::byte>(b));
    }
    put_chunk(png, "IHDR", ihdr);
    std::vector<std::byte> idat;
    for (const std::uint8_t b : kZlibAndBlockHeader) {
        idat.push_back(static_cast<std::byte>(b));
    }
    std::vector<std::byte> raw;
    for (const std::uint8_t b : kRaw) {
        raw.push_back(static_cast<std::byte>(b));
    }
    idat.insert(idat.end(), raw.begin(), raw.end());
    put_be32(idat, pz::app::adler32(raw));
    put_chunk(png, "IDAT", idat);
    put_chunk(png, "IEND", {});
    return png;
}

TEST(M11GatePngDecoder, CraftedHeaderCannotForceAHugeAllocation) {
    // 16384 x 16384 = 256 Mi pixels (1 GiB of RGBA8) declared by a ~70-byte file.
    const auto huge = pz::app::decode_png_rgba8_stored(crafted_png(16384u, 16384u));
    ASSERT_FALSE(huge.has_value());
    EXPECT_EQ(huge.error().category, pz::core::ErrorCategory::OutOfBounds);
    EXPECT_EQ(huge.error().message, "PNG pixel count exceeds the decoder limit");

    // Within the pixel cap but far more pixels than the IDAT carries.
    const auto short_idat = pz::app::decode_png_rgba8_stored(crafted_png(4096u, 4096u));
    ASSERT_FALSE(short_idat.has_value());
    EXPECT_EQ(short_idat.error().category, pz::core::ErrorCategory::OutOfBounds);
    EXPECT_EQ(short_idat.error().message, "IDAT is too short for the IHDR dimensions");

    // The same construction with matching dimensions decodes (the crafted stream is well formed).
    const auto one = pz::app::decode_png_rgba8_stored(crafted_png(1u, 1u));
    ASSERT_TRUE(one.has_value()) << one.error().message;
    EXPECT_EQ(one->width, 1u);
    EXPECT_EQ(one->rgba.size(), 4u);
}

// ---- Guests that must never run ------------------------------------------------------------------------------

// Missing manifest: G1 fails and nothing after it happens.
TEST(M11GateGuestRun, MissingManifestFailsG1AndTheGuestIsNotExecuted) {
    const auto exe = kGateDir / "m11_gate_marker_app.exe";
    ASSERT_TRUE(std::filesystem::exists(exe));
    ASSERT_FALSE(std::filesystem::exists(pz::app::default_manifest_path(exe)));
    const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(exe));
    EXPECT_EQ(gate(out.report, GateId::G1).state, GateState::Failed) << describe(out.report);
    // The image parsed, so G2 is evaluated as the static audit it is (the owner asked for every failed check of a
    // run): a stock guest has nothing unresolved, so it passes - behind a failed G1, which blocks everything else.
    EXPECT_TRUE(out.imports.has_value());
    EXPECT_EQ(gate(out.report, GateId::G2).state, GateState::Passed) << describe(out.report);
    EXPECT_TRUE(evidence_or(gate(out.report, GateId::G2), "g2.evaluated_after_failed_g1").starts_with("G1 failed;"));
    EXPECT_FALSE(out.report.passed_through(GateId::G2));
    EXPECT_FALSE(out.guest_loaded);
    EXPECT_FALSE(out.guest_executed);
    EXPECT_FALSE(out.report.guest_executed);
    EXPECT_FALSE(out.facts.has_value());
    for (GateId id : {GateId::G3, GateId::G7}) {
        EXPECT_EQ(gate(out.report, id).state, GateState::NotReached);
        EXPECT_EQ(gate(out.report, id).summary, "blocked by G1: Failed");
    }

    const Captured runner = run_captured(kRunner, L"--exe \"" + exe.wstring() + L"\"");
    ASSERT_TRUE(runner.started);
    EXPECT_EQ(runner.exit_code, 1u) << runner.out;
    EXPECT_EQ(runner.out.find(kMarker), std::string::npos) << runner.out;
    EXPECT_NE(runner.out.find("guest executed: no"), std::string::npos) << runner.out;
    EXPECT_NE(without_cr(runner.out).find("failed gate checks: 1\n  G1: 1\n"), std::string::npos) << runner.out;
}

// G1 fails for a manifest reason and the image has an import no provider serves: ONE run reports both, the later
// gates are blocked by G1, and the guest is not executed (not loaded either).
TEST(M11GateGuestRun, G1AndG2FailuresAreReportedTogetherAndTheGuestIsNeverExecuted) {
    m11gate::TempDir dir;
    const auto exe = dir.path() / "m11_gate_unlisted_app.exe";
    std::filesystem::copy_file(kGateDir / "m11_gate_unlisted_app.exe", exe);  // no manifest beside the copy
    ASSERT_FALSE(std::filesystem::exists(pz::app::default_manifest_path(exe)));

    const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(exe));
    ASSERT_TRUE(out.error.empty()) << out.error;
    const GateResult& g1 = gate(out.report, GateId::G1);
    const GateResult& g2 = gate(out.report, GateId::G2);
    EXPECT_EQ(g1.state, GateState::Failed) << describe(out.report);
    EXPECT_TRUE(has_diag(g1, "G1_MANIFEST_MISSING"));
    EXPECT_EQ(g1.summary, "1 G1 check(s) failed: G1_MANIFEST_MISSING");
    EXPECT_NE(m11gate::find_evidence(g1, "pe.runtime_function_count"), nullptr);
    EXPECT_NE(m11gate::find_evidence(g1, "pe.relocation_count"), nullptr);
    EXPECT_EQ(g2.state, GateState::Failed) << describe(out.report);
    bool named = false;
    for (const auto& d : g2.diagnostics) {
        named = named || (d.code == "G2_REJECTED_IMPORT" && d.symbol == "GetComputerNameW");
    }
    EXPECT_TRUE(named) << describe(out.report);
    EXPECT_TRUE(evidence_or(g2, "g2.evaluated_after_failed_g1").starts_with("G1 failed;"));
    EXPECT_NE(g2.summary.find("failed checks: G2_REJECTED_IMPORT"), std::string::npos) << g2.summary;
    EXPECT_TRUE(out.imports.has_value());
    for (GateId id : {GateId::G3, GateId::G4, GateId::G5, GateId::G6, GateId::G7}) {
        EXPECT_EQ(gate(out.report, id).state, GateState::NotReached);
        EXPECT_EQ(gate(out.report, id).summary, "blocked by G1: Failed");  // why: G1 failed (not "audit only")
    }
    EXPECT_FALSE(out.guest_loaded);
    EXPECT_FALSE(out.guest_executed);
    EXPECT_FALSE(out.report.guest_executed);
    EXPECT_FALSE(out.facts.has_value());
    EXPECT_FALSE(out.exit.has_value());
    EXPECT_FALSE(out.report.passed_through(GateId::G2));
    EXPECT_FALSE(out.report.highest_passed_gate().has_value());
    EXPECT_EQ(out.report.failed_check_total(), 2u);

    // The same through the runner, with --audit-only too: console block, JSON counts, the guest never ran.
    for (const wchar_t* mode : {L"", L"--audit-only "}) {
        const auto report_path = dir.path() / "report.json";
        const Captured runner = run_captured(
            kRunner, std::wstring(mode) + L"--exe \"" + exe.wstring() + L"\" --report \"" + report_path.wstring() + L"\"");
        ASSERT_TRUE(runner.started);
        EXPECT_EQ(runner.exit_code, 1u) << runner.out;
        EXPECT_EQ(runner.out.find(kMarker), std::string::npos) << runner.out;
        EXPECT_NE(runner.out.find("guest executed: no"), std::string::npos) << runner.out;
        EXPECT_NE(runner.out.find("G1  Failed"), std::string::npos) << runner.out;
        EXPECT_NE(runner.out.find("G2  Failed"), std::string::npos) << runner.out;
        EXPECT_NE(runner.out.find("G1 diagnostics:"), std::string::npos) << runner.out;
        EXPECT_NE(runner.out.find("G2 diagnostics:"), std::string::npos) << runner.out;
        EXPECT_NE(runner.out.find("[G1_MANIFEST_MISSING]"), std::string::npos) << runner.out;
        EXPECT_NE(runner.out.find("GetComputerNameW"), std::string::npos) << runner.out;
        EXPECT_NE(without_cr(runner.out).find("failed gate checks: 2\n  G1: 1\n  G2: 1\n"), std::string::npos) << runner.out;
        EXPECT_EQ(runner.out.find("audit only: the guest was not executed"), std::string::npos) << runner.out;

        const auto bytes = m11gate::read_all(report_path);
        const auto parsed = pz::app::json::parse(std::string_view(bytes.data(), bytes.size()));
        ASSERT_TRUE(parsed.has_value()) << parsed.error();
        EXPECT_EQ(parsed->find("failed_checks")->find("total")->text, "2");
        EXPECT_EQ(parsed->find("failed_checks")->find("per_gate")->find("G1")->text, "1");
        EXPECT_EQ(parsed->find("failed_checks")->find("per_gate")->find("G2")->text, "1");
        EXPECT_EQ(parsed->find("guest_executed")->boolean, false);
        EXPECT_EQ(parsed->find("all_evaluated_gates_passed")->boolean, false);
        EXPECT_EQ(parsed->find("gates")->items[0].find("state")->text, "Failed");
        EXPECT_EQ(parsed->find("gates")->items[1].find("state")->text, "Failed");
        EXPECT_EQ(parsed->find("gates")->items[2].find("state")->text, "NotReached");
    }
}

// A guest that WOULD run (it prints the marker) but whose G1 failed (a manifest digest that does not match the
// image) is audited and never executed, whichever way it is started.
TEST(M11GateGuestRun, AnImageWhoseG1FailedIsNeverExecutedEvenWhenItsG2Passes) {
    m11gate::TempDir dir;
    const auto exe = dir.path() / "m11_gate_marker_app.exe";
    std::filesystem::copy_file(kGateDir / "m11_gate_marker_app.exe", exe);
    m11gate::write_text(pz::app::default_manifest_path(exe),
                        "{\"name\":\"m11_gate_marker_app.exe\",\"origin\":\"unit test\",\"license\":\"GPL-3.0-or-later\","
                        "\"sha256\":\"" + std::string(64, '0') + "\"}");
    const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(exe));
    EXPECT_EQ(gate(out.report, GateId::G1).state, GateState::Failed) << describe(out.report);
    EXPECT_TRUE(has_diag(gate(out.report, GateId::G1), "G1_DIGEST_MISMATCH"));
    EXPECT_EQ(gate(out.report, GateId::G2).state, GateState::Passed) << describe(out.report);
    EXPECT_FALSE(out.guest_loaded);
    EXPECT_FALSE(out.guest_executed);
    EXPECT_FALSE(out.report.guest_executed);
    EXPECT_FALSE(out.exit.has_value());
    for (const wchar_t* mode : {L"", L"--audit-only "}) {
        const Captured runner = run_captured(kRunner, std::wstring(mode) + L"--exe \"" + exe.wstring() + L"\"");
        ASSERT_TRUE(runner.started);
        EXPECT_EQ(runner.exit_code, 1u) << runner.out;
        EXPECT_EQ(runner.out.find(kMarker), std::string::npos) << runner.out;
        EXPECT_NE(runner.out.find("guest executed: no"), std::string::npos) << runner.out;
    }
}

// ---- Production mode: --inspect-json and --play (separate from the gate workflow) -----------------------------------

std::string sha256_of_file(const std::filesystem::path& p) {
    const auto bytes = m11gate::read_all(p);
    return *pz::app::sha256_hex(std::as_bytes(std::span<const char>(bytes)));
}

// The stock guest copied alone into a fresh folder: no authorization manifest beside it.
std::filesystem::path copy_guest_alone(const m11gate::TempDir& dir, const char* name) {
    const auto exe = dir.path() / name;
    std::filesystem::copy_file(kGateDir / name, exe);
    return exe;
}

pz::app::json::Value parse_json_text(const std::string& text) {
    auto v = pz::app::json::parse(without_cr(text));
    EXPECT_TRUE(v.has_value()) << (v.has_value() ? "" : v.error()) << "\n" << text;
    return v.has_value() ? std::move(*v) : pz::app::json::Value{};
}

pz::app::json::Value read_json_file(const std::filesystem::path& p) {
    const auto bytes = m11gate::read_all(p);
    return parse_json_text(std::string(bytes.data(), bytes.size()));
}

pz::app::json::Value inspect(const std::filesystem::path& exe, DWORD* exit_code = nullptr) {
    const Captured c = run_captured(kRunner, L"--inspect-json --exe \"" + exe.wstring() + L"\"");
    EXPECT_TRUE(c.started);
    if (exit_code != nullptr) {
        *exit_code = c.exit_code;
    }
    return parse_json_text(c.out);
}

std::vector<std::string> problem_codes(const pz::app::json::Value& doc) {
    std::vector<std::string> codes;
    for (const auto& p : doc.find("problems")->items) {
        codes.push_back(p.find("code")->text);
    }
    return codes;
}

TEST(M11GateInspect, AGoodGuestIsRunnableAndTheDocumentHasTheAgreedShape) {
    m11gate::TempDir dir;
    const auto exe = copy_guest_alone(dir, "m11_gate_marker_app.exe");
    DWORD code = 99;
    const auto doc = inspect(exe, &code);
    EXPECT_EQ(code, 0u);
    EXPECT_EQ(doc.find("schema")->text, "pz.inspect/1");
    EXPECT_EQ(doc.find("path")->text, pz::app::path_to_utf8(exe));
    EXPECT_EQ(doc.find("size_bytes")->text, std::to_string(std::filesystem::file_size(exe)));
    EXPECT_EQ(doc.find("sha256")->text, sha256_of_file(exe));
    EXPECT_EQ(doc.find("runnable")->boolean, true);
    EXPECT_TRUE(doc.find("problems")->items.empty());
    const auto* pe = doc.find("pe");
    ASSERT_NE(pe, nullptr);
    ASSERT_EQ(pe->kind, pz::app::json::Kind::Object);
    EXPECT_NE(pe->find("subsystem"), nullptr);
    EXPECT_NE(pe->find("size_of_image"), nullptr);
    EXPECT_NE(pe->find("import_module_count"), nullptr);
}

TEST(M11GateInspect, ProblemsAreNamedByTheClosedErrorCodesAndNothingIsRun) {
    m11gate::TempDir dir;
    // A text file, an MZ-only file, a DLL (a stock guest with the DLL bit set), and a missing file.
    const auto text = dir.path() / "notes.exe";
    m11gate::write_text(text, "this is just text, not a program\n");
    const auto mz = dir.path() / "mz.exe";
    m11gate::write_text(mz, std::string("MZ") + std::string(300, '\x01'));
    const auto dll = dir.path() / "guest.exe";
    {
        std::filesystem::copy_file(kGateDir / "m11_gate_marker_app.exe", dll);
        auto bytes = m11gate::read_all(dll);
        std::uint32_t pe_offset = 0;
        std::memcpy(&pe_offset, bytes.data() + 0x3C, sizeof(pe_offset));
        std::uint16_t characteristics = 0;
        std::memcpy(&characteristics, bytes.data() + pe_offset + 4 + 18, sizeof(characteristics));
        characteristics = static_cast<std::uint16_t>(characteristics | 0x2000u);  // IMAGE_FILE_DLL
        std::memcpy(bytes.data() + pe_offset + 4 + 18, &characteristics, sizeof(characteristics));
        m11gate::write_all(dll, bytes);
    }
    for (const auto& p : {text, mz, dll}) {
        const auto doc = inspect(p);
        EXPECT_EQ(doc.find("runnable")->boolean, false) << p.string();
        const auto codes = problem_codes(doc);
        ASSERT_FALSE(codes.empty()) << p.string();
        EXPECT_EQ(codes.front(), "unsupported-executable") << p.string();
        EXPECT_EQ(doc.find("sha256")->text, sha256_of_file(p));
        EXPECT_FALSE(doc.find("problems")->items.front().find("message")->text.empty());
    }
    EXPECT_EQ(inspect(text).find("pe")->kind, pz::app::json::Kind::Null);
    EXPECT_EQ(inspect(mz).find("pe")->kind, pz::app::json::Kind::Null);
    const auto dll_doc = inspect(dll);
    EXPECT_EQ(dll_doc.find("pe")->kind, pz::app::json::Kind::Object);  // it parsed: the DLL is the problem
    EXPECT_NE(dll_doc.find("problems")->items.front().find("message")->text.find("DLL"), std::string::npos);

    DWORD code = 99;
    const auto missing = inspect(dir.path() / "absent.exe", &code);
    EXPECT_EQ(code, 0u);  // a document was printed
    EXPECT_EQ(missing.find("runnable")->boolean, false);
    EXPECT_EQ(problem_codes(missing), std::vector<std::string>{"executable-unreadable"});
    EXPECT_EQ(missing.find("sha256")->kind, pz::app::json::Kind::Null);
    EXPECT_EQ(missing.find("pe")->kind, pz::app::json::Kind::Null);
    EXPECT_EQ(missing.find("size_bytes")->text, "0");

    // Usage: nothing but --exe.
    EXPECT_EQ(run_captured(kRunner, L"--inspect-json").exit_code, 2u);
    EXPECT_EQ(run_captured(kRunner, L"--inspect-json --exe \"" + text.wstring() + L"\" --window").exit_code, 2u);
}

TEST(M11GatePlay, TheCapabilityReportAnnouncesBothModes) {
    const Captured c = run_captured(kRunner, L"--capabilities-json");
    ASSERT_TRUE(c.started);
    EXPECT_EQ(c.exit_code, 0u);
    const auto doc = parse_json_text(c.out);
    EXPECT_EQ(doc.find("capabilities")->find("runtime.inspect")->find("supported")->boolean, true);
    EXPECT_EQ(doc.find("capabilities")->find("runtime.play")->find("supported")->boolean, true);
}

TEST(M11GatePlay, AGuestWithTheRightDigestRunsWithoutAnyManifestAndTheResultSaysSo) {
    m11gate::TempDir dir;
    const auto exe = copy_guest_alone(dir, "m11_gate_marker_app.exe");
    ASSERT_FALSE(std::filesystem::exists(pz::app::default_manifest_path(exe)));
    const auto result = dir.path() / "out" / "result.json";
    // The digest may be given in capitals; the result reports lowercase.
    std::string expected = sha256_of_file(exe);
    for (char& c : expected) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const Captured c = run_captured(kRunner, L"--play --exe \"" + exe.wstring() + L"\" --expect-sha256 " +
                                                 std::wstring(expected.begin(), expected.end()) + L" --result \"" +
                                                 result.wstring() + L"\"");
    ASSERT_TRUE(c.started);
    EXPECT_EQ(c.exit_code, 0u) << c.out;
    EXPECT_NE(c.out.find(kMarker), std::string::npos) << c.out;  // the guest ran
    EXPECT_EQ(c.out.find("manifest"), std::string::npos) << c.out;
    EXPECT_EQ(c.out.find("G1"), std::string::npos) << c.out;  // no gate verdict on the console either
    const auto doc = read_json_file(result);
    EXPECT_EQ(doc.find("schema")->text, "pz.play_result/1");
    EXPECT_EQ(doc.find("started")->boolean, true);
    EXPECT_EQ(doc.find("outcome")->text, "exited");
    EXPECT_EQ(doc.find("error")->kind, pz::app::json::Kind::Null);
    EXPECT_EQ(doc.find("sha256")->text, sha256_of_file(exe));
    EXPECT_EQ(doc.find("guest_exit")->find("code")->text, "0");
    EXPECT_EQ(doc.find("guest_fault")->kind, pz::app::json::Kind::Null);
    EXPECT_EQ(doc.find("run_classification")->text, "standard");
    EXPECT_EQ(doc.find("unsupported_operations")->find("total")->text, "0");
    // Nothing else came out of it: no manifest, no gate report, no frame, and no gate verdict in the result.
    std::size_t files = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir.path())) {
        files += e.is_regular_file() ? 1u : 0u;
        EXPECT_NE(e.path().extension(), ".png");
    }
    EXPECT_EQ(files, 2u);  // the guest and result.json
    for (const char* word : {"manifest", "gates", "G1", "all_evaluated_gates_passed"}) {
        EXPECT_EQ(doc.find(word), nullptr) << word;
    }
}

TEST(M11GatePlay, TheGuestsOwnExitCodeIsReportedAndNeverTheProcessExitCode) {
    m11gate::TempDir dir;
    const auto exe = copy_guest_alone(dir, "m11_gate_exit_app.exe");  // without arguments: prints usage, exits 2
    const auto result = dir.path() / "result.json";
    const std::string sha = sha256_of_file(exe);
    const Captured run = run_captured(kRunner, L"--play --exe \"" + exe.wstring() + L"\" --expect-sha256 " +
                                                   std::wstring(sha.begin(), sha.end()) + L" --result \"" +
                                                   result.wstring() + L"\"");
    ASSERT_TRUE(run.started);
    EXPECT_EQ(run.exit_code, 0u) << run.out;
    const auto doc = read_json_file(result);
    EXPECT_EQ(doc.find("outcome")->text, "exited");
    EXPECT_EQ(doc.find("guest_exit")->find("code")->text, "2");
}

TEST(M11GatePlay, AWrongDigestIsNotStartedAndTheGuestNeverRuns) {
    m11gate::TempDir dir;
    const auto exe = copy_guest_alone(dir, "m11_gate_marker_app.exe");
    const auto result = dir.path() / "result.json";
    const Captured c = run_captured(kRunner, L"--play --exe \"" + exe.wstring() + L"\" --expect-sha256 " +
                                                 std::wstring(64, L'0') + L" --result \"" + result.wstring() + L"\"");
    ASSERT_TRUE(c.started);
    EXPECT_EQ(c.exit_code, 10u) << c.out;
    EXPECT_EQ(c.out.find(kMarker), std::string::npos) << c.out;
    const auto doc = read_json_file(result);
    EXPECT_EQ(doc.find("started")->boolean, false);
    EXPECT_EQ(doc.find("outcome")->text, "not-started");
    EXPECT_EQ(doc.find("error")->find("code")->text, "executable-changed");
    EXPECT_EQ(doc.find("sha256")->text, sha256_of_file(exe));  // the digest of the file as read
    EXPECT_EQ(doc.find("guest_exit")->kind, pz::app::json::Kind::Null);
    // The same file, the other problems in order: not an image at all -> unsupported (the digest also differs, which
    // is the first problem in the closed order, and the image problem goes to the details).
    const auto text = dir.path() / "notes.exe";
    m11gate::write_text(text, "this is just text, not a program\n");
    const auto text_result = dir.path() / "text.json";
    const Captured t = run_captured(kRunner, L"--play --exe \"" + text.wstring() + L"\" --expect-sha256 " +
                                                 std::wstring(64, L'0') + L" --result \"" + text_result.wstring() + L"\"");
    EXPECT_EQ(t.exit_code, 10u) << t.out;
    const auto text_doc = read_json_file(text_result);
    EXPECT_EQ(text_doc.find("error")->find("code")->text, "executable-changed");
    EXPECT_EQ(text_doc.find("error")->find("details_total")->text, "1");
    // With the right digest the same file is unsupported.
    const std::string text_sha = sha256_of_file(text);
    const Captured u = run_captured(kRunner, L"--play --exe \"" + text.wstring() + L"\" --expect-sha256 " +
                                                 std::wstring(text_sha.begin(), text_sha.end()) + L" --result \"" +
                                                 text_result.wstring() + L"\"");
    EXPECT_EQ(u.exit_code, 10u) << u.out;
    EXPECT_EQ(read_json_file(text_result).find("error")->find("code")->text, "unsupported-executable");
    // A missing file is unreadable and has no digest.
    const auto absent_result = dir.path() / "absent.json";
    const Captured a = run_captured(kRunner, L"--play --exe \"" + (dir.path() / "absent.exe").wstring() +
                                                 L"\" --expect-sha256 " + std::wstring(64, L'0') + L" --result \"" +
                                                 absent_result.wstring() + L"\"");
    EXPECT_EQ(a.exit_code, 10u) << a.out;
    const auto absent_doc = read_json_file(absent_result);
    EXPECT_EQ(absent_doc.find("error")->find("code")->text, "executable-unreadable");
    EXPECT_EQ(absent_doc.find("sha256")->kind, pz::app::json::Kind::Null);
}

TEST(M11GatePlay, AnImportNoProviderServesIsMissingFunctionsAndTheGuestIsNotStarted) {
    m11gate::TempDir dir;
    const auto exe = copy_guest_alone(dir, "m11_gate_unlisted_app.exe");
    const auto result = dir.path() / "result.json";
    const std::string sha = sha256_of_file(exe);
    const Captured c = run_captured(kRunner, L"--play --exe \"" + exe.wstring() + L"\" --expect-sha256 " +
                                                 std::wstring(sha.begin(), sha.end()) + L" --result \"" +
                                                 result.wstring() + L"\"");
    ASSERT_TRUE(c.started);
    EXPECT_EQ(c.exit_code, 10u) << c.out;
    EXPECT_EQ(c.out.find(kMarker), std::string::npos) << c.out;
    const auto doc = read_json_file(result);
    EXPECT_EQ(doc.find("started")->boolean, false);
    EXPECT_EQ(doc.find("error")->find("code")->text, "missing-functions");
    const auto& details = doc.find("error")->find("details")->items;
    ASSERT_EQ(details.size(), 1u);
    EXPECT_NE(details[0].text.find("!GetComputerNameW"), std::string::npos) << details[0].text;
    EXPECT_EQ(doc.find("error")->find("details_total")->text, "1");
}

TEST(M11GatePlay, AGuestThatFaultsIsFaultedWithExitCode11) {
    m11gate::TempDir dir;
    const auto exe = copy_guest_alone(dir, "m11_gate_fault_app.exe");
    const auto result = dir.path() / "result.json";
    const std::string sha = sha256_of_file(exe);
    const Captured c = run_captured(kRunner, L"--play --exe \"" + exe.wstring() + L"\" --expect-sha256 " +
                                                 std::wstring(sha.begin(), sha.end()) + L" --result \"" +
                                                 result.wstring() + L"\"");
    ASSERT_TRUE(c.started);
    EXPECT_EQ(c.exit_code, 11u) << c.out;
    const auto doc = read_json_file(result);
    EXPECT_EQ(doc.find("started")->boolean, true);
    EXPECT_EQ(doc.find("outcome")->text, "faulted");
    EXPECT_EQ(doc.find("error")->find("code")->text, "application-fault");
    EXPECT_EQ(doc.find("guest_fault")->kind, pz::app::json::Kind::Object);
    EXPECT_EQ(doc.find("guest_exit")->find("reason")->text, "UnhandledFault");
}

TEST(M11GatePlay, ForbiddenAndMissingOptionsAreUsageErrors) {
    m11gate::TempDir dir;
    const auto exe = copy_guest_alone(dir, "m11_gate_marker_app.exe");
    const std::wstring base = L"--exe \"" + exe.wstring() + L"\"";
    const std::wstring sha(64, L'a');
    const std::wstring play = L"--play " + base + L" --expect-sha256 " + sha;
    for (const wchar_t* extra : {L" --manifest x.json", L" --report r.json", L" --audit-only", L" --require-gate G1",
                                 L" --frames-to-capture 0", L" --timeout-ms 5", L" --window"}) {
        const Captured c = run_captured(kRunner, play + extra);
        ASSERT_TRUE(c.started);
        EXPECT_EQ(c.exit_code, 2u) << extra << c.out;
        EXPECT_EQ(c.out.find(kMarker), std::string::npos) << extra;
    }
    EXPECT_EQ(run_captured(kRunner, L"--play " + base).exit_code, 2u);                                  // no digest
    EXPECT_EQ(run_captured(kRunner, L"--play " + base + L" --expect-sha256 abc").exit_code, 2u);        // not hex64
    EXPECT_EQ(run_captured(kRunner, L"--play " + base + L" --expect-sha256 " + std::wstring(64, L'g')).exit_code, 2u);
    EXPECT_EQ(run_captured(kRunner, base + L" --expect-sha256 " + sha).exit_code, 2u);                   // without --play
    EXPECT_EQ(run_captured(kRunner, base + L" --result r.json").exit_code, 2u);
    EXPECT_EQ(run_captured(kRunner, L"--play --inspect-json " + base + L" --expect-sha256 " + sha).exit_code, 2u);
}

// No wall-clock limit: the production run asks GuestProcess for milliseconds::max(), which is INFINITE and not a large
// number. Here: the very option, through the one run path, with a pinned digest (no manifest anywhere).
TEST(M11GatePlay, TheProductionOptionsRunThroughTheOneRunPathWithNoTimeLimitAndNoManifest) {
    m11gate::TempDir dir;
    const auto exe = copy_guest_alone(dir, "m11_gate_marker_app.exe");
    GuestGateRunOptions opt = options_for(exe);
    opt.pinned_sha256 = sha256_of_file(exe);
    opt.timeout = std::chrono::milliseconds::max();
    opt.frames_to_capture.clear();
    const GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    ASSERT_TRUE(out.error.empty()) << out.error;
    EXPECT_TRUE(out.guest_executed) << describe(out.report);
    EXPECT_TRUE(out.frames.empty());
    EXPECT_TRUE(out.report.manifest_path.empty());
    const GateResult& g1 = gate(out.report, GateId::G1);
    EXPECT_EQ(g1.state, GateState::Passed) << g1.summary;
    EXPECT_EQ(evidence_or(g1, "authorization.source"), "pinned digest (--expect-sha256)");
    ASSERT_TRUE(out.exit.has_value());
    EXPECT_NE(out.exit->reason, pz::abi::GuestExitReason::Timeout);

    // A failed pinned validation stops before any provider exists and never reaches the permit.
    GuestGateRunOptions bad = opt;
    bad.pinned_sha256 = std::string(64, '0');
    const GuestGateRunOutcome refused = pz::app::run_application_gates(bad);
    EXPECT_EQ(gate(refused.report, GateId::G1).state, GateState::Failed);
    EXPECT_FALSE(refused.imports.has_value());  // not even the import audit
    EXPECT_FALSE(refused.guest_loaded);
    EXPECT_FALSE(refused.guest_executed);
}

TEST(M11GatePlay, TheResultMapsDetailsWithTheirTrueTotal) {
    GuestGateRunOutcome out{};
    out.report = AppGateReport::begin("x.exe", "base");
    GateResult g1;
    g1.id = GateId::G1;
    g1.state = GateState::Passed;
    out.report.record(g1);
    GateResult g2;
    g2.id = GateId::G2;
    g2.state = GateState::Failed;
    for (int i = 0; i < 70; ++i) {
        g2.add_diagnostic("G2_UNRESOLVED_IMPORT", "no binding", "a.dll", "F" + std::to_string(i));
    }
    g2.add_diagnostic("G2_MORE", "100 more", "", "", 100);
    out.report.record(g2);
    AppCompatGate::complete_report(out.report, nullptr);
    const pz::app::PlayResult r = pz::app::make_play_result(out);
    ASSERT_TRUE(r.error.has_value());
    EXPECT_EQ(r.error->code, "missing-functions");
    EXPECT_EQ(r.error->details.size(), 64u);
    EXPECT_EQ(r.error->details_total, 170u);
    EXPECT_EQ(r.error->details.front(), "a.dll!F0");
    EXPECT_FALSE(r.started);
    EXPECT_EQ(pz::app::play_exit_code(r), 10);
    const auto doc = parse_json_text(pz::app::play_result_to_json(r));
    EXPECT_EQ(doc.find("error")->find("details_total")->text, "170");
    EXPECT_EQ(doc.find("error")->find("details")->items.size(), 64u);
}

// An image that does not parse has no imports to audit: G2 stays not reached, blocked by G1.
TEST(M11GateGuestRun, AnImageThatDoesNotParseLeavesG2NotReached) {
    m11gate::TempDir dir;
    const auto text = dir.path() / "notes.exe";
    m11gate::write_text(text, "this is just text, not a program\n");
    const auto broken = dir.path() / "broken.exe";
    m11gate::write_text(broken, std::string("MZ") + std::string(300, '\x01'));  // MZ, but no PE32+ image behind it
    for (const auto& exe : {text, broken}) {
        const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(exe));
        EXPECT_EQ(gate(out.report, GateId::G1).state, GateState::Failed) << describe(out.report);
        EXPECT_EQ(gate(out.report, GateId::G2).state, GateState::NotReached) << describe(out.report);
        EXPECT_EQ(gate(out.report, GateId::G2).summary, "blocked by G1: Failed");
        EXPECT_EQ(gate(out.report, GateId::G3).summary, "blocked by G1: Failed");
        EXPECT_FALSE(out.imports.has_value());
        EXPECT_FALSE(out.guest_loaded);
        EXPECT_FALSE(out.guest_executed);
        EXPECT_EQ(out.report.failed_check_total(), gate(out.report, GateId::G1).diagnostics.size());
        EXPECT_EQ(out.report.failed_check_counts().size(), 1u);
    }
    EXPECT_TRUE(has_diag(gate(pz::app::run_application_gates(options_for(text)).report, GateId::G1), "G1_NOT_PE"));
    EXPECT_TRUE(has_diag(gate(pz::app::run_application_gates(options_for(broken)).report, GateId::G1), "G1_PE_PARSE"));
}

// Unlisted import: G2 fails from the real ledger; the image is never mapped or run.
TEST(M11GateGuestRun, UnlistedImportFailsG2AndTheGuestIsNotExecuted) {
    const auto exe = kGateDir / "m11_gate_unlisted_app.exe";
    const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(exe));
    EXPECT_EQ(gate(out.report, GateId::G1).state, GateState::Passed) << describe(out.report);
    const GateResult& g2 = gate(out.report, GateId::G2);
    EXPECT_EQ(g2.state, GateState::Failed) << describe(out.report);
    // The KERNEL32 provider's policy records every KERNEL32 export it does not list as Rejected.
    bool named = false;
    for (const auto& d : g2.diagnostics) {
        named = named || (d.code == "G2_REJECTED_IMPORT" && d.symbol == "GetComputerNameW" &&
                          pz::abi::ImportLedger::normalize_module_name(d.module) == "kernel32");
    }
    EXPECT_EQ(g2.diagnostics.size(), 1u) << describe(out.report);
    EXPECT_TRUE(named) << describe(out.report);
    ASSERT_TRUE(out.imports.has_value());
    EXPECT_FALSE(out.guest_loaded);
    EXPECT_FALSE(out.guest_executed);
    EXPECT_FALSE(out.report.guest_executed);
    EXPECT_FALSE(out.facts.has_value());
    EXPECT_EQ(gate(out.report, GateId::G3).summary, "blocked by G2: Failed");

    const Captured runner = run_captured(kRunner, L"--exe \"" + exe.wstring() + L"\" --require-gate G2");
    ASSERT_TRUE(runner.started);
    EXPECT_EQ(runner.exit_code, 1u) << runner.out;
    EXPECT_EQ(runner.out.find(kMarker), std::string::npos) << runner.out;
    EXPECT_NE(runner.out.find("GetComputerNameW"), std::string::npos) << runner.out;
    EXPECT_NE(runner.out.find("guest executed: no"), std::string::npos) << runner.out;
}

// --require-gate <G> judges G1 through <G> only (a ratchet): a gate that failed after <G> does not
// change the exit code. Without --require-gate any Failed gate gives 1, also in --audit-only mode
// (W2B-9b). The guest here passes G1 and fails G2 (an import no provider serves).
TEST(M11GateGuestRun, RequireGateJudgesOnlyThroughTheRequiredGateAndPlainModeJudgesEveryGate) {
    const auto exe = kGateDir / "m11_gate_unlisted_app.exe";
    for (const wchar_t* mode : {L"", L"--audit-only "}) {
        const Captured ratchet =
            run_captured(kRunner, std::wstring(mode) + L"--exe \"" + exe.wstring() + L"\" --require-gate G1");
        ASSERT_TRUE(ratchet.started);
        EXPECT_EQ(ratchet.exit_code, 0u) << ratchet.out;
        EXPECT_NE(ratchet.out.find("required gate: G1 (met)"), std::string::npos) << ratchet.out;
        EXPECT_NE(ratchet.out.find("G2  Failed"), std::string::npos) << ratchet.out;
        EXPECT_EQ(ratchet.out.find(kMarker), std::string::npos) << ratchet.out;

        const Captured required_g2 =
            run_captured(kRunner, std::wstring(mode) + L"--exe \"" + exe.wstring() + L"\" --require-gate G2");
        ASSERT_TRUE(required_g2.started);
        EXPECT_EQ(required_g2.exit_code, 1u) << required_g2.out;
        EXPECT_NE(required_g2.out.find("required gate: G2 (NOT met)"), std::string::npos) << required_g2.out;

        const Captured plain = run_captured(kRunner, std::wstring(mode) + L"--exe \"" + exe.wstring() + L"\"");
        ASSERT_TRUE(plain.started);
        EXPECT_EQ(plain.exit_code, 1u) << plain.out;
        EXPECT_NE(plain.out.find("G2  Failed"), std::string::npos) << plain.out;
        EXPECT_EQ(plain.out.find(kMarker), std::string::npos) << plain.out;
    }
}

// WP-G3 (W2B-3): a run-time lookup of a name the host module exports natively but no provider
// gives guests is a refusal (G4 fails and names it); a lookup of a name the host module does not
// export either is an optional-API probe (G4 passes, the miss is evidence).
TEST(M11GateGuestRun, DynamicLookupOfANativelyPresentButRejectedApiFailsG4) {
    const GuestGateRunOutcome out =
        pz::app::run_application_gates(options_for(kGateDir / "m11_gate_dynlookup_app.exe", {L"--present"}));
    ASSERT_TRUE(out.error.empty()) << out.error;
    ASSERT_TRUE(out.guest_executed);
    ASSERT_TRUE(out.exit.has_value());
    EXPECT_EQ(out.exit->exit_code, 0u);
    EXPECT_TRUE(out.report.passed_through(GateId::G3)) << describe(out.report);
    const GateResult& g4 = gate(out.report, GateId::G4);
    EXPECT_EQ(g4.state, GateState::Failed) << describe(out.report);
    bool named = false;
    for (const auto& d : g4.diagnostics) {
        named = named || (d.code == "G4_SERVICE_REJECTED" && d.symbol == "GetProcAddress" &&
                          pz::abi::ImportLedger::normalize_module_name(d.module) == "kernel32" &&
                          d.message.find("GetComputerNameW") != std::string::npos &&
                          d.message.find("exported natively") != std::string::npos);
    }
    EXPECT_TRUE(named) << describe(out.report);
    EXPECT_EQ(evidence_or(g4, "services.dynamic_lookup_misses"), "0");

    // W2B-11: the same rule for an ntdll handle.
    const GuestGateRunOutcome nt =
        pz::app::run_application_gates(options_for(kGateDir / "m11_gate_dynlookup_app.exe", {L"--present-ntdll"}));
    ASSERT_TRUE(nt.error.empty()) << nt.error;
    ASSERT_TRUE(nt.exit.has_value());
    EXPECT_EQ(nt.exit->exit_code, 0u) << "the guest could not obtain an ntdll handle\n" << describe(nt.report);
    const GateResult& nt_g4 = gate(nt.report, GateId::G4);
    EXPECT_EQ(nt_g4.state, GateState::Failed) << describe(nt.report);
    bool nt_named = false;
    for (const auto& d : nt_g4.diagnostics) {
        nt_named = nt_named || (d.code == "G4_SERVICE_REJECTED" && d.symbol == "GetProcAddress" &&
                                pz::abi::ImportLedger::normalize_module_name(d.module) == "ntdll" &&
                                d.message.find("NtCreateThreadEx") != std::string::npos);
    }
    EXPECT_TRUE(nt_named) << describe(nt.report);
}

TEST(M11GateGuestRun, DynamicLookupOfANativelyAbsentApiPassesG4WithMissEvidence) {
    const GuestGateRunOutcome out =
        pz::app::run_application_gates(options_for(kGateDir / "m11_gate_dynlookup_app.exe", {L"--absent"}));
    ASSERT_TRUE(out.error.empty()) << out.error;
    ASSERT_TRUE(out.guest_executed);
    EXPECT_TRUE(out.report.passed_through(GateId::G4)) << describe(out.report);
    const GateResult& g4 = gate(out.report, GateId::G4);
    EXPECT_EQ(evidence_or(g4, "services.dynamic_lookup_misses"), "1") << describe(out.report);
    EXPECT_EQ(evidence_or(g4, "services.dynamic_lookup_miss.1"), "kernel32.dll!PzGateNoSuchExport");
    EXPECT_EQ(evidence_or(g4, "services.rejection_count"), "0");
}

// Addendum F: --audit-only is exactly "G1 and G2 from the real ledger, no execution".
TEST(M11GateGuestRun, AuditOnlyEvaluatesG1AndG2FromTheLedgerWithoutExecuting) {
    auto opt = options_for(kWindowedDir / "m11_md_windowed_d3d12_app.exe", {L"--frames", L"3"});
    opt.audit_only = true;
    const GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    EXPECT_TRUE(out.report.passed_through(GateId::G2)) << describe(out.report);
    EXPECT_EQ(evidence_or(gate(out.report, GateId::G2), "g2.source").find("import ledger"), 0u);
    EXPECT_FALSE(out.guest_loaded);
    EXPECT_FALSE(out.guest_executed);
    for (GateId id : {GateId::G3, GateId::G4, GateId::G5, GateId::G6, GateId::G7}) {
        EXPECT_EQ(gate(out.report, id).state, GateState::NotReached);
        EXPECT_EQ(gate(out.report, id).summary, "audit only: the guest was not executed");
    }

    // The unlisted guest fails G2 in audit mode too, and is not executed.
    const Captured runner = run_captured(
        kRunner, L"--audit-only --exe \"" + (kGateDir / "m11_gate_unlisted_app.exe").wstring() + L"\"");
    ASSERT_TRUE(runner.started);
    EXPECT_EQ(runner.exit_code, 1u) << runner.out;
    EXPECT_EQ(runner.out.find(kMarker), std::string::npos) << runner.out;
    EXPECT_NE(runner.out.find("G2  Failed"), std::string::npos) << runner.out;
}

// Addendum D: the bytes resolved and executed are the bytes G1 hashed, even if the file changes
// between G1 and the import resolution.
TEST(M11GateGuestRun, FileChangedAfterG1DoesNotChangeTheExecutedImage) {
    m11gate::TempDir dir;
    const auto exe = dir.path() / "m11_gate_marker_app.exe";
    std::filesystem::copy_file(kGateDir / "m11_gate_marker_app.exe", exe);
    m11gate::write_manifest_for(exe, pz::app::default_manifest_path(exe));
    auto opt = options_for(exe);
    bool replaced = false;
    opt.after_g1_for_testing = [&] {
        // m11_gate_exit_app.exe without arguments prints its usage and exits 2; the marker guest exits 0.
        std::error_code ec;
        replaced = std::filesystem::copy_file(kGateDir / "m11_gate_exit_app.exe", exe,
                                              std::filesystem::copy_options::overwrite_existing, ec);
    };
    const GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    ASSERT_TRUE(replaced);
    EXPECT_TRUE(out.report.passed_through(GateId::G2)) << describe(out.report);
    const auto g1_sha = pz::app::sha256_hex(std::as_bytes(std::span<const char>(m11gate::read_all(kGateDir / "m11_gate_marker_app.exe"))));
    ASSERT_TRUE(g1_sha.has_value());
    EXPECT_EQ(evidence_or(gate(out.report, GateId::G2), "image.resolved_sha256"), *g1_sha);
    ASSERT_TRUE(out.exit.has_value());
    EXPECT_EQ(out.exit->exit_code, 0u);  // the marker guest ran, not the file now on disk
    EXPECT_TRUE(out.guest_executed);
}

// ---- Stock guests that run ----------------------------------------------------------------------------------

TEST(M11GateGuestRun, ConsoleGuestPassesG4AndG5ToG7AreNotReached) {
    const GuestGateRunOutcome out = pz::app::run_application_gates(
        options_for(kConsoleDir / "m11_md_console_app.exe", {L"alpha", L"beta gamma"}));
    ASSERT_TRUE(out.error.empty()) << out.error;
    EXPECT_TRUE(out.guest_executed);
    EXPECT_TRUE(out.report.guest_executed);
    EXPECT_TRUE(out.report.passed_through(GateId::G4)) << describe(out.report);
    ASSERT_TRUE(out.exit.has_value());
    EXPECT_EQ(out.exit->reason, pz::abi::GuestExitReason::ExitRequested);
    EXPECT_EQ(out.exit->exit_code, 23u);
    const GateResult& g3 = gate(out.report, GateId::G3);
    EXPECT_EQ(evidence_or(g3, "entry.on_guest_main_thread"), "true");
    EXPECT_EQ(evidence_or(g3, "exit.reason"), "ExitRequested");
    EXPECT_NE(evidence_or(g3, "initializers.tables_started"), "0");
    EXPECT_EQ(evidence_or(g3, "initializers.tables_started"), evidence_or(g3, "initializers.tables_completed"));
    const GateResult& g4 = gate(out.report, GateId::G4);
    EXPECT_NE(evidence_or(g4, "services.heap_calls"), "0");
    EXPECT_NE(evidence_or(g4, "services.file_calls"), "0");
    EXPECT_NE(evidence_or(g4, "services.thread_calls"), "0");
    for (GateId id : {GateId::G5, GateId::G6, GateId::G7}) {
        EXPECT_EQ(gate(out.report, id).state, GateState::NotReached);
        EXPECT_EQ(gate(out.report, id).summary.rfind("not a graphics application", 0), 0u) << gate(out.report, id).summary;
    }
    EXPECT_EQ(out.report.highest_passed_gate(), GateId::G4);
    EXPECT_FALSE(out.report.guest_fault.has_value());
}

// A console-style executable (tests/exec/payloads/console/console_frame_app.c: game runtime
// initialization, console device, 30 frames presented with PresentX) is judged as a graphics guest:
// G5..G7 from the console provider's host device, its own swap chain and the captured present.
// A console title's own manifest (MicrosoftGame.config beside its executable) is read by the run: its
// title id is what the game area reports and its persistent-storage size is the quota of the storage
// kept under the run's data directory. console_services_s_app.exe expects Series S, title id 5A0000C3
// and a 1 MiB storage that the run creates ("fresh"), and exits 0x7001 only then; without the manifest
// it stops at its title-id step (0x323).
// (Its deliberate calls into unimplemented areas fail G4 either way; the exit code is the subject.)
TEST(M11GateGuestRun, ConsoleTitleManifestBesideTheExecutableGivesTheTitleId) {
    const std::filesystem::path built = std::filesystem::path{PZ_CONSOLE_SERVICES_PAYLOAD_DIR};
    if (!std::filesystem::exists(built / "console_services_s_app.exe")) {
        GTEST_SKIP() << "console_services_s_app.exe was not built";
    }
    m11gate::TempDir dir;
    const std::filesystem::path exe = dir.path() / "console_services_s_app.exe";
    std::filesystem::copy_file(built / "console_services_s_app.exe", exe);
    std::filesystem::copy_file(built / "console_services_s_app.manifest.json",
                               dir.path() / "console_services_s_app.manifest.json");

    m11gate::TempDir data;  // outside the package: a data directory inside it is refused
    auto opt = options_for(exe, {L"fresh"});
    opt.console_profile = "series-s";
    opt.data_root = data.path();
    const GuestGateRunOutcome without = pz::app::run_application_gates(opt);
    ASSERT_TRUE(without.error.empty()) << without.error;
    EXPECT_FALSE(without.title_manifest.has_value());
    ASSERT_TRUE(without.exit.has_value()) << describe(without.report);
    EXPECT_EQ(without.exit->exit_code, 0x323u);

    {
        std::ofstream manifest{dir.path() / "MicrosoftGame.config", std::ios::binary};
        manifest << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<Game configVersion=\"1\">\r\n"
                    "  <TitleId>5A0000C3</TitleId>\r\n"
                    "  <PersistentLocalStorage>\r\n    <SizeMB>1</SizeMB>\r\n  </PersistentLocalStorage>\r\n</Game>\r\n";
    }
    const GuestGateRunOutcome with = pz::app::run_application_gates(opt);
    ASSERT_TRUE(with.error.empty()) << with.error;
    ASSERT_TRUE(with.title_manifest.has_value());
    EXPECT_EQ(with.title_manifest->title_id, 0x5A0000C3u);
    EXPECT_EQ(with.title_manifest->persistent_storage_bytes, 1ull << 20);
    ASSERT_TRUE(with.exit.has_value()) << describe(with.report);
    EXPECT_EQ(with.exit->exit_code, 0x7001u);
    EXPECT_TRUE(std::filesystem::is_directory(data.path() / "5A0000C3" / "storage"));
}

// The G4 listing names every recorded console gap, the memory calls refused as not implemented among them
// (ConsoleRuntimeProvider::unimplemented_memory_calls): console_memory_app.c asks for physical pages and a 64 KiB
// page reservation, both of which are refused and recorded, and the guest still ends with 0 (Series X). Each
// refusal is a G4 diagnostic under xmem.dll, with the call's own text, and the aggregate count is listed too.
TEST(M11GateGuestRun, ConsoleMemoryGapsAreListedByG4LikeTheOtherRecordedGaps) {
    const std::filesystem::path exe = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR} / "console_memory_app.exe";
    if (!std::filesystem::exists(exe)) {
        GTEST_SKIP() << "console_memory_app.exe was not built";
    }
    const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(exe));
    ASSERT_TRUE(out.error.empty()) << out.error;
    ASSERT_TRUE(out.exit.has_value()) << describe(out.report);
    EXPECT_EQ(out.exit->exit_code, 0u) << "0x7xx names the guest's step that failed";
    const GateResult& g4 = gate(out.report, GateId::G4);
    EXPECT_EQ(g4.state, GateState::Failed) << "an unimplemented call is a rejection, as for every other console gap";
    std::vector<std::string> memory;
    for (const auto& d : g4.diagnostics) {
        if (d.code == "G4_SERVICE_REJECTED" && d.module == "xmem.dll") {
            memory.push_back(d.message);
        }
    }
    const auto listed = [&](const std::string& text) {
        return std::find(memory.begin(), memory.end(), text) != memory.end();
    };
    // Physical pages and 64 KiB-page reservations are served since 63a42a6; the guest's remaining recorded
    // gap is the host AWE allocation type.
    EXPECT_TRUE(listed("xmem.dll XMemVirtualAlloc: the allocation type 0x00400000 without 0x20000000 (host AWE "
                       "memory) is not implemented"));
    EXPECT_TRUE(std::any_of(memory.begin(), memory.end(), [](const std::string& m) {
        return m == "calls to memory methods not implemented (1 call(s))";
    })) << "the aggregate line is listed too";
    EXPECT_EQ(memory.size(), 2u);
}

// `exe_name` is console_frame_app.exe (older queue layout) or console_frame_newer_app.exe (the same frames on a
// device created as ID3D12Device11, presented through PresentX at the newer queue slot).
static void expect_console_frame_guest_passes_g7(const char* exe_name) {
    const std::filesystem::path exe = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR} / exe_name;
    if (!std::filesystem::exists(exe)) {
        GTEST_SKIP() << exe_name << " was not built (no dxc.exe with dxil.dll at build time)";
    }
    m11gate::TempDir dir;
    auto opt = options_for(exe);
    opt.report_path = dir.path() / "console_frame.json";
    opt.frames_to_capture = {7};
    const GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    ASSERT_TRUE(out.error.empty()) << out.error;
    const AppGateReport& r = out.report;
    ASSERT_TRUE(r.passed_through(GateId::G7)) << describe(r);
    EXPECT_EQ(r.highest_passed_gate(), GateId::G7);
    EXPECT_FALSE(r.software_rasterized);
    ASSERT_TRUE(out.exit.has_value());
    EXPECT_EQ(out.exit->exit_code, 0u);
    EXPECT_TRUE(out.exit->unreleased_host_objects.evaluated);
    EXPECT_EQ(out.exit->unreleased_host_objects.total, 0u);

    const GateResult& g4 = gate(r, GateId::G4);
    EXPECT_NE(evidence_or(g4, "services.console_runtime_calls"), "<absent>");
    EXPECT_EQ(evidence_or(g4, "services.rejection_count"), "0");

    const GateResult& g5 = gate(r, GateId::G5);
    EXPECT_EQ(evidence_or(g5, "graphics.path").rfind("console device (d3d12_xs.dll)", 0), 0u);
    EXPECT_EQ(evidence_or(g5, "graphics.debug_layer_enabled"), "true");
    EXPECT_EQ(evidence_or(g5, "adapter.class"), "hardware");
    EXPECT_EQ(evidence_or(g5, "devices.observed"), "1");
    EXPECT_EQ(evidence_or(g5, "queue.created"), "true");
    EXPECT_EQ(evidence_or(g5, "swapchain.created"), "true");
    EXPECT_EQ(evidence_or(g5, "swapchain.id"), "1");
    EXPECT_EQ(evidence_or(g5, "swapchain.captured_frame_swapchain_id"), "1");
    EXPECT_EQ(evidence_or(g5, "swapchain.swap_effect"), "4");  // DXGI_SWAP_EFFECT_FLIP_DISCARD
    EXPECT_EQ(evidence_or(g5, "infoqueue.errors"), "0");
    EXPECT_EQ(evidence_or(g5, "infoqueue.warnings"), "0");
    EXPECT_EQ(evidence_or(g5, "presents"), "30");
    EXPECT_EQ(evidence_or(g5, "presents.succeeded"), "30");
    EXPECT_EQ(evidence_or(g5, "presents.failed"), "0");
    EXPECT_EQ(evidence_or(g5, "window.visible"), "false");

    const GateResult& g6 = gate(r, GateId::G6);
    EXPECT_NE(evidence_or(g6, "pipeline.creation_messages"), "0");
    EXPECT_NE(evidence_or(g6, "shader.compiles_requested"), "0");
    EXPECT_EQ(evidence_or(g6, "shader.compiles_requested"), evidence_or(g6, "shader.compiles_succeeded"));

    const GateResult& g7 = gate(r, GateId::G7);
    EXPECT_EQ(evidence_or(g7, "present.index"), "7");
    EXPECT_EQ(evidence_or(g7, "present.completed"), "true");
    EXPECT_EQ(evidence_or(g7, "debug_layer.error_count"), "0");
    ASSERT_EQ(out.frames.size(), 1u);
    EXPECT_EQ(out.frames[0].present_index, 7u);
    EXPECT_EQ(out.frames[0].swapchain_id, 1u);
    EXPECT_TRUE(out.frames[0].present_completed);
    EXPECT_EQ(out.frames[0].present_hresult, 0);
    EXPECT_FALSE(out.frames[0].png_path.empty());
}

TEST(M11GateGuestRun, ConsoleFrameGuestPassesG7ThroughTheConsoleDevice) {
    expect_console_frame_guest_passes_g7("console_frame_app.exe");
}

TEST(M11GateGuestRun, ConsoleFrameGuestOnTheNewerQueueLayoutPassesG7ThroughTheConsoleDevice) {
    expect_console_frame_guest_passes_g7("console_frame_newer_app.exe");
}

// ---- diagnostics.textureSwizzle through the gate ---------------------------------------------------------
// The values below are arbitrary valid ones (4 pipes, 2 packers, a base XOR of one pipe bit; the second also has a
// bank bit, outside the 4 KiB modes' mask), not a console's. Owner's decision: the graphics and frame gates are
// judged as usual when they are supplied, the run is classified DIAGNOSTIC (a marker, never a gap), and genuine
// unsupported-operation gaps still fail G4.
constexpr pz::abi::ConsoleDiagnosticSwizzle kArbitraryParameters{.pipes_log2 = 2u, .packers_log2 = 1u, .pipe_bank_xor = 0x1u};
constexpr pz::abi::ConsoleDiagnosticSwizzle kArbitraryWithBankBits{.pipes_log2 = 2u, .packers_log2 = 1u, .pipe_bank_xor = 0x31u};

bool g4_lists_the_marker(const AppGateReport& r) {
    for (const auto& d : gate(r, GateId::G4).diagnostics) {
        if (d.message.find("DIAGNOSTIC") != std::string::npos) {
            return true;
        }
    }
    return false;
}

TEST(M11GateGuestRun, DiagnosticSwizzleParametersLetG4ToG7BeJudgedAndMarkTheRunDiagnostic) {
    const std::filesystem::path exe = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR} / "console_frame_app.exe";
    if (!std::filesystem::exists(exe)) {
        GTEST_SKIP() << "console_frame_app.exe was not built (no dxc.exe with dxil.dll at build time)";
    }
    // Without the parameters (the existing behaviour): passes G7, not classified diagnostic.
    auto plain_opt = options_for(exe);
    plain_opt.frames_to_capture = {7};
    const GuestGateRunOutcome plain = pz::app::run_application_gates(plain_opt);
    ASSERT_TRUE(plain.error.empty()) << plain.error;
    ASSERT_TRUE(plain.report.passed_through(GateId::G7)) << describe(plain.report);
    EXPECT_FALSE(plain.report.diagnostic_run());
    EXPECT_TRUE(plain.report.diagnostic_marker.empty());
    const std::string plain_json = pz::app::report_to_json(plain.report);
    EXPECT_NE(plain_json.find("\"run_classification\": \"standard\""), std::string::npos) << plain_json;
    EXPECT_NE(plain_json.find("\"diagnostic_marker\": null"), std::string::npos) << plain_json;

    // With them: G4..G7 are evaluated and pass as without, the report is classified diagnostic with the marker.
    auto diag_opt = options_for(exe);
    diag_opt.frames_to_capture = {7};
    diag_opt.diagnostic_swizzle = kArbitraryParameters;
    const GuestGateRunOutcome diag = pz::app::run_application_gates(diag_opt);
    ASSERT_TRUE(diag.error.empty()) << diag.error;
    const AppGateReport& r = diag.report;
    ASSERT_TRUE(r.passed_through(GateId::G7)) << describe(r);
    for (const GateId id : {GateId::G4, GateId::G5, GateId::G6, GateId::G7}) {
        EXPECT_EQ(gate(r, id).state, gate(plain.report, id).state) << to_string(id);
    }
    EXPECT_EQ(evidence_or(gate(r, GateId::G4), "services.rejection_count"), "0");
    EXPECT_TRUE(r.all_evaluated_gates_passed());
    EXPECT_TRUE(r.diagnostic_run());
    EXPECT_NE(r.diagnostic_marker.find("pipes log2 2, packers log2 1, base pipe / bank XOR 0x1"), std::string::npos)
        << r.diagnostic_marker;
    EXPECT_NE(r.diagnostic_marker.find("0 texture layout(s) were addressed"), std::string::npos) << r.diagnostic_marker;
    EXPECT_NE(r.diagnostic_marker.find("not verified against console hardware"), std::string::npos);
    EXPECT_NE(r.diagnostic_marker.find("not evidence of console compatibility"), std::string::npos);
    EXPECT_EQ(evidence_or(gate(r, GateId::G5), "graphics.diagnostic_swizzle"), r.diagnostic_marker);
    EXPECT_FALSE(g4_lists_the_marker(r));
    const std::string json = pz::app::report_to_json(r);
    EXPECT_NE(json.find("\"run_classification\": \"diagnostic\""), std::string::npos) << json;
    const auto doc = pz::app::json::parse(json);
    ASSERT_TRUE(doc.has_value());
    ASSERT_NE(doc->find("diagnostic_marker"), nullptr);
    EXPECT_EQ(doc->find("diagnostic_marker")->text, r.diagnostic_marker);
}

// The swizzle guest under parameters that address everything it uses: the marker is not among G4's rejections (it is
// no gap), G4 passes and G5 is reached; the three round-trip layouts and the target's are counted in the marker.
TEST(M11GateGuestRun, SwizzleGuestUnderTheParametersDoesNotFailG4ForTheSettingItself) {
    const std::filesystem::path exe = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR} / "console_swizzle_app.exe";
    if (!std::filesystem::exists(exe)) {
        GTEST_SKIP() << "console_swizzle_app.exe was not built";
    }
    auto opt = options_for(exe);
    opt.diagnostic_swizzle = kArbitraryParameters;
    const GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    ASSERT_TRUE(out.error.empty()) << out.error;
    const AppGateReport& r = out.report;
    EXPECT_FALSE(g4_lists_the_marker(r)) << describe(r);
    EXPECT_EQ(gate(r, GateId::G4).state, GateState::Passed) << describe(r);
    EXPECT_NE(gate(r, GateId::G5).state, GateState::NotReached) << describe(r);
    EXPECT_TRUE(r.diagnostic_run());
    EXPECT_EQ(r.diagnostic_marker.find("0 texture layout(s) were addressed"), std::string::npos)
        << "the swizzle guest's XOR layouts are counted: " << r.diagnostic_marker;
}

// A genuine unsupported operation under the parameters (a base XOR outside the 4 KiB modes' mask, never clamped) is
// still a recorded gap that fails G4, and the run is also marked diagnostic.
TEST(M11GateGuestRun, AGenuineGapUnderTheParametersStillFailsG4AndTheRunIsAlsoDiagnostic) {
    const std::filesystem::path exe = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR} / "console_swizzle_app.exe";
    if (!std::filesystem::exists(exe)) {
        GTEST_SKIP() << "console_swizzle_app.exe was not built";
    }
    auto opt = options_for(exe);
    opt.diagnostic_swizzle = kArbitraryWithBankBits;
    const GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    ASSERT_TRUE(out.error.empty()) << out.error;
    const AppGateReport& r = out.report;
    EXPECT_EQ(gate(r, GateId::G4).state, GateState::Failed) << describe(r);
    EXPECT_TRUE(m11gate::has_diag(gate(r, GateId::G4), "G4_SERVICE_REJECTED"));
    bool names_the_gap = false;
    for (const auto& d : gate(r, GateId::G4).diagnostics) {
        names_the_gap = names_the_gap || d.message.find("outside the mode's mask") != std::string::npos;
    }
    EXPECT_TRUE(names_the_gap) << describe(r);
    EXPECT_FALSE(g4_lists_the_marker(r)) << describe(r);
    EXPECT_FALSE(r.all_evaluated_gates_passed());
    EXPECT_TRUE(r.diagnostic_run());
    EXPECT_NE(r.diagnostic_marker.find("base pipe / bank XOR 0x31"), std::string::npos) << r.diagnostic_marker;
}

// The marker is set whenever the parameters were supplied, also on a run that ends before the guest executes.
TEST(M11GateGuestRun, DiagnosticMarkerIsSetEvenWhenTheGuestIsNotExecuted) {
    auto opt = options_for(kGateDir / "no_such_guest.exe");
    opt.diagnostic_swizzle = kArbitraryParameters;
    const GuestGateRunOutcome out = pz::app::run_application_gates(opt);
    EXPECT_EQ(gate(out.report, GateId::G1).state, GateState::Failed);
    EXPECT_TRUE(out.report.diagnostic_run());
    EXPECT_NE(out.report.diagnostic_marker.find("0 texture layout(s) were addressed"), std::string::npos);
}

struct WindowedRun {
    GuestGateRunOutcome out;
    std::string fnv;
};

WindowedRun run_windowed(const std::filesystem::path& report_path) {
    auto opt = options_for(kWindowedDir / "m11_md_windowed_d3d12_app.exe", {L"--frames", L"3"});
    opt.report_path = report_path;
    opt.frames_to_capture = {1};
    WindowedRun r{pz::app::run_application_gates(opt), {}};
    r.fnv = evidence_or(gate(r.out.report, GateId::G7), "image.fnv1a64");
    return r;
}

TEST(M11GateGuestRun, WindowedGuestPassesG7OnTheHardwareAdapterTwiceWithTheSameFrame) {
    m11gate::TempDir dir;
    const WindowedRun first = run_windowed(dir.path() / "first.json");
    ASSERT_TRUE(first.out.error.empty()) << first.out.error;
    const AppGateReport& r = first.out.report;
    ASSERT_TRUE(r.passed_through(GateId::G7)) << describe(r);
    EXPECT_EQ(r.highest_passed_gate(), GateId::G7);
    EXPECT_FALSE(r.software_rasterized);
    for (GateId id : {GateId::G5, GateId::G6, GateId::G7}) {
        EXPECT_EQ(evidence_or(gate(r, id), "adapter.class"), "hardware") << pz::app::to_string(id);
    }
    const GateResult& g5 = gate(r, GateId::G5);
    EXPECT_EQ(evidence_or(g5, "graphics.debug_layer_enabled"), "true");
    EXPECT_EQ(evidence_or(g5, "infoqueue.errors"), "0");
    EXPECT_EQ(evidence_or(g5, "infoqueue.corruption"), "0");
    const GateResult& g7 = gate(r, GateId::G7);
    EXPECT_EQ(evidence_or(g7, "image.non_uniform"), "true");
    EXPECT_EQ(evidence_or(g7, "present.hresult"), "0x00000000");
    EXPECT_EQ(evidence_or(g7, "present.completed"), "true");
    EXPECT_EQ(evidence_or(g7, "device.removed_reason"), "0x00000000");
    EXPECT_EQ(evidence_or(g7, "debug_layer.error_count"), "0");
    EXPECT_EQ(evidence_or(g7, "present.index"), "1");
    ASSERT_NE(first.fnv, "<absent>");

    // The PNG next to the report decodes to the captured frame.
    const std::string png_path = evidence_or(g7, "capture.png");
    ASSERT_NE(png_path, "<absent>");
    const std::filesystem::path png{std::u8string(png_path.begin(), png_path.end())};
    EXPECT_EQ(png.parent_path(), dir.path());
    EXPECT_EQ(png.filename(), "first.frame1.png");
    const auto bytes = m11gate::read_all(png);
    const auto decoded = pz::app::decode_png_rgba8_stored(std::as_bytes(std::span<const char>(bytes)));
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    EXPECT_EQ(std::to_string(decoded->width), evidence_or(g7, "capture.width"));
    EXPECT_EQ(std::to_string(decoded->height), evidence_or(g7, "capture.height"));

    // A second run in the same host process starts clean and renders the identical frame.
    const WindowedRun second = run_windowed(dir.path() / "second.json");
    ASSERT_TRUE(second.out.report.passed_through(GateId::G7)) << describe(second.out.report);
    EXPECT_EQ(second.fnv, first.fnv);
    EXPECT_EQ(second.out.debug_layer.gate_runs_in_process, first.out.debug_layer.gate_runs_in_process + 1u);
    EXPECT_TRUE(second.out.debug_layer.already_enabled_by_earlier_run);
    EXPECT_EQ(evidence_or(gate(second.out.report, GateId::G5), "debug_layer.scope").find("already enabled"),
              std::string("process-wide and irreversible: ").size());
}

TEST(M11GateGuestRun, SoftwareAdapterFailsG5UnlessExplicitlyAllowedAndIsLabelled) {
    const auto exe = kGateDir / "m11_gate_warp_app.exe";
    {
        const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(exe));
        ASSERT_TRUE(out.error.empty()) << out.error;
        EXPECT_TRUE(out.report.passed_through(GateId::G4)) << describe(out.report);
        const GateResult& g5 = gate(out.report, GateId::G5);
        EXPECT_EQ(g5.state, GateState::Failed) << describe(out.report);
        EXPECT_TRUE(has_diag(g5, "G5_SOFTWARE_ADAPTER"));
        EXPECT_NE(g5.diagnostics.front().message.find("hardware adapter required"), std::string::npos) << describe(out.report);
        EXPECT_EQ(g5.summary, "1 check(s) failed: G5_SOFTWARE_ADAPTER");
        EXPECT_EQ(evidence_or(g5, "adapter.class"), "software");
        EXPECT_FALSE(out.report.software_rasterized);
        EXPECT_EQ(gate(out.report, GateId::G6).summary, "blocked by G5: Failed");
    }
    {
        auto opt = options_for(exe);
        opt.allow_software_adapter = true;
        const GuestGateRunOutcome out = pz::app::run_application_gates(opt);
        ASSERT_TRUE(out.error.empty()) << out.error;
        EXPECT_TRUE(out.report.passed_through(GateId::G7)) << describe(out.report);
        EXPECT_TRUE(out.report.software_rasterized);
        for (GateId id : {GateId::G5, GateId::G6, GateId::G7}) {
            EXPECT_EQ(evidence_or(gate(out.report, id), "adapter.class"), "software") << pz::app::to_string(id);
        }
        EXPECT_EQ(evidence_or(gate(out.report, GateId::G5), "adapter.software_allowed"), "true");
        EXPECT_NE(pz::app::report_to_json(out.report).find("\"software_rasterized\": true"), std::string::npos);
    }
}

TEST(M11GateGuestRun, FaultingGuestFailsWithGuestFaultAndItsAddress) {
    const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(kGateDir / "m11_gate_fault_app.exe"));
    ASSERT_TRUE(out.error.empty()) << out.error;
    EXPECT_TRUE(out.guest_executed);
    ASSERT_TRUE(out.exit.has_value());
    EXPECT_EQ(out.exit->reason, pz::abi::GuestExitReason::UnhandledFault);
    ASSERT_TRUE(out.report.guest_fault.has_value());
    const auto& f = *out.report.guest_fault;
    EXPECT_EQ(f.fault_code, 0xC0000005u);
    EXPECT_NE(f.address, 0u);
    EXPECT_NE(f.description.find("EXCEPTION_ACCESS_VIOLATION"), std::string::npos) << f.description;
    EXPECT_NE(f.description.find("m11_gate_fault_app.exe+0x"), std::string::npos) << f.description;
    EXPECT_TRUE(out.report.passed_through(GateId::G4)) << describe(out.report);
    EXPECT_EQ(evidence_or(gate(out.report, GateId::G4), "window.classes_registered"), "1");
    EXPECT_EQ(evidence_or(gate(out.report, GateId::G4), "window.windows_created"), "1");
    // WP-G3 (W2B-12, corrected expectation): this guest imports neither d3d12.dll nor dxgi.dll, so
    // G5..G7 do not apply; its fault after G4 is not a failed graphics gate. It stays visible in the
    // report-level record (guest_fault, attributed after the last applicable gate) and verdict.
    EXPECT_EQ(out.report.guest_fault_gate, "after_last_applicable_gate");
    const GateResult& g5 = gate(out.report, GateId::G5);
    EXPECT_EQ(g5.state, GateState::NotReached) << describe(out.report);
    EXPECT_EQ(g5.summary.rfind("not a graphics application", 0), 0u) << g5.summary;
    EXPECT_TRUE(out.report.guest_ended_by_fault);
    const std::string address = std::format("0x{:016X}", f.address);
    const std::string json = pz::app::report_to_json(out.report);
    EXPECT_NE(json.find("\"address\": \"" + address + "\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"attributed_to\": \"after_last_applicable_gate\""), std::string::npos) << json;
    EXPECT_EQ(evidence_or(gate(out.report, GateId::G3), "exit.reason"), "UnhandledFault");
}

#ifdef PZ_M11_E3_TLSCB_EXE
// W2A-6 end to end: G3 judges the image's process-attach TLS callbacks from the loader record. They
// all ran, on the guest main thread (before the fix they ran on the embedder's thread and G3 said
// "not observable").
TEST(M11GateGuestRun, TlsCallbacksAreObservedAndRanOnTheGuestMainThread) {
    const std::filesystem::path source{PZ_M11_E3_TLSCB_EXE};
    ASSERT_TRUE(std::filesystem::exists(source)) << source.string();
    m11gate::TempDir dir;
    const auto exe = dir.path() / source.filename();
    std::filesystem::copy_file(source, exe);
    m11gate::write_manifest_for(exe, pz::app::default_manifest_path(exe));

    const GuestGateRunOutcome out = pz::app::run_application_gates(options_for(exe, {L"run"}));
    ASSERT_TRUE(out.error.empty()) << out.error;
    ASSERT_TRUE(out.exit.has_value());
    EXPECT_EQ(out.exit->exit_code, 0u);
    const GateResult& g3 = gate(out.report, GateId::G3);
    EXPECT_EQ(g3.state, GateState::Passed) << describe(out.report);
    const std::string in_image = evidence_or(g3, "tls.callbacks_in_image");
    EXPECT_TRUE(in_image != "<absent>" && in_image != "0") << in_image;
    EXPECT_EQ(evidence_or(g3, "tls.callbacks_run"), in_image);
    EXPECT_EQ(evidence_or(g3, "tls.callbacks_thread_id"), evidence_or(g3, "thread.id"));
    EXPECT_EQ(evidence_or(g3, "entry.on_guest_main_thread"), "true");
}
#endif

#ifdef PZ_M11_DESKTOP_EXIT_DIR
// W2B-10 end to end, through the same orchestration the runner uses: a guest that makes one invalid
// D3D12 call fails G5 on the debug-layer ERROR; a guest that first removes the bridge's debug-message
// observation through the public D3D12 API and then makes the same call fails G5 because the
// observation was lost. Before the fix the second guest passed G1..G7.
TEST(M11GateGuestRun, RemovingTheDebugObservationFailsG5InsteadOfHidingTheError) {
    const std::filesystem::path source = std::filesystem::path(PZ_M11_DESKTOP_EXIT_DIR) / "m11_desktop_exit_app.exe";
    ASSERT_TRUE(std::filesystem::exists(source)) << source.string();
    m11gate::TempDir dir;
    const auto exe = dir.path() / "m11_desktop_exit_app.exe";
    std::filesystem::copy_file(source, exe);
    m11gate::write_manifest_for(exe, pz::app::default_manifest_path(exe));
    const auto has = [](const GateResult& g, std::string_view code) {
        for (const auto& d : g.diagnostics) {
            if (d.code == code) {
                return true;
            }
        }
        return false;
    };

    const GuestGateRunOutcome control = pz::app::run_application_gates(options_for(exe, {L"iq-control"}));
    ASSERT_TRUE(control.error.empty()) << control.error;
    ASSERT_TRUE(control.report.passed_through(GateId::G4)) << describe(control.report);
    const GateResult& control_g5 = gate(control.report, GateId::G5);
    EXPECT_EQ(control_g5.state, GateState::Failed) << describe(control.report);
    EXPECT_TRUE(has(control_g5, "G5_DEBUG_LAYER_ERRORS")) << describe(control.report);
    EXPECT_FALSE(has(control_g5, "G5_DEBUG_OBSERVATION_LOST")) << describe(control.report);
    EXPECT_EQ(evidence_or(control_g5, "infoqueue.observation_lost"), "<absent>");  // only emitted when lost

    const GuestGateRunOutcome evade = pz::app::run_application_gates(options_for(exe, {L"iq-evade"}));
    ASSERT_TRUE(evade.error.empty()) << evade.error;
    ASSERT_TRUE(evade.report.passed_through(GateId::G4)) << describe(evade.report);
    const GateResult& evade_g5 = gate(evade.report, GateId::G5);
    EXPECT_EQ(evade_g5.state, GateState::Failed) << describe(evade.report);
    ASSERT_FALSE(evade_g5.diagnostics.empty());
    EXPECT_EQ(evade_g5.diagnostics.front().code, "G5_DEBUG_OBSERVATION_LOST") << describe(evade.report);
    const std::string lost = evidence_or(evade_g5, "infoqueue.observation_lost");
    EXPECT_TRUE(lost != "<absent>" && lost != "0") << lost;
    EXPECT_NE(evidence_or(evade_g5, "infoqueue.observation_loss.1"), "<absent>");
    EXPECT_FALSE(evade.report.passed_through(GateId::G5));
    EXPECT_FALSE(evade.report.all_evaluated_gates_passed());
}
#endif

// WP-G3 (W2B-13, W2B-15): the real runner on the WARP guest. A fault after the first presented
// frame keeps G1..G7 Passed but exits 4; a clean run exits 0; a fault before the device exits 1
// with GUEST_FAULT leading G5.
// A diagnostic run that ends by a fault after the first frame exits 4, not 6, but is still printed and written as
// diagnostic (arbitrary valid parameters, not a console's): a consumer reading the report or stdout is never told
// it was an ordinary run.
TEST(M11GateGuestRun, ADiagnosticRunThatFaultsStaysClassifiedDiagnosticOnExit4) {
    const auto exe = kGateDir / "m11_gate_warp_app.exe";
    m11gate::TempDir dir;
    const auto config = dir.path() / "diag.json";
    {
        std::ofstream f(config, std::ios::binary);
        f << R"({"schemaVersion":1,"runtime":{},"launcher":{},"selectedGameId":null,"global":{"settings":{"diagnostics":)"
             R"({"textureSwizzle":{"pipesLog2":2,"packersLog2":1,"pipeBankXor":1}}}},"profiles":[],"games":[]})";
    }
    const auto report = dir.path() / "diag_fault.json";
    const Captured c = run_captured(kRunner, L"--allow-software-adapter --config \"" + config.wstring() + L"\" --report \"" +
                                                 report.wstring() + L"\" --exe \"" + exe.wstring() +
                                                 L"\" -- --fault after-first-present");
    ASSERT_TRUE(c.started);
    EXPECT_EQ(c.exit_code, 4u) << c.out;
    EXPECT_NE(c.out.find("run classification: DIAGNOSTIC"), std::string::npos) << c.out;
    EXPECT_NE(c.out.find("DIAGNOSTIC RUN: diagnostics.textureSwizzle supplied"), std::string::npos) << c.out;
    const auto bytes = m11gate::read_all(report);
    const auto doc = pz::app::json::parse(std::string(bytes.begin(), bytes.end()));
    ASSERT_TRUE(doc.has_value()) << doc.error();
    EXPECT_EQ(doc->find("run_classification")->text, "diagnostic");
    EXPECT_TRUE(doc->find("guest_ended_by_fault")->boolean);
}

TEST(M11GateGuestRun, RunnerExitCodesForFaultsBeforeAndAfterTheFirstFrame) {
    const auto exe = kGateDir / "m11_gate_warp_app.exe";
    m11gate::TempDir dir;
    const auto run = [&](const std::wstring& name, const std::wstring& guest_args) {
        const auto report = dir.path() / (name + L".json");
        Captured c = run_captured(kRunner, L"--allow-software-adapter --report \"" + report.wstring() + L"\" --exe \"" +
                                               exe.wstring() + L"\" -- " + guest_args);
        const auto bytes = m11gate::read_all(report);
        return std::make_pair(c, pz::app::json::parse(std::string(bytes.begin(), bytes.end())));
    };
    const auto gate_state = [](const pz::app::json::Value& doc, std::size_t i) {
        return doc.find("gates")->items.at(i).find("state")->text;
    };

    {
        const auto [c, doc] = run(L"after_first_present", L"--fault after-first-present");
        ASSERT_TRUE(c.started);
        EXPECT_EQ(c.exit_code, 4u) << c.out;
        EXPECT_NE(c.out.find("the guest ended by an unhandled fault: exit code 4"), std::string::npos) << c.out;
        ASSERT_TRUE(doc.has_value()) << doc.error();
        for (std::size_t i = 0; i < 7; ++i) {
            EXPECT_EQ(gate_state(*doc, i), "Passed") << "G" << (i + 1) << "\n" << c.out;
        }
        EXPECT_TRUE(doc->find("guest_ended_by_fault")->boolean);
        EXPECT_EQ(doc->find("guest_fault")->find("attributed_to")->text, "after_last_gate");
        EXPECT_EQ(doc->find("fault_after_last_gate")->kind, pz::app::json::Kind::Object);
    }
    {
        const auto [c, doc] = run(L"clean", L"--frames 2");
        ASSERT_TRUE(c.started);
        EXPECT_EQ(c.exit_code, 0u) << c.out;
        ASSERT_TRUE(doc.has_value()) << doc.error();
        EXPECT_FALSE(doc->find("guest_ended_by_fault")->boolean);
        EXPECT_EQ(gate_state(*doc, 6), "Passed") << c.out;
    }
    {
        const auto [c, doc] = run(L"before_device", L"--fault before-device");
        ASSERT_TRUE(c.started);
        EXPECT_EQ(c.exit_code, 1u) << c.out;
        ASSERT_TRUE(doc.has_value()) << doc.error();
        EXPECT_EQ(gate_state(*doc, 3), "Passed") << c.out;
        EXPECT_EQ(gate_state(*doc, 4), "Failed") << c.out;
        const auto& g5 = doc->find("gates")->items.at(4);
        EXPECT_EQ(g5.find("diagnostics")->items.at(0).find("code")->text, "GUEST_FAULT") << c.out;
        EXPECT_EQ(g5.find("summary")->text.rfind("guest fault 0xC0000005", 0), 0u) << c.out;
        EXPECT_TRUE(doc->find("guest_ended_by_fault")->boolean);
    }
    // With --require-gate the fault is judged only if no gate after the required one holds it.
    const auto run_required = [&](const std::wstring& gate_name, const std::wstring& guest_args) {
        return run_captured(kRunner, L"--allow-software-adapter --require-gate " + gate_name + L" --exe \"" +
                                         exe.wstring() + L"\" -- " + guest_args);
    };
    {
        // Fault before the device: G5 holds it. Required G4 is met and G5 is not judged.
        const Captured c = run_required(L"G4", L"--fault before-device");
        ASSERT_TRUE(c.started);
        EXPECT_EQ(c.exit_code, 0u) << c.out;
        EXPECT_NE(c.out.find("required gate: G4 (met)"), std::string::npos) << c.out;
    }
    {
        // The same run judged through G5: the gate that holds the fault failed.
        const Captured c = run_required(L"G5", L"--fault before-device");
        ASSERT_TRUE(c.started);
        EXPECT_EQ(c.exit_code, 1u) << c.out;
    }
    {
        // Fault after the first frame: no gate holds it, so it is judged whatever gate is required.
        const Captured c = run_required(L"G4", L"--fault after-first-present");
        ASSERT_TRUE(c.started);
        EXPECT_EQ(c.exit_code, 4u) << c.out;
    }
}

}  // namespace
