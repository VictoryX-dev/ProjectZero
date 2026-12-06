// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/app/app_compat_gate.hpp"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <new>

#include "pz/core/checked_math.hpp"

namespace pz::app {
namespace {

using core::ErrorCategory;

[[nodiscard]] std::unexpected<core::Error> fail(ErrorCategory cat, std::string_view msg, std::uint32_t os = 0) {
    return std::unexpected(core::Error::make(cat, msg, os));
}

[[nodiscard]] std::string hex_u64(std::uint64_t v) {
    return std::format("0x{:016X}", v);
}

[[nodiscard]] std::string num(std::uint64_t v) {
    return std::to_string(v);
}

[[nodiscard]] bool equals_nocase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

// Returns the length of the valid UTF-8 sequence starting at s[i], or 0 if it is invalid.
[[nodiscard]] std::size_t utf8_sequence_length(std::string_view s, std::size_t i) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    auto cont = [&](std::size_t k) -> int {
        if (i + k >= s.size()) {
            return -1;
        }
        const auto b = static_cast<unsigned char>(s[i + k]);
        return (b & 0xC0u) == 0x80u ? static_cast<int>(b & 0x3Fu) : -1;
    };
    if (b0 < 0x80u) {
        return 1;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        return cont(1) >= 0 ? 2u : 0u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        const int c1 = cont(1);
        const int c2 = cont(2);
        if (c1 < 0 || c2 < 0) {
            return 0;
        }
        const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x0Fu) << 12) |
                                 (static_cast<std::uint32_t>(c1) << 6) | static_cast<std::uint32_t>(c2);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            return 0;
        }
        return 3;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        const int c1 = cont(1);
        const int c2 = cont(2);
        const int c3 = cont(3);
        if (c1 < 0 || c2 < 0 || c3 < 0) {
            return 0;
        }
        const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x07u) << 18) |
                                 (static_cast<std::uint32_t>(c1) << 12) |
                                 (static_cast<std::uint32_t>(c2) << 6) | static_cast<std::uint32_t>(c3);
        if (cp < 0x10000u || cp > 0x10FFFFu) {
            return 0;
        }
        return 4;
    }
    return 0;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// ----------------------------------------------------------------------------------------
// JSON parser
// ----------------------------------------------------------------------------------------

class JsonParser {
public:
    explicit JsonParser(std::string_view text) : s_(text) {}

    std::expected<json::Value, std::string> run() {
        if (s_.size() > json::kMaxDocumentBytes) {
            return err("document exceeds the maximum size");
        }
        if (s_.size() >= 3 && static_cast<unsigned char>(s_[0]) == 0xEFu &&
            static_cast<unsigned char>(s_[1]) == 0xBBu && static_cast<unsigned char>(s_[2]) == 0xBFu) {
            pos_ = 3;
        }
        skip_ws();
        json::Value v;
        if (auto r = parse_value(v, 0); !r) {
            return std::unexpected(std::move(r.error()));
        }
        skip_ws();
        if (pos_ != s_.size()) {
            return err("unexpected trailing content");
        }
        return v;
    }

private:
    std::unexpected<std::string> err(std::string_view msg) const {
        return std::unexpected(std::format("JSON error at byte {}: {}", pos_, msg));
    }

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) {
            ++pos_;
        }
    }

    bool consume(char c) {
        if (pos_ < s_.size() && s_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    std::expected<void, std::string> parse_value(json::Value& out, std::size_t depth) {
        if (depth > json::kMaxDepth) {
            return err("nesting too deep");
        }
        if (pos_ >= s_.size()) {
            return err("unexpected end of input");
        }
        const char c = s_[pos_];
        if (c == '{') {
            return parse_object(out, depth);
        }
        if (c == '[') {
            return parse_array(out, depth);
        }
        if (c == '"') {
            out.kind = json::Kind::String;
            return parse_string(out.text);
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return parse_number(out);
        }
        return parse_literal(out);
    }

    std::expected<void, std::string> parse_literal(json::Value& out) {
        auto match = [&](std::string_view word) {
            if (s_.substr(pos_, word.size()) == word) {
                pos_ += word.size();
                return true;
            }
            return false;
        };
        if (match("true")) {
            out.kind = json::Kind::Bool;
            out.boolean = true;
        } else if (match("false")) {
            out.kind = json::Kind::Bool;
            out.boolean = false;
        } else if (match("null")) {
            out.kind = json::Kind::Null;
        } else {
            return err("unexpected character");
        }
        return {};
    }

    std::expected<void, std::string> parse_number(json::Value& out) {
        const std::size_t start = pos_;
        consume('-');
        if (pos_ >= s_.size()) {
            return err("incomplete number");
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            return err("invalid number");
        }
        if (consume('.')) {
            const std::size_t digits = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
            if (pos_ == digits) {
                return err("digits required after decimal point");
            }
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
                ++pos_;
            }
            const std::size_t digits = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
            if (pos_ == digits) {
                return err("digits required in exponent");
            }
        }
        out.kind = json::Kind::Number;
        out.text.assign(s_.substr(start, pos_ - start));
        return {};
    }

    std::expected<std::uint32_t, std::string> parse_hex4() {
        if (pos_ + 4 > s_.size()) {
            return err("incomplete \\u escape");
        }
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') {
                v |= static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v |= static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v |= static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return err("invalid hex digit in \\u escape");
            }
        }
        return v;
    }

    std::expected<void, std::string> parse_string(std::string& out) {
        if (!consume('"')) {
            return err("expected string");
        }
        out.clear();
        for (;;) {
            if (pos_ >= s_.size()) {
                return err("unterminated string");
            }
            const auto uc = static_cast<unsigned char>(s_[pos_]);
            if (uc == '"') {
                ++pos_;
                return {};
            }
            if (uc < 0x20u) {
                return err("control character in string");
            }
            if (uc == '\\') {
                ++pos_;
                if (pos_ >= s_.size()) {
                    return err("unterminated escape");
                }
                const char e = s_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        auto hi = parse_hex4();
                        if (!hi) {
                            return std::unexpected(std::move(hi.error()));
                        }
                        std::uint32_t cp = *hi;
                        if (cp >= 0xD800u && cp <= 0xDBFFu) {
                            if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                                return err("unpaired high surrogate");
                            }
                            pos_ += 2;
                            auto lo = parse_hex4();
                            if (!lo) {
                                return std::unexpected(std::move(lo.error()));
                            }
                            if (*lo < 0xDC00u || *lo > 0xDFFFu) {
                                return err("invalid low surrogate");
                            }
                            cp = 0x10000u + ((cp - 0xD800u) << 10) + (*lo - 0xDC00u);
                        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                            return err("unpaired low surrogate");
                        }
                        if (cp == 0u) {
                            return err("\\u0000 is not accepted");
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        return err("invalid escape sequence");
                }
                continue;
            }
            const std::size_t n = utf8_sequence_length(s_, pos_);
            if (n == 0) {
                return err("invalid UTF-8");
            }
            out.append(s_.substr(pos_, n));
            pos_ += n;
        }
    }

    std::expected<void, std::string> parse_array(json::Value& out, std::size_t depth) {
        ++pos_;  // '['
        out.kind = json::Kind::Array;
        skip_ws();
        if (consume(']')) {
            return {};
        }
        for (;;) {
            skip_ws();
            json::Value item;
            if (auto r = parse_value(item, depth + 1); !r) {
                return r;
            }
            out.items.push_back(std::move(item));
            skip_ws();
            if (consume(',')) {
                continue;
            }
            if (consume(']')) {
                return {};
            }
            return err("expected ',' or ']'");
        }
    }

    std::expected<void, std::string> parse_object(json::Value& out, std::size_t depth) {
        ++pos_;  // '{'
        out.kind = json::Kind::Object;
        skip_ws();
        if (consume('}')) {
            return {};
        }
        for (;;) {
            skip_ws();
            std::string key;
            if (pos_ >= s_.size() || s_[pos_] != '"') {
                return err("expected object key");
            }
            if (auto r = parse_string(key); !r) {
                return r;
            }
            if (std::find(out.keys.begin(), out.keys.end(), key) != out.keys.end()) {
                return err("duplicate object key");
            }
            skip_ws();
            if (!consume(':')) {
                return err("expected ':'");
            }
            skip_ws();
            json::Value item;
            if (auto r = parse_value(item, depth + 1); !r) {
                return r;
            }
            out.keys.push_back(std::move(key));
            out.items.push_back(std::move(item));
            skip_ws();
            if (consume(',')) {
                continue;
            }
            if (consume('}')) {
                return {};
            }
            return err("expected ',' or '}'");
        }
    }

    std::string_view s_;
    std::size_t pos_{0};
};

// ----------------------------------------------------------------------------------------
// CRC-32 / Adler-32 tables
// ----------------------------------------------------------------------------------------

constexpr std::array<std::uint32_t, 256> make_crc_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t n = 0; n < 256; ++n) {
        std::uint32_t c = n;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) != 0u ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        table[n] = c;
    }
    return table;
}
constexpr auto kCrcTable = make_crc_table();

// ----------------------------------------------------------------------------------------
// PNG helpers
// ----------------------------------------------------------------------------------------

constexpr std::array<std::uint8_t, 8> kPngSignature{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

void put_be32(std::vector<std::byte>& out, std::uint32_t v) {
    out.push_back(static_cast<std::byte>(v >> 24));
    out.push_back(static_cast<std::byte>(v >> 16));
    out.push_back(static_cast<std::byte>(v >> 8));
    out.push_back(static_cast<std::byte>(v));
}

void put_chunk(std::vector<std::byte>& out, const char (&type)[5], std::span<const std::byte> data) {
    put_be32(out, static_cast<std::uint32_t>(data.size()));
    std::uint32_t crc = 0;
    std::array<std::byte, 4> t{};
    for (std::size_t i = 0; i < 4; ++i) {
        t[i] = static_cast<std::byte>(type[i]);
        out.push_back(t[i]);
    }
    crc = crc32_ieee_update(crc, t);
    out.insert(out.end(), data.begin(), data.end());
    crc = crc32_ieee_update(crc, data);
    put_be32(out, crc);
}

[[nodiscard]] std::uint32_t get_be32(std::span<const std::byte> d, std::size_t off) noexcept {
    return (static_cast<std::uint32_t>(d[off]) << 24) | (static_cast<std::uint32_t>(d[off + 1]) << 16) |
           (static_cast<std::uint32_t>(d[off + 2]) << 8) | static_cast<std::uint32_t>(d[off + 3]);
}

// ----------------------------------------------------------------------------------------
// G1 helpers
// ----------------------------------------------------------------------------------------

constexpr std::uint64_t kMaxImageFileBytes = 1ull << 30;
constexpr std::uint64_t kMaxManifestBytes = 64ull * 1024ull;

[[nodiscard]] std::optional<std::string_view> identify_container(std::span<const std::byte> d) noexcept {
    auto starts = [&](std::size_t off, std::string_view magic) {
        if (d.size() < off + magic.size()) {
            return false;
        }
        return std::memcmp(d.data() + off, magic.data(), magic.size()) == 0;
    };
    if (starts(0, std::string_view("PK\x03\x04", 4)) || starts(0, std::string_view("PK\x05\x06", 4))) {
        return "ZIP-based package container (zip/msix/appx)";
    }
    if (starts(0, "msft-xvd") || starts(0x200, "msft-xvd")) {
        return "XVD/XVC package container";
    }
    if (starts(0, "MSCF")) {
        return "cabinet (CAB) archive";
    }
    if (starts(0, "Rar!")) {
        return "RAR archive";
    }
    if (starts(0, std::string_view("7z\xBC\xAF\x27\x1C", 6))) {
        return "7-Zip archive";
    }
    if (starts(0, std::string_view("\x1F\x8B", 2))) {
        return "gzip archive";
    }
    return std::nullopt;
}

[[nodiscard]] bool is_hex64(std::string_view s) noexcept {
    if (s.size() != 64) {
        return false;
    }
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

[[nodiscard]] std::string lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

// ----------------------------------------------------------------------------------------
// G2 helpers
// ----------------------------------------------------------------------------------------

struct ModuleTally {
    std::string name{};
    std::uint64_t total{0};
    std::uint64_t resolved{0};
    std::uint64_t unresolved{0};
    std::uint64_t rejected{0};
};

}  // namespace

// ========================================================================================
// json
// ========================================================================================

namespace json {

const Value* Value::find(std::string_view key) const noexcept {
    if (kind != Kind::Object) {
        return nullptr;
    }
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (keys[i] == key) {
            return &items[i];
        }
    }
    return nullptr;
}

std::expected<Value, std::string> parse(std::string_view document) {
    try {
        return JsonParser(document).run();
    } catch (const std::bad_alloc&) {
        return std::unexpected(std::string("JSON error: out of memory"));
    }
}

std::string quote(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (std::size_t i = 0; i < s.size();) {
        const auto uc = static_cast<unsigned char>(s[i]);
        if (uc < 0x80u) {
            switch (uc) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (uc < 0x20u) {
                        out += std::format("\\u{:04x}", static_cast<unsigned>(uc));
                    } else {
                        out.push_back(static_cast<char>(uc));
                    }
                    break;
            }
            ++i;
            continue;
        }
        const std::size_t n = utf8_sequence_length(s, i);
        if (n == 0) {
            out += "\xEF\xBF\xBD";
            ++i;
        } else {
            out.append(s.substr(i, n));
            i += n;
        }
    }
    out.push_back('"');
    return out;
}

}  // namespace json

