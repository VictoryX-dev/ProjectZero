// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A endurance harness: pure parts (see m11_endurance_core.hpp).

#include "m11_endurance_core.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <format>
#include <limits>
#include <set>

namespace pz::m11e {

std::string_view kind_name(Kind kind) noexcept {
    return kind == Kind::Windowed ? "windowed" : "console";
}

std::string gate_name(int gate) {
    if (gate < 1 || gate > kGateMax) {
        return "none";
    }
    return std::format("G{}", gate);
}

std::uint32_t effective_expect_exit_code(const Config& c) noexcept {
    if (c.expect_exit_code.has_value()) {
        return *c.expect_exit_code;
    }
    return c.kind == Kind::Windowed ? 0u : 23u;
}

int effective_expect_highest_gate(const Config& c) noexcept {
    if (c.expect_highest_gate.has_value()) {
        return *c.expect_highest_gate;
    }
    return c.kind == Kind::Windowed ? 7 : 4;
}

std::vector<std::uint64_t> effective_frames_to_capture(const Config& c) {
    if (c.frames_to_capture.has_value()) {
        return *c.frames_to_capture;
    }
    // Present index 1 is the first presented frame the conformance guest draws a complete scene into.
    return c.kind == Kind::Windowed ? std::vector<std::uint64_t>{1} : std::vector<std::uint64_t>{0};
}

// ---- argument parsing ---------------------------------------------------------------------------------------

namespace {

std::optional<std::uint64_t> parse_decimal(std::wstring_view s) {
    if (s.empty() || s.size() > 20u) {
        return std::nullopt;
    }
    std::uint64_t v = 0;
    for (const wchar_t c : s) {
        if (c < L'0' || c > L'9') {
            return std::nullopt;
        }
        const std::uint64_t digit = static_cast<std::uint64_t>(c - L'0');
        if (v > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u) {
            return std::nullopt;
        }
        v = v * 10u + digit;
    }
    return v;
}

std::optional<std::uint32_t> parse_u32(std::wstring_view s) {
    const auto v = parse_decimal(s);
    if (!v.has_value() || *v > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(*v);
}

std::optional<int> parse_gate(std::wstring_view s) {
    if (s.size() < 2u || s.front() != L'G') {
        return std::nullopt;
    }
    const auto n = parse_decimal(s.substr(1));
    if (!n.has_value() || *n < 1u || *n > static_cast<std::uint64_t>(kGateMax)) {
        return std::nullopt;
    }
    // Reject leading zeros ("G07") so one gate has one spelling.
    if (s.size() > 2u && s[1] == L'0') {
        return std::nullopt;
    }
    return static_cast<int>(*n);
}

std::optional<std::vector<std::uint64_t>> parse_index_list(std::wstring_view s) {
    std::vector<std::uint64_t> out;
    while (true) {
        const std::size_t comma = s.find(L',');
        const auto v = parse_decimal(s.substr(0, comma));
        if (!v.has_value()) {
            return std::nullopt;
        }
        out.push_back(*v);
        if (out.size() > kMaxFrameIndices) {
            return std::nullopt;
        }
        if (comma == std::wstring_view::npos) {
            break;
        }
        s.remove_prefix(comma + 1u);
    }
    return out;
}

std::string narrow_for_message(std::wstring_view s) {
    std::string out;
    for (const wchar_t c : s) {
        out.push_back(c >= 0x20 && c < 0x7F ? static_cast<char>(c) : '?');
    }
    return out;
}

}  // namespace

std::string_view usage_text() noexcept {
    return "usage: pz_m11_endurance --guest <exe> [--manifest <path>] [--kind windowed|console] [--cycles N]\n"
           "                        [--warmup W] [--frames-to-capture i,j] [--expect-exit-code C]\n"
           "                        [--expect-highest-gate Gn] [--allow-software-adapter] [--timeout-ms T]\n"
           "                        [--out <telemetry.json>] [-- <guest arguments...>]\n"
           "  --guest <exe>               guest executable (required)\n"
           "  --manifest <path>           authorization manifest (default: <exe without extension>.manifest.json)\n"
           "  --kind windowed|console     guest kind (default windowed)\n"
           "  --cycles N                  number of guest process cycles in this host process (default 100)\n"
           "  --warmup W                  cycles excluded as baseline period, W >= 1 (default 5); N >= W + 2\n"
           "  --frames-to-capture i,j     present indices captured at the presentation boundary (windowed default 1)\n"
           "  --expect-exit-code C        expected guest exit code (default 0 windowed, 23 console)\n"
           "  --expect-highest-gate Gn    expected highest passed gate (default G7 windowed, G4 console)\n"
           "  --allow-software-adapter    accept a D3D12 device on a software adapter (labelled in the output)\n"
           "  --timeout-ms T              wall-clock limit of one guest run (default 60000)\n"
           "  --out <file>                write the telemetry JSON (temp file, then rename)\n"
           "  --inventory                 diagnostic: print handles by type, module, heap and memory changes per cycle\n"
           "  -- <arguments>              everything after -- is passed to the guest as argv[1..]\n"
           "exit code: 0 all criteria passed, 1 a criterion failed, 2 usage error, 3 internal error\n";
}

std::expected<Config, std::string> parse_arguments(std::span<const std::wstring> args) {
    Config c{};
    std::set<std::wstring> seen;
    bool have_guest = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::wstring& arg = args[i];
        if (arg == L"--") {
            for (++i; i < args.size(); ++i) {
                c.guest_args.push_back(args[i]);
            }
            break;
        }
        if (!arg.starts_with(L"--")) {
            return std::unexpected("unexpected argument '" + narrow_for_message(arg) + "'");
        }
        if (!seen.insert(arg).second) {
            return std::unexpected("option " + narrow_for_message(arg) + " given more than once");
        }
        const std::string name = narrow_for_message(arg);
        const auto value = [&]() -> std::optional<std::wstring_view> {
            if (i + 1 >= args.size()) {
                return std::nullopt;
            }
            return std::wstring_view(args[++i]);
        };
        const auto need = [&](const char* what) -> std::unexpected<std::string> {
            return std::unexpected(name + " needs " + what);
        };
        if (arg == L"--allow-software-adapter") {
            c.allow_software_adapter = true;
        } else if (arg == L"--inventory") {
            c.inventory = true;
        } else if (arg == L"--guest") {
            const auto v = value();
            if (!v || v->empty()) {
                return need("a path");
            }
            c.guest = std::wstring(*v);
            have_guest = true;
        } else if (arg == L"--manifest") {
            const auto v = value();
            if (!v || v->empty()) {
                return need("a path");
            }
            c.manifest = std::wstring(*v);
        } else if (arg == L"--out") {
            const auto v = value();
            if (!v || v->empty()) {
                return need("a path");
            }
            c.out = std::wstring(*v);
        } else if (arg == L"--kind") {
            const auto v = value();
            if (v && *v == L"windowed") {
                c.kind = Kind::Windowed;
            } else if (v && *v == L"console") {
                c.kind = Kind::Console;
            } else {
                return need("windowed or console");
            }
        } else if (arg == L"--cycles") {
            const auto v = value();
            const auto n = v ? parse_u32(*v) : std::nullopt;
            if (!n || *n == 0u || *n > kMaxCycles) {
                return need("a decimal number of cycles in 1..1000000");
            }
            c.cycles = *n;
        } else if (arg == L"--warmup") {
            const auto v = value();
            const auto n = v ? parse_u32(*v) : std::nullopt;
            if (!n || *n == 0u || *n > kMaxCycles) {
                return need("a decimal number of warm-up cycles in 1..1000000");
            }
            c.warmup = *n;
        } else if (arg == L"--timeout-ms") {
            const auto v = value();
            const auto n = v ? parse_u32(*v) : std::nullopt;
            if (!n || *n == 0u || *n > 0x7FFFFFFFu) {
                return need("a positive number of milliseconds");
            }
            c.timeout_ms = *n;
        } else if (arg == L"--expect-exit-code") {
            const auto v = value();
            const auto n = v ? parse_u32(*v) : std::nullopt;
            if (!n) {
                return need("an unsigned 32-bit decimal exit code");
            }
            c.expect_exit_code = *n;
        } else if (arg == L"--expect-highest-gate") {
            const auto v = value();
            const auto g = v ? parse_gate(*v) : std::nullopt;
            if (!g) {
                return need("a gate name G1..G10");
            }
            c.expect_highest_gate = *g;
        } else if (arg == L"--frames-to-capture") {
            const auto v = value();
            auto list = v ? parse_index_list(*v) : std::nullopt;
            if (!list) {
                return need("a comma-separated list of at most 64 present indices");
            }
            c.frames_to_capture = std::move(*list);
        } else {
            return std::unexpected("unknown option " + name);
        }
    }
    if (!have_guest) {
        return std::unexpected(std::string("--guest is required"));
    }
    if (static_cast<std::uint64_t>(c.cycles) < static_cast<std::uint64_t>(c.warmup) + 2u) {
        return std::unexpected(std::format("--cycles ({}) must be at least --warmup + 2 ({})", c.cycles,
                                           static_cast<std::uint64_t>(c.warmup) + 2u));
    }
    return c;
}

// ---- statistics -----------------------------------------------------------------------------------------------

std::optional<std::int64_t> percentile_nearest_rank(std::span<const std::int64_t> sorted, std::uint32_t permille) {
    if (sorted.empty() || permille == 0u || permille > 1000u) {
        return std::nullopt;
    }
    const std::uint64_t n = sorted.size();
    const std::uint64_t rank = std::max<std::uint64_t>((static_cast<std::uint64_t>(permille) * n + 999u) / 1000u, 1u);
    return sorted[static_cast<std::size_t>(rank - 1u)];
}

std::optional<CycleTimeStats> summarize_cycle_times(std::vector<std::int64_t> values) {
    if (values.empty()) {
        return std::nullopt;
    }
    std::sort(values.begin(), values.end());
    CycleTimeStats s{};
    s.count = values.size();
    s.min = values.front();
    s.max = values.back();
    s.p50 = *percentile_nearest_rank(values, 500u);
    s.p95 = *percentile_nearest_rank(values, 950u);
    s.p99 = *percentile_nearest_rank(values, 990u);
    s.p999 = *percentile_nearest_rank(values, 999u);
    return s;
}

std::optional<Regression> least_squares(std::span<const double> xs, std::span<const double> ys) {
    if (xs.size() != ys.size() || xs.size() < 2u) {
        return std::nullopt;
    }
    const double n = static_cast<double>(xs.size());
    double sx = 0.0;
    double sy = 0.0;
    for (std::size_t i = 0; i < xs.size(); ++i) {
        sx += xs[i];
        sy += ys[i];
    }
    const double mx = sx / n;
    const double my = sy / n;
    double sxx = 0.0;
    double sxy = 0.0;
    for (std::size_t i = 0; i < xs.size(); ++i) {
        const double dx = xs[i] - mx;
        sxx += dx * dx;
        sxy += dx * (ys[i] - my);
    }
    if (!(sxx > 0.0) || !std::isfinite(sxx) || !std::isfinite(sxy)) {
        return std::nullopt;
    }
    Regression r{};
    r.count = xs.size();
    r.slope = sxy / sxx;
    r.intercept = my - r.slope * mx;
    return r;
}

std::optional<std::int64_t> ticks_to_microseconds(std::int64_t ticks, std::int64_t frequency) {
    if (frequency <= 0 || ticks < 0) {
        return std::nullopt;
    }
    constexpr std::uint64_t kMicro = 1'000'000;
    const std::uint64_t f = static_cast<std::uint64_t>(frequency);
    if (f > std::numeric_limits<std::uint64_t>::max() / kMicro) {
        return std::nullopt;  // rest * 1e6 below could overflow
    }
    const std::uint64_t t = static_cast<std::uint64_t>(ticks);
    const std::uint64_t whole = t / f;
    const std::uint64_t rest = t % f;
    if (whole > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) / kMicro) {
        return std::nullopt;
    }
    const std::uint64_t result = whole * kMicro + rest * kMicro / f;  // rest * kMicro / f < kMicro
    if (result > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(result);
}

// ---- criteria -------------------------------------------------------------------------------------------------

namespace {

std::optional<std::int64_t> checked_delta(std::uint64_t last, std::uint64_t reference) {
    constexpr std::uint64_t kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (last > kMax || reference > kMax) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(last) - static_cast<std::int64_t>(reference);
}

void add(std::vector<Criterion>& out, std::string name, std::string limit, std::string observed, bool passed) {
    out.push_back(Criterion{std::move(name), std::move(limit), std::move(observed), passed});
}

// Counts the cycles for which `bad(sample)` holds and remembers the first one.
template <class Pred>
std::pair<std::size_t, std::size_t> scan(std::span<const CycleSample> samples, Pred bad) {
    std::size_t count = 0;
    std::size_t first = 0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        if (bad(samples[i])) {
            if (count == 0u) {
                first = i;
            }
            ++count;
        }
    }
    return {count, first};
}

}  // namespace

