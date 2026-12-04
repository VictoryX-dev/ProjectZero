// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/core/log.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

namespace pz::core {

namespace {

template <std::size_t N>
void copy_bounded(std::array<char, N>& dst, std::string_view src) noexcept {
    static_assert(N > 0);
    const std::size_t copy_len = std::min(src.size(), N - 1);
    if (copy_len > 0) {
        std::memcpy(dst.data(), src.data(), copy_len);
    }
    dst[copy_len] = '\0';
}

struct DiagnosticsState {
    std::atomic<LogLevel> min_level{LogLevel::Off};
    std::atomic<bool> initialized{false};
    std::mutex sink_mutex{};
    std::shared_ptr<ILogSink> sink{};
};

DiagnosticsState& diagnostics_state() noexcept {
    static DiagnosticsState state{};
    return state;
}

}  // namespace

MemoryRingLogSink::MemoryRingLogSink(std::size_t capacity) : entries_(capacity) {}

void MemoryRingLogSink::write(const LogRecord& record) noexcept {
    std::scoped_lock lock(mutex_);
    ++total_written_;
    if (entries_.empty()) {
        return;
    }

    StoredRecord& slot = entries_[write_index_];
    slot.timestamp = record.timestamp;
    slot.level = record.level;
    slot.thread_id = record.thread_id;
    slot.error_code = record.error_code;
    slot.location = record.location;
    copy_bounded(slot.subsystem, record.subsystem);
    copy_bounded(slot.message, record.message);

    write_index_ = (write_index_ + 1) % entries_.size();
    if (count_ < entries_.size()) {
        ++count_;
    }
}

std::size_t MemoryRingLogSink::total_written() const noexcept {
    std::scoped_lock lock(mutex_);
    return total_written_;
}

std::size_t MemoryRingLogSink::size() const noexcept {
    std::scoped_lock lock(mutex_);
    return count_;
}

std::size_t MemoryRingLogSink::capacity() const noexcept {
    return entries_.size();
}

void MemoryRingLogSink::clear() noexcept {
    std::scoped_lock lock(mutex_);
    write_index_ = 0;
    count_ = 0;
    total_written_ = 0;
}

Status DiagnosticsSystem::initialize(
    LogLevel min_level,
    std::shared_ptr<ILogSink> sink) noexcept {
    auto& state = diagnostics_state();
    std::shared_ptr<ILogSink> previous_sink;
    {
        std::scoped_lock lock(state.sink_mutex);
        previous_sink = std::exchange(state.sink, std::move(sink));
        state.min_level.store(min_level, std::memory_order_relaxed);
        state.initialized.store(true, std::memory_order_release);
    }
    if (previous_sink) {
        previous_sink->flush();
    }
    return Status{};
}

void DiagnosticsSystem::shutdown() noexcept {
    auto& state = diagnostics_state();
    std::shared_ptr<ILogSink> previous_sink;
    {
        std::scoped_lock lock(state.sink_mutex);
        state.initialized.store(false, std::memory_order_release);
        state.min_level.store(LogLevel::Off, std::memory_order_relaxed);
        previous_sink = std::move(state.sink);
    }
    if (previous_sink) {
        previous_sink->flush();
    }
}

bool DiagnosticsSystem::is_initialized() noexcept {
    return diagnostics_state().initialized.load(std::memory_order_acquire);
}

void DiagnosticsSystem::set_min_level(LogLevel level) noexcept {
    diagnostics_state().min_level.store(level, std::memory_order_relaxed);
}

LogLevel DiagnosticsSystem::min_level() noexcept {
    return diagnostics_state().min_level.load(std::memory_order_relaxed);
}

bool DiagnosticsSystem::should_log(LogLevel level) noexcept {
    if (level == LogLevel::Off) {
        return false;
    }
    auto& state = diagnostics_state();
    const LogLevel threshold = state.min_level.load(std::memory_order_relaxed);
    if (threshold == LogLevel::Off ||
        static_cast<std::uint8_t>(level) < static_cast<std::uint8_t>(threshold)) {
        return false;
    }
    return state.initialized.load(std::memory_order_relaxed);
}

void DiagnosticsSystem::log(
    LogLevel level,
    std::string_view subsystem,
    std::string_view message,
    std::uint32_t error_code,
    std::source_location loc) noexcept {
    if (!should_log(level)) {
        return;
    }

    auto& state = diagnostics_state();
    std::shared_ptr<ILogSink> local_sink;
    {
        std::scoped_lock lock(state.sink_mutex);
        if (!state.initialized.load(std::memory_order_acquire)) {
            return;
        }
        local_sink = state.sink;
    }

    if (!local_sink) {
        return;
    }

    const LogRecord record{
        .timestamp = MonotonicClock::now(),
        .level = level,
        .thread_id = static_cast<std::uint32_t>(GetCurrentThreadId()),
        .error_code = error_code,
        .subsystem = subsystem,
        .message = message,
        .location = loc,
    };
    local_sink->write(record);
}

}  // namespace pz::core