// ========================================================================================
// Primitives
// ========================================================================================

core::Result<std::string> sha256_hex(std::span<const std::byte> data) noexcept {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<UCHAR> object;
    auto cleanup = [&]() {
        if (hash != nullptr) {
            BCryptDestroyHash(hash);
        }
        if (alg != nullptr) {
            BCryptCloseAlgorithmProvider(alg, 0);
        }
    };
    try {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
            return fail(ErrorCategory::PlatformWin32, "BCryptOpenAlgorithmProvider(SHA256) failed");
        }
        DWORD object_size = 0;
        DWORD got = 0;
        if (!BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_size),
                                              sizeof(object_size), &got, 0))) {
            cleanup();
            return fail(ErrorCategory::PlatformWin32, "BCryptGetProperty(object length) failed");
        }
        object.resize(object_size);
        if (!BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, object.data(), object_size, nullptr, 0, 0))) {
            hash = nullptr;
            cleanup();
            return fail(ErrorCategory::PlatformWin32, "BCryptCreateHash failed");
        }
        constexpr std::size_t kChunk = 1u << 26;
        std::size_t offset = 0;
        while (offset < data.size()) {
            const std::size_t n = std::min(kChunk, data.size() - offset);
            if (!BCRYPT_SUCCESS(BCryptHashData(
                    hash, reinterpret_cast<PUCHAR>(const_cast<std::byte*>(data.data() + offset)),
                    static_cast<ULONG>(n), 0))) {
                cleanup();
                return fail(ErrorCategory::PlatformWin32, "BCryptHashData failed");
            }
            offset += n;
        }
        std::array<UCHAR, 32> digest{};
        if (!BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0))) {
            cleanup();
            return fail(ErrorCategory::PlatformWin32, "BCryptFinishHash failed");
        }
        cleanup();
        std::string hex;
        hex.reserve(64);
        for (const UCHAR b : digest) {
            hex += std::format("{:02x}", static_cast<unsigned>(b));
        }
        return hex;
    } catch (const std::bad_alloc&) {
        cleanup();
        return fail(ErrorCategory::OutOfMemory, "out of memory computing SHA-256");
    }
}

core::Result<std::vector<std::byte>> read_file_bounded(const std::filesystem::path& path,
                                                       std::uint64_t max_bytes) noexcept {
    try {
        std::error_code ec;
        const auto status = std::filesystem::status(path, ec);
        if (ec || !std::filesystem::is_regular_file(status)) {
            return fail(ErrorCategory::PlatformWin32, "file does not exist or is not a regular file");
        }
        const std::uint64_t size = std::filesystem::file_size(path, ec);
        if (ec) {
            return fail(ErrorCategory::PlatformWin32, "cannot determine file size");
        }
        if (size > max_bytes) {
            return fail(ErrorCategory::OutOfBounds, "file exceeds the maximum accepted size");
        }
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) {
            return fail(ErrorCategory::PlatformWin32, "cannot open file for reading");
        }
        std::vector<std::byte> bytes(static_cast<std::size_t>(size));
        if (size != 0) {
            in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
            if (static_cast<std::uint64_t>(in.gcount()) != size) {
                return fail(ErrorCategory::PlatformWin32, "short read");
            }
        }
        // The size came from an earlier stat: a file that grew in between would be hashed only up
        // to that size. Require end-of-file exactly there (coordinator addendum D).
        if (in.peek() != std::char_traits<char>::eof()) {
            return fail(ErrorCategory::InvalidState, "file changed while it was being read");
        }
        return bytes;
    } catch (const std::bad_alloc&) {
        return fail(ErrorCategory::OutOfMemory, "out of memory reading file");
    } catch (const std::exception&) {
        return fail(ErrorCategory::PlatformWin32, "file system error");
    }
}

std::uint32_t crc32_ieee_update(std::uint32_t crc, std::span<const std::byte> data) noexcept {
    std::uint32_t c = ~crc;
    for (const std::byte b : data) {
        c = kCrcTable[(c ^ static_cast<std::uint32_t>(b)) & 0xFFu] ^ (c >> 8);
    }
    return ~c;
}

std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept {
    return crc32_ieee_update(0, data);
}

std::uint32_t adler32(std::span<const std::byte> data) noexcept {
    constexpr std::uint32_t kMod = 65521u;
    constexpr std::size_t kNmax = 5552;
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    std::size_t i = 0;
    while (i < data.size()) {
        const std::size_t end = std::min(data.size(), i + kNmax);
        for (; i < end; ++i) {
            a += static_cast<std::uint32_t>(data[i]);
            b += a;
        }
        a %= kMod;
        b %= kMod;
    }
    return (b << 16) | a;
}

std::uint64_t fnv1a64(std::span<const std::uint8_t> data) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::uint8_t b : data) {
        h ^= static_cast<std::uint64_t>(b);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string utc_now_iso8601() {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return std::format("{:%Y-%m-%dT%H:%M:%SZ}", now);
}

std::string path_to_utf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

// ========================================================================================
// Images
// ========================================================================================

bool RgbaImage::valid() const noexcept {
    if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension) {
        return false;
    }
    const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
    if (pixels > (1ull << 26)) {
        return false;
    }
    return rgba.size() == pixels * 4u;
}

core::Result<ImageStats> analyze_rgba8(const RgbaImage& image) noexcept {
    if (!image.valid()) {
        return fail(ErrorCategory::InvalidArgument, "invalid RGBA8 image (dimensions or buffer size)");
    }
    try {
        const std::size_t pixels = static_cast<std::size_t>(image.width) * image.height;
        std::vector<std::uint32_t> packed(pixels);
        for (std::size_t i = 0; i < pixels; ++i) {
            const std::uint8_t* p = image.rgba.data() + i * 4u;
            packed[i] = (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
                        (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
        }
        std::sort(packed.begin(), packed.end());
        ImageStats stats{};
        stats.pixel_count = pixels;
        std::uint64_t best_count = 0;
        std::uint32_t best_color = 0;
        std::uint64_t distinct = 0;
        for (std::size_t i = 0; i < pixels;) {
            std::size_t j = i + 1;
            while (j < pixels && packed[j] == packed[i]) {
                ++j;
            }
            ++distinct;
            const std::uint64_t run = j - i;
            if (run > best_count) {  // ascending order: ties keep the lowest packed colour
                best_count = run;
                best_color = packed[i];
            }
            i = j;
        }
        stats.distinct_colors = distinct;
        stats.modal_color_rgba = best_color;
        stats.modal_pixel_count = best_count;
        stats.differing_from_modal = stats.pixel_count - best_count;
        stats.fnv1a64 = fnv1a64(image.rgba);
        stats.non_uniform = distinct >= 2 && stats.differing_from_modal * 100u >= stats.pixel_count;
        return stats;
    } catch (const std::bad_alloc&) {
        return fail(ErrorCategory::OutOfMemory, "out of memory analyzing image");
    }
}

core::Result<ImageDiff> diff_rgba8(const RgbaImage& actual, const RgbaImage& reference,
                                   std::uint8_t per_channel_tolerance) noexcept {
    if (!actual.valid() || !reference.valid()) {
        return fail(ErrorCategory::InvalidArgument, "invalid RGBA8 image in differential");
    }
    if (actual.width != reference.width || actual.height != reference.height) {
        return fail(ErrorCategory::InvalidArgument, "differential images have different dimensions");
    }
    ImageDiff diff{};
    diff.pixel_count = static_cast<std::uint64_t>(actual.width) * actual.height;
    for (std::uint64_t i = 0; i < diff.pixel_count; ++i) {
        bool mismatch = false;
        for (std::size_t c = 0; c < 4; ++c) {
            const int a = actual.rgba[i * 4u + c];
            const int b = reference.rgba[i * 4u + c];
            const auto d = static_cast<std::uint8_t>(a > b ? a - b : b - a);
            diff.max_channel_difference = std::max(diff.max_channel_difference, d);
            if (d > per_channel_tolerance) {
                mismatch = true;
            }
        }
        if (mismatch) {
            ++diff.mismatching_pixels;
        }
    }
    diff.within_tolerance = diff.mismatching_pixels == 0;
    return diff;
}

core::Result<std::vector<std::byte>> encode_png_rgba8(const RgbaImage& image) noexcept {
    if (!image.valid()) {
        return fail(ErrorCategory::InvalidArgument, "invalid RGBA8 image for PNG encoding");
    }
    try {
        const std::size_t row_bytes = static_cast<std::size_t>(image.width) * 4u;
        const std::size_t raw_size = (row_bytes + 1u) * image.height;
        std::vector<std::byte> raw(raw_size);
        for (std::uint32_t y = 0; y < image.height; ++y) {
            std::byte* dst = raw.data() + static_cast<std::size_t>(y) * (row_bytes + 1u);
            dst[0] = std::byte{0};  // filter type 0 (None)
            std::memcpy(dst + 1, image.rgba.data() + static_cast<std::size_t>(y) * row_bytes, row_bytes);
        }
        constexpr std::size_t kMaxStored = 65535;
        const std::size_t blocks = (raw_size + kMaxStored - 1) / kMaxStored;
        std::vector<std::byte> z;
        z.reserve(raw_size + blocks * 5 + 6);
        z.push_back(std::byte{0x78});
        z.push_back(std::byte{0x01});
        for (std::size_t off = 0; off < raw_size;) {
            const std::size_t n = std::min(kMaxStored, raw_size - off);
            const bool final_block = off + n == raw_size;
            z.push_back(std::byte{static_cast<unsigned char>(final_block ? 1 : 0)});
            const auto len = static_cast<std::uint16_t>(n);
            const auto nlen = static_cast<std::uint16_t>(~len);
            z.push_back(static_cast<std::byte>(len & 0xFFu));
            z.push_back(static_cast<std::byte>(len >> 8));
            z.push_back(static_cast<std::byte>(nlen & 0xFFu));
            z.push_back(static_cast<std::byte>(nlen >> 8));
            z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(off),
                     raw.begin() + static_cast<std::ptrdiff_t>(off + n));
            off += n;
        }
        put_be32(z, adler32(raw));
        if (z.size() > 0x7FFFFFFFu) {
            return fail(ErrorCategory::OutOfBounds, "PNG IDAT too large");
        }

        std::vector<std::byte> png;
        png.reserve(z.size() + 128);
        for (const std::uint8_t b : kPngSignature) {
            png.push_back(static_cast<std::byte>(b));
        }
        std::vector<std::byte> ihdr;
        put_be32(ihdr, image.width);
        put_be32(ihdr, image.height);
        ihdr.push_back(std::byte{8});  // bit depth
        ihdr.push_back(std::byte{6});  // colour type RGBA
        ihdr.push_back(std::byte{0});  // compression
        ihdr.push_back(std::byte{0});  // filter method
        ihdr.push_back(std::byte{0});  // interlace
        put_chunk(png, "IHDR", ihdr);
        put_chunk(png, "IDAT", z);
        put_chunk(png, "IEND", {});
        return png;
    } catch (const std::bad_alloc&) {
        return fail(ErrorCategory::OutOfMemory, "out of memory encoding PNG");
    }
}

core::Status write_png_rgba8(const std::filesystem::path& path, const RgbaImage& image) noexcept {
    auto png = encode_png_rgba8(image);
    if (!png) {
        return std::unexpected(png.error());
    }
    try {
        std::error_code ec;
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return fail(ErrorCategory::PlatformWin32, "cannot open PNG output file");
        }
        out.write(reinterpret_cast<const char*>(png->data()), static_cast<std::streamsize>(png->size()));
        out.flush();
        if (!out) {
            return fail(ErrorCategory::PlatformWin32, "failed writing PNG output file");
        }
        return {};
    } catch (const std::exception&) {
        return fail(ErrorCategory::PlatformWin32, "file system error writing PNG");
    }
}