Analysis analyze(const Config& config, std::span<const CycleSample> samples) {
    Analysis a{};
    auto& crit = a.criteria;
    const std::size_t n = samples.size();
    const std::size_t warmup = config.warmup;

    add(crit, "cycles_completed", std::format("== {}", config.cycles), std::format("{}", n), n == config.cycles);

    // ---- 1. every cycle -------------------------------------------------------------------------------------------
    const int expect_gate = effective_expect_highest_gate(config);
    const std::uint32_t expect_exit = effective_expect_exit_code(config);
    {
        const auto [bad, first] = scan(samples, [&](const CycleSample& s) { return s.highest_gate != expect_gate; });
        add(crit, "highest_passed_gate", std::format("every cycle == {}", gate_name(expect_gate)),
            bad == 0u ? std::format("{} of {} cycles reached {}", n, n, gate_name(expect_gate))
                      : std::format("{} of {} cycles differ; first: cycle {} reached {}", bad, n, samples[first].cycle,
                                    gate_name(samples[first].highest_gate)),
            bad == 0u);
    }
    {
        const auto [bad, first] = scan(samples, [&](const CycleSample& s) {
            return !s.has_exit || !s.exit_normal || s.exit_code != expect_exit;
        });
        add(crit, "guest_exit", std::format("every cycle: normal exit reason (ReturnedFromEntry or ExitRequested, no fault), exit code == {}", expect_exit),
            bad == 0u ? std::format("{} of {} cycles exited normally with code {}", n, n, expect_exit)
                      : std::format("{} of {} cycles differ; first: cycle {} reason {} code {}", bad, n, samples[first].cycle,
                                    samples[first].has_exit ? samples[first].exit_reason : std::string("no exit status"),
                                    samples[first].exit_code),
            bad == 0u);
    }
    {
        std::uint64_t max_stranded = 0;
        for (const auto& s : samples) {
            max_stranded = std::max(max_stranded, s.stranded_threads);
        }
        add(crit, "stranded_threads", "every cycle == 0", std::format("max {}", max_stranded), max_stranded == 0u);
    }
    {
        const auto [bad, first] = scan(samples, [](const CycleSample& s) { return !s.failed_gates.empty(); });
        add(crit, "no_failed_gate", "no gate in state Failed in any cycle",
            bad == 0u ? std::string("no Failed gate") : std::format("{} of {} cycles; first: cycle {} gate {}", bad, n, samples[first].cycle, gate_name(samples[first].failed_gates.front())),
            bad == 0u);
    }
    {
        const auto [bad, first] = scan(samples, [](const CycleSample& s) { return !s.run_error.empty(); });
        add(crit, "no_runner_error", "no runner infrastructure error in any cycle",
            bad == 0u ? std::string("none") : std::format("{} of {} cycles; first: cycle {}: {}", bad, n, samples[first].cycle, samples[first].run_error),
            bad == 0u);
    }

    // ---- 2. frames (windowed) -------------------------------------------------------------------------------------
    if (config.kind == Kind::Windowed) {
        const std::vector<FrameSample> empty_ref{};
        const std::vector<FrameSample>& ref = n > 0u ? samples[0].frames : empty_ref;
        const auto find = [](const CycleSample& s, std::uint64_t index) -> const FrameSample* {
            for (const auto& f : s.frames) {
                if (f.present_index == index) {
                    return &f;
                }
            }
            return nullptr;
        };
        {
            const auto [bad, first] = scan(samples, [&](const CycleSample& s) {
                if (s.frames.empty() || s.frames.size() != ref.size()) {
                    return true;
                }
                for (std::size_t k = 0; k < ref.size(); ++k) {
                    if (s.frames[k].present_index != ref[k].present_index) {
                        return true;
                    }
                }
                return false;
            });
            add(crit, "frames_captured", "every cycle captures at least one frame, the same present indices as cycle 1",
                n == 0u ? std::string("no cycles")
                : bad == 0u ? std::format("{} frame(s) per cycle in all {} cycles", ref.size(), n)
                            : std::format("{} of {} cycles differ; first: cycle {} captured {} frame(s) (cycle 1: {})", bad, n,
                                          samples[first].cycle, samples[first].frames.size(), ref.size()),
                n > 0u && bad == 0u);
        }
        {
            const auto [bad, first] = scan(samples, [&](const CycleSample& s) {
                for (const auto& r : ref) {
                    const FrameSample* f = find(s, r.present_index);
                    if (f == nullptr || f->fnv1a64 != r.fnv1a64) {
                        return true;
                    }
                }
                return false;
            });
            add(crit, "frame_hash_identical", "FNV-1a hash of each present index identical in every cycle",
                n == 0u ? std::string("no cycles")
                : bad == 0u ? std::string("identical in all cycles")
                            : std::format("{} of {} cycles differ from cycle 1; first: cycle {}", bad, n, samples[first].cycle),
                n > 0u && bad == 0u);
        }
        {
            const auto [bad, first] = scan(samples, [&](const CycleSample& s) {
                for (const auto& r : ref) {
                    const FrameSample* f = find(s, r.present_index);
                    if (f == nullptr || f->width != r.width || f->height != r.height) {
                        return true;
                    }
                }
                return false;
            });
            add(crit, "frame_dimensions_constant", "width and height of each present index constant in every cycle",
                n == 0u ? std::string("no cycles")
                : bad == 0u ? std::string("constant in all cycles")
                            : std::format("{} of {} cycles differ from cycle 1; first: cycle {}", bad, n, samples[first].cycle),
                n > 0u && bad == 0u);
        }
    }

    // ---- 3. live state objects --------------------------------------------------------------------------------------
    {
        std::uint32_t max_window = 0;
        std::uint32_t max_dxgi = 0;
        for (const auto& s : samples) {
            max_window = std::max(max_window, s.window_provider_live);
            max_dxgi = std::max(max_dxgi, s.dxgi_bridge_live);
        }
        add(crit, "window_provider_live_state_objects", "== 0 after every cycle", std::format("max {}", max_window), max_window == 0u);
        add(crit, "dxgi_bridge_live_state_objects", "== 0 after every cycle", std::format("max {}", max_dxgi), max_dxgi == 0u);
    }

    // ---- cycle time (report only) and 4./5. memory/resource criteria -------------------------------------------------
    const bool enough = warmup >= 1u && n >= warmup + 2u;
    if (!enough) {
        const std::string why = std::format("insufficient samples: {} cycles with warm-up {} (need warm-up >= 1 and cycles >= warm-up + 2)", n, warmup);
        add(crit, "user_objects_delta", std::format("<= {}", kMaxUserObjectDelta), why, false);
        add(crit, "gdi_objects_delta", std::format("<= {}", kMaxGdiObjectDelta), why, false);
        add(crit, "thread_count_delta", std::format("<= {}", kMaxThreadDelta), why, false);
        add(crit, "pool_worker_threads_delta", std::format("<= {}", kMaxPoolWorkerDelta), why, false);
        add(crit, "module_count_delta", std::format("<= {}", kMaxModuleDelta), why, false);
        add(crit, "handle_count_delta", std::format("<= {}", kMaxHandleDelta), why, false);
        add(crit, "private_bytes_slope", std::format("<= {:.0f} bytes/cycle", kMaxPrivateSlopeBytesPerCycle), why, false);
        add(crit, "private_bytes_growth", std::format("<= {} bytes", kMaxPrivateGrowthBytes), why, false);
    } else {
        const CycleSample& ref = samples[warmup - 1u];
        const CycleSample& last = samples[n - 1u];
        const auto delta_criterion = [&](const char* name, std::uint64_t reference, std::uint64_t lastv, std::int64_t limit) {
            const auto d = checked_delta(lastv, reference);
            add(crit, name, std::format("(cycle {} value) - (cycle {} value) <= {}", last.cycle, ref.cycle, limit),
                d.has_value() ? std::format("{:+} (reference {} at cycle {}, last {} at cycle {})", *d, reference, ref.cycle, lastv, last.cycle)
                              : std::string("value out of range"),
                d.has_value() && *d <= limit);
        };
        if (ref.process.pool_classified && last.process.pool_classified) {
            // Each GUI thread of the process carries one USER object, and default-pool workers become GUI threads one by one
            // (the software rasterizer uses many of them). Measured: a 100-cycle WARP run went from USER 5 (main + 4 GUI pool
            // workers) to USER 8 (main + 7 GUI pool workers), rising exactly as pool workers became GUI threads; a hardware
            // run showed USER 1 with only the main thread GUI and USER 2 with one GUI pool worker. The count is bounded by the
            // number of pool workers, not by the number of cycles. USER objects attributable to GUI pool workers are therefore
            // subtracted; a leaked window or any other USER object (owned by any thread) is not matched by a new GUI pool
            // worker and still fails. Shrinking the GUI pool worker count while USER stays constant also fails.
            const auto net = [](const ProcessState& p) {
                return static_cast<std::int64_t>(p.user_objects) - static_cast<std::int64_t>(p.gui_pool_worker_threads);
            };
            const std::int64_t d = net(last.process) - net(ref.process);
            add(crit, "user_objects_delta",
                std::format("((cycle {} user_objects) - (its GUI pool workers)) - ((cycle {} user_objects) - (its GUI pool workers)) <= {}; "
                            "USER objects attributable to GUI default-thread-pool workers are not counted",
                            last.cycle, ref.cycle, kMaxUserObjectDelta),
                std::format("{:+} (reference: user_objects {} GUI pool workers {} at cycle {}; last: user_objects {} GUI pool workers {} at cycle {})",
                            d, ref.process.user_objects, ref.process.gui_pool_worker_threads, ref.cycle, last.process.user_objects,
                            last.process.gui_pool_worker_threads, last.cycle),
                d <= kMaxUserObjectDelta);
        } else {
            delta_criterion("user_objects_delta", ref.process.user_objects, last.process.user_objects, kMaxUserObjectDelta);
        }
        delta_criterion("gdi_objects_delta", ref.process.gdi_objects, last.process.gdi_objects, kMaxGdiObjectDelta);
        if (ref.process.pool_classified && last.process.pool_classified) {
            // Threads that are not default-thread-pool workers must not grow; pool workers are judged separately below.
            const auto d = checked_delta(last.process.other_threads, ref.process.other_threads);
            add(crit, "thread_count_delta",
                std::format("(cycle {} other_threads) - (cycle {} other_threads) <= {}; other_threads = threads that are not default-thread-pool workers",
                            last.cycle, ref.cycle, kMaxThreadDelta),
                d.has_value() ? std::format("{:+} (reference {} at cycle {}, last {} at cycle {}; pool workers {} -> {})", *d,
                                            ref.process.other_threads, ref.cycle, last.process.other_threads, last.cycle,
                                            ref.process.pool_worker_threads, last.process.pool_worker_threads)
                              : std::string("value out of range"),
                d.has_value() && *d <= kMaxThreadDelta);
            std::uint32_t max_pool = 0;
            for (std::size_t i = warmup - 1u; i < n; ++i) {
                max_pool = std::max(max_pool, samples[i].process.pool_worker_threads);
            }
            const auto pd = checked_delta(max_pool, ref.process.pool_worker_threads);
            add(crit, "pool_worker_threads_delta",
                std::format("(max pool_worker_threads over cycles {}..{}) - (cycle {} value) <= {}", ref.cycle, last.cycle, ref.cycle,
                            kMaxPoolWorkerDelta),
                pd.has_value() ? std::format("{:+} (reference {} at cycle {}, max {})", *pd, ref.process.pool_worker_threads, ref.cycle,
                                             max_pool)
                               : std::string("value out of range"),
                pd.has_value() && *pd <= kMaxPoolWorkerDelta);
        } else {
            delta_criterion("thread_count_delta", ref.process.threads, last.process.threads, kMaxThreadDelta);
            add(crit, "pool_worker_threads_delta", std::format("<= {}", kMaxPoolWorkerDelta),
                "not applicable: pool worker classification unavailable (every thread is judged by thread_count_delta)", true);
        }
        delta_criterion("module_count_delta", ref.process.modules, last.process.modules, kMaxModuleDelta);
        delta_criterion("handle_count_delta", ref.process.handles, last.process.handles, kMaxHandleDelta);

        std::vector<double> xs;
        std::vector<double> ys;
        for (std::size_t i = warmup; i < n; ++i) {
            xs.push_back(static_cast<double>(samples[i].cycle));
            ys.push_back(static_cast<double>(samples[i].process.private_bytes));
        }
        a.memory.evaluated = true;
        a.memory.first_cycle = samples[0].cycle;
        a.memory.reference_cycle = ref.cycle;
        a.memory.last_cycle = last.cycle;
        a.memory.first_bytes = samples[0].process.private_bytes;
        a.memory.reference_bytes = ref.process.private_bytes;
        a.memory.last_bytes = last.process.private_bytes;
        a.memory.regression = least_squares(xs, ys);
        const std::string slope_limit = std::format("<= {:.0f} bytes/cycle (least squares over cycles {}..{})", kMaxPrivateSlopeBytesPerCycle,
                                                    samples[warmup].cycle, last.cycle);
        if (a.memory.regression.has_value()) {
            add(crit, "private_bytes_slope", slope_limit,
                std::format("{:.1f} bytes/cycle (intercept {:.1f}, n={})", a.memory.regression->slope, a.memory.regression->intercept,
                            a.memory.regression->count),
                a.memory.regression->slope <= kMaxPrivateSlopeBytesPerCycle);
        } else {
            add(crit, "private_bytes_slope", slope_limit, "regression not computable", false);
        }
        const auto growth = checked_delta(last.process.private_bytes, ref.process.private_bytes);
        add(crit, "private_bytes_growth", std::format("last - reference <= {} bytes", kMaxPrivateGrowthBytes),
            growth.has_value() ? std::format("{:+} bytes (first {} at cycle {}, reference {} at cycle {}, last {} at cycle {})", *growth,
                                             a.memory.first_bytes, a.memory.first_cycle, a.memory.reference_bytes, ref.cycle,
                                             a.memory.last_bytes, last.cycle)
                               : std::string("value out of range"),
            growth.has_value() && *growth <= kMaxPrivateGrowthBytes);

        std::vector<std::int64_t> times;
        for (std::size_t i = warmup; i < n; ++i) {
            times.push_back(samples[i].wall_us);
        }
        a.cycle_time_us = summarize_cycle_times(std::move(times));
    }

    a.passed = std::all_of(crit.begin(), crit.end(), [](const Criterion& c) { return c.passed; });
    return a;
}

