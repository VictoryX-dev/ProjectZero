// SPDX-License-Identifier: GPL-3.0-or-later
// MicrosoftGame.config reader (console_title.hpp). Adapted to C++ from ReVIctory (GPL-3.0-or-later,
// commit 22c60db, crates/victory-hle/src/runtime.rs).

#include "pz/abi/console_title.hpp"

#include <charconv>
#include <cstddef>
#include <fstream>
#include <system_error>
#include <utility>
#include <vector>

namespace pz::abi {

namespace {

constexpr std::uintmax_t kMaxManifestBytes = 1u << 20;

constexpr bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && is_space(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && is_space(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

// runtime.rs `tag_end`: where the tag that starts `text` ends, past its '>'; a '>' inside a quoted
// attribute value belongs to the value.
std::optional<std::size_t> tag_end(std::string_view text) noexcept {
    char quote = 0;
    for (std::size_t at = 0; at < text.size(); ++at) {
        const char c = text[at];
        if (quote == 0) {
            if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '>') {
                return at + 1u;
            }
        } else if (c == quote) {
            quote = 0;
        }
    }
    return std::nullopt;
}

// runtime.rs `field_text`: the trimmed text of an element up to its first child or its end; comments
// inside it are skipped (a generator may write <TitleId><!-- generated -->0123ABCD</TitleId>).
std::string field_text(std::string_view rest) {
    std::string out;
    for (;;) {
        const std::size_t open = rest.find('<');
        if (open == std::string_view::npos) {
            out.append(rest);
            break;
        }
        out.append(rest.substr(0, open));
        const std::string_view from = rest.substr(open);
        if (!from.starts_with("<!--")) {
            break;  // a child element, a closing tag or anything else ends the text
        }
        const std::size_t end = from.find("-->");
        if (end == std::string_view::npos) {
            break;
        }
        rest = from.substr(end + 3u);
    }
    return std::string{trim(out)};
}

void replace_all(std::string& s, std::string_view what, std::string_view with) {
    for (std::size_t at = 0; (at = s.find(what, at)) != std::string::npos; at += with.size()) {
        s.replace(at, what.size(), with);
    }
}

std::string join(const std::vector<std::string_view>& path) {
    std::string out;
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (i != 0u) {
            out.push_back('/');
        }
        out.append(path[i]);
    }
    return out;
}

// runtime.rs `elements`: each element as its path from the root and its text.
std::vector<std::pair<std::string, std::string>> elements(std::string_view text) {
    std::vector<std::pair<std::string, std::string>> out;
    std::vector<std::string_view> path;
    std::string_view rest = text;
    for (std::size_t open = rest.find('<'); open != std::string_view::npos; open = rest.find('<')) {
        rest = rest.substr(open);
        std::optional<std::size_t> end;
        if (rest.starts_with("<!--")) {
            const std::size_t e = rest.find("-->");
            end = e == std::string_view::npos ? std::nullopt : std::optional<std::size_t>{e + 3u};
        } else if (rest.starts_with("<![CDATA[")) {
            const std::size_t e = rest.find("]]>");
            end = e == std::string_view::npos ? std::nullopt : std::optional<std::size_t>{e + 3u};
        } else {
            end = tag_end(rest);
        }
        if (!end.has_value()) {
            break;
        }
        const std::string_view tag = rest.substr(1u, *end - 2u);
        rest = rest.substr(*end);
        if (tag.starts_with('!') || tag.starts_with('?')) {
            continue;
        }
        if (tag.starts_with('/')) {
            const std::string_view name = trim(tag.substr(1u));
            for (std::size_t i = path.size(); i-- != 0u;) {
                if (path[i] == name) {
                    path.resize(i);
                    break;
                }
            }
            continue;
        }
        const bool closed = tag.ends_with('/');
        std::string_view name = tag;
        while (name.ends_with('/')) {
            name.remove_suffix(1u);
        }
        name = trim(name);
        for (std::size_t i = 0; i < name.size(); ++i) {
            if (is_space(name[i])) {
                name = name.substr(0, i);  // attributes follow the name
                break;
            }
        }
        path.push_back(name);
        std::string body = field_text(rest);
        replace_all(body, "&lt;", "<");
        replace_all(body, "&gt;", ">");
        replace_all(body, "&quot;", "\"");
        replace_all(body, "&apos;", "'");
        replace_all(body, "&amp;", "&");
        out.emplace_back(join(path), std::move(body));
        if (closed) {
            path.pop_back();
        }
    }
    return out;
}

template <typename T>
std::optional<T> number(std::string_view text, int base) noexcept {
    T value{};
    const char* const first = text.data();
    const char* const last = first + text.size();
    const auto [ptr, ec] = std::from_chars(first, last, value, base);
    if (text.empty() || ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}

}  // namespace

ConsoleTitleManifest parse_console_title_manifest(std::string_view text) {
    const auto all = elements(text);
    const auto get = [&](std::string_view path) -> const std::string* {
        for (const auto& [p, value] : all) {
            if (p == path) {
                return &value;  // the first one, as in the model
            }
        }
        return nullptr;
    };
    ConsoleTitleManifest out{};
    if (const std::string* id = get("Game/TitleId"); id != nullptr) {
        out.title_id = number<std::uint32_t>(*id, 16).value_or(0u);
    }
    if (const std::string* store = get("Game/StoreId"); store != nullptr) {
        out.store_id = *store;
    }
    if (const std::string* mb = get("Game/PersistentLocalStorage/SizeMB"); mb != nullptr) {
        const std::uint64_t megabytes = number<std::uint64_t>(*mb, 10).value_or(0u);
        out.persistent_storage_bytes = megabytes <= (~std::uint64_t{0} >> 20) ? megabytes << 20 : 0u;
    }
    return out;
}

std::optional<ConsoleTitleManifest> load_console_title_manifest(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec) || ec) {
        return std::nullopt;
    }
    const std::uintmax_t size = std::filesystem::file_size(file, ec);
    if (ec || size > kMaxManifestBytes) {
        return std::nullopt;
    }
    std::ifstream in{file, std::ios::binary};
    if (!in) {
        return std::nullopt;
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (in.gcount() != static_cast<std::streamsize>(bytes.size())) {
        return std::nullopt;
    }
    // UTF-16 little endian with a byte-order mark: the fields read here are ASCII, so every code unit
    // outside ASCII becomes '?' (it can only be part of text this reader does not interpret).
    if (bytes.size() >= 2u && static_cast<unsigned char>(bytes[0]) == 0xFFu &&
        static_cast<unsigned char>(bytes[1]) == 0xFEu) {
        std::string narrow;
        narrow.reserve(bytes.size() / 2u);
        for (std::size_t i = 2u; i + 1u < bytes.size(); i += 2u) {
            const auto lo = static_cast<unsigned char>(bytes[i]);
            const auto hi = static_cast<unsigned char>(bytes[i + 1u]);
            narrow.push_back(hi == 0u && lo < 0x80u ? static_cast<char>(lo) : '?');
        }
        bytes = std::move(narrow);
    }
    return parse_console_title_manifest(bytes);
}

}  // namespace pz::abi