core::Result<RgbaImage> decode_png_rgba8_stored(std::span<const std::byte> png) noexcept {
    try {
        if (png.size() < kPngSignature.size() + 12) {
            return fail(ErrorCategory::InvalidArgument, "PNG too short");
        }
        for (std::size_t i = 0; i < kPngSignature.size(); ++i) {
            if (static_cast<std::uint8_t>(png[i]) != kPngSignature[i]) {
                return fail(ErrorCategory::InvalidArgument, "bad PNG signature");
            }
        }
        std::size_t pos = kPngSignature.size();
        std::vector<std::byte> idat;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        bool saw_ihdr = false;
        bool saw_iend = false;
        bool idat_started = false;
        bool idat_ended = false;
        while (pos < png.size()) {
            if (saw_iend) {
                return fail(ErrorCategory::InvalidArgument, "data after IEND");
            }
            if (png.size() - pos < 12) {
                return fail(ErrorCategory::OutOfBounds, "truncated PNG chunk header");
            }
            const std::uint32_t len = get_be32(png, pos);
            if (len > png.size() - pos - 12) {
                return fail(ErrorCategory::OutOfBounds, "PNG chunk length exceeds data");
            }
            const std::span<const std::byte> type = png.subspan(pos + 4, 4);
            const std::span<const std::byte> body = png.subspan(pos + 8, len);
            const std::uint32_t stored_crc = get_be32(png, pos + 8 + len);
            if (crc32_ieee(png.subspan(pos + 4, 4 + static_cast<std::size_t>(len))) != stored_crc) {
                return fail(ErrorCategory::InvalidArgument, "PNG chunk CRC-32 mismatch");
            }
            auto is_type = [&](const char* t) { return std::memcmp(type.data(), t, 4) == 0; };
            if (!saw_ihdr) {
                if (!is_type("IHDR") || len != 13) {
                    return fail(ErrorCategory::InvalidArgument, "first PNG chunk is not a 13-byte IHDR");
                }
                width = get_be32(body, 0);
                height = get_be32(body, 4);
                const bool fmt_ok = body[8] == std::byte{8} && body[9] == std::byte{6} &&
                                    body[10] == std::byte{0} && body[11] == std::byte{0} &&
                                    body[12] == std::byte{0};
                if (!fmt_ok) {
                    return fail(ErrorCategory::UnsupportedFeature, "IHDR is not 8-bit RGBA, non-interlaced");
                }
                if (width == 0 || height == 0 || width > RgbaImage::kMaxDimension ||
                    height > RgbaImage::kMaxDimension) {
                    return fail(ErrorCategory::InvalidArgument, "IHDR dimensions out of range");
                }
                saw_ihdr = true;
            } else if (is_type("IDAT")) {
                if (idat_ended) {
                    return fail(ErrorCategory::InvalidArgument, "IDAT chunks are not consecutive");
                }
                idat_started = true;
                idat.insert(idat.end(), body.begin(), body.end());
            } else if (is_type("IEND")) {
                if (len != 0) {
                    return fail(ErrorCategory::InvalidArgument, "IEND must be empty");
                }
                saw_iend = true;
            } else {
                if (idat_started) {
                    idat_ended = true;
                }
                if ((static_cast<std::uint8_t>(type[0]) & 0x20u) == 0u) {
                    return fail(ErrorCategory::UnsupportedFeature, "unknown critical PNG chunk");
                }
            }
            if (idat_started && !is_type("IDAT")) {
                idat_ended = true;
            }
            pos += 12 + static_cast<std::size_t>(len);
        }
        if (!saw_ihdr || !saw_iend || idat.empty()) {
            return fail(ErrorCategory::InvalidArgument, "PNG missing IHDR, IDAT or IEND");
        }

        // zlib container with stored deflate blocks.
        if (idat.size() < 6) {
            return fail(ErrorCategory::InvalidArgument, "zlib stream too short");
        }
        const auto cmf = static_cast<unsigned>(idat[0]);
        const auto flg = static_cast<unsigned>(idat[1]);
        if ((cmf & 0x0Fu) != 8u || ((cmf << 8) | flg) % 31u != 0u || (flg & 0x20u) != 0u) {
            return fail(ErrorCategory::InvalidArgument, "invalid zlib header");
        }
        // Bound the allocation before trusting IHDR (coordinator addendum E): cap the pixel count,
        // and require the stored stream to be large enough to hold the decoded rows (stored deflate
        // never expands, so idat must carry at least every raw byte plus the zlib framing).
        constexpr std::uint64_t kMaxDecodePixels = 64ull * 1024ull * 1024ull;  // 256 MiB of RGBA8
        if (static_cast<std::uint64_t>(width) * height > kMaxDecodePixels) {
            return fail(ErrorCategory::OutOfBounds, "PNG pixel count exceeds the decoder limit");
        }
        const std::size_t row_bytes = static_cast<std::size_t>(width) * 4u;
        const std::size_t expected_raw = (row_bytes + 1u) * height;
        if (idat.size() < expected_raw + 6u) {
            return fail(ErrorCategory::OutOfBounds, "IDAT is too short for the IHDR dimensions");
        }
        std::vector<std::byte> raw;
        raw.reserve(expected_raw);
        std::size_t z = 2;
        bool final_seen = false;
        while (!final_seen) {
            if (idat.size() - z < 5) {
                return fail(ErrorCategory::OutOfBounds, "truncated deflate block header");
            }
            const auto hdr = static_cast<unsigned>(idat[z]);
            if ((hdr & 0x06u) != 0u || (hdr & 0xF8u) != 0u) {
                return fail(ErrorCategory::UnsupportedFeature, "deflate block is not a stored block");
            }
            final_seen = (hdr & 1u) != 0u;
            const unsigned len = static_cast<unsigned>(idat[z + 1]) | (static_cast<unsigned>(idat[z + 2]) << 8);
            const unsigned nlen = static_cast<unsigned>(idat[z + 3]) | (static_cast<unsigned>(idat[z + 4]) << 8);
            if ((len ^ 0xFFFFu) != nlen) {
                return fail(ErrorCategory::InvalidArgument, "stored block LEN/NLEN mismatch");
            }
            z += 5;
            if (idat.size() - z < len) {
                return fail(ErrorCategory::OutOfBounds, "truncated stored block data");
            }
            if (raw.size() + len > expected_raw) {
                return fail(ErrorCategory::InvalidArgument, "decoded data exceeds the IHDR size");
            }
            raw.insert(raw.end(), idat.begin() + static_cast<std::ptrdiff_t>(z),
                       idat.begin() + static_cast<std::ptrdiff_t>(z + len));
            z += len;
        }
        if (idat.size() - z != 4) {
            return fail(ErrorCategory::InvalidArgument, "zlib stream has missing or trailing bytes");
        }
        if (get_be32(idat, z) != adler32(raw)) {
            return fail(ErrorCategory::InvalidArgument, "zlib Adler-32 mismatch");
        }
        if (raw.size() != expected_raw) {
            return fail(ErrorCategory::InvalidArgument, "decoded size does not match IHDR");
        }
        RgbaImage img;
        img.width = width;
        img.height = height;
        img.rgba.resize(row_bytes * height);
        for (std::uint32_t y = 0; y < height; ++y) {
            const std::byte* src = raw.data() + static_cast<std::size_t>(y) * (row_bytes + 1u);
            if (src[0] != std::byte{0}) {
                return fail(ErrorCategory::UnsupportedFeature, "row filter type is not 0");
            }
            std::memcpy(img.rgba.data() + static_cast<std::size_t>(y) * row_bytes, src + 1, row_bytes);
        }
        return img;
    } catch (const std::bad_alloc&) {
        return fail(ErrorCategory::OutOfMemory, "out of memory decoding PNG");
    }
}

// ========================================================================================
// Gate model
// ========================================================================================

std::string_view to_string(GateId id) noexcept {
    static constexpr std::array<std::string_view, kGateCount> names{"G1", "G2", "G3", "G4", "G5",
                                                                    "G6", "G7", "G8", "G9", "G10"};
    const auto i = static_cast<std::size_t>(id);
    return i < names.size() ? names[i] : std::string_view("G?");
}

std::string_view to_string(GateState state) noexcept {
    switch (state) {
        case GateState::Passed: return "Passed";
        case GateState::Failed: return "Failed";
        case GateState::NotReached: return "NotReached";
    }
    return "Unknown";
}

void GateResult::add_evidence(std::string key, std::string value) {
    evidence.emplace_back(std::move(key), std::move(value));
}

void GateResult::add_diagnostic(std::string code, std::string message, std::string module, std::string symbol,
                                std::uint64_t represents) {
    diagnostics.push_back(
        GateDiagnostic{std::move(code), std::move(message), std::move(module), std::move(symbol), represents});
}

std::uint64_t GateResult::failed_checks() const noexcept {
    if (state != GateState::Failed) {
        return 0;
    }
    std::uint64_t total = 0;
    for (const GateDiagnostic& d : diagnostics) {
        total += d.represents;
    }
    return total != 0 ? total : 1;  // a Failed gate without a diagnostic failed at least itself
}

GateResult make_not_reached(GateId id, std::string summary) {
    GateResult r;
    r.id = id;
    r.state = GateState::NotReached;
    r.summary = std::move(summary);
    return r;
}

AppGateReport AppGateReport::begin(std::string input_path, std::string runtime_baseline_commit) {
    AppGateReport report;
    report.input_path = std::move(input_path);
    report.runtime_baseline_commit = std::move(runtime_baseline_commit);
    report.started_utc = utc_now_iso8601();
    for (std::size_t i = 0; i < kGateCount; ++i) {
        report.gates[i] = make_not_reached(static_cast<GateId>(i), "not evaluated");
    }
    return report;
}

void AppGateReport::record(GateResult result) {
    const auto idx = static_cast<std::size_t>(result.id);
    if (idx >= kGateCount) {
        return;
    }
    if (result.state != GateState::NotReached) {
        for (std::size_t i = 0; i < idx; ++i) {
            if (gates[i].state != GateState::Passed) {
                gates[idx] = make_not_reached(
                    result.id, std::format("blocked by {}: {}", to_string(gates[i].id), to_string(gates[i].state)));
                return;
            }
        }
    }
    gates[idx] = std::move(result);
}

void AppGateReport::record_static_audit_after_failed_g1(GateResult result) {
    if (result.id != GateId::G2 || gates[static_cast<std::size_t>(GateId::G1)].state != GateState::Failed) {
        record(std::move(result));  // the sequencing rule applies to everything else
        return;
    }
    gates[static_cast<std::size_t>(GateId::G2)] = std::move(result);
}

std::vector<std::pair<GateId, std::uint64_t>> AppGateReport::failed_check_counts() const {
    std::vector<std::pair<GateId, std::uint64_t>> counts;
    for (const GateResult& g : gates) {
        if (g.state == GateState::Failed) {
            counts.emplace_back(g.id, g.failed_checks());
        }
    }
    return counts;
}

std::uint64_t AppGateReport::failed_check_total() const noexcept {
    std::uint64_t total = 0;
    for (const GateResult& g : gates) {
        total += g.failed_checks();
    }
    return total;
}

bool AppGateReport::all_evaluated_gates_passed() const noexcept {
    return gates[0].state == GateState::Passed && count(GateState::Failed) == 0;
}

std::optional<GateId> AppGateReport::highest_passed_gate() const noexcept {
    std::optional<GateId> highest;
    for (std::size_t i = 0; i < kGateCount; ++i) {
        if (gates[i].state != GateState::Passed) {
            break;
        }
        highest = static_cast<GateId>(i);
    }
    return highest;
}

bool AppGateReport::passed_through(GateId gate) const noexcept {
    const auto last = static_cast<std::size_t>(gate);
    if (last >= kGateCount) {
        return false;
    }
    for (std::size_t i = 0; i <= last; ++i) {
        if (gates[i].state != GateState::Passed) {
            return false;
        }
    }
    return true;
}

std::size_t AppGateReport::count(GateState state) const noexcept {
    return static_cast<std::size_t>(std::count_if(gates.begin(), gates.end(),
                                                  [state](const GateResult& g) { return g.state == state; }));
}

void AppGateReport::finish() {
    finished_utc = utc_now_iso8601();
}

// ========================================================================================
// G1
// ========================================================================================

namespace {

// "CODE_A, CODE_B x3": every distinct diagnostic code of a gate, in first-seen order, with the number of failed
// checks it stands for when that is more than one. A summary names the count and all of these, never only the
// first failure (the full messages stay in the diagnostics).
[[nodiscard]] std::string failed_check_codes(const std::vector<GateDiagnostic>& diagnostics) {
    std::vector<std::pair<std::string, std::uint64_t>> codes;
    for (const GateDiagnostic& d : diagnostics) {
        auto it = std::find_if(codes.begin(), codes.end(), [&](const auto& c) { return c.first == d.code; });
        if (it == codes.end()) {
            codes.emplace_back(d.code, d.represents);
        } else {
            it->second += d.represents;
        }
    }
    std::string text;
    for (const auto& [code, n] : codes) {
        if (!text.empty()) {
            text += ", ";
        }
        text += n > 1 ? std::format("{} x{}", code, n) : code;
    }
    return text;
}

[[nodiscard]] std::uint64_t failed_check_sum(const std::vector<GateDiagnostic>& diagnostics) {
    std::uint64_t total = 0;
    for (const GateDiagnostic& d : diagnostics) {
        total += d.represents;
    }
    return total;
}

}  // namespace

