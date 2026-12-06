// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A endurance harness tests: pure parts (arguments, statistics, criteria, JSON) and two smoke runs of the
// real pz_m11_endurance binary (console guest and windowed guest).

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "m11_endurance_core.hpp"

namespace {

using namespace pz::m11e;

// ---- a minimal JSON reader (enough to validate and inspect the tool's output) -------------------------------------

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object } type{Type::Null};
    bool b{false};
    double num{0.0};
    std::string str{};
    std::vector<JsonValue> arr{};
    std::vector<std::pair<std::string, JsonValue>> obj{};

    const JsonValue* get(const std::string& key) const {
        for (const auto& kv : obj) {
            if (kv.first == key) {
                return &kv.second;
            }
        }
        return nullptr;
    }
};

class JsonReader {
public:
    explicit JsonReader(std::string_view text) : text_(text) {}
    bool parse(JsonValue& out) {
        if (!value(out, 0)) {
            return false;
        }
        skip();
        return pos_ == text_.size();
    }

private:
    void skip() {
        while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\n' || text_[pos_] == '\r' || text_[pos_] == '\t')) {
            ++pos_;
        }
    }
    bool lit(std::string_view s) {
        if (text_.substr(pos_, s.size()) == s) {
            pos_ += s.size();
            return true;
        }
        return false;
    }
    bool string_value(std::string& out) {
        if (pos_ >= text_.size() || text_[pos_] != '"') {
            return false;
        }
        ++pos_;
        while (pos_ < text_.size()) {
            const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"') {
                return true;
            }
            if (c < 0x20u) {
                return false;
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= text_.size()) {
                return false;
            }
            const char e = text_[pos_++];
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
                    if (pos_ + 4u > text_.size()) {
                        return false;
                    }
                    unsigned v = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = text_[pos_++];
                        v <<= 4;
                        if (h >= '0' && h <= '9') v |= static_cast<unsigned>(h - '0');
                        else if (h >= 'a' && h <= 'f') v |= static_cast<unsigned>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') v |= static_cast<unsigned>(h - 'A' + 10);
                        else return false;
                    }
                    if (v >= 0x80u) {
                        return false;  // the tool only escapes control characters
                    }
                    out.push_back(static_cast<char>(v));
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }
    bool value(JsonValue& out, int depth) {
        if (depth > 32) {
            return false;
        }
        skip();
        if (pos_ >= text_.size()) {
            return false;
        }
        const char c = text_[pos_];
        if (c == '{') {
            ++pos_;
            out.type = JsonValue::Type::Object;
            skip();
            if (pos_ < text_.size() && text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            while (true) {
                skip();
                std::string key;
                if (!string_value(key)) {
                    return false;
                }
                skip();
                if (pos_ >= text_.size() || text_[pos_++] != ':') {
                    return false;
                }
                JsonValue v;
                if (!value(v, depth + 1)) {
                    return false;
                }
                out.obj.emplace_back(std::move(key), std::move(v));
                skip();
                if (pos_ < text_.size() && text_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < text_.size() && text_[pos_] == '}') {
                    ++pos_;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            ++pos_;
            out.type = JsonValue::Type::Array;
            skip();
            if (pos_ < text_.size() && text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            while (true) {
                JsonValue v;
                if (!value(v, depth + 1)) {
                    return false;
                }
                out.arr.push_back(std::move(v));
                skip();
                if (pos_ < text_.size() && text_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < text_.size() && text_[pos_] == ']') {
                    ++pos_;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            out.type = JsonValue::Type::String;
            return string_value(out.str);
        }
        if (lit("true")) {
            out.type = JsonValue::Type::Bool;
            out.b = true;
            return true;
        }
        if (lit("false")) {
            out.type = JsonValue::Type::Bool;
            out.b = false;
            return true;
        }
        if (lit("null")) {
            out.type = JsonValue::Type::Null;
            return true;
        }
        const std::size_t start = pos_;
        while (pos_ < text_.size() && (std::isdigit(static_cast<unsigned char>(text_[pos_])) || text_[pos_] == '-' || text_[pos_] == '+' ||
                                       text_[pos_] == '.' || text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
        }
        if (start == pos_) {
            return false;
        }
        const std::string num(text_.substr(start, pos_ - start));
        char* end = nullptr;
        out.num = std::strtod(num.c_str(), &end);
        out.type = JsonValue::Type::Number;
        return end == num.c_str() + num.size();
    }

    std::string_view text_;
    std::size_t pos_{0};
};

// ---- helpers --------------------------------------------------------------------------------------------------

std::vector<std::wstring> W(std::initializer_list<const wchar_t*> l) {
    std::vector<std::wstring> v;
    for (const wchar_t* s : l) {
        v.emplace_back(s);
    }
    return v;
}

std::expected<Config, std::string> parse(std::initializer_list<const wchar_t*> l) {
    const auto v = W(l);
    return parse_arguments(v);
}

const Criterion* find_criterion(const Analysis& a, const std::string& name) {
    for (const auto& c : a.criteria) {
        if (c.name == name) {
            return &c;
        }
    }
    return nullptr;
}

Config make_config(Kind kind, std::uint32_t cycles, std::uint32_t warmup) {
    Config c{};
    c.guest = L"guest.exe";
    c.kind = kind;
    c.cycles = cycles;
    c.warmup = warmup;
    return c;
}

// A clean sample set: constant resource counts, flat memory, identical frames.
std::vector<CycleSample> clean_samples(const Config& c) {
    std::vector<CycleSample> v;
    for (std::uint32_t i = 1; i <= c.cycles; ++i) {
        CycleSample s{};
        s.cycle = i;
        s.wall_us = 1000 + static_cast<std::int64_t>(i);
        s.highest_gate = effective_expect_highest_gate(c);
        s.has_exit = true;
        s.exit_reason = c.kind == Kind::Windowed ? "ReturnedFromEntry" : "ExitRequested";
        s.exit_normal = true;
        s.exit_code = effective_expect_exit_code(c);
        if (c.kind == Kind::Windowed) {
            s.frames.push_back(FrameSample{1, 1280, 720, 0x1122334455667788ull});
        }
        s.process.handles = 200;
        s.process.user_objects = 10;
        s.process.gdi_objects = 20;
        s.process.threads = 8;
        s.process.modules = 90;
        s.process.private_bytes = 100u * 1024u * 1024u;
        s.process.working_set = 50u * 1024u * 1024u;
        v.push_back(std::move(s));
    }
    return v;
}

// Applies `mutate` to a clean sample set and asserts exactly the named criterion fails.
template <class F>
void expect_only_fails(const Config& c, const std::string& name, F mutate) {
    auto samples = clean_samples(c);
    const Analysis clean = analyze(c, samples);
    ASSERT_TRUE(clean.passed) << "clean sample set must pass";
    ASSERT_NE(find_criterion(clean, name), nullptr) << name;
    mutate(samples);
    const Analysis a = analyze(c, samples);
    EXPECT_FALSE(a.passed) << name;
    for (const auto& k : a.criteria) {
        EXPECT_EQ(k.passed, k.name != name) << "criterion " << k.name << " observed: " << k.observed;
    }
}

// ---- argument parsing --------------------------------------------------------------------------------------------

TEST(M11EnduranceArgs, DefaultsAndKindDependentExpectations) {
    const auto c = parse({L"--guest", L"a.exe"});
    ASSERT_TRUE(c.has_value()) << c.error();
    EXPECT_EQ(c->guest, L"a.exe");
    EXPECT_EQ(c->kind, Kind::Windowed);
    EXPECT_EQ(c->cycles, 100u);
    EXPECT_EQ(c->warmup, 5u);
    EXPECT_EQ(effective_expect_exit_code(*c), 0u);
    EXPECT_EQ(effective_expect_highest_gate(*c), 7);
    EXPECT_EQ(effective_frames_to_capture(*c), (std::vector<std::uint64_t>{1}));
    EXPECT_FALSE(c->allow_software_adapter);
    EXPECT_EQ(c->timeout_ms, 60000u);
    EXPECT_FALSE(c->out.has_value());

    const auto k = parse({L"--guest", L"a.exe", L"--kind", L"console"});
    ASSERT_TRUE(k.has_value()) << k.error();
    EXPECT_EQ(effective_expect_exit_code(*k), 23u);
    EXPECT_EQ(effective_expect_highest_gate(*k), 4);
}

TEST(M11EnduranceArgs, AllOptionsAndGuestArgumentsAfterDoubleDash) {
    const auto c = parse({L"--guest", L"g.exe", L"--manifest", L"m.json", L"--kind", L"console", L"--cycles", L"12", L"--warmup", L"3",
                          L"--frames-to-capture", L"1,4,9", L"--expect-exit-code", L"4294967295", L"--expect-highest-gate", L"G10",
                          L"--allow-software-adapter", L"--timeout-ms", L"1500", L"--out", L"t.json", L"--", L"--frames", L"3",
                          L"beta gamma"});
    ASSERT_TRUE(c.has_value()) << c.error();
    EXPECT_EQ(*c->manifest, L"m.json");
    EXPECT_EQ(c->kind, Kind::Console);
    EXPECT_EQ(c->cycles, 12u);
    EXPECT_EQ(c->warmup, 3u);
    EXPECT_EQ(*c->frames_to_capture, (std::vector<std::uint64_t>{1, 4, 9}));
    EXPECT_EQ(*c->expect_exit_code, 4294967295u);
    EXPECT_EQ(*c->expect_highest_gate, 10);
    EXPECT_TRUE(c->allow_software_adapter);
    EXPECT_EQ(c->timeout_ms, 1500u);
    EXPECT_EQ(*c->out, L"t.json");
    EXPECT_EQ(c->guest_args, (std::vector<std::wstring>{L"--frames", L"3", L"beta gamma"}));
}

TEST(M11EnduranceArgs, MalformedInputIsRejectedWithAMessage) {
    const std::vector<std::vector<const wchar_t*>> bad = {
        {},                                                                // no --guest
        {L"--guest"},                                                      // missing value
        {L"--guest", L""},                                                 // empty path
        {L"--guest", L"a.exe", L"--bogus"},                                // unknown option
        {L"--guest", L"a.exe", L"stray"},                                  // positional
        {L"--guest", L"a.exe", L"--guest", L"b.exe"},                      // duplicate
        {L"--guest", L"a.exe", L"--kind", L"gui"},                         // bad kind
        {L"--guest", L"a.exe", L"--kind"},                                 // missing kind value
        {L"--guest", L"a.exe", L"--cycles", L"abc"},                       // not a number
        {L"--guest", L"a.exe", L"--cycles", L"-5"},                        // negative
        {L"--guest", L"a.exe", L"--cycles", L"12x"},                       // trailing garbage
        {L"--guest", L"a.exe", L"--cycles", L"0"},                         // zero
        {L"--guest", L"a.exe", L"--cycles", L"1000001"},                   // too many
        {L"--guest", L"a.exe", L"--cycles", L"99999999999999999999999"},   // overflow
        {L"--guest", L"a.exe", L"--warmup", L"0"},                         // no baseline period
        {L"--guest", L"a.exe", L"--cycles", L"6", L"--warmup", L"5"},      // cycles < warmup + 2
        {L"--guest", L"a.exe", L"--cycles", L"5"},                         // default warmup 5 leaves no slope
        {L"--guest", L"a.exe", L"--expect-highest-gate", L"G11"},          // gate out of range
        {L"--guest", L"a.exe", L"--expect-highest-gate", L"G0"},
        {L"--guest", L"a.exe", L"--expect-highest-gate", L"g7"},
        {L"--guest", L"a.exe", L"--expect-highest-gate", L"G07"},
        {L"--guest", L"a.exe", L"--expect-highest-gate", L"7"},
        {L"--guest", L"a.exe", L"--expect-exit-code", L"4294967296"},      // > u32
        {L"--guest", L"a.exe", L"--frames-to-capture", L""},               // empty list
        {L"--guest", L"a.exe", L"--frames-to-capture", L"1,,2"},           // empty element
        {L"--guest", L"a.exe", L"--frames-to-capture", L"1,2,"},           // trailing comma
        {L"--guest", L"a.exe", L"--timeout-ms", L"0"},
        {L"--guest", L"a.exe", L"--timeout-ms", L"2147483648"},
        {L"--guest", L"a.exe", L"--out", L""},
    };
    for (std::size_t n = 0; n < bad.size(); ++n) {
        const auto& args = bad[n];
        std::vector<std::wstring> v(args.begin(), args.end());
        const auto r = parse_arguments(v);
        EXPECT_FALSE(r.has_value()) << "accepted malformed argument set #" << n;
        if (!r.has_value()) {
            EXPECT_FALSE(r.error().empty());
        }
    }
    // A list of 65 indices is too long; 64 is accepted.
    std::wstring list65;
    std::wstring list64;
    for (int i = 0; i < 65; ++i) {
        list65 += (i == 0 ? L"" : L",") + std::to_wstring(i);
        if (i < 64) {
            list64 += (i == 0 ? L"" : L",") + std::to_wstring(i);
        }
    }
    EXPECT_FALSE(parse_arguments(std::vector<std::wstring>{L"--guest", L"a.exe", L"--frames-to-capture", list65}).has_value());
    EXPECT_TRUE(parse_arguments(std::vector<std::wstring>{L"--guest", L"a.exe", L"--frames-to-capture", list64}).has_value());
}

// ---- statistics ---------------------------------------------------------------------------------------------------

TEST(M11EnduranceStats, NearestRankPercentilesOfOneToHundred) {
    std::vector<std::int64_t> v;
    for (std::int64_t i = 100; i >= 1; --i) {
        v.push_back(i);  // deliberately unsorted
    }
    const auto s = summarize_cycle_times(v);
    ASSERT_TRUE(s.has_value());
    EXPECT_EQ(s->count, 100u);
    EXPECT_EQ(s->min, 1);
    EXPECT_EQ(s->p50, 50);
    EXPECT_EQ(s->p95, 95);
    EXPECT_EQ(s->p99, 99);
    EXPECT_EQ(s->p999, 100);  // ceil(0.999 * 100) = 100
    EXPECT_EQ(s->max, 100);
}

TEST(M11EnduranceStats, PercentileEdgeCases) {
    const std::vector<std::int64_t> one{42};
    EXPECT_EQ(percentile_nearest_rank(one, 500u), 42);
    EXPECT_EQ(percentile_nearest_rank(one, 999u), 42);
    const std::vector<std::int64_t> five{10, 20, 30, 40, 50};
    EXPECT_EQ(percentile_nearest_rank(five, 500u), 30);   // ceil(2.5) = 3
    EXPECT_EQ(percentile_nearest_rank(five, 950u), 50);   // ceil(4.75) = 5
    EXPECT_EQ(percentile_nearest_rank(five, 200u), 10);   // ceil(1.0) = 1
    EXPECT_EQ(percentile_nearest_rank(five, 1u), 10);     // clamped to rank 1
    EXPECT_FALSE(percentile_nearest_rank(std::span<const std::int64_t>{}, 500u).has_value());
    EXPECT_FALSE(percentile_nearest_rank(five, 0u).has_value());
    EXPECT_FALSE(percentile_nearest_rank(five, 1001u).has_value());
    EXPECT_FALSE(summarize_cycle_times({}).has_value());
}

TEST(M11EnduranceStats, LeastSquaresKnownAnswers) {
    {
        const std::vector<double> x{1, 2, 3, 4, 5};
        const std::vector<double> y{10, 13, 16, 19, 22};  // y = 3x + 7
        const auto r = least_squares(x, y);
        ASSERT_TRUE(r.has_value());
        EXPECT_NEAR(r->slope, 3.0, 1e-12);
        EXPECT_NEAR(r->intercept, 7.0, 1e-12);
        EXPECT_EQ(r->count, 5u);
    }
    {
        const std::vector<double> x{1, 2, 3, 4, 5};
        const std::vector<double> y{2, 4, 5, 4, 5};  // classic textbook set: slope 0.6, intercept 2.2
        const auto r = least_squares(x, y);
        ASSERT_TRUE(r.has_value());
        EXPECT_NEAR(r->slope, 0.6, 1e-12);
        EXPECT_NEAR(r->intercept, 2.2, 1e-12);
    }
    {
        // Large offsets (private bytes around 1e8, cycle numbers around 1e2) stay exact enough.
        std::vector<double> x;
        std::vector<double> y;
        for (int i = 96; i <= 100; ++i) {
            x.push_back(i);
            y.push_back(104857600.0 + 4096.0 * i);
        }
        const auto r = least_squares(x, y);
        ASSERT_TRUE(r.has_value());
        EXPECT_NEAR(r->slope, 4096.0, 1e-6);
        EXPECT_NEAR(r->intercept, 104857600.0, 1e-3);
    }
    EXPECT_FALSE(least_squares(std::vector<double>{1.0}, std::vector<double>{2.0}).has_value());
    EXPECT_FALSE(least_squares(std::vector<double>{3.0, 3.0}, std::vector<double>{1.0, 2.0}).has_value());
    EXPECT_FALSE(least_squares(std::vector<double>{1.0, 2.0}, std::vector<double>{1.0}).has_value());
}

TEST(M11EnduranceStats, TicksToMicroseconds) {
    EXPECT_EQ(ticks_to_microseconds(10'000'000, 10'000'000), 1'000'000);
    EXPECT_EQ(ticks_to_microseconds(15, 10'000'000), 1);  // 1.5 us truncates to 1
    EXPECT_EQ(ticks_to_microseconds(0, 10'000'000), 0);
    EXPECT_EQ(ticks_to_microseconds(123'456'789'012, 10'000'000), 12'345'678'901);
    EXPECT_FALSE(ticks_to_microseconds(1, 0).has_value());
    EXPECT_FALSE(ticks_to_microseconds(-1, 10).has_value());
    EXPECT_FALSE(ticks_to_microseconds(INT64_MAX, 1).has_value());  // overflows microseconds
}

// ---- criteria -----------------------------------------------------------------------------------------------------

TEST(M11EnduranceCriteria, CleanWindowedAndConsoleSamplesPass) {
    for (const Kind kind : {Kind::Windowed, Kind::Console}) {
        const Config c = make_config(kind, 12, 3);
        const Analysis a = analyze(c, clean_samples(c));
        EXPECT_TRUE(a.passed);
        for (const auto& k : a.criteria) {
            EXPECT_TRUE(k.passed) << k.name << ": " << k.observed;
            EXPECT_FALSE(k.limit.empty());
            EXPECT_FALSE(k.observed.empty());
        }
        ASSERT_TRUE(a.cycle_time_us.has_value());
        EXPECT_EQ(a.cycle_time_us->count, 9u);  // cycles 4..12
        EXPECT_EQ(find_criterion(a, "frame_hash_identical") != nullptr, kind == Kind::Windowed);
        EXPECT_TRUE(a.memory.evaluated);
        EXPECT_EQ(a.memory.reference_cycle, 3u);
        EXPECT_EQ(a.memory.last_cycle, 12u);
    }
}

TEST(M11EnduranceCriteria, HighestGateMustEqualTheExpectation) {
    const Config c = make_config(Kind::Windowed, 10, 2);
    expect_only_fails(c, "highest_passed_gate", [](auto& s) { s[6].highest_gate = 6; });
    expect_only_fails(c, "highest_passed_gate", [](auto& s) { s[3].highest_gate = 8; });  // higher than expected also fails
}

TEST(M11EnduranceCriteria, ExitReasonAndCodeMustMatch) {
    const Config w = make_config(Kind::Windowed, 10, 2);
    expect_only_fails(w, "guest_exit", [](auto& s) { s[4].exit_code = 1; });
    expect_only_fails(w, "guest_exit", [](auto& s) { s[4].exit_normal = false; s[4].exit_reason = "UnhandledFault"; });
    expect_only_fails(w, "guest_exit", [](auto& s) { s[4].has_exit = false; });
    const Config k = make_config(Kind::Console, 10, 2);
    expect_only_fails(k, "guest_exit", [](auto& s) { s[0].exit_code = 0; });  // console expects 23
    Config custom = make_config(Kind::Console, 10, 2);
    custom.expect_exit_code = 7u;
    auto samples = clean_samples(custom);
    EXPECT_TRUE(analyze(custom, samples).passed);
    samples[2].exit_code = 23u;
    EXPECT_FALSE(analyze(custom, samples).passed);
}

TEST(M11EnduranceCriteria, StrandedThreadsMustBeZero) {
    expect_only_fails(make_config(Kind::Console, 10, 2), "stranded_threads", [](auto& s) { s[8].stranded_threads = 1; });
}

TEST(M11EnduranceCriteria, NoGateMayBeFailed) {
    expect_only_fails(make_config(Kind::Windowed, 10, 2), "no_failed_gate", [](auto& s) { s[5].failed_gates = {5}; });
}

TEST(M11EnduranceCriteria, RunnerErrorsFail) {
    expect_only_fails(make_config(Kind::Windowed, 10, 2), "no_runner_error", [](auto& s) { s[1].run_error = "boom"; });
}

TEST(M11EnduranceCriteria, MissingCyclesFail) {
    const Config c = make_config(Kind::Console, 10, 2);
    auto samples = clean_samples(c);
    samples.pop_back();
    const Analysis a = analyze(c, samples);
    EXPECT_FALSE(a.passed);
    EXPECT_FALSE(find_criterion(a, "cycles_completed")->passed);
    const Analysis none = analyze(c, std::span<const CycleSample>{});
    EXPECT_FALSE(none.passed);
}

TEST(M11EnduranceCriteria, FrameHashMustBeIdenticalAcrossCycles) {
    expect_only_fails(make_config(Kind::Windowed, 10, 2), "frame_hash_identical", [](auto& s) { s[7].frames[0].fnv1a64 ^= 1u; });
}

TEST(M11EnduranceCriteria, FrameDimensionsMustBeConstant) {
    expect_only_fails(make_config(Kind::Windowed, 10, 2), "frame_dimensions_constant", [](auto& s) { s[7].frames[0].height += 1u; });
}

TEST(M11EnduranceCriteria, EveryCycleMustCaptureTheSameFrames) {
    const Config c = make_config(Kind::Windowed, 10, 2);
    auto samples = clean_samples(c);
    samples[4].frames.clear();
    const Analysis a = analyze(c, samples);
    EXPECT_FALSE(find_criterion(a, "frames_captured")->passed);
    EXPECT_FALSE(a.passed);
}

TEST(M11EnduranceCriteria, LiveStateObjectsMustBeZeroAfterEveryCycle) {
    const Config c = make_config(Kind::Windowed, 10, 2);
    expect_only_fails(c, "window_provider_live_state_objects", [](auto& s) { s[3].window_provider_live = 1; });
    expect_only_fails(c, "dxgi_bridge_live_state_objects", [](auto& s) { s[3].dxgi_bridge_live = 2; });
}

TEST(M11EnduranceCriteria, ResourceDeltasAreMeasuredFromTheReferenceCycleToTheLast) {
    const Config c = make_config(Kind::Console, 10, 3);
    // A change before the reference cycle (cycle 3 is the reference) is baseline, not growth.
    {
        auto s = clean_samples(c);
        s[0].process.user_objects = 500;
        s[1].process.handles = 900;
        EXPECT_TRUE(analyze(c, s).passed);
    }
    expect_only_fails(c, "user_objects_delta", [](auto& s) { s.back().process.user_objects += 1; });
    expect_only_fails(c, "gdi_objects_delta", [](auto& s) { s.back().process.gdi_objects += 1; });
    expect_only_fails(c, "thread_count_delta", [](auto& s) { s.back().process.threads += 1; });
    expect_only_fails(c, "module_count_delta", [](auto& s) { s.back().process.modules += 1; });
    expect_only_fails(c, "handle_count_delta", [](auto& s) { s.back().process.handles += 9; });
    // Limits are inclusive: +8 handles passes, a decrease of threads/modules passes.
    auto s = clean_samples(c);
    s.back().process.handles += 8;
    s.back().process.threads -= 1;
    s.back().process.modules -= 2;
    EXPECT_TRUE(analyze(c, s).passed);
}

TEST(M11EnduranceCriteria, PrivateBytesSlopeLimit) {
    const Config c = make_config(Kind::Console, 12, 2);
    // 20 KiB per cycle: slope fails; total growth stays far below 16 MiB.
    expect_only_fails(c, "private_bytes_slope", [](auto& s) {
        for (std::size_t i = 0; i < s.size(); ++i) {
            s[i].process.private_bytes = 100u * 1024u * 1024u + 20u * 1024u * i;
        }
    });
    // Exactly 16 KiB per cycle passes (limit is inclusive).
    auto s = clean_samples(c);
    for (std::size_t i = 0; i < s.size(); ++i) {
        s[i].process.private_bytes = 100u * 1024u * 1024u + 16u * 1024u * i;
    }
    const Analysis a = analyze(c, s);
    EXPECT_TRUE(find_criterion(a, "private_bytes_slope")->passed) << find_criterion(a, "private_bytes_slope")->observed;
    ASSERT_TRUE(a.memory.regression.has_value());
    EXPECT_NEAR(a.memory.regression->slope, 16384.0, 1e-3);
}

TEST(M11EnduranceCriteria, PrivateBytesGrowthLimit) {
    const Config c = make_config(Kind::Console, 12, 2);
    // A single 17 MiB step at the last cycle: slope over cycles 3..12 is 17 MiB * ... large too, so isolate the growth
    // criterion by checking its own verdict.
    auto s = clean_samples(c);
    s.back().process.private_bytes += 17u * 1024u * 1024u;
    const Analysis a = analyze(c, s);
    EXPECT_FALSE(find_criterion(a, "private_bytes_growth")->passed);
    EXPECT_FALSE(a.passed);
    // Exactly 16 MiB is allowed.
    auto t = clean_samples(c);
    t.back().process.private_bytes += 16u * 1024u * 1024u;
    EXPECT_TRUE(find_criterion(analyze(c, t), "private_bytes_growth")->passed);
}

TEST(M11EnduranceCriteria, CycleTimeIsReportOnly) {
    const Config c = make_config(Kind::Console, 12, 2);
    auto s = clean_samples(c);
    for (auto& x : s) {
        x.wall_us = 3'600'000'000;  // an hour per cycle must not fail anything
    }
    const Analysis a = analyze(c, s);
    EXPECT_TRUE(a.passed);
    ASSERT_TRUE(a.cycle_time_us.has_value());
    EXPECT_EQ(a.cycle_time_us->count, 10u);
    EXPECT_EQ(a.cycle_time_us->p50, 3'600'000'000);
}

TEST(M11EnduranceCriteria, TooFewSamplesFailTheResourceCriteriaInsteadOfPassingVacuously) {
    const Config c = make_config(Kind::Console, 6, 2);
    auto s = clean_samples(c);
    s.resize(3);  // warm-up 2 needs at least 4 samples
    const Analysis a = analyze(c, s);
    EXPECT_FALSE(a.passed);
    EXPECT_FALSE(find_criterion(a, "user_objects_delta")->passed);
    EXPECT_FALSE(find_criterion(a, "private_bytes_slope")->passed);
    EXPECT_FALSE(a.memory.evaluated);
}

// ---- JSON ---------------------------------------------------------------------------------------------------------

TEST(M11EnduranceJson, EscapeCoversQuotesBackslashesAndControlCharacters) {
    EXPECT_EQ(json_escape("plain"), "plain");
    EXPECT_EQ(json_escape("a\"b"), "a\\\"b");
    EXPECT_EQ(json_escape("C:\\dir\\f"), "C:\\\\dir\\\\f");
    EXPECT_EQ(json_escape("l1\nl2\r\t"), "l1\\nl2\\r\\t");
    EXPECT_EQ(json_escape(std::string("\x01\x1f", 2)), "\\u0001\\u001f");
    EXPECT_EQ(json_escape(std::string("\b\f")), "\\b\\f");
    EXPECT_EQ(json_escape("caf\xc3\xa9"), "caf\xc3\xa9");  // valid UTF-8 passes through
    EXPECT_EQ(json_escape(std::string("a\0b", 3)), "a\\u0000b");
}

TEST(M11EnduranceJson, WideToUtf8RejectsUnpairedSurrogates) {
    EXPECT_EQ(wide_to_utf8(L"abc"), "abc");
    EXPECT_EQ(wide_to_utf8(L"caf\u00e9"), "caf\xc3\xa9");
    EXPECT_EQ(wide_to_utf8(L""), "");
    EXPECT_FALSE(wide_to_utf8(std::wstring_view(L"\xD800", 1)).has_value());
    EXPECT_TRUE(wide_to_utf8(L"\xD83D\xDE00").has_value());  // a valid surrogate pair
}

TEST(M11EnduranceJson, RenderedReportParsesAndRoundTripsHostileStrings) {
    ReportInput in{};
    in.git_commit = "abc\"def";
    in.config = make_config(Kind::Windowed, 8, 2);
    in.config.guest = L"C:\\dir with \"quotes\"\\g\u00e9.exe";
    in.config.manifest = L"m\n.json";
    in.config.guest_args = {L"--frames", L"3", L"beta \"gamma\""};
    in.adapter = AdapterInfo{"GPU \"X\"\\1", "hardware"};
    in.debug_layer_evidence = "true";
    in.samples = clean_samples(in.config);
    in.samples[2].run_error = "bad\tthing\n";
    in.analysis = analyze(in.config, in.samples);
    const auto json = render_json(in);
    ASSERT_TRUE(json.has_value()) << json.error();

    JsonValue root;
    ASSERT_TRUE(JsonReader(*json).parse(root)) << *json;
    ASSERT_EQ(root.type, JsonValue::Type::Object);
    EXPECT_EQ(root.get("tool")->str, "pz_m11_endurance");
    EXPECT_EQ(root.get("git_commit")->str, "abc\"def");
    EXPECT_EQ(root.get("guest")->str, "C:\\dir with \"quotes\"\\g\xc3\xa9.exe");
    EXPECT_EQ(root.get("manifest")->str, "m\n.json");
    ASSERT_EQ(root.get("guest_arguments")->arr.size(), 3u);
    EXPECT_EQ(root.get("guest_arguments")->arr[2].str, "beta \"gamma\"");
    EXPECT_EQ(root.get("kind")->str, "windowed");
    EXPECT_EQ(root.get("cycles")->num, 8.0);
    EXPECT_EQ(root.get("warmup")->num, 2.0);
    EXPECT_EQ(root.get("adapter")->get("description")->str, "GPU \"X\"\\1");
    EXPECT_EQ(root.get("adapter")->get("class")->str, "hardware");
    EXPECT_EQ(root.get("debug_layer")->get("graphics.debug_layer_enabled")->str, "true");
    ASSERT_EQ(root.get("samples")->arr.size(), 8u);
    EXPECT_EQ(root.get("samples")->arr[2].get("run_error")->str, "bad\tthing\n");
    EXPECT_EQ(root.get("samples")->arr[0].get("frames")->arr[0].get("fnv1a64")->str, "0x1122334455667788");
    EXPECT_FALSE(root.get("passed")->b);  // the injected run_error fails no_runner_error
    for (const auto& k : root.get("criteria")->arr) {
        ASSERT_NE(k.get("name"), nullptr);
        ASSERT_NE(k.get("limit"), nullptr);
        ASSERT_NE(k.get("observed"), nullptr);
        ASSERT_NE(k.get("passed"), nullptr);
        EXPECT_EQ(k.get("passed")->type, JsonValue::Type::Bool);
    }
    const JsonValue* ct = root.get("cycle_time_us");
    ASSERT_EQ(ct->type, JsonValue::Type::Object);
    for (const char* key : {"method", "count", "min", "p50", "p95", "p99", "p99_9", "max"}) {
        EXPECT_NE(ct->get(key), nullptr) << key;
    }
    const JsonValue* mem = root.get("memory");
    ASSERT_EQ(mem->type, JsonValue::Type::Object);
    for (const char* key : {"slope_bytes_per_cycle", "intercept_bytes", "first", "reference", "last"}) {
        EXPECT_NE(mem->get(key), nullptr) << key;
    }
    EXPECT_EQ(mem->get("reference")->get("cycle")->num, 2.0);
}

TEST(M11EnduranceJson, UnpairedSurrogateInAPathIsAnErrorNotASilentReplacement) {
    ReportInput in{};
    in.config = make_config(Kind::Console, 6, 2);
    in.config.guest = std::wstring(L"a\xD800");
    in.samples = clean_samples(in.config);
    in.analysis = analyze(in.config, in.samples);
    EXPECT_FALSE(render_json(in).has_value());
}

TEST(M11EnduranceJson, AtomicWriteReplacesAnExistingFileAndLeavesNoTemporary) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("pz_m11_endurance_atomic_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const std::filesystem::path file = dir / "out.json";
    ASSERT_TRUE(write_file_atomic(file.wstring(), "first").has_value());
    ASSERT_TRUE(write_file_atomic(file.wstring(), "second content").has_value());
    std::ifstream in(file, std::ios::binary);
    const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(got, "second content");
    EXPECT_FALSE(std::filesystem::exists(dir / "out.json.tmp"));
    // Unwritable target directory: an error, no file.
    EXPECT_FALSE(write_file_atomic((dir / "missing_dir" / "x.json").wstring(), "x").has_value());
    in.close();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(M11EnduranceProcess, SamplerReportsPlausibleValuesForTheTestProcess) {
    const auto s = sample_process_state();
    ASSERT_TRUE(s.has_value()) << s.error();
    EXPECT_GT(s->handles, 0u);
    EXPECT_GE(s->threads, 1u);
    EXPECT_GE(s->modules, 2u);
    EXPECT_GT(s->private_bytes, 0u);
    EXPECT_GT(s->working_set, 0u);
    // The inventory covers every thread counted, and the calling thread (not a GUI thread here) resolves to a module.
    ASSERT_EQ(s->thread_inventory.size(), s->threads);
    const std::uint32_t self_tid = GetCurrentThreadId();
    const auto self = std::find_if(s->thread_inventory.begin(), s->thread_inventory.end(),
                                   [&](const ThreadInfo& t) { return t.tid == self_tid; });
    ASSERT_NE(self, s->thread_inventory.end());
    EXPECT_NE(self->start_address, 0u);
    EXPECT_NE(self->module, "unknown");
}

ThreadInfo make_thread(std::uint32_t tid, std::string module, std::uint64_t offset, bool gui, std::vector<WindowInfo> windows,
                       bool pool = false) {
    ThreadInfo t{};
    t.pool_worker = pool;
    t.tid = tid;
    t.module = std::move(module);
    t.module_offset = offset;
    t.start_address = 0x7ff600000000ull + offset;
    t.gui = gui;
    t.windows = std::move(windows);
    return t;
}

TEST(M11EnduranceDiagnostics, ThreadInventoryLineNamesModuleOffsetGuiAndWindows) {
    const std::vector<ThreadInfo> v{make_thread(10, "a.dll", 0x1a2b, false, {}),
                                    make_thread(11, "user32.dll", 0x10, true, {{"Cls", false}, {"Msg", true}})};
    const std::string text = format_thread_inventory(v);
    EXPECT_NE(text.find("tid 10 start a.dll+0x1a2b (0x7ff600001a2b) gui=no pool=no windows=[]"), std::string::npos) << text;
    EXPECT_NE(text.find("tid 11 start user32.dll+0x10 (0x7ff600000010) gui=yes pool=no windows=[top \"Cls\", msg \"Msg\"]"), std::string::npos) << text;
}

TEST(M11EnduranceDiagnostics, NewThreadsAreThoseAbsentFromTheEarlierInventory) {
    const std::vector<ThreadInfo> before{make_thread(1, "m", 0, false, {}), make_thread(2, "m", 0, false, {})};
    const std::vector<ThreadInfo> now{make_thread(2, "m", 0, false, {}), make_thread(3, "x", 4, false, {})};
    const auto fresh = new_threads(before, now);
    ASSERT_EQ(fresh.size(), 1u);
    EXPECT_EQ(fresh[0].tid, 3u);
}

TEST(M11EnduranceDiagnostics, OnlyBuiltWhenAThreadOrUserObjectCriterionFails) {
    const Config c = make_config(Kind::Console, 10, 3);
    {
        const auto s = clean_samples(c);
        EXPECT_FALSE(build_failure_diagnostics(c, analyze(c, s), s).has_value());
    }
    {
        auto s = clean_samples(c);
        s.back().process.handles += 9;  // another criterion fails: no thread diagnostics
        EXPECT_FALSE(build_failure_diagnostics(c, analyze(c, s), s).has_value());
    }
    for (const bool threads : {true, false}) {
        auto s = clean_samples(c);
        (threads ? s.back().process.threads : s.back().process.user_objects) += 1;
        s.back().process.thread_inventory.push_back(make_thread(77, "ext.dll", 0x40, true, {{"ExtClass", false}}));
        const Analysis a = analyze(c, s);
        ASSERT_FALSE(a.passed);
        const auto d = build_failure_diagnostics(c, a, s);
        ASSERT_TRUE(d.has_value());
        EXPECT_EQ(d->reference_cycle, 3u);
        EXPECT_EQ(d->last_cycle, 10u);
        EXPECT_FALSE(d->has_settled);
    }
}

TEST(M11EnduranceDiagnostics, FormattedReportShowsJudgedSettledAndPersistence) {
    FailureDiagnostics d{};
    d.reference_cycle = 1;
    d.last_cycle = 4;
    d.reference.threads = 4;
    d.reference.user_objects = 1;
    d.reference.thread_inventory = {make_thread(1, "m", 0, false, {})};
    d.last.threads = 5;
    d.last.user_objects = 2;
    d.last.thread_inventory = {make_thread(1, "m", 0, false, {}), make_thread(9, "ext.dll", 0x40, true, {{"ExtClass", false}})};
    std::string text = format_failure_diagnostics(d);
    EXPECT_NE(text.find("settled: not taken"), std::string::npos) << text;
    EXPECT_NE(text.find("judged last cycle 4:      user_objects 2 threads 5"), std::string::npos) << text;

    d.has_settled = true;
    d.settled.threads = 4;
    d.settled.user_objects = 1;
    d.settled.thread_inventory = d.reference.thread_inventory;
    text = format_failure_diagnostics(d);
    EXPECT_NE(text.find("settled (+500 ms, NON-JUDGED): user_objects 1 threads 4"), std::string::npos) << text;
    EXPECT_NE(text.find("tid 9: GONE (transient) after settling"), std::string::npos) << text;

    d.settled.thread_inventory = d.last.thread_inventory;
    text = format_failure_diagnostics(d);
    EXPECT_NE(text.find("tid 9: STILL PRESENT (persistent) after settling"), std::string::npos) << text;
}

TEST(M11EnduranceDiagnostics, JsonCarriesDiagnosticsOnlyWhenPresentAndStaysParsable) {
    ReportInput in{};
    in.config = make_config(Kind::Console, 10, 3);
    in.samples = clean_samples(in.config);
    in.samples.back().process.threads += 1;
    in.samples.back().process.thread_inventory.push_back(make_thread(77, "ex\"t.dll", 0x40, true, {{"Ext\\Class", true}}));
    in.analysis = analyze(in.config, in.samples);
    {
        const auto json = render_json(in);
        ASSERT_TRUE(json.has_value());
        EXPECT_EQ(json->find("failure_diagnostics"), std::string::npos);
    }
    in.failure_diagnostics = build_failure_diagnostics(in.config, in.analysis, in.samples);
    ASSERT_TRUE(in.failure_diagnostics.has_value());
    in.failure_diagnostics->has_settled = true;
    in.failure_diagnostics->settled = in.samples.back().process;
    const auto json = render_json(in);
    ASSERT_TRUE(json.has_value());
    JsonValue root;
    ASSERT_TRUE(JsonReader(*json).parse(root)) << *json;
    const JsonValue* fd = root.get("failure_diagnostics");
    ASSERT_NE(fd, nullptr);
    EXPECT_EQ(fd->get("settle_delay_ms")->num, 500.0);
    const JsonValue* fresh = fd->get("threads_new_in_last_vs_reference");
    ASSERT_NE(fresh, nullptr);
    ASSERT_EQ(fresh->arr.size(), 1u);
    EXPECT_EQ(fresh->arr[0].get("module")->str, "ex\"t.dll");
    EXPECT_EQ(fresh->arr[0].get("windows")->arr[0].get("class")->str, "Ext\\Class");
    EXPECT_NE(fd->get("settled")->type, JsonValue::Type::Null);
}

// ---- pool worker classification ---------------------------------------------------------------------------------

struct PoolTestContext {
    HANDLE started{nullptr};
    HANDLE release{nullptr};
    DWORD tid{0};
};

VOID CALLBACK pool_test_callback(PTP_CALLBACK_INSTANCE, PVOID p) {
    auto* ctx = static_cast<PoolTestContext*>(p);
    ctx->tid = GetCurrentThreadId();
    SetEvent(ctx->started);
    (void)WaitForSingleObject(ctx->release, 20000);
}

TEST(M11EnduranceDiagnostics, ClassifierMarksPoolCallbackThreadsAsPoolWorkersAndOthersNot) {
    ASSERT_TRUE(measure_pool_worker_start_address());
    ASSERT_TRUE(pool_worker_classification_available());
    PoolTestContext ctx{};
    ctx.started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ctx.release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE std_started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD std_tid = 0;
    std::thread own([&] {
        std_tid = GetCurrentThreadId();
        SetEvent(std_started);
        (void)WaitForSingleObject(ctx.release, 20000);
    });
    ASSERT_TRUE(TrySubmitThreadpoolCallback(pool_test_callback, &ctx, nullptr));
    ASSERT_EQ(WaitForSingleObject(ctx.started, 20000), WAIT_OBJECT_0);
    ASSERT_EQ(WaitForSingleObject(std_started, 20000), WAIT_OBJECT_0);
    const auto s = sample_process_state();
    SetEvent(ctx.release);
    own.join();
    CloseHandle(std_started);
    CloseHandle(ctx.started);
    CloseHandle(ctx.release);
    ASSERT_TRUE(s.has_value()) << s.error();
    EXPECT_TRUE(s->pool_classified);
    EXPECT_EQ(s->pool_worker_threads + s->other_threads, s->threads);
    const auto find = [&](DWORD tid) {
        return std::find_if(s->thread_inventory.begin(), s->thread_inventory.end(), [&](const ThreadInfo& t) { return t.tid == tid; });
    };
    const auto pool = find(ctx.tid);
    const auto other = find(std_tid);
    ASSERT_NE(pool, s->thread_inventory.end());
    ASSERT_NE(other, s->thread_inventory.end());
    EXPECT_TRUE(pool->pool_worker);
    EXPECT_FALSE(other->pool_worker);
    EXPECT_GE(s->pool_worker_threads, 1u);
    EXPECT_GE(s->other_threads, 2u);  // main thread and the std::thread
}

// Classified samples: 3 pool workers and 5 other threads in every cycle.
std::vector<CycleSample> classified_samples(const Config& c) {
    auto v = clean_samples(c);
    for (auto& s : v) {
        s.process.pool_classified = true;
        s.process.pool_worker_threads = 3;
        s.process.other_threads = 5;
    }
    return v;
}

std::vector<std::string> failed_names(const Config& c, const std::vector<CycleSample>& samples) {
    std::vector<std::string> out;
    for (const Criterion& k : analyze(c, samples).criteria) {
        if (!k.passed) {
            out.push_back(k.name);
        }
    }
    return out;
}

TEST(M11EnduranceCriteria, ClassifiedThreadCriteriaJudgeOtherThreadsStrictlyAndPoolWorkersLoosely) {
    const Config c = make_config(Kind::Console, 12, 3);
    EXPECT_TRUE(failed_names(c, classified_samples(c)).empty());
    {
        auto s = classified_samples(c);  // one more non-pool thread: fails
        s.back().process.other_threads += 1;
        s.back().process.threads += 1;
        EXPECT_EQ(failed_names(c, s), std::vector<std::string>{"thread_count_delta"});
    }
    {
        auto s = classified_samples(c);  // one more pool worker: passes
        s.back().process.pool_worker_threads += 1;
        s.back().process.threads += 1;
        EXPECT_TRUE(failed_names(c, s).empty());
    }
    {
        auto s = classified_samples(c);  // reference + 8 passes (limit is inclusive)
        s[7].process.pool_worker_threads += 8;
        EXPECT_TRUE(failed_names(c, s).empty());
    }
    {
        auto s = classified_samples(c);  // reference + 9 at any judged cycle fails, even if it is gone by the last cycle
        s[7].process.pool_worker_threads += 9;
        EXPECT_EQ(failed_names(c, s), std::vector<std::string>{"pool_worker_threads_delta"});
    }
}

TEST(M11EnduranceCriteria, UnclassifiedSamplesKeepTheStrictAllThreadsRule) {
    const Config c = make_config(Kind::Console, 12, 3);
    auto s = clean_samples(c);  // pool_classified == false
    s.back().process.threads += 1;
    EXPECT_EQ(failed_names(c, s), std::vector<std::string>{"thread_count_delta"});
    const Analysis a = analyze(c, clean_samples(c));
    const Criterion* pool = find_criterion(a, "pool_worker_threads_delta");
    ASSERT_NE(pool, nullptr);
    EXPECT_NE(pool->observed.find("unavailable"), std::string::npos);
}

TEST(M11EnduranceCriteria, UserObjectsAttributableToGuiPoolWorkersAreNotCounted) {
    const Config c = make_config(Kind::Console, 12, 3);
    const auto classified = [&] {
        auto v = classified_samples(c);
        for (auto& s : v) {
            s.process.user_objects = 5;
            s.process.gui_pool_worker_threads = 2;
        }
        return v;
    };
    EXPECT_TRUE(failed_names(c, classified()).empty());
    {
        auto s = classified();  // +1 USER with +1 GUI pool worker: passes
        s.back().process.user_objects += 1;
        s.back().process.gui_pool_worker_threads += 1;
        EXPECT_TRUE(failed_names(c, s).empty());
    }
    {
        auto s = classified();  // +1 USER with no new GUI pool worker: a leak, fails
        s.back().process.user_objects += 1;
        EXPECT_EQ(failed_names(c, s), std::vector<std::string>{"user_objects_delta"});
    }
    {
        auto s = classified();  // +2 USER with +1 GUI pool worker: fails
        s.back().process.user_objects += 2;
        s.back().process.gui_pool_worker_threads += 1;
        EXPECT_EQ(failed_names(c, s), std::vector<std::string>{"user_objects_delta"});
    }
    {
        auto s = classified();  // fewer GUI pool workers with unchanged USER would hide a leak: fails
        s.back().process.gui_pool_worker_threads -= 1;
        EXPECT_EQ(failed_names(c, s), std::vector<std::string>{"user_objects_delta"});
    }
    {
        auto s = classified();  // classification unavailable: the raw rule applies unchanged
        for (auto& x : s) {
            x.process.pool_classified = false;
        }
        s.back().process.user_objects += 1;
        s.back().process.gui_pool_worker_threads += 1;
        EXPECT_EQ(failed_names(c, s), std::vector<std::string>{"user_objects_delta"});
    }
}

// ---- smoke runs of the real tool ----------------------------------------------------------------------------------

struct ToolRun {
    bool started{false};
    DWORD exit_code{0xFFFFFFFFu};
    std::string output{};
};

std::wstring quote(const std::wstring& s) {
    return L"\"" + s + L"\"";
}

ToolRun run_tool(const std::wstring& arguments, DWORD timeout_ms = 300000) {
    ToolRun r{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return r;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    const std::filesystem::path tool{PZ_M11_ENDURANCE_TOOL};
    std::wstring cmd = quote(tool.wstring()) + L" " + arguments;
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, tool.parent_path().c_str(), &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return r;
    }
    CloseHandle(wr);
    r.started = true;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got != 0) {
        r.output.append(buf, got);
    }
    CloseHandle(rd);
    if (WaitForSingleObject(pi.hProcess, timeout_ms) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 0xDEAD);
        (void)WaitForSingleObject(pi.hProcess, 5000);
    }
    (void)GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return r;
}

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() / ("pz_m11_endurance_smoke_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++counter));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

JsonValue read_json(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    JsonValue root;
    EXPECT_TRUE(JsonReader(text).parse(root)) << "output is not valid JSON";
    return root;
}

// A 3- or 4-point least-squares fit over the first cycles of a fresh process measures the process warm-up
// transient (heap, driver and allocator caches still filling), not a leak: on the reference machine the
// 16 KiB/cycle slope criterion fails on such short windows in most runs. The smoke runs therefore require the
// exit code to agree with the report ("passed" <=> 0) and every criterion except the two private-bytes criteria to
// pass; those are judged only on the 100-cycle measured runs. (Under AddressSanitizer the quarantine and shadow
// memory also add tens of MiB of private bytes within the first cycles, which trips private_bytes_growth.)
void expect_report_shape(const JsonValue& root, const char* kind, double cycles, double warmup) {
    ASSERT_EQ(root.type, JsonValue::Type::Object);
    EXPECT_EQ(root.get("tool")->str, "pz_m11_endurance");
    EXPECT_FALSE(root.get("git_commit")->str.empty());
    EXPECT_EQ(root.get("kind")->str, kind);
    EXPECT_EQ(root.get("cycles")->num, cycles);
    EXPECT_EQ(root.get("warmup")->num, warmup);
    ASSERT_NE(root.get("adapter"), nullptr);
    ASSERT_NE(root.get("debug_layer"), nullptr);
    const JsonValue* criteria = root.get("criteria");
    ASSERT_NE(criteria, nullptr);
    EXPECT_FALSE(criteria->arr.empty());
    bool all_passed = true;
    for (const auto& k : criteria->arr) {
        all_passed = all_passed && k.get("passed")->b;
        const std::string& name = k.get("name")->str;
        if (name != "private_bytes_slope" && name != "private_bytes_growth") {
            EXPECT_TRUE(k.get("passed")->b) << k.get("name")->str << ": " << k.get("observed")->str;
        }
    }
    EXPECT_EQ(root.get("passed")->b, all_passed);
    const JsonValue* ct = root.get("cycle_time_us");
    ASSERT_EQ(ct->type, JsonValue::Type::Object);
    EXPECT_EQ(ct->get("count")->num, cycles - warmup);
    EXPECT_GT(ct->get("min")->num, 0.0);
    EXPECT_GE(ct->get("max")->num, ct->get("p50")->num);
    ASSERT_EQ(root.get("memory")->type, JsonValue::Type::Object);
    const JsonValue* samples = root.get("samples");
    ASSERT_EQ(samples->arr.size(), static_cast<std::size_t>(cycles));
    for (const auto& s : samples->arr) {
        for (const char* key : {"cycle", "wall_us", "highest_gate", "exit_reason", "exit_code", "stranded_threads", "frames", "handles",
                                "user_objects", "gdi_objects", "threads", "modules", "private_bytes", "working_set",
                                "window_provider_live", "dxgi_bridge_live"}) {
            EXPECT_NE(s.get(key), nullptr) << key;
        }
        EXPECT_EQ(s.get("window_provider_live")->num, 0.0);
        EXPECT_EQ(s.get("dxgi_bridge_live")->num, 0.0);
        EXPECT_EQ(s.get("stranded_threads")->num, 0.0);
    }
}

TEST(M11EnduranceTool, ConsoleGuestSixCyclesWithWarmupTwo) {
    TempDir dir;
    const std::filesystem::path guest = std::filesystem::path(PZ_M11_CONSOLE_DIR) / "m11_md_console_app.exe";
    const std::filesystem::path out = dir.path / "console.json";
    const ToolRun r = run_tool(L"--guest " + quote(guest.wstring()) + L" --kind console --cycles 6 --warmup 2 --out " + quote(out.wstring()) +
                               L" -- alpha \"beta gamma\"");
    ASSERT_TRUE(r.started);
    ASSERT_TRUE(std::filesystem::exists(out)) << r.output;
    EXPECT_FALSE(std::filesystem::exists(out.wstring() + L".tmp"));
    const JsonValue root = read_json(out);
    EXPECT_EQ(r.exit_code, root.get("passed")->b ? 0u : 1u) << r.output;
    expect_report_shape(root, "console", 6, 2);
    EXPECT_EQ(root.get("samples")->arr[0].get("highest_gate")->str, "G4");
    EXPECT_EQ(root.get("samples")->arr[0].get("exit_code")->num, 23.0);
    EXPECT_EQ(root.get("samples")->arr[0].get("exit_reason")->str, "ExitRequested");
    EXPECT_EQ(root.get("adapter")->get("class")->str, "not_applicable");
    if (::testing::Test::HasFailure()) {
        (void)std::fputs(r.output.c_str(), stderr);
    }
}

TEST(M11EnduranceTool, WindowedGuestFourCyclesWithWarmupOne) {
    TempDir dir;
    const std::filesystem::path guest = std::filesystem::path(PZ_M11_WINDOWED_DIR) / "m11_md_windowed_d3d12_app.exe";
    const std::filesystem::path out = dir.path / "windowed.json";
    const ToolRun r = run_tool(L"--guest " + quote(guest.wstring()) + L" --kind windowed --cycles 4 --warmup 1 --frames-to-capture 1 --out " +
                               quote(out.wstring()) + L" -- --frames 3");
    ASSERT_TRUE(r.started);
    ASSERT_TRUE(std::filesystem::exists(out)) << r.output;
    const JsonValue root = read_json(out);
    EXPECT_EQ(r.exit_code, root.get("passed")->b ? 0u : 1u) << r.output;
    expect_report_shape(root, "windowed", 4, 1);
    const auto& first = root.get("samples")->arr[0];
    EXPECT_EQ(first.get("highest_gate")->str, "G7");
    ASSERT_EQ(first.get("frames")->arr.size(), 1u);
    EXPECT_GT(first.get("frames")->arr[0].get("width")->num, 0.0);
    EXPECT_FALSE(root.get("adapter")->get("description")->str.empty());
    for (const auto& s : root.get("samples")->arr) {
        EXPECT_EQ(s.get("frames")->arr[0].get("fnv1a64")->str, first.get("frames")->arr[0].get("fnv1a64")->str);
    }
    if (::testing::Test::HasFailure()) {
        // Structured failure diagnostics of the tool (thread inventory, settled observation) for the log.
        (void)std::fputs(r.output.c_str(), stderr);
    }
}

TEST(M11EnduranceTool, UsageErrorsExitWithTwo) {
    const ToolRun none = run_tool(L"");
    ASSERT_TRUE(none.started);
    EXPECT_EQ(none.exit_code, 2u) << none.output;
    const ToolRun bad = run_tool(L"--guest x.exe --cycles 3");
    ASSERT_TRUE(bad.started);
    EXPECT_EQ(bad.exit_code, 2u) << bad.output;
}

TEST(M11EnduranceTool, AViolatedExpectationExitsNonZeroAndIsRecorded) {
    TempDir dir;
    const std::filesystem::path guest = std::filesystem::path(PZ_M11_CONSOLE_DIR) / "m11_md_console_app.exe";
    const std::filesystem::path out = dir.path / "wrong.json";
    // The console guest exits with 23, not 5.
    const ToolRun r = run_tool(L"--guest " + quote(guest.wstring()) + L" --kind console --cycles 4 --warmup 1 --expect-exit-code 5 --out " +
                               quote(out.wstring()) + L" -- alpha \"beta gamma\"");
    ASSERT_TRUE(r.started);
    EXPECT_EQ(r.exit_code, 1u) << r.output;
    const JsonValue root = read_json(out);
    EXPECT_FALSE(root.get("passed")->b);
    bool saw_failed_exit = false;
    for (const auto& k : root.get("criteria")->arr) {
        if (k.get("name")->str == "guest_exit") {
            saw_failed_exit = !k.get("passed")->b;
        }
    }
    EXPECT_TRUE(saw_failed_exit);
}

}  // namespace
