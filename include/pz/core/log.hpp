// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <source_location>
#include <string_view>
#include <vector>

#include "pz/core/config.hpp"
#include "pz/core/error.hpp"
#include "pz/core/time.hpp"

namespace pz::core {

struct LogRecord {
    Timestamp timestamp{};
    LogLevel level{LogLevel::Info};
    std::uint32_t thread_id{0};
    std::uint32_t error_code{0};
    std::string_view subsystem{};
    std::string_view message{};
    std::source_location location{};
};

class ILogSink {
public:
    virtual ~ILogSink() = default;
    virtual void write(const LogRecord& record) noexcept = 0;
    virtual void flush() noexcept {}
};

class MemoryRingLogSink final : public ILogSink {
public:
    explicit MemoryRingLogSink(std::size_t capacity = 256);
    void write(const LogRecord& record) noexcept override;
    [[nodiscard]] std::size_t total_written() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept;
    void clear() noexcept;

private:
    struct StoredRecord {
        Timestamp timestamp{};
        LogLevel level{LogLevel::Info};
        std::uint32_t thread_id{0};
        std::uint32_t error_code{0};
        std::source_location location{};
        std::array<char, 64> subsystem{};
        std::array<char, 512> message{};
    };

    mutable std::mutex mutex_{};
    std::vector<StoredRecord> entries_{};
    std::size_t write_index_{0};
    std::size_t count_{0};
    std::size_t total_written_{0};
};

class DiagnosticsSystem {
public:
    static Status initialize(
        LogLevel min_level = LogLevel::Info,
        std::shared_ptr<ILogSink> sink = nullptr) noexcept;
    static void shutdown() noexcept;
    [[nodiscard]] static bool is_initialized() noexcept;

    static void set_min_level(LogLevel level) noexcept;
    [[nodiscard]] static LogLevel min_level() noexcept;
    [[nodiscard]] static bool should_log(LogLevel level) noexcept;

    static void log(
        LogLevel level,
        std::string_view subsystem,
        std::string_view message,
        std::uint32_t error_code = 0,
        std::source_location loc = std::source_location::current()) noexcept;
};

}  // namespace pz::core