// ---- JSON / files -----------------------------------------------------------------------------------------------

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2u);
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20u) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    return out;
}

std::optional<std::string> wide_to_utf8(std::wstring_view s) {
    if (s.empty()) {
        return std::string{};
    }
    if (s.size() > static_cast<std::size_t>(INT_MAX)) {
        return std::nullopt;
    }
    const int in_len = static_cast<int>(s.size());
    const int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s.data(), in_len, nullptr, 0, nullptr, nullptr);
    if (need <= 0) {
        return std::nullopt;
    }
    std::string out(static_cast<std::size_t>(need), '\0');
    const int got = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s.data(), in_len, out.data(), need, nullptr, nullptr);
    if (got != need) {
        return std::nullopt;
    }
    return out;
}

namespace {

std::string q(std::string_view s) {
    return "\"" + json_escape(s) + "\"";
}

std::string hex64(std::uint64_t v) {
    return std::format("\"0x{:016x}\"", v);
}

std::string json_thread(const ThreadInfo& t) {
    std::string w = "[";
    for (std::size_t i = 0; i < t.windows.size(); ++i) {
        w += std::format("{}{{\"class\":{},\"message_only\":{}}}", i == 0u ? "" : ",", q(t.windows[i].class_name),
                         t.windows[i].message_only ? "true" : "false");
    }
    w += "]";
    return std::format("{{\"tid\":{},\"start_address\":{},\"module\":{},\"module_offset\":\"0x{:x}\",\"gui\":{},\"pool_worker\":{},\"windows\":{}}}", t.tid,
                       hex64(t.start_address), q(t.module), t.module_offset, t.gui ? "true" : "false",
                       t.pool_worker ? "true" : "false", w);
}

std::string json_observation(std::string_view label, const ProcessState& p, std::uint32_t cycle, bool with_cycle) {
    std::string threads = "[";
    for (std::size_t i = 0; i < p.thread_inventory.size(); ++i) {
        threads += (i == 0u ? "" : ",") + json_thread(p.thread_inventory[i]);
    }
    threads += "]";
    return std::format("{}: {{{}\"user_objects\":{},\"gdi_objects\":{},\"thread_count\":{},\"pool_worker_threads\":{},\"other_threads\":{},\"thread_inventory\":{}}}", q(label),
                       with_cycle ? std::format("\"cycle\":{},", cycle) : std::string(), p.user_objects, p.gdi_objects, p.threads,
                       p.pool_worker_threads, p.other_threads, threads);
}

std::string json_failure_diagnostics(const FailureDiagnostics& d) {
    std::string out = "  \"failure_diagnostics\": {\n";
    out += std::format("    \"note\": {},\n",
                       q("Emitted only because user_objects_delta or thread_count_delta failed. 'reference' and 'last' are the "
                         "judged samples; 'settled' is a NON-JUDGED observation taken settle_delay_ms after the last sample and "
                         "does not influence pass/fail."));
    out += std::format("    \"settle_delay_ms\": {},\n", kSettleDelayMs);
    out += "    " + json_observation("reference", d.reference, d.reference_cycle, true) + ",\n";
    out += "    " + json_observation("last", d.last, d.last_cycle, true) + ",\n";
    out += "    " + (d.has_settled ? json_observation("settled", d.settled, 0, false) : std::string("\"settled\": null")) + ",\n";
    std::string nt = "[";
    const auto fresh = new_threads(d.reference.thread_inventory, d.last.thread_inventory);
    for (std::size_t i = 0; i < fresh.size(); ++i) {
        nt += (i == 0u ? "" : ",") + json_thread(fresh[i]);
    }
    nt += "]";
    out += "    \"threads_new_in_last_vs_reference\": " + nt + "\n";
    out += "  },\n";
    return out;
}

std::string describe_thread(const ThreadInfo& t) {
    std::string w;
    for (const WindowInfo& win : t.windows) {
        w += std::format("{}{} \"{}\"", w.empty() ? "" : ", ", win.message_only ? "msg" : "top", win.class_name);
    }
    return std::format("tid {} start {}+0x{:x} (0x{:x}) gui={} pool={} windows=[{}]", t.tid, t.module, t.module_offset, t.start_address,
                       t.gui ? "yes" : "no", t.pool_worker ? "yes" : "no", w);
}

}  // namespace