std::expected<AuthorizationManifest, std::string> parse_authorization_manifest(std::string_view document) {
    auto parsed = json::parse(document);
    if (!parsed) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (parsed->kind != json::Kind::Object) {
        return std::unexpected(std::string("manifest must be a JSON object"));
    }
    AuthorizationManifest m;
    auto field = [&](std::string_view key, std::string& dst) -> std::expected<void, std::string> {
        const json::Value* v = parsed->find(key);
        if (v == nullptr) {
            return std::unexpected(std::format("manifest field \"{}\" is missing", key));
        }
        if (!v->is_string()) {
            return std::unexpected(std::format("manifest field \"{}\" must be a string", key));
        }
        const auto first = v->text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            return std::unexpected(std::format("manifest field \"{}\" is empty", key));
        }
        dst = v->text;
        return {};
    };
    if (auto r = field("name", m.name); !r) return std::unexpected(std::move(r.error()));
    if (auto r = field("origin", m.origin); !r) return std::unexpected(std::move(r.error()));
    if (auto r = field("license", m.license); !r) return std::unexpected(std::move(r.error()));
    if (auto r = field("sha256", m.sha256); !r) return std::unexpected(std::move(r.error()));
    if (!is_hex64(m.sha256)) {
        return std::unexpected(std::string("manifest field \"sha256\" must be 64 hexadecimal digits"));
    }
    m.sha256 = lower_ascii(std::move(m.sha256));
    return m;
}

std::filesystem::path default_manifest_path(const std::filesystem::path& exe) noexcept {
    try {
        std::filesystem::path p = exe;
        p.replace_extension();
        p += ".manifest.json";
        return p;
    } catch (...) {
        return {};
    }
}

namespace {

// The file and PE part of G1, shared by the gate path (authorization manifest) and the play / inspect paths (pinned
// digest, no digest): reads the file once, hashes those bytes, identifies a packaged container, parses the image and
// records every problem found as a diagnostic of `out.result` (the evidence and diagnostics it adds are the ones G1 has
// always had). Returns the SHA-256 of the bytes read, empty when the file could not be read or hashed. The image
// (out.image) keeps those same bytes: nothing reads the file a second time.
std::string check_image_file(const std::filesystem::path& exe, G1Output& out) {
    GateResult& r = out.result;
    r.add_evidence("file.path", path_to_utf8(exe));
    auto bytes = read_file_bounded(exe, kMaxImageFileBytes);
    if (!bytes) {
        r.add_diagnostic(bytes.error().category == ErrorCategory::OutOfBounds ? "G1_FILE_TOO_LARGE" : "G1_UNREADABLE",
                         std::string("cannot read image: ") + std::string(bytes.error().message));
        return {};
    }
    const std::span<const std::byte> data(*bytes);
    r.add_evidence("file.size_bytes", num(data.size()));
    auto digest = sha256_hex(data);
    if (!digest) {
        r.add_diagnostic("G1_HASH_FAILED", std::string("SHA-256 failed: ") + std::string(digest.error().message));
        return {};
    }
    r.add_evidence("file.sha256", *digest);
    // Content, never extension, decides whether this is a PE image.
    const bool has_mz = data.size() >= 2 && data[0] == std::byte{'M'} && data[1] == std::byte{'Z'};
    std::optional<exec::ParsedPeImage> pe;
    if (!has_mz) {
        if (const auto container = identify_container(data)) {
            r.add_diagnostic("G1_PACKAGED_CONTAINER",
                             std::format("file is a {}, not a PE image; extract an authorized unencrypted "
                                         "executable first",
                                         *container));
        } else {
            r.add_diagnostic("G1_NOT_PE", "file content is not a PE image (missing MZ signature)");
        }
    } else if (auto parsed = exec::parse_pe_image(data); !parsed) {
        r.add_diagnostic("G1_PE_PARSE", std::format("not a supported PE32+ AMD64 image: {}", parsed.error().message));
    } else {
        pe = std::move(*parsed);
    }

    if (pe) {
        r.add_evidence("pe.format", "PE32+");
        r.add_evidence("pe.machine", "AMD64");
        r.add_evidence("pe.subsystem", num(pe->subsystem));
        r.add_evidence("pe.entry_point_rva", std::format("0x{:08X}", pe->entry_point_rva.value));
        r.add_evidence("pe.preferred_image_base", hex_u64(pe->preferred_image_base));
        r.add_evidence("pe.size_of_image", num(pe->size_of_image));
        r.add_evidence("pe.section_count", num(pe->sections.size()));
        r.add_evidence("pe.is_dll", pe->is_dll ? "true" : "false");
        r.add_evidence("pe.has_clr_runtime", pe->features.has_clr_runtime ? "true" : "false");
        r.add_evidence("pe.has_wx_section", pe->features.has_wx_section ? "true" : "false");
        r.add_evidence("pe.has_static_tls", pe->tls.present ? "true" : "false");
        r.add_evidence("pe.runtime_function_count", num(pe->runtime_functions.size()));
        r.add_evidence("pe.relocation_count", num(pe->relocations.size()));
        r.add_evidence("pe.import_module_count", num(pe->imports.size()));
        r.add_evidence("pe.delay_import_module_count", num(pe->delay_imports.size()));
        if (pe->features.has_clr_runtime) {
            r.add_diagnostic("G1_CLR_IMAGE", "image carries a CLR (managed) runtime header; only native images are accepted");
        }
        if (pe->features.has_wx_section) {
            r.add_diagnostic("G1_WX_SECTION", "image has a section that is both writable and executable");
        }
        if (pe->is_dll) {
            r.add_diagnostic("G1_NOT_EXECUTABLE", "image is a DLL, not an executable");
        }
        GuestImage img;
        img.path = exe;
        img.file_size_bytes = data.size();
        img.file_bytes.assign(data.begin(), data.end());
        img.sha256 = *digest;
        img.pe = std::move(*pe);
        out.image = std::move(img);
    }
    return *digest;
}

}  // namespace

G1Output AppCompatGate::evaluate_image_file(const std::filesystem::path& exe) {
    G1Output out;
    out.result.id = GateId::G1;
    out.result.state = GateState::Failed;
    (void)check_image_file(exe, out);
    out.result.state = out.result.diagnostics.empty() ? GateState::Passed : GateState::Failed;
    out.result.summary = out.result.diagnostics.empty()
                             ? "supported native PE32+ AMD64 executable"
                             : std::format("{} check(s) failed: {}", failed_check_sum(out.result.diagnostics),
                                           failed_check_codes(out.result.diagnostics));
    return out;
}

G1Output AppCompatGate::evaluate_g1_pinned(const std::filesystem::path& exe, std::string_view expected_sha256) {
    G1Output out;
    GateResult& r = out.result;
    r.id = GateId::G1;
    r.state = GateState::Failed;
    // Production run: no authorization manifest exists in this path. The executable is held to the digest the caller
    // pinned, and the checks on the file and the image are the ones G1 makes.
    r.add_evidence("authorization.source", "pinned digest (--expect-sha256)");
    const bool valid = is_hex64(expected_sha256);
    const std::string expected = valid ? lower_ascii(std::string(expected_sha256)) : std::string(expected_sha256);
    r.add_evidence("pinned.sha256", expected);
    const std::string digest = check_image_file(exe, out);
    if (!valid) {
        r.add_diagnostic("G1_PINNED_DIGEST_INVALID", "the pinned digest is not 64 hexadecimal digits");
    } else if (!digest.empty()) {
        const bool match = digest == expected;
        r.add_evidence("pinned.digest_match", match ? "true" : "false");
        if (!match) {
            r.add_diagnostic("G1_PINNED_DIGEST_MISMATCH",
                             std::format("the executable's sha256 {} is not the expected sha256 {}", digest, expected));
        }
    }
    if (r.diagnostics.empty()) {
        r.state = GateState::Passed;
        r.summary = "supported native PE32+ AMD64 executable whose digest equals the pinned digest";
    } else {
        r.state = GateState::Failed;
        r.summary = std::format("{} executable check(s) failed: {}", failed_check_sum(r.diagnostics),
                                failed_check_codes(r.diagnostics));
    }
    return out;
}

G1Output AppCompatGate::evaluate_g1(const std::filesystem::path& exe,
                                    const std::optional<std::filesystem::path>& manifest) {
    G1Output out;
    GateResult& r = out.result;
    r.id = GateId::G1;
    r.state = GateState::Failed;

    auto finish = [&]() -> G1Output {
        if (r.diagnostics.empty()) {
            r.state = GateState::Passed;
            r.summary = "authorized PE32+ AMD64 native executable with matching manifest digest";
        } else {
            r.state = GateState::Failed;
            r.summary = std::format("{} G1 check(s) failed: {}", failed_check_sum(r.diagnostics),
                                    failed_check_codes(r.diagnostics));
        }
        return std::move(out);
    };

    const std::string digest_text = check_image_file(exe, out);
    if (digest_text.empty()) {
        return finish();  // unreadable, too large or not hashable: nothing to compare a manifest to
    }
    const std::string* const digest = &digest_text;

    // Authorization manifest.
    const std::filesystem::path manifest_path = manifest.has_value() ? *manifest : default_manifest_path(exe);
    r.add_evidence("manifest.path", path_to_utf8(manifest_path));
    auto manifest_bytes = read_file_bounded(manifest_path, kMaxManifestBytes);
    if (!manifest_bytes) {
        r.add_diagnostic("G1_MANIFEST_MISSING",
                         std::format("authorization manifest unavailable ({}): {}", manifest_bytes.error().message,
                                     path_to_utf8(manifest_path)));
        return finish();
    }
    const std::string_view manifest_text(reinterpret_cast<const char*>(manifest_bytes->data()),
                                         manifest_bytes->size());
    auto parsed_manifest = parse_authorization_manifest(manifest_text);
    if (!parsed_manifest) {
        r.add_diagnostic("G1_MANIFEST_INVALID", parsed_manifest.error());
        return finish();
    }
    r.add_evidence("manifest.name", parsed_manifest->name);
    // The manifest authorizes one executable by file name (gen_manifest.cmake records the EXE's
    // file name): a manifest written for another EXE does not authorize this one, even when the
    // digest it carries happens to match. Compared like the file system compares names.
    {
        const std::wstring file_name = exe.filename().wstring();
        std::wstring manifest_name;
        try {
            manifest_name = std::filesystem::path(
                                std::u8string(parsed_manifest->name.begin(), parsed_manifest->name.end()))
                                .wstring();
        } catch (...) {
            manifest_name.clear();
        }
        const bool same = !manifest_name.empty() && manifest_name.size() == file_name.size() &&
                          CompareStringOrdinal(manifest_name.data(), static_cast<int>(manifest_name.size()),
                                               file_name.data(), static_cast<int>(file_name.size()),
                                               TRUE) == CSTR_EQUAL;
        r.add_evidence("manifest.name_match", same ? "true" : "false");
        if (!same) {
            r.add_diagnostic("G1_MANIFEST_NAME_MISMATCH",
                             std::format("the manifest authorizes \"{}\", not the executable \"{}\"",
                                         parsed_manifest->name, path_to_utf8(exe.filename())));
        }
    }
    r.add_evidence("manifest.origin", parsed_manifest->origin);
    r.add_evidence("manifest.license", parsed_manifest->license);
    r.add_evidence("manifest.sha256", parsed_manifest->sha256);
    const bool match = parsed_manifest->sha256 == *digest;
    r.add_evidence("manifest.digest_match", match ? "true" : "false");
    if (!match) {
        r.add_diagnostic("G1_DIGEST_MISMATCH",
                         std::format("manifest sha256 {} does not match image sha256 {}", parsed_manifest->sha256, *digest));
    }
    return finish();
}

// ========================================================================================
// G2
// ========================================================================================

