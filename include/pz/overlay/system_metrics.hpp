// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace pz::overlay {

// A telemetry value. `value` is only meaningful when `available` is true. `note` is the source of
// the value when available and the reason it is missing when not (a string with static storage).
// A metric without a real source is never estimated or invented.
template <typename T>
struct Metric {
    T value{};
    bool available{false};
    std::string_view note{"not sampled yet"};
};

struct SystemMetricsSnapshot {
    std::uint64_t sequence{0};  // number of completed samples; 0 until the first one finishes

    Metric<double> gpu_utilization_percent{};  // PDH "\GPU Engine(*)\Utilization Percentage"
    Metric<std::uint64_t> vram_usage_bytes{};  // IDXGIAdapter3::QueryVideoMemoryInfo (LOCAL)
    Metric<std::uint64_t> vram_budget_bytes{};
    Metric<double> cpu_utilization_percent{};          // GetSystemTimes, all logical processors
    Metric<double> process_cpu_percent{};              // GetProcessTimes, share of total CPU capacity
    Metric<std::uint64_t> ram_used_bytes{};            // GlobalMemoryStatusEx
    Metric<std::uint64_t> ram_total_bytes{};
    Metric<std::uint64_t> process_working_set_bytes{};  // GetProcessMemoryInfo
    Metric<std::uint64_t> process_commit_bytes{};       // GetProcessMemoryInfo (PrivateUsage)

    // No vendor telemetry source is wired in this build: always unavailable.
    Metric<double> gpu_temperature_c{};
    Metric<double> cpu_temperature_c{};
    Metric<double> power_draw_w{};
    Metric<double> fan_rpm{};
};

struct SystemMetricsConfig {
    double sample_hz{2.0};
    // Packed LUID (HighPart << 32 | LowPart) of the adapter to query for VRAM and GPU utilization.
    // When empty the first hardware adapter is used.
    std::optional<std::uint64_t> adapter_luid{};
};

// Samples on its own background thread; nothing runs on the caller's (render) thread except the
// short copy in snapshot(). The thread is joined on destruction.
class SystemMetricsSampler {
public:
    explicit SystemMetricsSampler(const SystemMetricsConfig& config = {});
    ~SystemMetricsSampler();

    SystemMetricsSampler(const SystemMetricsSampler&) = delete;
    SystemMetricsSampler& operator=(const SystemMetricsSampler&) = delete;

    [[nodiscard]] SystemMetricsSnapshot snapshot() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pz::overlay