std::vector<ThreadInfo> new_threads(std::span<const ThreadInfo> before, std::span<const ThreadInfo> now) {
    std::vector<ThreadInfo> out;
    for (const ThreadInfo& t : now) {
        const bool known = std::any_of(before.begin(), before.end(), [&](const ThreadInfo& b) { return b.tid == t.tid; });
        if (!known) {
            out.push_back(t);
        }
    }
    return out;
}

std::string format_thread_inventory(std::span<const ThreadInfo> threads) {
    std::string out;
    for (const ThreadInfo& t : threads) {
        out += "    " + describe_thread(t) + "\n";
    }
    return out;
}

std::optional<FailureDiagnostics> build_failure_diagnostics(const Config& config, const Analysis& analysis,
                                                            std::span<const CycleSample> samples) {
    const std::size_t n = samples.size();
    const std::size_t warmup = config.warmup;
    if (warmup < 1u || n < warmup + 2u) {
        return std::nullopt;
    }
    bool failed = false;
    for (const Criterion& c : analysis.criteria) {
        if ((c.name == "user_objects_delta" || c.name == "thread_count_delta" || c.name == "pool_worker_threads_delta") && !c.passed) {
            failed = true;
        }
    }
    if (!failed) {
        return std::nullopt;
    }
    FailureDiagnostics d{};
    d.reference_cycle = samples[warmup - 1u].cycle;
    d.last_cycle = samples[n - 1u].cycle;
    d.reference = samples[warmup - 1u].process;
    d.last = samples[n - 1u].process;
    return d;
}

