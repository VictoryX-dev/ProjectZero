// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-T: ADR-060 stock-toolchain static-TLS guest, native vs pz::abi::GuestProcess.
//
// m11_tls_stock_app.exe is an ordinary /MD /O2 C++ console program (thread_local int, array and
// object with printing constructor/destructor, a function-local static, two std::threads). The
// reference linker merges its static-TLS template into .rdata. The same EXE runs natively and through
// GuestProcess (out of process via pz_m11_guest_runner); stdout and the exit code must be identical.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/guest_process.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/static_tls.hpp"

namespace {

const std::filesystem::path kTlsDir{PZ_M11_TLS_DIR};
constexpr const wchar_t* kStockExe = L"m11_tls_stock_app.exe";
constexpr DWORD kExpectedExit = 37u;

struct ProcResult {
    bool started{false};
    DWORD exit_code{0};
    std::string out;
};

std::string strip_cr(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (const char c : s) {
        if (c != '\r') {
            o.push_back(c);
        }
    }
    return o;
}

ProcResult run_process(const std::wstring& exe, const std::wstring& args, const std::filesystem::path& cwd) {
    ProcResult r{};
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
    si.hStdInput = nullptr;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    const std::wstring wd = cwd.wstring();
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, wd.c_str(), &si,
                        &pi)) {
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
    (void)WaitForSingleObject(pi.hProcess, 120000);
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    r.out = strip_cr(r.out);
    return r;
}

std::vector<std::string> lines_of(const std::string& s) {
    std::vector<std::string> v;
    std::istringstream is(s);
    std::string line;
    while (std::getline(is, line)) {
        v.push_back(line);
    }
    return v;
}

struct RunnerResult {
    ProcResult proc;
    std::string guest_out;  // runner output without RUNNER_ lines
    std::optional<std::string> done_line;
};

RunnerResult run_guest(const std::wstring& exe) {
    RunnerResult rr{};
    const std::wstring runner_args = L"\"" + kTlsDir.wstring() + L"\" " + exe;
    rr.proc = run_process(std::filesystem::path{PZ_M11_RUNNER}.wstring(), runner_args, kTlsDir);
    for (const auto& l : lines_of(rr.proc.out)) {
        if (l.rfind("RUNNER_ATEXIT", 0) == 0) {
            continue;
        }
        if (l.rfind("RUNNER_", 0) == 0) {
            rr.done_line = l;
        } else {
            rr.guest_out += l;
            rr.guest_out += '\n';
        }
    }
    return rr;
}

std::size_t count_lines(const std::string& out, const std::string& line) {
    std::size_t n = 0;
    for (const auto& l : lines_of(out)) {
        if (l == line) {
            ++n;
        }
    }
    return n;
}