GateResult AppCompatGate::evaluate_g2(const exec::ParsedPeImage& image, const exec::HostImportRegistry* registry,
                                      const ImportClassifier& classifier, const G2Options& options) {
    GateResult r;
    r.id = GateId::G2;
    if (registry == nullptr && !classifier) {
        r.state = GateState::Failed;
        r.summary = "no import registry or classifier supplied";
        r.add_diagnostic("G2_NO_RESOLVER", "G2 requires a HostImportRegistry or an import classifier");
        return r;
    }

    std::vector<ModuleTally> modules;
    std::uint64_t total = 0;
    std::uint64_t resolved_total = 0;
    std::uint64_t unresolved_total = 0;
    std::uint64_t rejected_total = 0;
    std::uint64_t disp_interposed = 0;
    std::uint64_t disp_forwarded = 0;
    std::uint64_t disp_rejected = 0;
    std::uint64_t disp_unclassified = 0;
    std::uint64_t listed = 0;
    std::uint64_t failing = 0;

    auto visit = [&](const std::string& module, const exec::PeImportSymbol& sym) {
        const std::string label = sym.by_ordinal ? std::format("#{}", sym.ordinal) : sym.name;
        std::optional<abi::ImportDisposition> disp;
        if (classifier) {
            disp = classifier(module, sym.by_ordinal ? std::string_view{} : std::string_view(sym.name),
                              sym.ordinal, sym.by_ordinal);
        }
        const bool rejected = disp.has_value() && *disp == abi::ImportDisposition::Rejected;
        bool resolved = false;
        if (registry != nullptr) {
            resolved = sym.by_ordinal ? registry->resolve_ordinal(module, sym.ordinal).has_value()
                                      : registry->resolve(module, sym.name).has_value();
        } else {
            resolved = disp.has_value() && !rejected;
        }
        auto it = std::find_if(modules.begin(), modules.end(),
                               [&](const ModuleTally& m) { return equals_nocase(m.name, module); });
        if (it == modules.end()) {
            modules.push_back(ModuleTally{module, 0, 0, 0, 0});
            it = modules.end() - 1;
        }
        ++it->total;
        ++total;
        if (classifier) {
            if (!disp.has_value()) {
                ++disp_unclassified;
            } else if (*disp == abi::ImportDisposition::Interposed) {
                ++disp_interposed;
            } else if (*disp == abi::ImportDisposition::HostForwarded) {
                ++disp_forwarded;
            } else {
                ++disp_rejected;
            }
        }
        // A supplied classifier must give every import a disposition (spec: every import is
        // Interposed or HostForwarded); "no disposition" fails even when the registry resolves it.
        const bool unclassified = static_cast<bool>(classifier) && !disp.has_value();
        if (resolved && !rejected && !unclassified) {
            ++it->resolved;
            ++resolved_total;
            return;
        }
        ++it->unresolved;
        ++unresolved_total;
        if (rejected) {
            ++it->rejected;
            ++rejected_total;
        }
        ++failing;
        if (listed < options.max_listed_diagnostics) {
            ++listed;
            if (rejected) {
                r.add_diagnostic("G2_REJECTED_IMPORT", "import is marked Rejected", module, label);
            } else if (unclassified) {
                r.add_diagnostic("G2_UNCLASSIFIED", "import has no disposition from the classifier", module, label);
            } else {
                r.add_diagnostic("G2_UNRESOLVED_IMPORT", "import has no binding in the registry", module, label);
            }
        }
    };
    for (const auto& mod : image.imports) {
        for (const auto& sym : mod.symbols) {
            visit(mod.module_name, sym);
        }
    }
    for (const auto& mod : image.delay_imports) {
        for (const auto& sym : mod.symbols) {
            visit(mod.module_name, sym);
        }
    }
    if (failing > listed) {
        r.add_diagnostic("G2_MORE", std::format("{} more unresolved, rejected or unclassified import(s) not listed",
                                                failing - listed),
                         {}, {}, failing - listed);
    }

    r.add_evidence("imports.module_count", num(modules.size()));
    r.add_evidence("imports.failing_total", num(failing));
    r.add_evidence("imports.failing_listed", num(listed));
    r.add_evidence("imports.total", num(total));
    r.add_evidence("imports.resolved", num(resolved_total));
    r.add_evidence("imports.unresolved", num(unresolved_total));
    if (classifier) {
        r.add_evidence("imports.rejected", num(rejected_total));
        r.add_evidence("disposition.Interposed", num(disp_interposed));
        r.add_evidence("disposition.HostForwarded", num(disp_forwarded));
        r.add_evidence("disposition.Rejected", num(disp_rejected));
        r.add_evidence("disposition.Unclassified", num(disp_unclassified));
    }
    for (const auto& m : modules) {
        r.add_evidence("dll." + m.name,
                       std::format("total={} resolved={} unresolved={}", m.total, m.resolved, m.unresolved));
    }
    if (failing == 0) {
        r.state = GateState::Passed;
        r.summary = std::format("all {} import(s) in {} module(s) resolved", total, modules.size());
    } else {
        r.state = GateState::Failed;
        r.summary = std::format("{} of {} import(s) unresolved or rejected; failed checks: {}", failing, total,
                                failed_check_codes(r.diagnostics));
    }
    return r;
}

GateResult AppCompatGate::evaluate_g2_ledger(const abi::ImageImportReport& imports, std::size_t disposition_conflicts,
                                             std::string_view validated_sha256, std::string_view resolved_sha256,
                                             const G2Options& options) {
    GateResult r;
    r.id = GateId::G2;
    r.add_evidence("g2.source", "import ledger joined with the image import table (GuestProcess::resolve_imports)");

    // The fallback provider name GuestProcess::resolve_imports uses for imports no provider binds.
    constexpr std::string_view kUnboundProvider = "pz_abi";
    struct Tally {
        std::string name;
        std::uint64_t total{0};
        std::uint64_t interposed{0};
        std::uint64_t forwarded{0};
        std::uint64_t rejected{0};
        std::uint64_t unresolved{0};
        std::uint64_t unclassified{0};
    };
    std::vector<Tally> modules;
    std::uint64_t interposed = 0;
    std::uint64_t forwarded = 0;
    std::uint64_t rejected = 0;
    std::uint64_t unresolved = 0;
    std::uint64_t unclassified = 0;
    std::uint64_t failing = 0;
    std::uint64_t listed = 0;
    for (const abi::ImageImportRow& row : imports.rows) {
        auto it = std::find_if(modules.begin(), modules.end(),
                               [&](const Tally& m) { return equals_nocase(m.name, row.module_name); });
        if (it == modules.end()) {
            modules.push_back(Tally{row.module_name});
            it = modules.end() - 1;
        }
        ++it->total;
        const std::string label = row.by_ordinal ? std::format("#{}", row.ordinal) : row.symbol_name;
        std::string_view code;
        std::string message;
        if (!row.recorded) {
            ++it->unclassified;
            ++unclassified;
            code = "G2_UNCLASSIFIED";
            message = "import has no ledger record (no provider classified it)";
        } else if (row.disposition == abi::ImportDisposition::Interposed) {
            ++it->interposed;
            ++interposed;
        } else if (row.disposition == abi::ImportDisposition::HostForwarded) {
            ++it->forwarded;
            ++forwarded;
        } else if (row.provider == kUnboundProvider) {
            ++it->unresolved;
            ++unresolved;
            code = "G2_UNRESOLVED_IMPORT";
            message = "no provider binds this import (Rejected by the guest-process import policy)";
        } else {
            ++it->rejected;
            ++rejected;
            code = "G2_REJECTED_IMPORT";
            message = std::format("import is Rejected by provider {}", row.provider);
        }
        if (code.empty()) {
            continue;
        }
        ++failing;
        if (listed < options.max_listed_diagnostics) {
            ++listed;
            r.add_diagnostic(std::string{code}, std::move(message), row.module_name, label);
        }
    }
    if (failing > listed) {
        r.add_diagnostic("G2_MORE", std::format("{} more unresolved, rejected or unclassified import(s) not listed",
                                                failing - listed),
                         {}, {}, failing - listed);
    }
    if (disposition_conflicts != 0u) {
        r.add_diagnostic("G2_DISPOSITION_CONFLICTS",
                         std::format("the import ledger recorded {} disposition conflict(s): a symbol was given "
                                     "more than one disposition",
                                     disposition_conflicts));
    }
    if (!validated_sha256.empty() && !resolved_sha256.empty() && validated_sha256 != resolved_sha256) {
        r.add_diagnostic("G2_IMAGE_CHANGED",
                         std::format("the image resolved for execution (sha256 {}) is not the image G1 validated "
                                     "(sha256 {})",
                                     resolved_sha256, validated_sha256));
    }
    if (!resolved_sha256.empty()) {
        r.add_evidence("image.resolved_sha256", std::string{resolved_sha256});
    }
    r.add_evidence("imports.module_count", num(modules.size()));
    r.add_evidence("imports.failing_total", num(failing));
    r.add_evidence("imports.failing_listed", num(listed));
    r.add_evidence("imports.total", num(imports.rows.size()));
    r.add_evidence("disposition.Interposed", num(interposed));
    r.add_evidence("disposition.HostForwarded", num(forwarded));
    r.add_evidence("disposition.Rejected", num(rejected + unresolved));
    r.add_evidence("imports.unresolved", num(unresolved));
    r.add_evidence("disposition.Unclassified", num(unclassified));
    r.add_evidence("ledger.disposition_conflicts", num(disposition_conflicts));
    for (const auto& m : modules) {
        r.add_evidence("dll." + m.name,
                       std::format("total={} interposed={} forwarded={} rejected={} unresolved={} unclassified={}",
                                   m.total, m.interposed, m.forwarded, m.rejected, m.unresolved, m.unclassified));
    }
    if (r.diagnostics.empty()) {
        r.state = GateState::Passed;
        r.summary = std::format("all {} import(s) in {} module(s) classified: {} Interposed, {} HostForwarded, 0 Rejected",
                                imports.rows.size(), modules.size(), interposed, forwarded);
    } else {
        r.state = GateState::Failed;
        r.summary = std::format("{} of {} import(s) rejected, unresolved or unclassified; {} disposition conflict(s); "
                                "failed checks: {}",
                                failing, imports.rows.size(), disposition_conflicts,
                                failed_check_codes(r.diagnostics));
        if (failing == 0u && disposition_conflicts == 0u) {
            r.summary = std::format("{} (failed checks: {})", r.diagnostics.front().message,
                                    failed_check_codes(r.diagnostics));
        }
    }
    return r;
}

bool AppCompatGate::image_creates_windows(const exec::ParsedPeImage& image) noexcept {
    auto scan = [](const auto& modules) {
        for (const auto& mod : modules) {
            for (const auto& sym : mod.symbols) {
                if (!sym.by_ordinal && (sym.name == "CreateWindowExW" || sym.name == "CreateWindowExA")) {
                    return true;
                }
            }
        }
        return false;
    };
    return scan(image.imports) || scan(image.delay_imports);
}

// ========================================================================================
// G3-G7 evaluators
// ========================================================================================

namespace {

GateResult finish_gate(GateResult r, std::string pass_summary) {
    if (r.diagnostics.empty()) {
        r.state = GateState::Passed;
        r.summary = std::move(pass_summary);
    } else {
        r.state = GateState::Failed;
        r.summary = std::format("{} check(s) failed: {}", failed_check_sum(r.diagnostics),
                                failed_check_codes(r.diagnostics));
    }
    return r;
}

[[nodiscard]] std::string yes_no(bool v) {
    return v ? "true" : "false";
}

}  // namespace

