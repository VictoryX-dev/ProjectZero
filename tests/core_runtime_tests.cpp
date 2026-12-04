// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <string_view>

#include "pz/core/config.hpp"
#include "pz/core/cpu_features.hpp"
#include "pz/core/error.hpp"
#include "pz/core/log.hpp"
#include "pz/core/platform_caps.hpp"
#include "pz/core/scope.hpp"
#include "pz/core/time.hpp"

namespace {

using pz::core::CapabilityState;
using pz::core::ConfigStore;
using pz::core::CpuFeatures;
using pz::core::DiagnosticsSystem;
using pz::core::Duration;
using pz::core::Error;
using pz::core::ErrorCategory;
using pz::core::LogLevel;
using pz::core::MemoryRingLogSink;
using pz::core::MonotonicClock;
using pz::core::PlatformCapabilities;
using pz::core::RuntimeConfig;
using pz::core::TargetConsoleProfile;
using pz::core::Timestamp;
using pz::core::UniqueResource;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::make_scope_exit;
using pz::core::platform_capabilities;
using pz::core::query_cpu_features;
using pz::core::query_platform_capabilities;
using pz::core::to_string;

TEST(ScopeTest, ScopeExitRunsMoveAndRelease) {
    int counter = 0;
    {
        auto guard = make_scope_exit([&counter]() noexcept { ++counter; });
        EXPECT_EQ(counter, 0);
    }
    EXPECT_EQ(counter, 1);

    {
        auto guard = make_scope_exit([&counter]() noexcept { ++counter; });
        guard.release();
    }
    EXPECT_EQ(counter, 1);

    {
        auto guard1 = make_scope_exit([&counter]() noexcept { ++counter; });
        auto guard2 = std::move(guard1);
        EXPECT_EQ(counter, 1);
    }
    EXPECT_EQ(counter, 2);
}

TEST(ScopeTest, UniqueResourceMoveAndReset) {
    int freed_value = 0;
    struct IntDeleter {
        int* freed_out{nullptr};
        void operator()(int h) const noexcept {
            if (freed_out != nullptr) {
                *freed_out = h;
            }
        }
    };

    {
        UniqueResource<int, IntDeleter, 0> r1{7, IntDeleter{&freed_value}};
        EXPECT_TRUE(r1.valid());
        EXPECT_EQ(r1.get(), 7);

        auto r2 = std::move(r1);
        EXPECT_FALSE(r1.valid());
        EXPECT_TRUE(r2.valid());
        EXPECT_EQ(r2.get(), 7);
        EXPECT_EQ(freed_value, 0);

        r2.reset(9);
        EXPECT_EQ(freed_value, 7);
        EXPECT_EQ(r2.get(), 9);

        int released = r2.release();
        EXPECT_EQ(released, 9);
        EXPECT_FALSE(r2.valid());
    }
    EXPECT_EQ(freed_value, 7);
}

TEST(ErrorTest, ErrorCategoriesHaveNonEmptyNames) {
    for (ErrorCategory cat : {
             ErrorCategory::None,
             ErrorCategory::InvalidArgument,
             ErrorCategory::ArithmeticOverflow,
             ErrorCategory::AlignmentViolation,
             ErrorCategory::OutOfBounds,
             ErrorCategory::OutOfMemory,
             ErrorCategory::PlatformWin32,
             ErrorCategory::PermissionDenied,
             ErrorCategory::UnsupportedFeature,
             ErrorCategory::InvalidState,
             ErrorCategory::ConfigError,
         }) {
        EXPECT_FALSE(to_string(cat).empty());
    }

    constexpr Error err = Error::make(ErrorCategory::PlatformWin32, "test", 5U);
    EXPECT_EQ(err.category, ErrorCategory::PlatformWin32);
    EXPECT_EQ(err.os_code, 5U);
    EXPECT_EQ(err.message, "test");
}

TEST(CpuFeaturesTest, DetectionSanityAndInvariants) {
    const CpuFeatures queried = query_cpu_features();
    const CpuFeatures& cached = cpu_features();

    EXPECT_GT(std::strlen(queried.vendor), 0U);
    EXPECT_EQ(std::string_view(queried.vendor), std::string_view(cached.vendor));
    EXPECT_GE(queried.cache_line_bytes, 32U);
    EXPECT_EQ(queried.cache_line_bytes, cached.cache_line_bytes);

    if (queried.can_use_avx2()) {
        EXPECT_TRUE(queried.avx2);
        EXPECT_TRUE(queried.os_xsave_avx);
    }
    if (queried.can_use_avx512()) {
        EXPECT_TRUE(queried.avx512f);
        EXPECT_TRUE(queried.avx512bw);
        EXPECT_TRUE(queried.avx512dq);
        EXPECT_TRUE(queried.avx512vl);
        EXPECT_TRUE(queried.os_xsave_avx512);
    }
}

TEST(PlatformCapsTest, WindowsPlatformCapabilitiesSanity) {
    auto res = query_platform_capabilities();
    ASSERT_TRUE(res.has_value());
    const PlatformCapabilities& caps = *res;
    const PlatformCapabilities& cached = platform_capabilities();

    EXPECT_EQ(caps.page_size, 4096ULL);
    EXPECT_EQ(caps.allocation_granularity, 65536ULL);
    EXPECT_GT(caps.total_physical_memory_bytes, 0ULL);
    EXPECT_LT(caps.min_application_address, caps.max_application_address);
    EXPECT_GE(caps.logical_processor_count, 1U);
    EXPECT_GE(caps.physical_core_count, 1U);
    EXPECT_GE(caps.numa_node_count, 1U);
    EXPECT_GE(caps.windows_major, 10U);
    EXPECT_GT(caps.windows_build, 0U);

    EXPECT_EQ(caps.page_size, cached.page_size);
    EXPECT_EQ(caps.allocation_granularity, cached.allocation_granularity);
    EXPECT_TRUE(
        caps.vbs_state == CapabilityState::Disabled ||
        caps.vbs_state == CapabilityState::Enabled ||
        caps.vbs_state == CapabilityState::Unknown);
}

TEST(TimeTest, MonotonicClockAndDurationMath) {
    const std::uint64_t freq = MonotonicClock::frequency_hz();
    ASSERT_GT(freq, 0ULL);

    const Duration one_sec = MonotonicClock::ticks_to_duration(freq);
    EXPECT_EQ(one_sec.nanoseconds, 1'000'000'000ULL);
    EXPECT_DOUBLE_EQ(one_sec.as_seconds(), 1.0);
    EXPECT_DOUBLE_EQ(one_sec.as_milliseconds(), 1000.0);
    EXPECT_DOUBLE_EQ(one_sec.as_microseconds(), 1'000'000.0);

    // Verify large tick counts do not overflow intermediate multiplication
    const std::uint64_t ten_days_ticks = freq * 86400ULL * 10ULL;
    const Duration ten_days = MonotonicClock::ticks_to_duration(ten_days_ticks);
    EXPECT_EQ(ten_days.nanoseconds, 86400ULL * 10ULL * 1'000'000'000ULL);

    const Timestamp t0 = MonotonicClock::now();
    const Timestamp t1 = MonotonicClock::now();
    EXPECT_GE(t1, t0);
    const Duration delta = elapsed_between(t0, t1);
    EXPECT_EQ(delta.nanoseconds, t1.nanoseconds - t0.nanoseconds);
}

TEST(ConfigTest, ParseValidAndRejectInvalidInputs) {
    ConfigStore store;
    const auto ok = store.parse_text(
        "# Comment line\n"
        "  profile = series_s  \n"
        "min_log_level = debug\n"
        "enable_diagnostics = true\n"
        "enable_experimental_command_ir = false\n"
        "custom_u64 = 123456\n");
    ASSERT_TRUE(ok.has_value());

    EXPECT_TRUE(store.contains("profile"));
    ASSERT_EQ(*store.get_string("profile"), "series_s");
    ASSERT_EQ(*store.get_bool("enable_diagnostics"), true);
    ASSERT_EQ(*store.get_bool("enable_experimental_command_ir"), false);
    ASSERT_EQ(*store.get_u64("custom_u64"), 123456ULL);

    auto rt = RuntimeConfig::from_store(store);
    ASSERT_TRUE(rt.has_value());
    EXPECT_EQ(rt->profile, TargetConsoleProfile::SeriesS);
    EXPECT_EQ(rt->min_log_level, LogLevel::Debug);
    EXPECT_TRUE(rt->enable_diagnostics);
    EXPECT_FALSE(rt->enable_experimental_command_ir);

    // Missing keys and invalid conversions
    EXPECT_FALSE(store.get_string("missing").has_value());
    store.set_string("bad_bool", "maybe");
    auto bad_bool = store.get_bool("bad_bool");
    ASSERT_FALSE(bad_bool.has_value());
    EXPECT_EQ(bad_bool.error().category, ErrorCategory::ConfigError);

    store.set_string("bad_u64", "12abc");
    auto bad_u64 = store.get_u64("bad_u64");
    ASSERT_FALSE(bad_u64.has_value());
    EXPECT_EQ(bad_u64.error().category, ErrorCategory::ConfigError);

    ConfigStore bad_store;
    auto malformed = bad_store.parse_text("line_without_equals_sign\n");
    ASSERT_FALSE(malformed.has_value());
    EXPECT_EQ(malformed.error().category, ErrorCategory::ConfigError);

    store.clear();
    EXPECT_FALSE(store.contains("profile"));
}

TEST(DiagnosticsTest, RepeatedInitializeShutdownCyclesAndFiltering) {
    // Ensure clean baseline if a previous test left it initialized
    DiagnosticsSystem::shutdown();
    EXPECT_FALSE(DiagnosticsSystem::is_initialized());

    // Logging while uninitialized must be a safe no-op
    DiagnosticsSystem::log(LogLevel::Error, "test", "before init");

    for (int cycle = 0; cycle < 5; ++cycle) {
        auto sink = std::make_shared<MemoryRingLogSink>(16);
        auto init_res = DiagnosticsSystem::initialize(LogLevel::Warn, sink);
        ASSERT_TRUE(init_res.has_value());
        EXPECT_TRUE(DiagnosticsSystem::is_initialized());
        EXPECT_EQ(DiagnosticsSystem::min_level(), LogLevel::Warn);

        EXPECT_FALSE(DiagnosticsSystem::should_log(LogLevel::Info));
        EXPECT_TRUE(DiagnosticsSystem::should_log(LogLevel::Warn));
        EXPECT_TRUE(DiagnosticsSystem::should_log(LogLevel::Error));

        // Filtered out
        DiagnosticsSystem::log(LogLevel::Debug, "core", "suppressed");
        DiagnosticsSystem::log(LogLevel::Info, "core", "suppressed");
        EXPECT_EQ(sink->total_written(), 0U);

        // Accepted
        DiagnosticsSystem::log(LogLevel::Warn, "core", "warning message", 123U);
        DiagnosticsSystem::log(LogLevel::Error, "vm", "error message", 456U);
        EXPECT_EQ(sink->total_written(), 2U);
        EXPECT_EQ(sink->size(), 2U);

        DiagnosticsSystem::set_min_level(LogLevel::Trace);
        EXPECT_TRUE(DiagnosticsSystem::should_log(LogLevel::Trace));
        DiagnosticsSystem::log(LogLevel::Trace, "core", "trace message");
        EXPECT_EQ(sink->total_written(), 3U);

        sink->clear();
        EXPECT_EQ(sink->size(), 0U);

        DiagnosticsSystem::shutdown();
        EXPECT_FALSE(DiagnosticsSystem::is_initialized());
    }

    // Repeated shutdown must also be safe
    DiagnosticsSystem::shutdown();
    EXPECT_FALSE(DiagnosticsSystem::is_initialized());
}

}  // namespace