std::vector<std::byte> read_binary_file(const std::filesystem::path& p) {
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

// The per-thread values and the destructor lines that prove independent copies.
void expect_tls_semantics(const std::string& out) {
    EXPECT_EQ(count_lines(out, "tls-object ctor seq=1"), 1u) << out;
    EXPECT_EQ(count_lines(out, "tls-object ctor seq=2"), 1u) << out;
    EXPECT_EQ(count_lines(out, "tls-object ctor seq=3"), 1u) << out;
    EXPECT_EQ(count_lines(out, "main initial-counter=42 initial-sum=36 reporter-seq=1"), 1u) << out;
    EXPECT_EQ(count_lines(out, "local-static ctor value=1234"), 1u) << out;
    EXPECT_EQ(count_lines(out, "main local-static first=1234 second=1234"), 1u) << out;
    EXPECT_EQ(count_lines(out, "worker-1 initial-counter=42 initial-sum=36 modified-counter=52 final-counter=52 "
                               "final-sum=360 reporter-seq=2 local-static=1234"),
              1u)
        << out;
    EXPECT_EQ(count_lines(out, "worker-2 initial-counter=42 initial-sum=36 modified-counter=142 final-counter=142 "
                               "final-sum=3600 reporter-seq=3 local-static=1234"),
              1u)
        << out;
    EXPECT_EQ(count_lines(out, "main final-counter=7 final-sum=135"), 1u) << out;
    EXPECT_EQ(count_lines(out, "tls-object dtor seq=2 owner=worker-1 value=52"), 1u) << out;
    EXPECT_EQ(count_lines(out, "tls-object dtor seq=3 owner=worker-2 value=142"), 1u) << out;
    EXPECT_EQ(count_lines(out, "tls-object dtor seq=1 owner=main value=7"), 1u) << out;
    for (const char* name : {"template-per-thread", "independent-copies", "main-copy-untouched",
                             "distinct-addresses", "one-tls-object-per-thread", "local-static-once"}) {
        EXPECT_EQ(count_lines(out, std::string{"check "} + name + " ok"), 1u) << name << "\n" << out;
    }
    EXPECT_EQ(count_lines(out, "m11-tls-stock-app failures=0"), 1u) << out;
}

TEST(M11TlsStockGuest, TemplateIsMergedIntoRdataByTheReferenceToolchain) {
    const auto bytes = read_binary_file(kTlsDir / kStockExe);
    ASSERT_FALSE(bytes.empty());
    const auto parsed = pz::exec::parse_pe_image(bytes);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->tls.present);
    EXPECT_TRUE(parsed->tls.well_formed_for_static_tls) << parsed->tls.tls_rejection_reason;
    EXPECT_TRUE(parsed->features.has_static_tls);
    EXPECT_TRUE(parsed->features.has_tls_callbacks);  // __dyn_tls_init / __dyn_tls_dtor
    EXPECT_GT(parsed->tls.raw_template_bytes, 0u);

    // No dedicated .tls section exists; the template lies strictly inside .rdata.
    const pz::exec::PeSectionDesc* holder = nullptr;
    for (const auto& s : parsed->sections) {
        EXPECT_NE(std::string{s.name}, ".tls");
        const std::uint64_t start_rva = parsed->tls.start_address_of_raw_data - parsed->preferred_image_base;
        if (start_rva >= s.virtual_address.value &&
            start_rva < static_cast<std::uint64_t>(s.virtual_address.value) + std::max(s.virtual_size, s.raw_data_size)) {
            holder = &s;
        }
    }
    ASSERT_NE(holder, nullptr);
    EXPECT_EQ(std::string{holder->name}, ".rdata");
    EXPECT_FALSE(holder->executable);
    EXPECT_FALSE(holder->writable);
    const std::uint64_t start_rva = parsed->tls.start_address_of_raw_data - parsed->preferred_image_base;
    const std::uint64_t end_rva = parsed->tls.end_address_of_raw_data - parsed->preferred_image_base;
    EXPECT_GT(start_rva, holder->virtual_address.value) << "template must start mid-section";
    EXPECT_LE(end_rva, static_cast<std::uint64_t>(holder->virtual_address.value) + holder->virtual_size);
}

TEST(M11TlsStockGuest, GuestMatchesNativeStdoutAndExitCode) {
    const ProcResult native = run_process((kTlsDir / kStockExe).wstring(), L"", kTlsDir);
    ASSERT_TRUE(native.started);
    EXPECT_EQ(native.exit_code, kExpectedExit) << native.out;
    expect_tls_semantics(native.out);

    const RunnerResult guest = run_guest(kStockExe);
    ASSERT_TRUE(guest.proc.started);
    EXPECT_EQ(guest.proc.exit_code, 0u) << guest.proc.out;
    ASSERT_TRUE(guest.done_line.has_value()) << guest.proc.out;
    EXPECT_EQ(*guest.done_line, "RUNNER_DONE reason=ExitRequested code=37 stranded=0 rejections=0") << guest.proc.out;
    expect_tls_semantics(guest.guest_out);
    EXPECT_EQ(guest.guest_out, native.out);
}

TEST(M11TlsStockGuest, SequentialInProcessGuestsReuseTheDonorSlotFromTheTemplate) {
    // Three guest processes in this host process, one after another: each is leased the donor slot
    // the previous one released, and each must see its thread_local template values again. The
    // guest exits with 37 only if all of its in-guest checks passed (1 otherwise).
    const std::uint32_t slots_before = pz::exec::StaticTlsSlotBank::instance().leased_slot_count();
    for (int i = 0; i < 3; ++i) {
        pz::abi::GuestProcessConfig cfg{};
        cfg.host_package_root = kTlsDir;
        cfg.exe_relative_path = kStockExe;
        auto gp = pz::abi::GuestProcess::create(std::move(cfg));
        ASSERT_TRUE(gp.has_value()) << gp.error().message;
        auto loaded = (*gp)->load();
        ASSERT_TRUE(loaded.has_value()) << "run " << i << ": " << loaded.error().detail << " "
                                        << loaded.error().module << "!" << loaded.error().symbol;
        EXPECT_EQ(pz::exec::StaticTlsSlotBank::instance().leased_slot_count(), slots_before + 1u);
        auto status = (*gp)->run();
        ASSERT_TRUE(status.has_value()) << status.error().message;
        EXPECT_EQ(status->reason, pz::abi::GuestExitReason::ExitRequested) << "run " << i;
        EXPECT_EQ(status->exit_code, kExpectedExit) << "run " << i;
        EXPECT_EQ(status->stranded_threads, 0u) << "run " << i;
        (*gp)->teardown();
        EXPECT_EQ(pz::exec::StaticTlsSlotBank::instance().leased_slot_count(), slots_before) << "run " << i;
    }
}

}  // namespace
