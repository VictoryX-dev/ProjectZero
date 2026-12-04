// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/core/config.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pz::core {

namespace {

constexpr bool is_ascii_space(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\v' || ch == '\f';
}

constexpr char ascii_tolower(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

constexpr std::string_view trim_ascii(std::string_view sv) noexcept {
    std::size_t first = 0;
    while (first < sv.size() && is_ascii_space(sv[first])) {
        ++first;
    }
    std::size_t last = sv.size();
    while (last > first && is_ascii_space(sv[last - 1])) {
        --last;
    }
    return sv.substr(first, last - first);
}

constexpr bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_tolower(a[i]) != ascii_tolower(b[i])) {
            return false;
        }
    }
    return true;
}

bool key_has_whitespace(std::string_view key) noexcept {
    for (char ch : key) {
        if (is_ascii_space(ch)) {
            return true;
        }
    }
    return false;
}

Result<TargetConsoleProfile> parse_profile(std::string_view raw) noexcept {
    if (iequals_ascii(raw, "series_x") || iequals_ascii(raw, "seriesx") ||
        iequals_ascii(raw, "xbox_series_x")) {
        return TargetConsoleProfile::SeriesX;
    }
    if (iequals_ascii(raw, "series_s") || iequals_ascii(raw, "seriess") ||
        iequals_ascii(raw, "xbox_series_s")) {
        return TargetConsoleProfile::SeriesS;
    }
    return std::unexpected(
        Error::make(ErrorCategory::ConfigError, "invalid target console profile"));
}

Result<LogLevel> parse_log_level(std::string_view raw) noexcept {
    if (iequals_ascii(raw, "trace")) {
        return LogLevel::Trace;
    }
    if (iequals_ascii(raw, "debug")) {
        return LogLevel::Debug;
    }
    if (iequals_ascii(raw, "info")) {
        return LogLevel::Info;
    }
    if (iequals_ascii(raw, "warn") || iequals_ascii(raw, "warning")) {
        return LogLevel::Warn;
    }
    if (iequals_ascii(raw, "error")) {
        return LogLevel::Error;
    }
    if (iequals_ascii(raw, "fatal")) {
        return LogLevel::Fatal;
    }
    if (iequals_ascii(raw, "off")) {
        return LogLevel::Off;
    }
    return std::unexpected(Error::make(ErrorCategory::ConfigError, "invalid log level"));
}

std::string_view find_first_present_key(
    const ConfigStore& store,
    std::initializer_list<std::string_view> candidates) noexcept {
    for (std::string_view key : candidates) {
        if (store.contains(key)) {
            return key;
        }
    }
    return {};
}

}  // namespace

Status ConfigStore::parse_text(std::string_view key_value_text) {
    std::vector<std::pair<std::string, std::string>> parsed;

    std::size_t pos = 0;
    while (pos <= key_value_text.size()) {
        const std::size_t nl = key_value_text.find('\n', pos);
        const std::string_view raw_line =
            (nl == std::string_view::npos) ? key_value_text.substr(pos)
                                           : key_value_text.substr(pos, nl - pos);

        const std::size_t hash_pos = raw_line.find('#');
        const std::string_view without_comment =
            (hash_pos == std::string_view::npos) ? raw_line : raw_line.substr(0, hash_pos);

        const std::string_view line = trim_ascii(without_comment);
        if (!line.empty()) {
            const std::size_t eq_pos = line.find('=');
            if (eq_pos == std::string_view::npos) {
                return std::unexpected(Error::make(
                    ErrorCategory::ConfigError, "malformed config line: missing '='"));
            }

            const std::string_view key = trim_ascii(line.substr(0, eq_pos));
            const std::string_view value = trim_ascii(line.substr(eq_pos + 1));

            if (key.empty() || key_has_whitespace(key)) {
                return std::unexpected(
                    Error::make(ErrorCategory::ConfigError, "malformed config key"));
            }
            if (value.empty()) {
                return std::unexpected(
                    Error::make(ErrorCategory::ConfigError, "malformed config line: empty value"));
            }

            parsed.emplace_back(std::string{key}, std::string{value});
        }

        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }

    for (auto& [k, v] : parsed) {
        entries_.insert_or_assign(std::move(k), std::move(v));
    }
    return Status{};
}

