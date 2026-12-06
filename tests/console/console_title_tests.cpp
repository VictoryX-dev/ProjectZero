// SPDX-License-Identifier: GPL-3.0-or-later
// The reader of a console title's own manifest (MicrosoftGame.config; pz/abi/console_title.hpp).

#include <gtest/gtest.h>

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include "pz/abi/console_title.hpp"

namespace {

using pz::abi::ConsoleTitleManifest;
using pz::abi::load_console_title_manifest;
using pz::abi::parse_console_title_manifest;

TEST(ConsoleTitle, ReadsTheThreeFields) {
    const ConsoleTitleManifest m = parse_console_title_manifest(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
        "<Game configVersion=\"1\">\r\n"
        "  <!-- a comment with <TitleId>11111111</TitleId> inside -->\r\n"
        "  <Identity Name=\"Probe\" Publisher=\"CN=a>b\" Version=\"1.0.0.0\"/>\r\n"
        "  <TitleId> 5A0000C3 </TitleId>\r\n"
        "  <StoreId>9PROBE&amp;CO</StoreId>\r\n"
        "  <PersistentLocalStorage>\r\n"
        "    <SizeMB>256</SizeMB>\r\n"
        "  </PersistentLocalStorage>\r\n"
        "</Game>\r\n");
    EXPECT_EQ(m.title_id, 0x5A0000C3u);
    EXPECT_EQ(m.store_id, "9PROBE&CO");
    EXPECT_EQ(m.persistent_storage_bytes, 256ull << 20);
}

TEST(ConsoleTitle, CommentsInsideAValueAreSkippedAndTheFirstElementCounts) {
    EXPECT_EQ(parse_console_title_manifest("<Game><TitleId><!-- generated -->00c0ffee</TitleId></Game>").title_id,
              0x00C0FFEEu);
    EXPECT_EQ(parse_console_title_manifest("<Game><TitleId>1</TitleId><TitleId>2</TitleId></Game>").title_id, 1u);
    // Only the element directly under Game is the title's id.
    EXPECT_EQ(parse_console_title_manifest("<Game><Other><TitleId>5</TitleId></Other></Game>").title_id, 0u);
    EXPECT_EQ(parse_console_title_manifest("<Package><TitleId>5</TitleId></Package>").title_id, 0u);
    // A self-closed sibling does not swallow what follows it.
    EXPECT_EQ(parse_console_title_manifest("<Game><Empty/><TitleId>7</TitleId></Game>").title_id, 7u);
    EXPECT_EQ(parse_console_title_manifest("<Game><![CDATA[<TitleId>9</TitleId>]]><TitleId>8</TitleId></Game>").title_id,
              8u);
}

TEST(ConsoleTitle, WhatIsAbsentOrNotANumberIsZero) {
    const ConsoleTitleManifest none = parse_console_title_manifest("");
    EXPECT_EQ(none.title_id, 0u);
    EXPECT_TRUE(none.store_id.empty());
    EXPECT_EQ(none.persistent_storage_bytes, 0u);
    for (const char* id : {"", "0x5A0000C3", "5A0000C3h", "G", "-1", "+1", "123456789", "5A 00"}) {
        EXPECT_EQ(parse_console_title_manifest(std::string("<Game><TitleId>") + id + "</TitleId></Game>").title_id, 0u)
            << "\"" << id << "\"";
    }
    EXPECT_EQ(parse_console_title_manifest("<Game><TitleId/></Game>").title_id, 0u);
    EXPECT_EQ(parse_console_title_manifest("<Game><TitleId>FFFFFFFF</TitleId></Game>").title_id, 0xFFFFFFFFu);
    for (const char* mb : {"", "12.5", "-3", "1e3", "17592186044416", "99999999999999999999999"}) {
        EXPECT_EQ(parse_console_title_manifest(std::string("<Game><PersistentLocalStorage><SizeMB>") + mb +
                                               "</SizeMB></PersistentLocalStorage></Game>")
                      .persistent_storage_bytes,
                  0u)
            << "\"" << mb << "\"";
    }
    // Damage: what was readable before it is kept.
    const ConsoleTitleManifest cut = parse_console_title_manifest("<Game><TitleId>ABC</TitleId><StoreId attr=\"unclosed");
    EXPECT_EQ(cut.title_id, 0xABCu);
    EXPECT_TRUE(cut.store_id.empty());
}

class TempFile {
public:
    explicit TempFile(const char* name) {
        dir_ = std::filesystem::temp_directory_path() / ("pz_console_title_" + std::to_string(GetCurrentProcessId()));
        std::filesystem::create_directories(dir_);
        path_ = dir_ / name;
    }
    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    void write(const std::string& bytes) const {
        std::ofstream out{path_, std::ios::binary | std::ios::trunc};
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

private:
    std::filesystem::path dir_;
    std::filesystem::path path_;
};

TEST(ConsoleTitle, LoadsUtf8AndUtf16Files) {
    const TempFile file{"MicrosoftGame.config"};
    EXPECT_FALSE(load_console_title_manifest(file.path()).has_value()) << "no such file";

    const std::string xml = "<Game><TitleId>5A0000C3</TitleId><StoreId>9PROBE</StoreId></Game>";
    file.write("\xEF\xBB\xBF" + xml);  // UTF-8 with a byte-order mark
    auto utf8 = load_console_title_manifest(file.path());
    ASSERT_TRUE(utf8.has_value());
    EXPECT_EQ(utf8->title_id, 0x5A0000C3u);
    EXPECT_EQ(utf8->store_id, "9PROBE");

    std::string wide = "\xFF\xFE";
    for (const char c : xml) {
        wide.push_back(c);
        wide.push_back('\0');
    }
    file.write(wide);
    auto utf16 = load_console_title_manifest(file.path());
    ASSERT_TRUE(utf16.has_value());
    EXPECT_EQ(utf16->title_id, 0x5A0000C3u);
    EXPECT_EQ(utf16->store_id, "9PROBE");

    file.write(std::string((1u << 20) + 1u, ' '));
    EXPECT_FALSE(load_console_title_manifest(file.path()).has_value()) << "larger than 1 MiB";
    EXPECT_FALSE(load_console_title_manifest(file.path().parent_path()).has_value()) << "a directory";
}

}  // namespace
