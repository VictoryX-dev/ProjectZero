// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

#include "child_process_harness.hpp"
#include "pz/core/error.hpp"
#include "pz/exec/pe_parser.hpp"

namespace {

using pz::core::ErrorCategory;
using pz::exec::ParsedPeImage;
using pz::exec::parse_pe_image;
using pz::exec::test::payload_path;
using pz::exec::test::read_binary_file;

TEST(PeParserTest, ParsesAllSyntheticPayloadsCleanly) {
    for (const char* name : {
             "payload_a_minimal.dll",
             "payload_b_args_simd.dll",
             "payload_c_globals_bss.dll",
             "payload_d_reloc.dll",
             "payload_e_nested.dll",
             "payload_f_imports.dll",
             "payload_g_multithread_tls.dll",
             "payload_h_unwind_seh.dll",
             "payload_bad_abi.dll",
         }) {
        const auto bytes = read_binary_file(payload_path(name));
        ASSERT_FALSE(bytes.empty()) << "Missing payload: " << name;

        const auto parsed = parse_pe_image(bytes);
        ASSERT_TRUE(parsed.has_value()) << name << ": " << parsed.error().message;
        EXPECT_TRUE(parsed->features.supported_for_execution) << name;
        EXPECT_FALSE(parsed->features.has_wx_section) << name;
        EXPECT_FALSE(parsed->sections.empty()) << name;
        EXPECT_FALSE(parsed->exports.empty()) << name;
    }

    // Verify payload_d_reloc has preferred base 0x180000000 and DIR64 relocations
    const auto d_bytes = read_binary_file(payload_path("payload_d_reloc.dll"));
    const auto d_parsed = parse_pe_image(d_bytes);
    ASSERT_TRUE(d_parsed.has_value());
    EXPECT_EQ(d_parsed->preferred_image_base, 0x180000000ULL);
    EXPECT_TRUE(d_parsed->features.has_relocations);
    EXPECT_GE(d_parsed->relocations.size(), 3U);

    // Verify payload_f_imports has imports from pz_guest_imports.dll
    const auto f_bytes = read_binary_file(payload_path("payload_f_imports.dll"));
    const auto f_parsed = parse_pe_image(f_bytes);
    ASSERT_TRUE(f_parsed.has_value());
    EXPECT_TRUE(f_parsed->features.has_imports);
    EXPECT_FALSE(f_parsed->imports.empty());
}

TEST(PeParserTest, RejectsTruncatedAndMalformedHeaders) {
    std::vector<std::byte> empty;
    EXPECT_FALSE(parse_pe_image(empty).has_value());

    const auto valid = read_binary_file(payload_path("payload_a_minimal.dll"));
    ASSERT_GT(valid.size(), 512U);

    // Truncated at DOS header, NT header, and mid-file
    for (std::size_t len : {std::size_t{4}, std::size_t{64}, std::size_t{256}}) {
        const auto res = parse_pe_image(std::span<const std::byte>(valid.data(), len));
        EXPECT_FALSE(res.has_value());
    }

    // Corrupt PE signature
    std::vector<std::byte> bad_sig = valid;
    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, bad_sig.data(), sizeof(dos));
    bad_sig[static_cast<std::size_t>(dos.e_lfanew)] = std::byte{0x00};
    EXPECT_FALSE(parse_pe_image(bad_sig).has_value());
}

