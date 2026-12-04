// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

#include "pz/core/error.hpp"

namespace pz::core {

enum class TargetConsoleProfile : std::uint8_t {
    SeriesX = 0,
    SeriesS = 1,
};

enum class LogLevel : std::uint8_t {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4,
    Fatal = 5,
    Off = 6,
};

class ConfigStore {
public:
    Status parse_text(std::string_view key_value_text);
    void set_string(std::string key, std::string value);
    void set_bool(std::string key, bool value);
    void set_u64(std::string key, std::uint64_t value);

    [[nodiscard]] Result<std::string_view> get_string(std::string_view key) const noexcept;
    [[nodiscard]] Result<bool> get_bool(std::string_view key) const noexcept;
    [[nodiscard]] Result<std::uint64_t> get_u64(std::string_view key) const noexcept;
    [[nodiscard]] bool contains(std::string_view key) const noexcept;
    void clear() noexcept;

private:
    std::map<std::string, std::string, std::less<>> entries_{};
};

struct RuntimeConfig {
    TargetConsoleProfile profile{TargetConsoleProfile::SeriesX};
    LogLevel min_log_level{LogLevel::Info};
    bool enable_diagnostics{true};
    bool enable_experimental_command_ir{false};

    // Reads optional keys (canonical: "profile", "min_log_level", "enable_diagnostics",
    // "enable_experimental_command_ir") and validates any present values strictly.
    [[nodiscard]] static Result<RuntimeConfig> from_store(const ConfigStore& store) noexcept;
};

}  // namespace pz::core