std::string format_failure_diagnostics(const FailureDiagnostics& d) {
    std::string out = "failure diagnostics (thread/USER-object criterion failed; settled values are NON-JUDGED)\n";
    out += std::format("  judged reference cycle {}: user_objects {} threads {}\n", d.reference_cycle, d.reference.user_objects,
                       d.reference.threads);
    out += std::format("  judged last cycle {}:      user_objects {} threads {}\n", d.last_cycle, d.last.user_objects, d.last.threads);
    if (d.has_settled) {
        out += std::format("  settled (+{} ms, NON-JUDGED): user_objects {} threads {}\n", kSettleDelayMs, d.settled.user_objects,
                           d.settled.threads);
    } else {
        out += "  settled: not taken\n";
    }
    const auto fresh = new_threads(d.reference.thread_inventory, d.last.thread_inventory);
    out += std::format("  threads in the last judged sample but not in the reference sample ({}):\n", fresh.size());
    out += format_thread_inventory(fresh);
    if (d.has_settled) {
        const auto gone = [&](const ThreadInfo& t) {
            return std::none_of(d.settled.thread_inventory.begin(), d.settled.thread_inventory.end(),
                                [&](const ThreadInfo& s) { return s.tid == t.tid; });
        };
        for (const ThreadInfo& t : fresh) {
            out += std::format("    tid {}: {} after settling\n", t.tid, gone(t) ? "GONE (transient)" : "STILL PRESENT (persistent)");
        }
        const auto appeared = new_threads(d.last.thread_inventory, d.settled.thread_inventory);
        out += std::format("  threads present only in the settled observation ({}):\n", appeared.size());
        out += format_thread_inventory(appeared);
        out += "  settled thread inventory:\n";
        out += format_thread_inventory(d.settled.thread_inventory);
    }
    out += "  last judged thread inventory:\n";
    out += format_thread_inventory(d.last.thread_inventory);
    out += "  reference thread inventory:\n";
    out += format_thread_inventory(d.reference.thread_inventory);
    return out;
}