TEST(PeParserTest, UnsupportedFeatureMatrixDetection) {
    const auto valid = read_binary_file(payload_path("payload_a_minimal.dll"));
    ASSERT_GT(valid.size(), 1024U);

    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, valid.data(), sizeof(dos));
    const std::size_t nt_off = static_cast<std::size_t>(dos.e_lfanew);

    // 1. W+X section
    {
        std::vector<std::byte> wx = valid;
        IMAGE_NT_HEADERS64 nt{};
        std::memcpy(&nt, wx.data() + nt_off, sizeof(nt));
        const std::size_t sec_off = nt_off + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) +
                                    nt.FileHeader.SizeOfOptionalHeader;
        IMAGE_SECTION_HEADER sec{};
        std::memcpy(&sec, wx.data() + sec_off, sizeof(sec));
        sec.Characteristics |= IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE;
        std::memcpy(wx.data() + sec_off, &sec, sizeof(sec));

        auto parsed = parse_pe_image(wx);
        if (parsed.has_value()) {
            EXPECT_TRUE(parsed->features.has_wx_section);
            EXPECT_FALSE(parsed->features.supported_for_execution);
        }
    }

    // 2. CLR runtime directory present
    {
        std::vector<std::byte> clr = valid;
        IMAGE_NT_HEADERS64 nt{};
        std::memcpy(&nt, clr.data() + nt_off, sizeof(nt));
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].VirtualAddress = 0x1000;
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].Size = 0x48;
        std::memcpy(clr.data() + nt_off, &nt, sizeof(nt));

        auto parsed = parse_pe_image(clr);
        if (parsed.has_value()) {
            EXPECT_TRUE(parsed->features.has_clr_runtime);
            EXPECT_FALSE(parsed->features.supported_for_execution);
        }
    }

    // 3. Delay-import directory present
    {
        std::vector<std::byte> delay = valid;
        IMAGE_NT_HEADERS64 nt{};
        std::memcpy(&nt, delay.data() + nt_off, sizeof(nt));
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress = 0x1000;
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].Size = 0x20;
        std::memcpy(delay.data() + nt_off, &nt, sizeof(nt));

        auto parsed = parse_pe_image(delay);
        if (parsed.has_value()) {
            EXPECT_TRUE(parsed->features.has_delay_imports);
            EXPECT_FALSE(parsed->features.supported_for_execution);
        }
    }

    // 4. Static TLS directory present
    {
        std::vector<std::byte> tls = valid;
        IMAGE_NT_HEADERS64 nt{};
        std::memcpy(&nt, tls.data() + nt_off, sizeof(nt));
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress = 0x1000;
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].Size = sizeof(IMAGE_TLS_DIRECTORY64);
        std::memcpy(tls.data() + nt_off, &nt, sizeof(nt));

        auto parsed = parse_pe_image(tls);
        if (parsed.has_value()) {
            EXPECT_TRUE(parsed->features.has_static_tls);
            EXPECT_FALSE(parsed->features.supported_for_execution);
        }
    }
}

TEST(PeParserTest, TenThousandSeedDeterministicMutationFuzzerNeverCrashes) {
    const auto seed_a = read_binary_file(payload_path("payload_f_imports.dll"));
    const auto seed_d = read_binary_file(payload_path("payload_d_reloc.dll"));
    ASSERT_FALSE(seed_a.empty());
    ASSERT_FALSE(seed_d.empty());

    std::mt19937_64 rng{0xFEED'BEEF'2026'0003ULL};
    std::vector<std::byte> buf;

    for (int iter = 0; iter < 10000; ++iter) {
        const auto& base = (iter % 2 == 0) ? seed_a : seed_d;
        buf = base;

        const std::size_t mutations = 1 + (rng() % 8);
        for (std::size_t m = 0; m < mutations; ++m) {
            const std::uint64_t kind = rng() % 3;
            if (kind == 0 && !buf.empty()) {
                const std::size_t pos = rng() % buf.size();
                buf[pos] = static_cast<std::byte>(rng() & 0xFF);
            } else if (kind == 1 && buf.size() > 16) {
                const std::size_t new_len = 1 + (rng() % buf.size());
                buf.resize(new_len);
            } else if (buf.size() >= 8) {
                const std::size_t pos = rng() % (buf.size() - 4);
                const std::uint32_t extreme = (rng() % 2 == 0) ? 0xFFFFFFFFu : 0x7FFFFFFFu;
                std::memcpy(buf.data() + pos, &extreme, sizeof(extreme));
            }
        }

        // Purely parse/validate; NEVER execute fuzzed bytes.
        (void)parse_pe_image(buf);
    }
}

}  // namespace