GateResult AppCompatGate::evaluate_g3(const std::optional<EntryFacts>& facts) {
    GateResult r;
    r.id = GateId::G3;
    if (!facts) {
        return make_not_reached(GateId::G3, "no guest run observed");
    }
    const EntryFacts& f = *facts;
    r.add_evidence("entry.invoked", yes_no(f.entry_invoked));
    r.add_evidence("entry.on_guest_main_thread", yes_no(f.on_guest_main_thread));
    r.add_evidence("thread.id", num(f.guest_thread_id));
    r.add_evidence("tls.image_has_static_tls", yes_no(f.image_has_static_tls));
    r.add_evidence("tls.initialized", yes_no(f.static_tls_initialized));
    r.add_evidence("tls.slot", std::to_string(f.tls_slot));
    if (f.tls_callbacks_observable) {
        r.add_evidence("tls.callbacks_in_image", num(f.tls_callbacks_in_image));
        r.add_evidence("tls.callbacks_run", num(f.tls_callbacks_run));
        r.add_evidence("tls.callbacks_thread_id", num(f.tls_callbacks_thread_id));
    } else {
        r.add_evidence("tls.callbacks_run", "not observable (no loader record for this run)");
    }
    r.add_evidence("initializers.tables_started", num(f.initializer_tables_started));
    r.add_evidence("initializers.tables_completed", num(f.initializer_tables_completed));
    r.add_evidence("initializers.entries_run", num(f.initializer_entries_run));
    r.add_evidence("initializers.image_imports_initterm", yes_no(f.image_imports_initializers));
    r.add_evidence("first_service_event_reached", yes_no(f.first_service_event_reached));
    r.add_evidence("exited_normally", yes_no(f.exited_normally));
    if (!f.exit_reason.empty()) {
        r.add_evidence("exit.reason", f.exit_reason);
        r.add_evidence("exit.code", num(f.exit_code));
    }
    if (f.fault) {
        r.add_evidence("fault.code", std::format("0x{:08X}", f.fault->fault_code));
        r.add_evidence("fault.address", hex_u64(f.fault->address));
        r.add_evidence("fault.description", f.fault->description);
    }
    if (!f.entry_invoked) {
        r.add_diagnostic("G3_ENTRY_NOT_INVOKED", "the image entry point was never invoked");
    }
    if (f.entry_invoked && !f.on_guest_main_thread) {
        r.add_diagnostic("G3_WRONG_THREAD", "the entry point did not run on the dedicated guest main thread");
    }
    if (f.image_has_static_tls && !f.static_tls_initialized) {
        r.add_diagnostic("G3_TLS_NOT_INITIALIZED", "the image has static TLS that was not initialized before the entry point");
    }
    // Process-attach TLS callbacks run before the entry point, on the thread that runs it. Judged
    // only when the loader record is available; an unobservable run is stated as such above.
    if (f.tls_callbacks_observable && f.entry_invoked) {
        if (f.tls_callbacks_run != f.tls_callbacks_in_image) {
            r.add_diagnostic("G3_TLS_CALLBACKS_NOT_RUN",
                             std::format("the image has {} TLS callback(s) but {} ran with DLL_PROCESS_ATTACH",
                                         f.tls_callbacks_in_image, f.tls_callbacks_run));
        }
        if (f.tls_callbacks_run != 0u && f.tls_callbacks_thread_id != f.guest_thread_id) {
            r.add_diagnostic("G3_TLS_CALLBACKS_WRONG_THREAD",
                             std::format("the TLS callbacks ran on thread {}, not on the guest main thread {}",
                                         f.tls_callbacks_thread_id, f.guest_thread_id));
        }
    }
    if (f.initializer_tables_completed != f.initializer_tables_started) {
        r.add_diagnostic("G3_INITIALIZERS_INCOMPLETE",
                         std::format("{} initializer table(s) started but only {} completed",
                                     f.initializer_tables_started, f.initializer_tables_completed));
    }
    // 0 started == 0 completed is no evidence for an image whose CRT startup runs its initializer
    // tables through _initterm / _initterm_e: the entry point ran but no table was entered.
    if (f.image_imports_initializers && f.entry_invoked && f.initializer_tables_started == 0u) {
        r.add_diagnostic("G3_INITIALIZERS_NOT_STARTED",
                         "the image imports _initterm/_initterm_e but its entry point ran without starting an "
                         "initializer table");
    }
    if (f.fault && !f.first_service_event_reached) {
        r.add_diagnostic("G3_FAULT_BEFORE_FIRST_SERVICE_EVENT",
                         std::format("guest fault 0x{:08X} at {} before the first system-service event: {}",
                                     f.fault->fault_code, hex_u64(f.fault->address), f.fault->description));
    }
    if (!f.fault && !f.first_service_event_reached && !f.exited_normally) {
        r.add_diagnostic("G3_NO_PROGRESS", "neither a first service event nor a normal exit was observed");
    }
    return finish_gate(std::move(r), "entry point ran on the guest main thread; TLS and initializers completed");
}

GateResult AppCompatGate::evaluate_g4(const std::optional<ServiceFacts>& facts) {
    GateResult r;
    r.id = GateId::G4;
    if (!facts) {
        return make_not_reached(GateId::G4, "no guest run observed");
    }
    const ServiceFacts& f = *facts;
    const std::uint64_t calls =
        f.heap_calls + f.file_calls + f.thread_calls + f.other_service_calls + f.console_runtime_calls;
    r.add_evidence("services.windowed_application", yes_no(f.windowed_application));
    r.add_evidence("services.heap_calls", num(f.heap_calls));
    r.add_evidence("services.file_calls", num(f.file_calls));
    r.add_evidence("services.thread_calls", num(f.thread_calls));
    r.add_evidence("services.other_calls", num(f.other_service_calls));
    if (f.console_runtime_calls != 0u) {
        r.add_evidence("services.console_runtime_calls", num(f.console_runtime_calls));
    }
    r.add_evidence("window.classes_registered", num(f.window_classes_registered));
    r.add_evidence("window.windows_created", num(f.windows_created));
    r.add_evidence("services.rejection_count", num(f.rejections.size()));
    // Failed GetProcAddress lookups of names the host module does not export natively either:
    // optional-API probes the native process would see fail too, so evidence, not a rejection.
    r.add_evidence("services.dynamic_lookup_misses",
                   f.dynamic_lookup_misses_lower_bound
                       ? num(f.dynamic_lookup_misses) + " (lower bound: diagnostics records were evicted)"
                       : num(f.dynamic_lookup_misses));
    for (std::size_t i = 0; i < f.dynamic_lookup_miss_names.size(); ++i) {
        r.add_evidence(std::format("services.dynamic_lookup_miss.{}", i + 1u), f.dynamic_lookup_miss_names[i]);
    }
    if (f.dynamic_lookup_misses > f.dynamic_lookup_miss_names.size()) {
        // The miss names are capped; the count above is the true total (or a lower bound, said there).
        r.add_evidence("services.dynamic_lookup_miss_names_listed",
                       std::format("{} of {}{} (the list shows the first {} only)", f.dynamic_lookup_miss_names.size(),
                                   f.dynamic_lookup_misses_lower_bound ? "at least " : "", f.dynamic_lookup_misses,
                                   f.dynamic_lookup_miss_names.size()));
    }
    for (const auto& [key, value] : f.list_totals) {
        r.add_evidence(key, value);
    }
    for (const auto& rej : f.rejections) {
        r.add_diagnostic("G4_SERVICE_REJECTED", rej.message, rej.module, rej.symbol, rej.represents);
    }
    if (calls == 0 && f.window_classes_registered == 0 && f.windows_created == 0) {
        r.add_diagnostic("G4_NO_SERVICE_ACTIVITY", "no system-service call was observed");
    }
    if (f.windowed_application && f.window_classes_registered == 0) {
        r.add_diagnostic("G4_NO_WINDOW_CLASS", "a windowed application registered no window class");
    }
    if (f.windowed_application && f.windows_created == 0) {
        r.add_diagnostic("G4_NO_WINDOW", "a windowed application created no window");
    }
    return finish_gate(std::move(r), "requested runtime services initialized without rejection");
}

GateResult AppCompatGate::evaluate_g5(const std::optional<GraphicsFacts>& facts) {
    GateResult r;
    r.id = GateId::G5;
    if (!facts) {
        return make_not_reached(GateId::G5, "no guest run observed");
    }
    const GraphicsFacts& f = *facts;
    r.add_evidence("graphics.created_through_bridge", yes_no(f.created_through_bridge));
    r.add_evidence("graphics.debug_layer_enabled", yes_no(f.debug_layer_enabled));
    r.add_evidence("adapter.description", f.adapter_description);
    r.add_evidence("adapter.class", f.software_adapter ? "software" : "hardware");
    if (f.software_adapter) {
        r.add_evidence("adapter.software_allowed", yes_no(f.software_adapter_allowed));
    }
    r.add_evidence("device.feature_level", std::format("0x{:04X}", f.feature_level));
    r.add_evidence("queue.created", yes_no(f.command_queue_created));
    r.add_evidence("swapchain.created", yes_no(f.swapchain_created));
    r.add_evidence("swapchain.window_provider_owned", yes_no(f.swapchain_window_provider_owned));
    r.add_evidence("swapchain.width", num(f.swapchain_width));
    r.add_evidence("swapchain.height", num(f.swapchain_height));
    r.add_evidence("swapchain.format", num(f.swapchain_format));
    r.add_evidence("swapchain.buffer_count", num(f.swapchain_buffer_count));
    r.add_evidence("swapchain.swap_effect", num(f.swapchain_swap_effect));
    r.add_evidence("infoqueue.errors", num(f.info_queue_error_messages));
    r.add_evidence("infoqueue.corruption", num(f.info_queue_corruption_messages));
    r.add_evidence("infoqueue.warnings", num(f.info_queue_warning_messages));
    r.add_evidence("infoqueue.info", num(f.info_queue_info_messages));
    // Every device the bridge observed (multi-device guests): adapter.<n>.*
    r.add_evidence("devices.observed", num(f.devices.size()));
    for (std::size_t i = 0; i < f.devices.size(); ++i) {
        const GraphicsDeviceFacts& d = f.devices[i];
        const std::string p = std::format("adapter.{}.", i);
        r.add_evidence(p + "description", d.adapter_description);
        r.add_evidence(p + "class", d.software_adapter ? "software" : "hardware");
        r.add_evidence(p + "feature_level", std::format("0x{:04X}", d.feature_level));
        r.add_evidence(p + "debug_layer_enabled", yes_no(d.debug_layer_enabled));
        r.add_evidence(p + "info_queue_available", yes_no(d.info_queue_available));
    }
    if (f.swapchain_id.has_value()) {
        r.add_evidence("swapchain.id", num(*f.swapchain_id));
    }
    if (f.frame_swapchain_id.has_value()) {
        r.add_evidence("swapchain.captured_frame_swapchain_id", num(*f.frame_swapchain_id));
    }
    if (f.swapchains_created != 0u) {
        r.add_evidence("swapchains.created", num(f.swapchains_created));
    }
    // Most specific first: without a device nothing below (debug layer, adapter) can be judged.
    if (!f.device_created) {
        r.add_diagnostic("G5_NO_DEVICE", "no D3D12 device was created");
    } else if (!f.created_through_bridge) {
        r.add_diagnostic("G5_NOT_THROUGH_BRIDGE", "the D3D12 device was not created through the DXGI/D3D12 bridge");
    }
    // W2B-10: before any statement about a clean debug layer: was the observation itself intact?
    if (f.info_queue_observation_lost != 0u) {
        r.add_evidence("infoqueue.observation_lost", num(f.info_queue_observation_lost));
        for (std::size_t i = 0; i < f.info_queue_observation_loss_reasons.size(); ++i) {
            r.add_evidence(std::format("infoqueue.observation_loss.{}", i + 1u), f.info_queue_observation_loss_reasons[i]);
        }
        r.add_diagnostic("G5_DEBUG_OBSERVATION_LOST",
                         std::format("the debug-message observation was lost (removed or altered by the guest, or "
                                     "messages discarded unread; {} time(s)){}; the debug-layer message counts are "
                                     "not evidence",
                                     f.info_queue_observation_lost,
                                     f.info_queue_observation_loss_reasons.empty()
                                         ? std::string{}
                                         : ": " + f.info_queue_observation_loss_reasons.front()));
    }
    if (f.devices_created > f.devices.size()) {
        r.add_diagnostic("G5_DEVICE_NOT_OBSERVED",
                         std::format("{} D3D12 device(s) were created but only {} were observed by the bridge; the "
                                     "debug layer and adapter of the others cannot be verified",
                                     f.devices_created, f.devices.size()));
    }
    // The debug-layer condition must hold for EVERY observed device, not only the first.
    bool device_specific_debug_diag = false;
    for (std::size_t i = 0; i < f.devices.size(); ++i) {
        const GraphicsDeviceFacts& d = f.devices[i];
        if (!d.debug_layer_enabled || !d.info_queue_available) {
            device_specific_debug_diag = true;
            r.add_diagnostic("G5_DEBUG_LAYER_DISABLED",
                             std::format("device {} on adapter \"{}\" {} (G5 is only evaluated with the debug layer "
                                         "and its info queue on every device)",
                                         i, d.adapter_description,
                                         d.debug_layer_enabled ? "has the D3D12 debug layer but no info queue"
                                                               : "runs without the D3D12 debug layer"));
        }
    }
    if (f.device_created && !f.debug_layer_enabled && !device_specific_debug_diag) {
        r.add_diagnostic("G5_DEBUG_LAYER_DISABLED", "G5 is only evaluated with the D3D12 debug layer enabled");
    }
    if (f.software_adapter && !f.software_adapter_allowed) {
        std::string software_name = f.adapter_description;
        for (const GraphicsDeviceFacts& d : f.devices) {
            if (d.software_adapter) {
                software_name = d.adapter_description;  // name the software device, not the first one
                break;
            }
        }
        r.add_diagnostic("G5_SOFTWARE_ADAPTER",
                         std::format("hardware adapter required: the device was created on the software adapter "
                                     "\"{}\" (allow it explicitly with --allow-software-adapter)",
                                     software_name));
    }
    if (!f.command_queue_created) {
        r.add_diagnostic("G5_NO_COMMAND_QUEUE", "no command queue was created");
    }
    if (!f.swapchain_created) {
        r.add_diagnostic("G5_NO_SWAPCHAIN", "no swapchain was created");
    } else if (!f.swapchain_window_provider_owned) {
        r.add_diagnostic("G5_SWAPCHAIN_WINDOW_NOT_PROVIDER_OWNED", "the swapchain target window is not owned by the window provider");
    }
    if (f.swapchain_created && f.frame_swapchain_id.has_value() && f.swapchain_id != f.frame_swapchain_id) {
        r.add_diagnostic("G5_SWAPCHAIN_NOT_THE_CAPTURED_ONE",
                         std::format("the captured frame came from swapchain {}, but the swapchain facts belong to {}",
                                     *f.frame_swapchain_id,
                                     f.swapchain_id.has_value() ? "swapchain " + std::to_string(*f.swapchain_id)
                                                                : std::string{"an unidentified swapchain"}));
    }
    if (f.info_queue_error_messages + f.info_queue_corruption_messages != 0) {
        r.add_diagnostic("G5_DEBUG_LAYER_ERRORS",
                         std::format("{} debug-layer ERROR and {} CORRUPTION message(s)",
                                     f.info_queue_error_messages, f.info_queue_corruption_messages));
    }
    return finish_gate(std::move(r), "D3D12 device, queue and provider-owned swapchain created with a clean debug layer");
}