void ConfigStore::set_string(std::string key, std::string value) {
    entries_.insert_or_assign(std::move(key), std::move(value));
}

void ConfigStore::set_bool(std::string key, bool value) {
    entries_.insert_or_assign(std::move(key), value ? std::string{"true"} : std::string{"false"});
}

void ConfigStore::set_u64(std::string key, std::uint64_t value) {
    entries_.insert_or_assign(std::move(key), std::to_string(value));
}

Result<std::string_view> ConfigStore::get_string(std::string_view key) const noexcept {
    const auto it = entries_.find(key);
    if (it == entries_.end()) {
        return std::unexpected(Error::make(ErrorCategory::ConfigError, "config key not found"));
    }
    return std::string_view{it->second};
}

Result<bool> ConfigStore::get_bool(std::string_view key) const noexcept {
    const auto raw = get_string(key);
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    const std::string_view v = trim_ascii(raw.value());
    if (iequals_ascii(v, "true") || iequals_ascii(v, "1") || iequals_ascii(v, "yes") ||
        iequals_ascii(v, "on")) {
        return true;
    }
    if (iequals_ascii(v, "false") || iequals_ascii(v, "0") || iequals_ascii(v, "no") ||
        iequals_ascii(v, "off")) {
        return false;
    }
    return std::unexpected(
        Error::make(ErrorCategory::ConfigError, "invalid boolean config value"));
}

Result<std::uint64_t> ConfigStore::get_u64(std::string_view key) const noexcept {
    const auto raw = get_string(key);
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    std::string_view v = trim_ascii(raw.value());
    if (v.empty()) {
        return std::unexpected(
            Error::make(ErrorCategory::ConfigError, "empty unsigned integer config value"));
    }

    int base = 10;
    if (v.size() >= 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
        base = 16;
        v.remove_prefix(2);
        if (v.empty()) {
            return std::unexpected(
                Error::make(ErrorCategory::ConfigError, "invalid hex integer config value"));
        }
    }

    std::uint64_t parsed = 0;
    const char* const begin = v.data();
    const char* const end = v.data() + v.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, base);
    if (ec != std::errc{} || ptr != end) {
        return std::unexpected(
            Error::make(ErrorCategory::ConfigError, "invalid unsigned integer config value"));
    }
    return parsed;
}

bool ConfigStore::contains(std::string_view key) const noexcept {
    return entries_.find(key) != entries_.end();
}

void ConfigStore::clear() noexcept {
    entries_.clear();
}

Result<RuntimeConfig> RuntimeConfig::from_store(const ConfigStore& store) noexcept {
    RuntimeConfig cfg{};

    if (const std::string_view key = find_first_present_key(
            store, {"profile", "target_console_profile", "console.profile", "console_profile"});
        !key.empty()) {
        const auto val = store.get_string(key);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        const auto parsed = parse_profile(trim_ascii(val.value()));
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        cfg.profile = parsed.value();
    }

    if (const std::string_view key = find_first_present_key(
            store, {"min_log_level", "log_level", "log.level", "diagnostics.min_log_level"});
        !key.empty()) {
        const auto val = store.get_string(key);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        const auto parsed = parse_log_level(trim_ascii(val.value()));
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        cfg.min_log_level = parsed.value();
    }

    if (const std::string_view key =
            find_first_present_key(store, {"enable_diagnostics", "diagnostics.enable"});
        !key.empty()) {
        const auto val = store.get_bool(key);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        cfg.enable_diagnostics = val.value();
    }

    if (const std::string_view key = find_first_present_key(
            store, {"enable_experimental_command_ir", "graphics.experimental_command_ir"});
        !key.empty()) {
        const auto val = store.get_bool(key);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        cfg.enable_experimental_command_ir = val.value();
    }

    return cfg;
}

}  // namespace pz::core