std::expected<std::string, std::string> render_json(const ReportInput& in) {
    const Config& c = in.config;
    const auto guest = wide_to_utf8(c.guest);
    if (!guest.has_value()) {
        return std::unexpected(std::string("guest path is not valid UTF-16"));
    }
    std::string manifest = "null";
    if (c.manifest.has_value()) {
        const auto m = wide_to_utf8(*c.manifest);
        if (!m.has_value()) {
            return std::unexpected(std::string("manifest path is not valid UTF-16"));
        }
        manifest = q(*m);
    }
    std::string args = "[";
    for (std::size_t i = 0; i < c.guest_args.size(); ++i) {
        const auto a = wide_to_utf8(c.guest_args[i]);
        if (!a.has_value()) {
            return std::unexpected(std::string("guest argument is not valid UTF-16"));
        }
        args += (i == 0u ? "" : ",") + q(*a);
    }
    args += "]";

    std::string j;
    j += "{\n";
    j += std::format("  \"tool\": {},\n", q(in.tool));
    j += std::format("  \"git_commit\": {},\n", q(in.git_commit));
    j += std::format("  \"guest\": {},\n", q(*guest));
    j += std::format("  \"manifest\": {},\n", manifest);
    j += std::format("  \"guest_arguments\": {},\n", args);
    j += std::format("  \"kind\": {},\n", q(kind_name(c.kind)));
    j += std::format("  \"cycles\": {},\n", c.cycles);
    j += std::format("  \"warmup\": {},\n", c.warmup);
    j += std::format("  \"expect_exit_code\": {},\n", effective_expect_exit_code(c));
    j += std::format("  \"expect_highest_gate\": {},\n", q(gate_name(effective_expect_highest_gate(c))));
    j += std::format("  \"allow_software_adapter\": {},\n", c.allow_software_adapter ? "true" : "false");
    j += std::format("  \"adapter\": {{\"description\": {}, \"class\": {}}},\n", q(in.adapter.description), q(in.adapter.klass));
    j += std::format(
        "  \"debug_layer\": {{\"note\": {}, \"graphics.debug_layer_enabled\": {}}},\n",
        q("The D3D12 debug layer is enabled by every windowed guest run of run_application_gates; it is process-wide and "
          "irreversible once enabled, so every cycle (and every number below) includes its overhead. Console guests create no "
          "D3D12 device."),
        in.debug_layer_evidence.empty() ? std::string("null") : q(in.debug_layer_evidence));
    j += std::format("  \"pool_worker_classification\": {},\n",
                     q(!in.samples.empty() && in.samples.back().process.pool_classified ? "available" : "unavailable"));
    j += std::format("  \"passed\": {},\n", in.analysis.passed ? "true" : "false");

    if (in.failure_diagnostics.has_value()) {
        j += json_failure_diagnostics(*in.failure_diagnostics);
    }

    j += "  \"criteria\": [\n";
    for (std::size_t i = 0; i < in.analysis.criteria.size(); ++i) {
        const Criterion& k = in.analysis.criteria[i];
        j += std::format("    {{\"name\": {}, \"limit\": {}, \"observed\": {}, \"passed\": {}}}{}\n", q(k.name), q(k.limit),
                         q(k.observed), k.passed ? "true" : "false", i + 1u < in.analysis.criteria.size() ? "," : "");
    }
    j += "  ],\n";

    j += "  \"cycle_time_us\": ";
    if (in.analysis.cycle_time_us.has_value()) {
        const CycleTimeStats& t = *in.analysis.cycle_time_us;
        j += std::format(
            "{{\"method\": {}, \"first_cycle\": {}, \"last_cycle\": {}, \"count\": {}, \"min\": {}, \"p50\": {}, \"p95\": {}, "
            "\"p99\": {}, \"p99_9\": {}, \"max\": {}}},\n",
            q("nearest-rank over cycles warmup+1..cycles: sort ascending, percentile p of n values is the value at 1-based rank "
              "ceil(p*n); min and max are the extremes; wall time of run_application_gates only, measured with QueryPerformanceCounter"),
            c.warmup + 1u, c.cycles, t.count, t.min, t.p50, t.p95, t.p99, t.p999, t.max);
    } else {
        j += "null,\n";
    }

    const MemorySummary& m = in.analysis.memory;
    j += "  \"memory\": ";
    if (m.evaluated) {
        j += std::format(
            "{{\"metric\": \"private_bytes\", \"x_axis\": {}, \"slope_bytes_per_cycle\": {}, \"intercept_bytes\": {}, "
            "\"regression_points\": {}, \"slope_limit_bytes_per_cycle\": {:.0f}, \"growth_limit_bytes\": {}, "
            "\"first\": {{\"cycle\": {}, \"bytes\": {}}}, \"reference\": {{\"cycle\": {}, \"bytes\": {}}}, "
            "\"last\": {{\"cycle\": {}, \"bytes\": {}}}}},\n",
            q("cycle number (1-based); least squares over cycles warmup+1..cycles; intercept is the fitted value at cycle 0"),
            m.regression.has_value() ? std::format("{:.3f}", m.regression->slope) : std::string("null"),
            m.regression.has_value() ? std::format("{:.3f}", m.regression->intercept) : std::string("null"),
            m.regression.has_value() ? m.regression->count : std::size_t{0}, kMaxPrivateSlopeBytesPerCycle, kMaxPrivateGrowthBytes,
            m.first_cycle, m.first_bytes, m.reference_cycle, m.reference_bytes, m.last_cycle, m.last_bytes);
    } else {
        j += "null,\n";
    }

    j += "  \"samples\": [\n";
    for (std::size_t i = 0; i < in.samples.size(); ++i) {
        const CycleSample& s = in.samples[i];
        std::string frames = "[";
        for (std::size_t k = 0; k < s.frames.size(); ++k) {
            const FrameSample& f = s.frames[k];
            frames += std::format("{}{{\"present_index\":{},\"width\":{},\"height\":{},\"fnv1a64\":{}}}", k == 0u ? "" : ",",
                                  f.present_index, f.width, f.height, hex64(f.fnv1a64));
        }
        frames += "]";
        std::string failed = "[";
        for (std::size_t k = 0; k < s.failed_gates.size(); ++k) {
            failed += std::format("{}{}", k == 0u ? "" : ",", q(gate_name(s.failed_gates[k])));
        }
        failed += "]";
        j += std::format(
            "    {{\"cycle\":{},\"wall_us\":{},\"highest_gate\":{},\"exit_reason\":{},\"exit_code\":{},\"stranded_threads\":{},"
            "\"failed_gates\":{},\"run_error\":{},\"frames\":{},\"handles\":{},\"user_objects\":{},\"gdi_objects\":{},"
            "\"threads\":{},\"modules\":{},\"private_bytes\":{},\"working_set\":{},\"window_provider_live\":{},"
            "\"dxgi_bridge_live\":{},\"pool_worker_threads\":{},\"other_threads\":{},\"gui_pool_worker_threads\":{},\"gui_other_threads\":{},"
            "\"unreleased_host_objects\":{},\"unreleased_host_objects_by_kind\":{}}}{}\n",
            s.cycle, s.wall_us, q(gate_name(s.highest_gate)), q(s.exit_reason), s.exit_code, s.stranded_threads, failed,
            q(s.run_error), frames, s.process.handles, s.process.user_objects, s.process.gdi_objects, s.process.threads,
            s.process.modules, s.process.private_bytes, s.process.working_set, s.window_provider_live, s.dxgi_bridge_live,
            s.process.pool_worker_threads, s.process.other_threads, s.process.gui_pool_worker_threads,
            s.process.gui_other_threads,
            s.unreleased_evaluated ? std::to_string(s.unreleased_host_objects) : std::string("null"), q(s.unreleased_by_kind),
            i + 1u < in.samples.size() ? "," : "");
    }
    j += "  ]\n}\n";
    return j;
}

std::expected<void, std::string> write_file_atomic(const std::wstring& path, std::string_view content) {
    const std::wstring tmp = path + L".tmp";
    const auto fail = [&](const char* what) {
        const DWORD err = GetLastError();
        (void)DeleteFileW(tmp.c_str());
        return std::unexpected(std::format("{} (Win32 error {})", what, static_cast<unsigned long>(err)));
    };
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return std::unexpected(std::format("cannot create temporary output file (Win32 error {})",
                                           static_cast<unsigned long>(GetLastError())));
    }
    std::size_t done = 0;
    while (done < content.size()) {
        const std::size_t left = content.size() - done;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(left, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(h, content.data() + done, chunk, &written, nullptr) || written == 0u) {
            const auto r = fail("cannot write output file");
            CloseHandle(h);
            (void)DeleteFileW(tmp.c_str());
            return r;
        }
        done += written;
    }
    if (!FlushFileBuffers(h)) {
        const auto r = fail("cannot flush output file");
        CloseHandle(h);
        (void)DeleteFileW(tmp.c_str());
        return r;
    }
    if (!CloseHandle(h)) {
        return fail("cannot close output file");
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return fail("cannot rename the temporary output file into place");
    }
    return {};
}

}  // namespace pz::m11e