GateResult AppCompatGate::evaluate_g6(const std::optional<PipelineFacts>& facts) {
    GateResult r;
    r.id = GateId::G6;
    if (!facts) {
        return make_not_reached(GateId::G6, "no guest run observed");
    }
    const PipelineFacts& f = *facts;
    r.add_evidence("debug_layer_enabled", yes_no(f.debug_layer_enabled));
    r.add_evidence("shader.compiles_requested", num(f.shader_compiles_requested));
    r.add_evidence("shader.compiles_succeeded", num(f.shader_compiles_succeeded));
    r.add_evidence("pipeline.creation_messages", num(f.pipeline_creation_messages));
    r.add_evidence("infoqueue.errors", num(f.info_queue_error_messages));
    r.add_evidence("infoqueue.corruption", num(f.info_queue_corruption_messages));
    if (!f.debug_layer_enabled) {
        r.add_diagnostic("G6_DEBUG_LAYER_DISABLED", "G6 is only evaluated with the D3D12 debug layer enabled");
    }
    // W2B-10: pipeline-state creation is observed through the debug messages; a lost observation
    // cannot prove it (nor the absence of errors).
    if (f.info_queue_observation_lost != 0u) {
        r.add_evidence("infoqueue.observation_lost", num(f.info_queue_observation_lost));
        for (std::size_t i = 0; i < f.info_queue_observation_loss_reasons.size(); ++i) {
            r.add_evidence(std::format("infoqueue.observation_loss.{}", i + 1u), f.info_queue_observation_loss_reasons[i]);
        }
        r.add_diagnostic("G6_DEBUG_OBSERVATION_LOST",
                         std::format("the debug-message observation was lost (removed or altered by the guest, or "
                                     "messages discarded unread; {} time(s)); pipeline-state evidence from it is not "
                                     "accepted",
                                     f.info_queue_observation_lost));
    }
    if (f.pipeline_creation_messages < 1) {
        r.add_diagnostic("G6_NO_PIPELINE_STATE", "no pipeline state creation was observed");
    }
    if (f.shader_compiles_succeeded > f.shader_compiles_requested) {
        r.add_diagnostic("G6_COMPILE_COUNT_INCONSISTENT", "more shader compiles succeeded than were requested");
    } else if (f.shader_compiles_succeeded < f.shader_compiles_requested) {
        r.add_diagnostic("G6_SHADER_COMPILE_FAILED",
                         std::format("{} of {} requested shader compile(s) failed",
                                     f.shader_compiles_requested - f.shader_compiles_succeeded,
                                     f.shader_compiles_requested));
    }
    if (f.info_queue_error_messages + f.info_queue_corruption_messages != 0) {
        r.add_diagnostic("G6_DEBUG_LAYER_ERRORS",
                         std::format("{} debug-layer ERROR and {} CORRUPTION message(s)",
                                     f.info_queue_error_messages, f.info_queue_corruption_messages));
    }
    return finish_gate(std::move(r), "pipeline state created, all shader compiles succeeded, debug layer clean");
}

GateResult AppCompatGate::evaluate_g7(const std::optional<FrameFacts>& facts) {
    GateResult r;
    r.id = GateId::G7;
    if (!facts) {
        return make_not_reached(GateId::G7, "no guest run observed");
    }
    const FrameFacts& f = *facts;
    r.add_evidence("present.index", num(f.present_index));
    r.add_evidence("present.hresult", std::format("0x{:08X}", static_cast<std::uint32_t>(f.present_hresult)));
    r.add_evidence("device.removed", yes_no(f.device_removed));
    if (f.present_completed.has_value()) {
        r.add_evidence("present.completed", yes_no(*f.present_completed));
        r.add_evidence("device.removed_reason",
                       std::format("0x{:08X}", static_cast<std::uint32_t>(f.device_removed_reason)));
    }
    r.add_evidence("debug_layer.error_count", num(f.debug_layer_error_count));
    if (f.capture_swapchain_id.has_value()) {
        r.add_evidence("capture.swapchain_id", num(*f.capture_swapchain_id));
    }
    if (f.present_swapchain_id.has_value()) {
        r.add_evidence("present.swapchain_id", num(*f.present_swapchain_id));
    }
    if (f.capture_swapchain_id.has_value() && f.present_swapchain_id.has_value() &&
        *f.capture_swapchain_id != *f.present_swapchain_id) {
        r.add_diagnostic("G7_SWAPCHAIN_MISMATCH",
                         std::format("present {} was captured from swapchain {} but its completion was reported for "
                                     "swapchain {}",
                                     f.present_index, *f.capture_swapchain_id, *f.present_swapchain_id));
    }
    if (!f.capture_png_path.empty()) {
        r.add_evidence("capture.png", f.capture_png_path);
    }
    if (!f.capture_skip_reason.empty()) {
        r.add_evidence("capture.skip_reason", f.capture_skip_reason);
        r.add_diagnostic("G7_CAPTURE_SKIPPED",
                         std::format("the presentation-boundary capture was skipped: {}", f.capture_skip_reason));
    }
    if (f.present_completed.has_value() && !*f.present_completed) {
        r.add_diagnostic("G7_PRESENT_NOT_COMPLETED",
                         "the captured present never completed (no on_present_completed for that present)");
    }
    if (f.device_removed_reason != 0 && !f.device_removed) {
        r.add_diagnostic("G7_DEVICE_REMOVED",
                         std::format("the device was removed (reason 0x{:08X})",
                                     static_cast<std::uint32_t>(f.device_removed_reason)));
    }
    if (f.present_hresult != 0) {
        r.add_diagnostic("G7_PRESENT_FAILED", std::format("Present returned 0x{:08X}, not S_OK",
                                                          static_cast<std::uint32_t>(f.present_hresult)));
    }
    if (f.device_removed) {
        r.add_diagnostic("G7_DEVICE_REMOVED", "the device was removed");
    }
    if (f.debug_layer_error_count != 0) {
        r.add_diagnostic("G7_DEBUG_LAYER_ERRORS", std::format("{} debug-layer error(s) observed", f.debug_layer_error_count));
    }
    if (!f.capture.has_value()) {
        r.add_diagnostic("G7_NO_CAPTURE", "no frame was captured at the presentation boundary");
        return finish_gate(std::move(r), {});
    }
    const RgbaImage& img = *f.capture;
    r.add_evidence("capture.width", num(img.width));
    r.add_evidence("capture.height", num(img.height));
    const auto stats = analyze_rgba8(img);
    if (!stats) {
        r.add_diagnostic("G7_CAPTURE_INVALID", std::format("captured image is invalid: {}", stats.error().message));
        return finish_gate(std::move(r), {});
    }
    r.add_evidence("image.fnv1a64", hex_u64(stats->fnv1a64));
    r.add_evidence("image.pixel_count", num(stats->pixel_count));
    r.add_evidence("image.distinct_colors", num(stats->distinct_colors));
    r.add_evidence("image.modal_color_rgba", std::format("0x{:08X}", stats->modal_color_rgba));
    r.add_evidence("image.modal_pixels", num(stats->modal_pixel_count));
    r.add_evidence("image.differing_from_modal", num(stats->differing_from_modal));
    r.add_evidence("image.differing_percent",
                   std::format("{:.4f}", 100.0 * static_cast<double>(stats->differing_from_modal) /
                                             static_cast<double>(stats->pixel_count)));
    r.add_evidence("image.non_uniform", yes_no(stats->non_uniform));
    if (f.reported_fnv1a64.has_value() && *f.reported_fnv1a64 != stats->fnv1a64) {
        r.add_diagnostic("G7_FNV_MISMATCH", std::format("capture provider reported {} but the pixels hash to {}",
                                                        hex_u64(*f.reported_fnv1a64), hex_u64(stats->fnv1a64)));
    }
    if (!stats->non_uniform) {
        r.add_diagnostic("G7_UNIFORM_IMAGE",
                         std::format("captured image is uniform: {} distinct colour(s), {} of {} pixel(s) differ from the modal colour (need >= 1%)",
                                     stats->distinct_colors, stats->differing_from_modal, stats->pixel_count));
    }
    if (f.reference.has_value()) {
        r.add_evidence("reference.tolerance", num(f.per_channel_tolerance));
        const auto diff = diff_rgba8(img, *f.reference, f.per_channel_tolerance);
        if (!diff) {
            r.add_diagnostic("G7_DIFFERENTIAL_ERROR", std::format("differential could not be computed: {}", diff.error().message));
        } else {
            r.add_evidence("reference.max_channel_difference", num(diff->max_channel_difference));
            r.add_evidence("reference.mismatching_pixels", num(diff->mismatching_pixels));
            r.add_evidence("reference.within_tolerance", yes_no(diff->within_tolerance));
            if (!diff->within_tolerance) {
                r.add_diagnostic("G7_DIFFERENTIAL_EXCEEDED",
                                 std::format("{} pixel(s) exceed the per-channel tolerance {} (max channel difference {})",
                                             diff->mismatching_pixels, f.per_channel_tolerance,
                                             diff->max_channel_difference));
            }
        }
    }
    return finish_gate(std::move(r), "valid non-uniform frame captured at the presentation boundary");
}

namespace {

// Records `fault` against the earliest gate of G3..G7 that is not Passed. If all of them passed
// the fault happened after the last gate and is kept in report.fault_after_last_gate.
// The first gate before `idx` that did not pass, as "blocked by <gate>: <state>"; empty if none.
[[nodiscard]] std::string blocked_by(const AppGateReport& report, std::size_t idx) {
    for (std::size_t i = 0; i < idx && i < kGateCount; ++i) {
        if (report.gates[i].state != GateState::Passed) {
            return std::format("blocked by {}: {}", to_string(report.gates[i].id), to_string(report.gates[i].state));
        }
    }
    return {};
}

// `last_applicable` is the last gate of G3..G7 that applies to the guest (G4 for a guest that is not a
// graphics application: its G5..G7 are NotReached for applicability and are never rewritten, W2B-12).
void attribute_guest_fault(AppGateReport& report, const GuestFaultFacts& fault, std::size_t last_applicable) {
    constexpr std::size_t kFirst = static_cast<std::size_t>(GateId::G3);
    constexpr std::size_t kLast = static_cast<std::size_t>(GateId::G7);
    // Report-level record first: the fault is never dropped, even when no gate can hold it.
    report.guest_fault = fault;
    for (std::size_t i = kFirst; i <= last_applicable; ++i) {
        if (report.gates[i].state == GateState::Passed) {
            continue;
        }
        GateResult r = report.gates[i];
        const std::string code = std::format("0x{:08X}", fault.fault_code);
        const std::string address = hex_u64(fault.address);
        const GateDiagnostic fault_diag{"GUEST_FAULT", std::format("guest fault {} at {}: {}", code, address, fault.description),
                                        {}, {}};
        if (r.state != GateState::Failed) {
            r = GateResult{};
            r.id = static_cast<GateId>(i);
            r.state = GateState::Failed;
            r.summary = std::format("guest fault {} at {} before this gate passed: {}", code, address,
                                    fault.description);
            r.diagnostics.push_back(fault_diag);
        } else {
            // The gate failed its own checks too, but the fault is the real cause (e.g. no device was
            // created because the guest faulted first): it leads, and the summary names it (W2B-15).
            r.diagnostics.insert(r.diagnostics.begin(), fault_diag);
            r.summary = std::format("guest fault {} at {} before this gate passed: {} ({} further check(s) failed: {})",
                                    code, address, fault.description, failed_check_sum(r.diagnostics) - 1u,
                                    failed_check_codes(std::vector<GateDiagnostic>(r.diagnostics.begin() + 1,
                                                                                    r.diagnostics.end())));
        }
        const auto add_once = [&r](const char* key, const std::string& value) {
            for (const auto& kv : r.evidence) {
                if (kv.first == key && kv.second == value) {
                    return;  // G3 already records the same fault in its own evidence
                }
            }
            r.add_evidence(key, value);
        };
        add_once("fault.code", code);
        add_once("fault.address", address);
        add_once("fault.description", fault.description);
        report.record(std::move(r));  // sequencing rule still applies (a blocked gate stays NotReached)
        if (report.gates[i].state == GateState::Failed) {
            report.guest_fault_gate = std::string{to_string(static_cast<GateId>(i))};
        } else {
            report.guest_fault_gate = "unattributed (" + blocked_by(report, i) + ")";
        }
        return;
    }
    if (last_applicable < kLast) {
        // Every applicable gate passed; the rest do not apply. Not "after the first valid frame".
        report.guest_fault_gate = "after_last_applicable_gate";
        return;
    }
    report.fault_after_last_gate = fault;
    report.guest_fault_gate = "after_last_gate";
}

// WP-G3 (W2B-6): stranded guest threads are recorded like a fault: GUEST_THREADS_STRANDED on the
// earliest applicable gate of G3..G7 that is not Passed (it becomes Failed if it was NotReached and
// is not blocked), or report-level only ("after_last_gate" / "after_last_applicable_gate") when the
// applicable gates all passed. The report fields stranded_threads / providers_leaked are set in
// every case.
void attribute_stranded_threads(AppGateReport& report, std::size_t stranded, bool providers_leaked,
                                std::string_view exit_reason, std::size_t last_applicable) {
    constexpr std::size_t kFirst = static_cast<std::size_t>(GateId::G3);
    constexpr std::size_t kLast = static_cast<std::size_t>(GateId::G7);
    report.stranded_threads = stranded;
    report.providers_leaked = providers_leaked;
    const std::string message = std::format(
        "{} guest thread(s) could not be cancelled when the run ended{}; they were left running (never "
        "terminated){}",
        stranded, exit_reason.empty() ? std::string{} : std::format(" (exit reason {})", exit_reason),
        providers_leaked ? "; the guest runtime, window provider, DXGI bridge and capture sink were deliberately "
                           "leaked for the life of the host process and later gate runs in it are refused"
                         : "");
    for (std::size_t i = kFirst; i <= last_applicable; ++i) {
        if (report.gates[i].state == GateState::Passed) {
            continue;
        }
        GateResult r = report.gates[i];
        if (r.state != GateState::Failed) {
            r = GateResult{};
            r.id = static_cast<GateId>(i);
            r.state = GateState::Failed;
            r.summary = std::format("{} guest thread(s) stranded before this gate passed", stranded);
        }
        r.add_diagnostic("GUEST_THREADS_STRANDED", message);
        r.add_evidence("run.stranded_threads", num(stranded));
        r.add_evidence("run.providers_leaked", yes_no(providers_leaked));
        report.record(std::move(r));  // sequencing rule still applies (a blocked gate stays NotReached)
        if (report.gates[i].state == GateState::Failed) {
            report.stranded_threads_gate = std::string{to_string(static_cast<GateId>(i))};
        } else {
            report.stranded_threads_gate = "unattributed (" + blocked_by(report, i) + ")";
        }
        return;
    }
    report.stranded_threads_gate = last_applicable < kLast ? "after_last_applicable_gate" : "after_last_gate";
}

// Replaces the NotReached results of G2..G7 ("not evaluated", "no guest run observed", "no ...
// facts") by the real reason when an earlier gate FAILED (the evaluator alone cannot know it).
// A gate behind a gate that is merely NotReached keeps its own reason (e.g. G6/G7 of a console
// guest: "not a graphics application ...").
void explain_blocked_gates(AppGateReport& report) {
    for (std::size_t i = static_cast<std::size_t>(GateId::G2); i <= static_cast<std::size_t>(GateId::G7); ++i) {
        if (report.gates[i].state != GateState::NotReached) {
            continue;
        }
        for (std::size_t k = 0; k < i; ++k) {
            if (report.gates[k].state == GateState::Passed) {
                continue;
            }
            if (report.gates[k].state == GateState::Failed) {
                report.gates[i] = make_not_reached(static_cast<GateId>(i), blocked_by(report, i));
            }
            break;
        }
    }
}

}  // namespace

void AppCompatGate::complete_report(AppGateReport& report, const GuestRunObserver* observer) {
    if (observer == nullptr) {
        constexpr std::string_view kReason = "no guest run observed (guest execution is not part of phase 1)";
        for (std::size_t i = static_cast<std::size_t>(GateId::G3); i <= static_cast<std::size_t>(GateId::G7); ++i) {
            report.record(make_not_reached(static_cast<GateId>(i), std::string(kReason)));
        }
        explain_blocked_gates(report);
    } else {
        // The observer-level fault is authoritative; entry->fault is the legacy location.
        std::optional<GuestFaultFacts> fault = observer->fault;
        if (!fault && observer->entry && observer->entry->fault) {
            fault = observer->entry->fault;
        }
        std::optional<EntryFacts> entry = observer->entry;
        if (entry && fault) {
            entry->fault = fault;  // G3's rule "fault before the first service event" sees it
        }
        // A guest run was observed: an absent fact set is named, never "no guest run observed".
        const auto absent = [](GateResult r, std::string_view what) {
            if (r.state == GateState::NotReached) {
                r.summary = std::format("the observed guest run produced no {} facts", what);
            }
            return r;
        };
        report.record(absent(evaluate_g3(entry), "entry"));
        report.record(absent(evaluate_g4(observer->services), "service"));
        const auto graphics_gate = [&](GateResult r) {
            if (r.state == GateState::NotReached) {
                r.summary = !observer->graphics_absent_reason.empty()
                                ? observer->graphics_absent_reason
                                : std::format("the observed guest run produced no {} facts",
                                              r.id == GateId::G5 ? "graphics" : (r.id == GateId::G6 ? "pipeline" : "frame"));
            }
            // Adapter policy evidence on every graphics gate (G5 records it itself).
            if (observer->graphics.has_value() && r.id != GateId::G5 && r.state != GateState::NotReached) {
                r.add_evidence("adapter.class", observer->graphics->software_adapter ? "software" : "hardware");
            }
            return r;
        };
        report.record(graphics_gate(evaluate_g5(observer->graphics)));
        report.record(graphics_gate(evaluate_g6(observer->pipeline)));
        report.record(graphics_gate(evaluate_g7(observer->frame)));
        explain_blocked_gates(report);
        // G5..G7 do not apply to a guest that is not a graphics application (no graphics facts at all
        // and a stated reason): a fault or stranded threads are never attributed to them (W2B-12).
        const bool graphics_applicable = observer->graphics_absent_reason.empty() || observer->graphics.has_value() ||
                                         observer->pipeline.has_value() || observer->frame.has_value();
        const std::size_t last_applicable =
            static_cast<std::size_t>(graphics_applicable ? GateId::G7 : GateId::G4);
        if (fault) {
            attribute_guest_fault(report, *fault, last_applicable);
        }
        // W2B-13: report-level verdict, independent of which gate (if any) holds the fault.
        const std::string_view exit_reason =
            !observer->exit_reason.empty() ? std::string_view{observer->exit_reason}
                                           : (entry ? std::string_view{entry->exit_reason} : std::string_view{});
        report.guest_ended_by_fault = fault.has_value() || exit_reason == "UnhandledFault";
        if (observer->stranded_threads != 0u) {
            attribute_stranded_threads(report, observer->stranded_threads, observer->providers_leaked,
                                       observer->exit_reason, last_applicable);
        } else {
            report.providers_leaked = observer->providers_leaked;
        }
        // An attribution may have turned a NotReached gate into Failed: the gates behind it now name it.
        explain_blocked_gates(report);
        if (observer->graphics.has_value() && observer->graphics->software_adapter &&
            observer->graphics->software_adapter_allowed) {
            report.software_rasterized = true;
        }
    }
    for (const GateId id : {GateId::G8, GateId::G9, GateId::G10}) {
        report.record(make_not_reached(id, "not part of M11-A"));
    }
    report.finish();
}

// ========================================================================================
// Report writer
// ========================================================================================

std::string report_to_json(const AppGateReport& report) {
    std::string o;
    o += "{\n";
    o += "  \"schema\": \"pz.app_gate_report/1\",\n";
    o += "  \"input_path\": " + json::quote(report.input_path) + ",\n";
    o += "  \"manifest_path\": " + json::quote(report.manifest_path) + ",\n";
    o += "  \"runtime_baseline_commit\": " + json::quote(report.runtime_baseline_commit) + ",\n";
    o += "  \"started_utc\": " + json::quote(report.started_utc) + ",\n";
    o += "  \"finished_utc\": " + json::quote(report.finished_utc) + ",\n";
    o += std::format("  \"all_evaluated_gates_passed\": {},\n", report.all_evaluated_gates_passed() ? "true" : "false");
    o += "  \"highest_passed_gate\": ";
    if (const auto highest = report.highest_passed_gate()) {
        o += json::quote(to_string(*highest));
    } else {
        o += "null";
    }
    o += ",\n";
    o += "  \"fault_after_last_gate\": ";
    if (report.fault_after_last_gate) {
        const GuestFaultFacts& f = *report.fault_after_last_gate;
        o += "{\"code\": " + json::quote(std::format("0x{:08X}", f.fault_code)) +
             ", \"address\": " + json::quote(hex_u64(f.address)) +
             ", \"description\": " + json::quote(f.description) + "}";
    } else {
        o += "null";
    }
    o += ",\n";
    o += "  \"guest_fault\": ";
    if (report.guest_fault) {
        const GuestFaultFacts& f = *report.guest_fault;
        o += "{\"code\": " + json::quote(std::format("0x{:08X}", f.fault_code)) +
             ", \"address\": " + json::quote(hex_u64(f.address)) +
             ", \"description\": " + json::quote(f.description) +
             ", \"attributed_to\": " + json::quote(report.guest_fault_gate) + "}";
    } else {
        o += "null";
    }
    o += ",\n";
    o += std::format("  \"guest_executed\": {},\n", report.guest_executed ? "true" : "false");
    o += std::format("  \"guest_ended_by_fault\": {},\n", report.guest_ended_by_fault ? "true" : "false");
    o += std::string{"  \"run_classification\": "} + (report.diagnostic_run() ? "\"diagnostic\"" : "\"standard\"") + ",\n";
    o += "  \"diagnostic_marker\": ";
    o += report.diagnostic_run() ? json::quote(report.diagnostic_marker) : std::string{"null"};
    o += ",\n";
    o += std::format("  \"stranded_threads\": {},\n", report.stranded_threads);
    o += std::format("  \"providers_leaked\": {},\n", report.providers_leaked ? "true" : "false");
    o += "  \"stranded_threads_attributed_to\": ";
    o += report.stranded_threads != 0u ? json::quote(report.stranded_threads_gate) : std::string{"null"};
    o += ",\n";
    o += std::format("  \"software_rasterized\": {},\n", report.software_rasterized ? "true" : "false");
    o += std::format("  \"gates_passed\": {},\n", report.count(GateState::Passed));
    o += std::format("  \"gates_failed\": {},\n", report.count(GateState::Failed));
    o += std::format("  \"gates_not_reached\": {},\n", report.count(GateState::NotReached));
    // Failed checks as they happened: a record that stands for unlisted checks ("N more not listed") counts all
    // of them, so these are never smaller than what the gates' diagnostic arrays list.
    o += std::format("  \"failed_checks\": {{\"total\": {}, \"per_gate\": {{", report.failed_check_total());
    {
        bool first = true;
        for (const auto& [id, n] : report.failed_check_counts()) {
            o += std::format("{}{}: {}", first ? "" : ", ", json::quote(to_string(id)), n);
            first = false;
        }
    }
    o += "}},\n";
    o += "  \"gates\": [\n";
    for (std::size_t i = 0; i < report.gates.size(); ++i) {
        const GateResult& g = report.gates[i];
        o += "    {\n";
        o += "      \"id\": " + json::quote(to_string(g.id)) + ",\n";
        o += "      \"state\": " + json::quote(to_string(g.state)) + ",\n";
        o += "      \"summary\": " + json::quote(g.summary) + ",\n";
        o += "      \"evidence\": [";
        for (std::size_t k = 0; k < g.evidence.size(); ++k) {
            o += k == 0 ? "\n" : ",\n";
            o += "        {\"key\": " + json::quote(g.evidence[k].first) + ", \"value\": " +
                 json::quote(g.evidence[k].second) + "}";
        }
        o += g.evidence.empty() ? "],\n" : "\n      ],\n";
        o += "      \"diagnostics\": [";
        for (std::size_t k = 0; k < g.diagnostics.size(); ++k) {
            const GateDiagnostic& d = g.diagnostics[k];
            o += k == 0 ? "\n" : ",\n";
            o += "        {\"code\": " + json::quote(d.code) + ", \"message\": " + json::quote(d.message) +
                 ", \"module\": " + json::quote(d.module) + ", \"symbol\": " + json::quote(d.symbol) + "}";
        }
        o += g.diagnostics.empty() ? "]\n" : "\n      ]\n";
        o += i + 1 < report.gates.size() ? "    },\n" : "    }\n";
    }
    o += "  ]\n}\n";
    return o;
}

core::Status write_report_json(const std::filesystem::path& path, const AppGateReport& report) noexcept {
    try {
        const std::string text = report_to_json(report);
        std::error_code ec;
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return fail(ErrorCategory::PlatformWin32, "cannot open report output file");
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            return fail(ErrorCategory::PlatformWin32, "failed writing report output file");
        }
        return {};
    } catch (const std::exception&) {
        return fail(ErrorCategory::PlatformWin32, "error writing report");
    }
}

}  // namespace pz::app
