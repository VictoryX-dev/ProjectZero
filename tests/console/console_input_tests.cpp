// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: targeted tests of the console input interface (gameinput.dll!GameInputCreate and the
// objects behind it). A probe guest (tests/exec/payloads/console_input) imports the entry point by
// ordinal the way a title does, polls the current gamepad reading and reads the reading, the device and
// the gamepad state through their function tables; it checks every result itself and reports the first
// failing step through its exit code. The host controllers are a scripted fake ConsoleInputSource: no
// physical controller is read. The fake is scripted by round (the polls of slot 0; see the header of
// console_input_app.c). The tests pin the exit code, the counters, the exact texts of what is not
// implemented and that everything ends with the guest process.

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/console_input.hpp"
#include "pz/abi/console_runtime.hpp"
#include "pz/abi/guest_process.hpp"

namespace {

using namespace pz::abi;

// Host states the probe guest expects, as the console state it must read (kS1..kS3 in the guest).
HostGamepadState host_s1() {
    HostGamepadState s{};
    s.buttons = host_pad_button::kA | host_pad_button::kB | host_pad_button::kDpadUp | host_pad_button::kStart |
                host_pad_button::kLeftShoulder | host_pad_button::kLeftThumb;
    s.left_trigger = 128;
    s.right_trigger = 255;
    s.left_x = 16383;
    s.left_y = -16384;
    s.right_x = 0;
    s.right_y = 32767;
    return s;
}

HostGamepadState host_s2() {
    HostGamepadState s{};
    s.buttons = host_pad_button::kX | host_pad_button::kY | host_pad_button::kDpadDown | host_pad_button::kDpadLeft |
                host_pad_button::kDpadRight | host_pad_button::kBack | host_pad_button::kRightShoulder |
                host_pad_button::kRightThumb;
    s.left_trigger = 0;
    s.right_trigger = 1;
    s.left_x = -32768;
    s.left_y = 32767;
    s.right_x = -1000;
    s.right_y = 1000;
    return s;
}

HostGamepadState host_s3() {
    HostGamepadState s{};
    s.left_trigger = 7;
    return s;
}

using Frame = std::array<std::optional<HostGamepadState>, kConsoleGamepadSlots>;

// A fake host: frame n is what the controllers read in round n (a round is one poll of slot 0); after
// the last frame the last one stays.
class ScriptedSource final : public ConsoleInputSource {
public:
    explicit ScriptedSource(std::vector<Frame> frames) : frames_{std::move(frames)} {}

    bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override {
        if (index >= kConsoleGamepadSlots) {
            return false;
        }
        if (index == 0u) {
            ++rounds_;
        }
        ++polls_[index];
        if (frames_.empty()) {
            return false;
        }
        const std::size_t round = std::max<std::size_t>(rounds_.load(), 1u);
        const Frame& f = frames_[std::min(round, frames_.size()) - 1u];
        if (!f[index].has_value()) {
            return false;
        }
        out = *f[index];
        return true;
    }

    void restart() {
        rounds_ = 0;
        for (auto& p : polls_) {
            p = 0;
        }
    }
    [[nodiscard]] std::uint64_t rounds() const { return rounds_.load(); }
    [[nodiscard]] std::uint64_t polls(std::uint32_t index) const { return polls_[index].load(); }

private:
    std::vector<Frame> frames_;
    std::atomic<std::uint64_t> rounds_{0};
    std::array<std::atomic<std::uint64_t>, kConsoleGamepadSlots> polls_{};
};

// The script of console_input_app.c: slot 0 absent in round 1, S1 in rounds 2-4, S2 in rounds 5-7 (slot
// 2 holds S3 from round 6), slot 0 gone from round 8.
std::vector<Frame> probe_script() {
    const Frame none{};
    Frame s1{};
    s1[0] = host_s1();
    Frame s2{};
    s2[0] = host_s2();
    Frame s2_with_third = s2;
    s2_with_third[2] = host_s3();
    Frame gone{};
    gone[2] = host_s3();
    return {none, s1, s1, s1, s2, s2_with_third, s2_with_third, gone};
}

struct Outcome {
    GuestExitStatus status{};
    ConsoleRuntimeCounters counters{};
    std::vector<std::string> gaps;
    std::vector<ConsoleApiQuery> asked;
};

// Runs a probe guest once through `console`.
void run_probe(ConsoleRuntimeProvider& console, Outcome& out, const wchar_t* exe = L"console_input_app.exe") {
    GuestProcessConfig gc{};
    gc.host_package_root = std::filesystem::path{PZ_CONSOLE_INPUT_PAYLOAD_DIR};
    gc.exe_relative_path = exe;
    gc.providers = {&console};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    ASSERT_TRUE(gp.has_value()) << gp.error().message;
    auto loaded = (*gp)->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().detail << " " << loaded.error().module << "!" << loaded.error().symbol;
    auto status = (*gp)->run();
    ASSERT_TRUE(status.has_value()) << status.error().message;
    (*gp)->teardown();
    out.status = *status;
    out.counters = console.counters();
    out.gaps = console.unimplemented_input_methods();
    out.asked = console.unimplemented_api_queries();
}

void expect_pad_run(const Outcome& o, const ScriptedSource& host) {
    // 0x7001: every step of the probe passed - the interface (two references from two creates,
    // released to zero and back, no other interface), no reading with no controller, the exact console
    // state of a scripted pad (buttons, both sticks, both triggers), the same reading while the pad is
    // unchanged, a new reading with the next sequence number after it changed, readings per device,
    // the newest of two devices, a disconnected device, a held reading that outlives its device, and
    // the methods not implemented answering "not implemented". The exit code of a failing step names
    // it (see the header of console_input_app.c).
    EXPECT_EQ(o.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(o.status.exit_code, 0x7001u);

    const ConsoleRuntimeCounters& c = o.counters;
    EXPECT_EQ(c.input_interface_requests, 2u);
    EXPECT_EQ(c.input_readings_handed, 6u);
    // Round 1 (nothing connected), round 8 (device 0 asked for, gone) and round 10 (a kind not offered).
    EXPECT_EQ(c.input_no_reading_results, 3u);
    // Eight calls of methods not implemented, seven of them distinct.
    EXPECT_EQ(c.input_method_gap_calls, 8u);
    // One reading was not given back by the probe (round 5's, held to the end).
    EXPECT_EQ(c.input_readings_open, 1u);
    // The input module needs neither the runtime areas nor the console device.
    EXPECT_EQ(c.api_queries, 0u);
    EXPECT_EQ(c.device_create_calls, 0u);

    std::string listed;
    for (const auto& g : o.gaps) {
        listed += g + "; ";
    }
    ASSERT_EQ(o.gaps.size(), 7u) << listed;
    EXPECT_EQ(o.gaps[0], "input method at table offset 0x0 not implemented");
    EXPECT_EQ(o.gaps[1], "input method at table offset 0x28 not implemented");
    EXPECT_EQ(o.gaps[2], "input method at table offset 0x48 not implemented");
    EXPECT_EQ(o.gaps[3], "input method at table offset 0x68 not implemented");
    EXPECT_EQ(o.gaps[4], "input device method at table offset 0x28 not implemented");
    EXPECT_EQ(o.gaps[5], "input reading method at table offset 0x38 not implemented");
    EXPECT_EQ(o.gaps[6], "input reading method at table offset 0x0 not implemented");

    // What the provider asked the host: slot 0 once per call that reaches it, a call without a device
    // asks every slot once, a call for one device only that slot.
    EXPECT_EQ(host.rounds(), 11u);
    EXPECT_EQ(host.polls(1), 7u);
    EXPECT_EQ(host.polls(2), 7u);
    EXPECT_EQ(host.polls(3), 7u);
}

TEST(ConsoleInput, ProbeGuestReadsTheScriptedGamepad) {
    ScriptedSource host{probe_script()};
    ConsoleRuntimeConfig cfg{};
    cfg.input_source = &host;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pad_run(o, host);
}

// No controller is ever connected: the title is told there is no reading, every time, for the gamepad
// kind as for any other, and is never handed a neutral pad. (0x41x are the steps; the guest checks the
// result code and that the out pointer was cleared.)
TEST(ConsoleInput, WithNoControllerTheTitleGetsNoReading) {
    ScriptedSource host{{Frame{}}};
    ConsoleRuntimeConfig cfg{};
    cfg.input_source = &host;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_input_none_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(o.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(o.status.exit_code, 0x7002u);
    EXPECT_EQ(o.counters.input_interface_requests, 2u);
    EXPECT_EQ(o.counters.input_readings_handed, 0u);
    EXPECT_EQ(o.counters.input_no_reading_results, 3u);
    EXPECT_EQ(o.counters.input_readings_open, 0u);
    EXPECT_EQ(o.counters.input_method_gap_calls, 1u);
    ASSERT_EQ(o.gaps.size(), 1u);
    EXPECT_EQ(o.gaps[0], "input method at table offset 0x0 not implemented");
    // The provider did ask the host about the controllers, on each call.
    EXPECT_EQ(host.polls(0), 3u);
    EXPECT_EQ(host.polls(3), 3u);
}

// The same pad script against the no-controller probe is not a pass: the probe expects none.
TEST(ConsoleInput, ARunWithAControllerIsNotTheNoControllerRun) {
    ScriptedSource host{probe_script()};
    ConsoleRuntimeConfig cfg{};
    cfg.input_source = &host;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_input_none_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    // 0x410: the first poll finds slot 0 absent (round 1), 0x411: the second finds S1 and answers a reading.
    EXPECT_EQ(o.status.exit_code, 0x411u);
}

// The input objects belong to one guest process: a second guest on the same provider (and a second
// provider after the first) starts from scratch - sequence numbers from 1, reference counts from 0, no
// reading of the first left (the probe checks the first two itself) - and the counters of a finished run
// stay readable until the next attach.
TEST(ConsoleInput, EverythingEndsWithTheGuestProcess) {
    ScriptedSource host1{probe_script()};
    ConsoleRuntimeConfig cfg{};
    cfg.input_source = &host1;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());
    Outcome first;
    run_probe(**console, first);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pad_run(first, host1);
    EXPECT_EQ((*console)->counters().input_readings_handed, 6u);  // readable after the run
    EXPECT_EQ((*console)->unimplemented_input_methods().size(), 7u);

    // A second guest on the same provider, the fake's rounds started over: the same run (the probe checks
    // that the first reading of a device is sequence 1 and that the interface starts at reference 0).
    host1.restart();
    Outcome second;
    run_probe(**console, second);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pad_run(second, host1);

    // A second provider after the first ended.
    console->reset();
    ScriptedSource host2{probe_script()};
    ConsoleRuntimeConfig cfg2{};
    cfg2.input_source = &host2;
    auto other = ConsoleRuntimeProvider::create(cfg2);
    ASSERT_TRUE(other.has_value());
    Outcome third;
    run_probe(**other, third);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pad_run(third, host2);
}

// The mapping, one fact at a time: every host button to its console bit, triggers and sticks in range,
// -32768 floored at -1, the Y axis not flipped, no dead zone.
TEST(ConsoleInput, HostStateMapsToTheConsoleGamepadState) {
    struct Case {
        std::uint16_t host;
        std::uint32_t console;
    };
    const Case buttons[] = {
        {host_pad_button::kStart, console_pad_button::kMenu},
        {host_pad_button::kBack, console_pad_button::kView},
        {host_pad_button::kA, console_pad_button::kA},
        {host_pad_button::kB, console_pad_button::kB},
        {host_pad_button::kX, console_pad_button::kX},
        {host_pad_button::kY, console_pad_button::kY},
        {host_pad_button::kDpadUp, console_pad_button::kUp},
        {host_pad_button::kDpadDown, console_pad_button::kDown},
        {host_pad_button::kDpadLeft, console_pad_button::kLeft},
        {host_pad_button::kDpadRight, console_pad_button::kRight},
        {host_pad_button::kLeftShoulder, console_pad_button::kLeftShoulder},
        {host_pad_button::kRightShoulder, console_pad_button::kRightShoulder},
        {host_pad_button::kLeftThumb, console_pad_button::kLeftStick},
        {host_pad_button::kRightThumb, console_pad_button::kRightStick},
    };
    std::uint32_t all = 0;
    for (const Case& c : buttons) {
        HostGamepadState h{};
        h.buttons = c.host;
        const ConsoleGamepadState s = map_host_gamepad(h);
        EXPECT_EQ(s.buttons, c.console) << "host button " << c.host;
        all |= c.console;
    }
    EXPECT_EQ(all, 0x3FFFu);  // fourteen distinct bits

    const ConsoleGamepadState rest = map_host_gamepad(HostGamepadState{});
    EXPECT_EQ(rest.buttons, 0u);
    EXPECT_EQ(rest.left_trigger, 0.0f);
    EXPECT_EQ(rest.left_y, 0.0f);

    HostGamepadState h{};
    h.left_trigger = 255;
    h.right_trigger = 51;
    h.left_x = 32767;
    h.left_y = 32767;
    h.right_x = -32768;
    h.right_y = -16384;
    const ConsoleGamepadState s = map_host_gamepad(h);
    EXPECT_EQ(s.left_trigger, 1.0f);
    EXPECT_EQ(s.right_trigger, 0.2f);
    EXPECT_EQ(s.left_x, 1.0f);
    EXPECT_EQ(s.left_y, 1.0f);  // up is positive on both sides
    EXPECT_EQ(s.right_x, -1.0f);
    EXPECT_EQ(s.right_y, -16384.0f / 32767.0f);

    // No dead zone: a small deflection is reported as it is.
    HostGamepadState drift{};
    drift.left_x = 100;
    drift.right_y = -3;
    drift.left_trigger = 1;
    const ConsoleGamepadState d = map_host_gamepad(drift);
    EXPECT_EQ(d.left_x, 100.0f / 32767.0f);
    EXPECT_EQ(d.right_y, -3.0f / 32767.0f);
    EXPECT_EQ(d.left_trigger, 1.0f / 255.0f);
}

// ---- input isolation: the gate the overlay closes while a menu or dialog is open ----------------------------------

// A pad whose reading the test sets directly.
class LivePad final : public ConsoleInputSource {
public:
    bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override {
        if (index != 0u || !connected) {
            return false;
        }
        out = state;
        return true;
    }
    bool connected{true};
    HostGamepadState state{};
};

TEST(ConsoleInputGate, WhileBlockedTheTitleSeesAConnectedNeutralPadAndWhatTheHostHasIsNotLost) {
    LivePad pad;
    GatedConsoleInputSource gate{&pad};
    HostGamepadState out{};
    pad.state.buttons = host_pad_button::kA | host_pad_button::kDpadUp;
    pad.state.left_x = 12000;
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out, pad.state) << "open: the title sees the pad as it is";

    gate.set_title_input_blocked(true);
    EXPECT_TRUE(gate.title_input_blocked());
    out.buttons = 0xFFFFu;
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out, HostGamepadState{}) << "blocked: connected, nothing pressed, everything at rest";
    EXPECT_FALSE(gate.poll_gamepad(1, out)) << "an empty slot stays empty";
    pad.connected = false;
    EXPECT_FALSE(gate.poll_gamepad(0, out)) << "an unplugged pad is not made up";
    pad.connected = true;
    EXPECT_FALSE(gate.poll_gamepad(kConsoleGamepadSlots, out));
}

TEST(ConsoleInputGate, AfterTheReleaseWhatWasHeldStaysNeutralUntilItIsLetGoAndNothingElseIsWithheld) {
    LivePad pad;
    GatedConsoleInputSource gate{&pad};
    HostGamepadState out{};
    gate.set_title_input_blocked(true);
    // B (closing the menu), a stick and a trigger are held at the moment the input is given back.
    pad.state.buttons = host_pad_button::kB | host_pad_button::kLeftShoulder;
    pad.state.left_y = -20000;
    pad.state.left_trigger = 200;
    pad.state.right_x = 5000;  // below the latch threshold: not "held"
    gate.set_title_input_blocked(false);

    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out.buttons, 0u);
    EXPECT_EQ(out.left_y, 0);
    EXPECT_EQ(out.left_trigger, 0);
    EXPECT_EQ(out.right_x, 5000) << "a small deflection was not held, the title gets it";
    // A button pressed now, while B is still down, reaches the title; B does not.
    pad.state.buttons = host_pad_button::kB | host_pad_button::kLeftShoulder | host_pad_button::kX;
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out.buttons, host_pad_button::kX);
    // B let go: gone from the latch; pressing it again is a real press the title sees.
    pad.state.buttons = host_pad_button::kLeftShoulder;
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out.buttons, 0u);
    pad.state.buttons = host_pad_button::kLeftShoulder | host_pad_button::kB;
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out.buttons, host_pad_button::kB);
    // The stick returns to rest, then deflects again: the title sees it.
    pad.state.left_y = 0;
    pad.state.left_trigger = 0;
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out.left_y, 0);
    pad.state.left_y = -30000;
    pad.state.left_trigger = 255;
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out.left_y, -30000);
    EXPECT_EQ(out.left_trigger, 255);
}

TEST(ConsoleInputGate, TheHeldStateIsTakenAtTheReleaseEvenWhenTheTitleDidNotPollWhileBlockedAndRepeatedCallsAreHarmless) {
    LivePad pad;
    GatedConsoleInputSource gate{&pad};
    HostGamepadState out{};
    gate.set_title_input_blocked(false);  // already open: not a release
    gate.set_title_input_blocked(true);
    gate.set_title_input_blocked(true);
    pad.state.buttons = host_pad_button::kA;
    gate.set_title_input_blocked(false);
    gate.set_title_input_blocked(false);
    ASSERT_TRUE(gate.poll_gamepad(0, out));  // the first poll after the release: A was held at the release
    EXPECT_EQ(out.buttons, 0u);
    // A pad that was unplugged and is plugged in again starts clean.
    pad.connected = false;
    EXPECT_FALSE(gate.poll_gamepad(0, out));
    pad.connected = true;
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    EXPECT_EQ(out.buttons, host_pad_button::kA);
}

TEST(ConsoleInputGate, ATitleReadsNeutralThroughTheInterfaceWhileTheGateIsClosed) {
    // End to end without a guest: the console input area on top of the gate answers a neutral reading.
    LivePad pad;
    pad.state.buttons = host_pad_button::kA;
    pad.state.left_x = 30000;
    GatedConsoleInputSource gate{&pad};
    gate.set_title_input_blocked(true);
    HostGamepadState out{};
    ASSERT_TRUE(gate.poll_gamepad(0, out));
    const ConsoleGamepadState mapped = map_host_gamepad(out);
    EXPECT_EQ(mapped.buttons, 0u);
    EXPECT_EQ(mapped.left_x, 0.0f);
}

}  // namespace

// ---- the SDL3 source: unit conversion and the build's two states -------------------------------------------

TEST(ConsoleInputSdl, SdlAxisUnitsBecomeXInputUnitsWithNoDeadZone) {
    // SDL: up is negative. XInput: up is positive. A full deflection stays full, nothing is cut near the middle.
    EXPECT_EQ(sdl_axis_to_host_stick(0, true), 0);
    EXPECT_EQ(sdl_axis_to_host_stick(1, true), -1);
    EXPECT_EQ(sdl_axis_to_host_stick(-1, true), 1);
    EXPECT_EQ(sdl_axis_to_host_stick(-32768, true), 32767);
    EXPECT_EQ(sdl_axis_to_host_stick(32767, true), -32767);
    EXPECT_EQ(sdl_axis_to_host_stick(-32768, false), -32768);
    EXPECT_EQ(sdl_axis_to_host_stick(12345, false), 12345);
    // Triggers: 0..32767 -> 0..255, rounded, a value below zero is not a pull.
    EXPECT_EQ(sdl_trigger_to_host(0), 0u);
    EXPECT_EQ(sdl_trigger_to_host(-5), 0u);
    EXPECT_EQ(sdl_trigger_to_host(1), 0u);
    EXPECT_EQ(sdl_trigger_to_host(129), 1u);  // the first value that rounds up
    EXPECT_EQ(sdl_trigger_to_host(16384), 128u);
    EXPECT_EQ(sdl_trigger_to_host(32767), 255u);
    // The mapped console values are the XInput path's: a full SDL trigger reads exactly 1.0.
    HostGamepadState h{};
    h.left_trigger = sdl_trigger_to_host(32767);
    h.left_y = sdl_axis_to_host_stick(-32768, true);
    const ConsoleGamepadState c = map_host_gamepad(h);
    EXPECT_FLOAT_EQ(c.left_trigger, 1.0f);
    EXPECT_FLOAT_EQ(c.left_y, 1.0f);
}

TEST(ConsoleInputSdl, TheSdlSourceStartsOrSaysWhyItDidNot) {
    std::string why;
    std::unique_ptr<ConsoleInputSource> source = ConsoleInputSource::create_sdl(&why);
#ifdef PZ_TEST_HAS_SDL3
    // Starting SDL needs no controller: with none attached every slot is empty.
    if (source == nullptr) {
        GTEST_SKIP() << "SDL could not start on this machine: " << why;
    }
    HostGamepadState st{};
    for (std::uint32_t i = 0; i < kConsoleGamepadSlots; ++i) {
        (void)source->poll_gamepad(i, st);  // connected or not, it must not crash or hang
    }
    EXPECT_FALSE(source->poll_gamepad(kConsoleGamepadSlots, st));
#else
    EXPECT_EQ(source, nullptr);
    EXPECT_FALSE(why.empty());
#endif
}

// ---- keyboard and mouse as a controller --------------------------------------------------------------------

namespace {
KeyboardMouseInputSource::KeyProbe holding(std::vector<std::uint8_t> keys) {
    return [keys = std::move(keys)](std::uint8_t vk) { return std::find(keys.begin(), keys.end(), vk) != keys.end(); };
}
}  // namespace

TEST(ConsoleInputKeyboard, NamesOfControlsAndKeysResolveAndUnknownOnesDoNot) {
    EXPECT_EQ(pad_control_from_name("leftStickUp"), PadControl::LeftStickUp);
    EXPECT_EQ(pad_control_from_name("LEFTSTICKUP"), PadControl::LeftStickUp);
    EXPECT_EQ(pad_control_from_name("a"), PadControl::A);
    EXPECT_FALSE(pad_control_from_name("jump").has_value());
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(PadControl::kCount); ++i) {
        const auto c = static_cast<PadControl>(i);
        EXPECT_EQ(pad_control_from_name(pad_control_name(c)), c);
    }
    EXPECT_EQ(virtual_key_from_name("w"), static_cast<std::uint8_t>('W'));
    EXPECT_EQ(virtual_key_from_name("7"), static_cast<std::uint8_t>('7'));
    EXPECT_EQ(virtual_key_from_name("F12"), static_cast<std::uint8_t>(VK_F12));
    EXPECT_EQ(virtual_key_from_name("space"), static_cast<std::uint8_t>(VK_SPACE));
    EXPECT_EQ(virtual_key_from_name("Numpad3"), static_cast<std::uint8_t>(VK_NUMPAD3));
    EXPECT_EQ(virtual_key_from_name("Mouse2"), static_cast<std::uint8_t>(VK_RBUTTON));
    EXPECT_EQ(virtual_key_from_name("LeftShift"), static_cast<std::uint8_t>(VK_LSHIFT));
    EXPECT_FALSE(virtual_key_from_name("F25").has_value());
    EXPECT_FALSE(virtual_key_from_name("Hyper").has_value());
    EXPECT_FALSE(virtual_key_from_name("").has_value());
    EXPECT_FALSE(virtual_key_from_name("!").has_value());
}

TEST(ConsoleInputKeyboard, TheDefaultLayoutMapsButtonsSticksAndTriggersAndOppositeKeysCancel) {
    const KeyboardMouseMapping m = KeyboardMouseMapping::defaults();
    EXPECT_EQ(m.evaluate(holding({})), HostGamepadState{});
    HostGamepadState st = m.evaluate(holding({VK_RETURN, VK_ESCAPE, 'Z', 'Q'}));
    EXPECT_EQ(st.buttons, host_pad_button::kA | host_pad_button::kStart | host_pad_button::kLeftShoulder);
    EXPECT_EQ(st.left_trigger, 255u);
    EXPECT_EQ(st.right_trigger, 0u);
    st = m.evaluate(holding({'W'}));
    EXPECT_EQ(st.left_y, 32767);  // up is positive, as XInput's
    EXPECT_EQ(st.left_x, 0);
    st = m.evaluate(holding({'A'}));
    EXPECT_EQ(st.left_x, -32767);
    st = m.evaluate(holding({'W', 'S'}));
    EXPECT_EQ(st.left_y, 0);
    st = m.evaluate(holding({'D', 'W'}));  // a diagonal is not longer than a full deflection
    EXPECT_EQ(st.left_x, 23170);
    EXPECT_EQ(st.left_y, 23170);
    st = m.evaluate(holding({'L', 'K'}));
    EXPECT_EQ(st.right_x, 23170);
    EXPECT_EQ(st.right_y, -23170);
    st = m.evaluate(holding({VK_UP, VK_LEFT, 'F', 'H'}));
    EXPECT_EQ(st.buttons, host_pad_button::kDpadUp | host_pad_button::kDpadLeft | host_pad_button::kLeftThumb |
                              host_pad_button::kRightThumb);
}

TEST(ConsoleInputKeyboard, OverridesRebindAControlTakeAKeyFromItsOldControlAndReportWhatTheyCouldNotUse) {
    std::vector<std::string> problems;
    const KeyboardMouseMapping m = KeyboardMouseMapping::from_bindings(
        {{"a", "Space"}, {"x", "Mouse1"}, {"leftStickUp", "Up"}, {"b", ""}, {"jump", "J"}, {"y", "Hyper"}}, &problems);
    EXPECT_EQ(m.key_for(PadControl::A), static_cast<std::uint8_t>(VK_SPACE));
    EXPECT_EQ(m.key_for(PadControl::X), static_cast<std::uint8_t>(VK_LBUTTON));
    EXPECT_FALSE(m.key_for(PadControl::B).has_value());  // unbound
    EXPECT_EQ(m.key_for(PadControl::Y), static_cast<std::uint8_t>('Y'));  // the bad key left it alone
    // Up arrow moved from the d-pad to the stick: a key stands for one control.
    EXPECT_FALSE(m.key_for(PadControl::Up).has_value());
    EXPECT_EQ(m.key_for(PadControl::LeftStickUp), static_cast<std::uint8_t>(VK_UP));
    EXPECT_EQ(problems.size(), 2u);
    // The old Enter no longer presses A; Space does; Mouse1 presses X.
    EXPECT_EQ(m.evaluate(holding({VK_RETURN})).buttons, 0u);
    EXPECT_EQ(m.evaluate(holding({VK_SPACE})).buttons, host_pad_button::kA);
    EXPECT_EQ(m.evaluate(holding({VK_LBUTTON})).buttons, host_pad_button::kX);
}

TEST(ConsoleInputKeyboard, SlotZeroIsAlwaysConnectedAndMergesWithAPhysicalPadOtherSlotsPassThrough) {
    // No physical pad: slot 0 is the keyboard's, always there; the others are empty.
    {
        KeyboardMouseInputSource source{nullptr, KeyboardMouseMapping::defaults(), holding({VK_RETURN})};
        HostGamepadState st{};
        ASSERT_TRUE(source.poll_gamepad(0, st));
        EXPECT_EQ(st.buttons, host_pad_button::kA);
        HostGamepadState none{};
        EXPECT_FALSE(source.poll_gamepad(1, none));
    }
    // A physical pad in slots 0 and 2: slot 0 merges, slot 2 is the pad's own.
    struct TwoPads final : ConsoleInputSource {
        bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override {
            if (index == 0u) {
                out = HostGamepadState{};
                out.buttons = host_pad_button::kB;
                out.left_x = -20000;
                out.left_y = 5000;
                out.left_trigger = 100;
                return true;
            }
            if (index == 2u) {
                out = HostGamepadState{};
                out.buttons = host_pad_button::kY;
                return true;
            }
            return false;
        }
    } pads;
    KeyboardMouseInputSource source{&pads, KeyboardMouseMapping::defaults(), holding({'D', 'Z'})};
    HostGamepadState st{};
    ASSERT_TRUE(source.poll_gamepad(0, st));
    EXPECT_EQ(st.buttons, host_pad_button::kB);
    EXPECT_EQ(st.left_x, 32767);   // the key's full deflection is further than the stick's -20000
    EXPECT_EQ(st.left_y, 5000);    // the pad's, the key adds nothing on that axis
    EXPECT_EQ(st.left_trigger, 255u);
    ASSERT_TRUE(source.poll_gamepad(2, st));
    EXPECT_EQ(st.buttons, host_pad_button::kY);
    EXPECT_FALSE(source.poll_gamepad(1, st));
    // The merge rule itself.
    HostGamepadState a{};
    a.left_x = -30000;
    HostGamepadState b{};
    b.left_x = 20000;
    EXPECT_EQ(merge_host_gamepads(a, b).left_x, -30000);
}

TEST(ConsoleInputKeyboard, AGatedKeyboardSourceIsNeutralWhileTheOverlayHoldsInputButStillConnected) {
    KeyboardMouseInputSource kbm{nullptr, KeyboardMouseMapping::defaults(), holding({VK_RETURN})};
    GatedConsoleInputSource gate{&kbm};
    gate.set_title_input_blocked(true);
    HostGamepadState st{};
    ASSERT_TRUE(gate.poll_gamepad(0, st));
    EXPECT_EQ(st, HostGamepadState{});
    gate.set_title_input_blocked(false);
    ASSERT_TRUE(gate.poll_gamepad(0, st));
    EXPECT_EQ(st.buttons, 0u);  // Enter was held at the release: neutral until it is let go
}


// ---- the keyboard as a device of its own ---------------------------------------------------------------------------

namespace {

// A host with a keyboard and no controller: round n (a call of poll_keyboard) holds the keys of frame n; after
// the last frame the last one stays.
class KeyScriptSource final : public ConsoleInputSource {
public:
    explicit KeyScriptSource(std::vector<std::vector<std::uint8_t>> frames) : frames_{std::move(frames)} {}
    bool poll_gamepad(std::uint32_t, HostGamepadState&) noexcept override { return false; }
    bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept override {
        const std::size_t round = ++rounds_;
        held = frames_.empty() ? std::vector<std::uint8_t>{} : frames_[std::min(round, frames_.size()) - 1u];
        return true;
    }
    [[nodiscard]] std::uint64_t rounds() const { return rounds_.load(); }

private:
    std::vector<std::vector<std::uint8_t>> frames_;
    std::atomic<std::uint64_t> rounds_{0};
};

// One connected pad at rest in slot 0 that records the vibration it is told to make.
class RumbleSource final : public ConsoleInputSource {
public:
    struct Call {
        std::uint32_t index;
        std::uint16_t low;
        std::uint16_t high;
        bool operator==(const Call&) const = default;
    };
    bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override {
        if (index != 0u) {
            return false;
        }
        out = HostGamepadState{};
        return true;
    }
    void set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept override {
        std::lock_guard lk{mu};
        calls.push_back(Call{index, low, high});
    }
    [[nodiscard]] std::vector<Call> recorded() {
        std::lock_guard lk{mu};
        return calls;
    }

private:
    std::mutex mu;
    std::vector<Call> calls;
};

}  // namespace

// The keyboard reading kind (0x10): an empty reading at rest (the keyboard is connected), a new reading when the
// keys change and the same one while they do not, keys in virtual-key order with the scan code and no character,
// room-limited copies, the device's id / kind / motors, and what is not served: no gamepad state on a keyboard
// reading, no reading of the mouse kind, and the mouse state slot is a recorded gap (ReVIctory serves none).
TEST(ConsoleInput, ProbeGuestReadsTheScriptedKeyboard) {
    KeyScriptSource host{{std::vector<std::uint8_t>{}, std::vector<std::uint8_t>{0x0D, 0x41},
                          std::vector<std::uint8_t>{0x0D, 0x41}, std::vector<std::uint8_t>{0x1B}}};
    ConsoleRuntimeConfig cfg{};
    cfg.input_source = &host;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_input_keys_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(o.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(o.status.exit_code, 0x7003u);
    EXPECT_EQ(o.counters.input_interface_requests, 2u);
    EXPECT_EQ(o.counters.input_readings_handed, 6u);
    EXPECT_EQ(o.counters.input_no_reading_results, 3u);  // the gamepad kind twice, the mouse kind
    EXPECT_EQ(o.counters.input_readings_open, 2u);       // the first two readings were not given back
    EXPECT_EQ(o.counters.input_method_gap_calls, 2u);
    ASSERT_EQ(o.gaps.size(), 2u);
    EXPECT_EQ(o.gaps[0], "input method at table offset 0x0 not implemented");
    EXPECT_EQ(o.gaps[1], "input reading method at table offset 0x80 not implemented");
    EXPECT_EQ(host.rounds(), 10u);
}

// A pad's device vibrates through slot 0x50: the two body motors reach the source as 0..65535 (clamped, a NaN is
// no level, no parameters stop it), a trigger motor request is recorded once and not driven, and what is still
// running when the guest ends is stopped.
TEST(ConsoleInput, ProbeGuestRumblesThePadAndItStopsWhenTheGuestEnds) {
    RumbleSource host;
    ConsoleRuntimeConfig cfg{};
    cfg.input_source = &host;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_input_rumble_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(o.status.exit_code, 0x7004u);
    using Call = RumbleSource::Call;
    const std::vector<Call> expected = {
        {0, 32767, 65535}, {0, 16383, 0}, {0, 0, 0}, {0, 65535, 0}, {0, 0, 0},
        {0, 0, 49151},     {0, 0, 0},     {0, 0, 0}, {0, 65535, 32767},
        {0, 0, 0},  // the guest ended with the last effect running: stopped by the provider
    };
    EXPECT_EQ(host.recorded(), expected);
    ASSERT_EQ(o.gaps.size(), 2u);
    EXPECT_EQ(o.gaps[0], "input method at table offset 0x0 not implemented");
    EXPECT_EQ(o.gaps[1], "input device rumble of the trigger motors not driven");
    EXPECT_EQ(o.counters.input_method_gap_calls, 1u);  // the note is not a call of a method that is not there
}

TEST(ConsoleInput, WithVibrationOffTheTitlesRumbleIsAcceptedAndNothingReachesTheController) {
    RumbleSource host;
    ConsoleInputTuning tuning{};
    tuning.vibration_percent = 0;
    TunedConsoleInputSource tuned{&host, tuning};
    ConsoleRuntimeConfig cfg{};
    cfg.input_source = &tuned;
    auto console = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_input_rumble_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(o.status.exit_code, 0x7004u) << "not a failure for the title: every request was accepted";
    EXPECT_TRUE(host.recorded().empty());
    EXPECT_EQ(tuned.rumble_sent(), 0u);
    EXPECT_GT(tuned.rumble_withheld(), 0u);
    ASSERT_EQ(o.gaps.size(), 2u);  // the same recorded gaps as with vibration on
}

TEST(ConsoleInput, ReducedVibrationScalesTheTitlesRumbleAndFullStrengthIsExactlyWhatTheTitleAsked) {
    using Call = RumbleSource::Call;
    const std::vector<Call> asked = {
        {0, 32767, 65535}, {0, 16383, 0}, {0, 0, 0}, {0, 65535, 0}, {0, 0, 0},
        {0, 0, 49151},     {0, 0, 0},     {0, 0, 0}, {0, 65535, 32767}, {0, 0, 0},
    };
    for (const std::uint32_t pct : {100u, 50u}) {
        RumbleSource host;
        ConsoleInputTuning tuning{};
        tuning.vibration_percent = pct;
        TunedConsoleInputSource tuned{&host, tuning};
        ConsoleRuntimeConfig cfg{};
        cfg.input_source = &tuned;
        auto console = ConsoleRuntimeProvider::create(cfg);
        ASSERT_TRUE(console.has_value());
        Outcome o;
        run_probe(**console, o, L"console_input_rumble_app.exe");
        if (::testing::Test::HasFatalFailure()) {
            return;
        }
        EXPECT_EQ(o.status.exit_code, 0x7004u);
        std::vector<Call> expected;
        for (const Call& c : asked) {
            expected.push_back(Call{c.index, static_cast<std::uint16_t>((c.low * pct + 50u) / 100u),
                                    static_cast<std::uint16_t>((c.high * pct + 50u) / 100u)});
        }
        EXPECT_EQ(host.recorded(), expected) << pct << "%";
        if (pct == 100u) {
            EXPECT_EQ(host.recorded(), asked);
        }
    }
}

TEST(ConsoleInput, TurningVibrationOffWhileItRunsStopsItAndTurningItOnAppliesTheLatestRequest) {
    using Call = RumbleSource::Call;
    RumbleSource host;
    TunedConsoleInputSource tuned{&host, ConsoleInputTuning{}};
    tuned.set_rumble(0, 1000, 2000);
    EXPECT_EQ(host.recorded(), (std::vector<Call>{{0, 1000, 2000}}));

    tuned.set_vibration_percent(0);  // what runs stops, once
    EXPECT_EQ(host.recorded(), (std::vector<Call>{{0, 1000, 2000}, {0, 0, 0}}));
    tuned.set_rumble(0, 3000, 4000);  // accepted, nothing sent
    tuned.set_rumble(1, 5, 5);
    EXPECT_EQ(host.recorded().size(), 2u);
    EXPECT_EQ(tuned.rumble_withheld(), 2u);

    tuned.set_vibration_percent(200);  // taken as 100: the title's latest request runs again
    EXPECT_EQ(tuned.vibration_percent(), 100u);
    const std::vector<Call> after = host.recorded();
    EXPECT_NE(std::find(after.begin(), after.end(), (Call{0, 3000, 4000})), after.end());
    EXPECT_NE(std::find(after.begin(), after.end(), (Call{1, 5, 5})), after.end());

    tuned.set_rumble(kConsoleGamepadSlots, 5, 5);  // out of range: ignored
    tuned.set_vibration_percent(50);
    EXPECT_EQ(host.recorded().back(), (Call{1, 3, 3}));  // 5 * 50% = 2.5, rounded up
}

TEST(ConsoleInputDeadZone, ZeroLeavesEveryValueRawAndTheDefaultTuningChangesNothing) {
    std::int16_t x = 1234;
    std::int16_t y = -5678;
    apply_stick_deadzone(x, y, 0);
    EXPECT_EQ(x, 1234);
    EXPECT_EQ(y, -5678);

    LivePad pad;
    pad.state = host_s1();
    TunedConsoleInputSource tuned{&pad, ConsoleInputTuning{}};
    HostGamepadState got{};
    ASSERT_TRUE(tuned.poll_gamepad(0, got));
    EXPECT_EQ(got, host_s1());
}

TEST(ConsoleInputDeadZone, InsideTheZoneReadsZeroAndPastItTheRangeRescalesToFullDeflection) {
    // 10%: radius 3277 of 32767. Inside (and on the edge) reads rest, in any direction.
    for (const auto& [ix, iy] : std::vector<std::pair<int, int>>{{3000, 0}, {0, -3000}, {2000, 2000}, {-3277, 0}}) {
        std::int16_t x = static_cast<std::int16_t>(ix);
        std::int16_t y = static_cast<std::int16_t>(iy);
        apply_stick_deadzone(x, y, 10);
        EXPECT_EQ(x, 0) << ix << "," << iy;
        EXPECT_EQ(y, 0) << ix << "," << iy;
    }
    // Full deflection stays full, on an axis and (clamped to the circle) at a corner.
    std::int16_t x = 32767, y = 0;
    apply_stick_deadzone(x, y, 10);
    EXPECT_EQ(x, 32767);
    EXPECT_EQ(y, 0);
    x = -32768;
    y = 0;
    apply_stick_deadzone(x, y, 10);
    EXPECT_EQ(x, -32767);
    x = 32767;
    y = 32767;
    apply_stick_deadzone(x, y, 50);
    EXPECT_NEAR(std::hypot(x / 32767.0, y / 32767.0), 1.0, 1e-3);
    EXPECT_EQ(x, y);
    // Half way between the edge of a 20% zone and full (60% of the range) reads 50%; the direction is kept.
    x = static_cast<std::int16_t>(0.6 * 32767.0);
    y = 0;
    apply_stick_deadzone(x, y, 20);
    EXPECT_NEAR(x / 32767.0, 0.5, 1e-3);
    x = static_cast<std::int16_t>(-0.6 * 32767.0 * 0.6);
    y = static_cast<std::int16_t>(0.6 * 32767.0 * 0.8);  // a 0.6 deflection at (-0.6, 0.8)
    apply_stick_deadzone(x, y, 20);
    EXPECT_NEAR(x / 32767.0, -0.5 * 0.6, 2e-3);
    EXPECT_NEAR(y / 32767.0, 0.5 * 0.8, 2e-3);
}

TEST(ConsoleInputDeadZone, EachStickHasItsOwnZoneAndTriggersAndButtonsAreUntouched) {
    LivePad pad;
    pad.state.buttons = host_pad_button::kA;
    pad.state.left_trigger = 3;
    pad.state.left_x = 2000;
    pad.state.right_x = 2000;
    ConsoleInputTuning tuning{};
    tuning.left_stick_deadzone_percent = 10;  // right stays raw
    TunedConsoleInputSource tuned{&pad, tuning};
    HostGamepadState got{};
    ASSERT_TRUE(tuned.poll_gamepad(0, got));
    EXPECT_EQ(got.left_x, 0);
    EXPECT_EQ(got.right_x, 2000);
    EXPECT_EQ(got.buttons, host_pad_button::kA);
    EXPECT_EQ(got.left_trigger, 3);
    pad.connected = false;
    EXPECT_FALSE(tuned.poll_gamepad(0, got));
}

TEST(ConsoleInputDeadZone, TriggerZoneReadsReleasedInsideAndRescalesSoAFullPullStaysFull) {
    for (const std::uint32_t pct : {0u, 5u, 50u}) {
        std::uint8_t full = 255;
        apply_trigger_deadzone(full, pct);
        EXPECT_EQ(full, 255) << pct;
        std::uint8_t none = 0;
        apply_trigger_deadzone(none, pct);
        EXPECT_EQ(none, 0) << pct;
    }
    std::uint8_t v = 10;
    apply_trigger_deadzone(v, 0);  // raw
    EXPECT_EQ(v, 10);
    v = 12;  // 5% of 255 = 12.75: inside
    apply_trigger_deadzone(v, 5);
    EXPECT_EQ(v, 0);
    v = 20;  // past the zone: (20/255 - .05) / .95 * 255 = 7.4
    apply_trigger_deadzone(v, 5);
    EXPECT_NEAR(v, 7, 1);
    v = 128;  // 20% zone: (128/255 - .2) / .8 = 0.377 -> 96
    apply_trigger_deadzone(v, 20);
    EXPECT_NEAR(v, 96, 1);
    std::uint8_t prev = 0;  // monotonic
    for (int i = 0; i <= 255; ++i) {
        std::uint8_t t = static_cast<std::uint8_t>(i);
        apply_trigger_deadzone(t, 30);
        EXPECT_GE(t, prev) << i;
        prev = t;
    }
}

TEST(ConsoleInputDeadZone, TheTunedSourceAppliesEachTriggersOwnZoneAndLeavesSticksAndButtons) {
    LivePad pad;
    pad.state.buttons = host_pad_button::kA;
    pad.state.left_trigger = 20;
    pad.state.right_trigger = 20;
    pad.state.left_x = 1000;
    ConsoleInputTuning tuning{};
    tuning.left_trigger_deadzone_percent = 10;  // right stays raw
    TunedConsoleInputSource tuned{&pad, tuning};
    HostGamepadState got{};
    ASSERT_TRUE(tuned.poll_gamepad(0, got));
    EXPECT_EQ(got.left_trigger, 0);   // 20 / 255 = 7.8% < 10%
    EXPECT_EQ(got.right_trigger, 20);
    EXPECT_EQ(got.left_x, 1000);
    EXPECT_EQ(got.buttons, host_pad_button::kA);
    pad.state.left_trigger = 255;
    ASSERT_TRUE(tuned.poll_gamepad(0, got));
    EXPECT_EQ(got.left_trigger, 255);
    // Through the console mapping a full pull is 1.0.
    EXPECT_FLOAT_EQ(map_host_gamepad(got).left_trigger, 1.0f);
}

TEST(ConsoleInputBindings, WithoutEntriesEveryButtonReadsItselfAndANamedButtonTakesTheOthersPlace) {
    const ControllerButtonMapping id = ControllerButtonMapping::from_bindings({}, nullptr);
    EXPECT_TRUE(id.is_identity());
    const std::uint16_t all = host_pad_button::kA | host_pad_button::kB | host_pad_button::kDpadUp |
                              host_pad_button::kStart | host_pad_button::kRightThumb;
    EXPECT_EQ(id.apply(all), all);

    // {"a": "b"}: the title's A reads the physical B; B, which A now takes, no longer drives its own control.
    std::vector<std::string> problems;
    const ControllerButtonMapping m = ControllerButtonMapping::from_bindings({{"a", "b"}}, &problems);
    EXPECT_TRUE(problems.empty());
    EXPECT_FALSE(m.is_identity());
    EXPECT_EQ(m.apply(host_pad_button::kB), host_pad_button::kA);
    EXPECT_EQ(m.apply(host_pad_button::kA), 0);  // the physical A drives nothing
    EXPECT_EQ(m.apply(host_pad_button::kX), host_pad_button::kX);  // others unchanged
    EXPECT_EQ(m.source_of(PadControl::A), host_pad_button::kB);
    EXPECT_EQ(m.source_of(PadControl::B), 0);
}

TEST(ConsoleInputBindings, ASwapSeveralControlsOnOnePhysicalButtonAndUnbindingWork) {
    const ControllerButtonMapping swap =
        ControllerButtonMapping::from_bindings({{"a", "b"}, {"B", "A"}}, nullptr);  // names ignore case
    EXPECT_EQ(swap.apply(host_pad_button::kA), host_pad_button::kB);
    EXPECT_EQ(swap.apply(host_pad_button::kB), host_pad_button::kA);
    EXPECT_EQ(swap.apply(host_pad_button::kA | host_pad_button::kB), host_pad_button::kA | host_pad_button::kB);

    const ControllerButtonMapping two =
        ControllerButtonMapping::from_bindings({{"x", "leftShoulder"}, {"y", "leftShoulder"}}, nullptr);
    EXPECT_EQ(two.apply(host_pad_button::kLeftShoulder), host_pad_button::kX | host_pad_button::kY);

    const ControllerButtonMapping off = ControllerButtonMapping::from_bindings({{"menu", ""}}, nullptr);
    EXPECT_EQ(off.apply(host_pad_button::kStart), 0);
    EXPECT_EQ(off.apply(host_pad_button::kBack), host_pad_button::kBack);
}

TEST(ConsoleInputBindings, UnknownNamesAxesAndATargetNamedTwiceAreReportedAndSkipped) {
    std::vector<std::string> problems;
    const ControllerButtonMapping m = ControllerButtonMapping::from_bindings(
        {{"jump", "a"}, {"a", "Space"}, {"leftTrigger", "a"}, {"b", "rightStickUp"}, {"x", "y"}, {"X", "a"}}, &problems);
    EXPECT_EQ(problems.size(), 5u);  // the unknown action, the key name, the trigger, the stick direction, the duplicate
    EXPECT_EQ(m.apply(host_pad_button::kY), host_pad_button::kX);  // the first x entry applied
    EXPECT_EQ(m.apply(host_pad_button::kA), host_pad_button::kA);  // nothing else changed
}

TEST(ConsoleInputBindings, TheRemappedSourceChangesOnlyTheButtonsOfThePhysicalPadAndPassesTheRestOn) {
    LivePad pad;
    pad.state.buttons = host_pad_button::kB | host_pad_button::kDpadUp;
    pad.state.left_x = 4000;
    pad.state.right_trigger = 77;
    RemappedConsoleInputSource remapped{&pad, ControllerButtonMapping::from_bindings({{"a", "b"}}, nullptr)};
    HostGamepadState got{};
    ASSERT_TRUE(remapped.poll_gamepad(0, got));
    EXPECT_EQ(got.buttons, host_pad_button::kA | host_pad_button::kDpadUp);
    EXPECT_EQ(got.left_x, 4000);
    EXPECT_EQ(got.right_trigger, 77);
    // The source underneath (what the overlay reads) still has the physical buttons.
    HostGamepadState physical{};
    ASSERT_TRUE(pad.poll_gamepad(0, physical));
    EXPECT_EQ(physical.buttons, host_pad_button::kB | host_pad_button::kDpadUp);
    pad.connected = false;
    EXPECT_FALSE(remapped.poll_gamepad(0, got));
}

TEST(ConsoleInputBindings, TheKeyboardStandInPadIsNotRemappedOnlyThePhysicalControllerIs) {
    LivePad pad;
    pad.state.buttons = host_pad_button::kB;  // physical B
    RemappedConsoleInputSource remapped{&pad, ControllerButtonMapping::from_bindings({{"a", "b"}}, nullptr)};
    // Backspace is the keyboard layout's B.
    KeyboardMouseInputSource kb{&remapped, KeyboardMouseMapping::defaults(),
                                [](std::uint8_t vk) { return vk == VK_BACK; }};
    HostGamepadState got{};
    ASSERT_TRUE(kb.poll_gamepad(0, got));
    // The physical B is the title's A; the keyboard's own B stays B (not turned into A by the remap).
    EXPECT_EQ(got.buttons, host_pad_button::kA | host_pad_button::kB);
}

TEST(ConsoleInputKeyboard, HeldKeysAreCollectedInOrderWithoutTheGenericModifiers) {
    const auto keys = collect_held_keys([](std::uint8_t vk) {
        return vk == 'A' || vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_RETURN ||
               vk == VK_LBUTTON || vk == VK_RBUTTON;
    });
    // Mouse buttons are below 0x08 and the generic Shift / Ctrl / Alt are not keys of the device.
    EXPECT_EQ(keys, (std::vector<std::uint8_t>{VK_RETURN, 'A', VK_LSHIFT}));
    EXPECT_TRUE(collect_held_keys([](std::uint8_t) { return false; }).empty());
}

TEST(ConsoleInputKeyboard, TheKeyboardMouseSourceReportsTheProbesKeysAndTheDefaultSourceHasNoKeyboard) {
    KeyboardMouseInputSource kbm{nullptr, KeyboardMouseMapping::defaults(), holding({'W', VK_SPACE})};
    std::vector<std::uint8_t> held{99};
    ASSERT_TRUE(kbm.poll_keyboard(held));
    EXPECT_EQ(held, (std::vector<std::uint8_t>{VK_SPACE, 'W'}));
    LivePad pad;
    held = {1, 2};
    EXPECT_FALSE(pad.poll_keyboard(held)) << "a source that says nothing has no keyboard";
    EXPECT_EQ(held, (std::vector<std::uint8_t>{1, 2}));
    // The mapping's rumble goes to the physical controllers; with none it is dropped.
    RumbleSource rumble;
    KeyboardMouseInputSource with_pad{&rumble, KeyboardMouseMapping::defaults(), holding({})};
    with_pad.set_rumble(0, 5, 6);
    EXPECT_EQ(rumble.recorded(), (std::vector<RumbleSource::Call>{{0, 5, 6}}));
    kbm.set_rumble(0, 5, 6);
}

namespace {
// A keyboard whose held keys the test sets.
class LiveKeys final : public ConsoleInputSource {
public:
    bool poll_gamepad(std::uint32_t, HostGamepadState&) noexcept override { return false; }
    bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept override {
        if (!connected) {
            return false;
        }
        held = keys;
        return true;
    }
    bool connected{true};
    std::vector<std::uint8_t> keys;
};
}  // namespace

TEST(ConsoleInputGate, WhileBlockedTheKeyboardIsConnectedAndEmptyAndAfterTheReleaseHeldKeysStayUnheldUntilLetGo) {
    LiveKeys kb;
    GatedConsoleInputSource gate{&kb};
    std::vector<std::uint8_t> held;
    kb.keys = {VK_RETURN, 'A'};
    ASSERT_TRUE(gate.poll_keyboard(held));
    EXPECT_EQ(held, (std::vector<std::uint8_t>{VK_RETURN, 'A'})) << "open: the title sees the keys";

    gate.set_title_input_blocked(true);
    held = {1};
    ASSERT_TRUE(gate.poll_keyboard(held));
    EXPECT_TRUE(held.empty()) << "blocked: connected, nothing held";
    kb.connected = false;
    EXPECT_FALSE(gate.poll_keyboard(held)) << "no keyboard is not made up";
    kb.connected = true;

    // Enter (confirming a dialog) is still down when the input is given back.
    kb.keys = {VK_RETURN};
    gate.set_title_input_blocked(false);
    ASSERT_TRUE(gate.poll_keyboard(held));
    EXPECT_TRUE(held.empty());
    kb.keys = {VK_RETURN, 'S'};  // S is a real press
    ASSERT_TRUE(gate.poll_keyboard(held));
    EXPECT_EQ(held, (std::vector<std::uint8_t>{'S'}));
    kb.keys = {VK_RETURN, VK_SPACE, 'S'};
    ASSERT_TRUE(gate.poll_keyboard(held));
    EXPECT_EQ(held, (std::vector<std::uint8_t>{VK_SPACE, 'S'}));
    kb.keys = {'S'};  // Enter let go: pressing it again is a real press
    ASSERT_TRUE(gate.poll_keyboard(held));
    EXPECT_EQ(held, (std::vector<std::uint8_t>{'S'}));
    kb.keys = {VK_RETURN, 'S'};
    ASSERT_TRUE(gate.poll_keyboard(held));
    EXPECT_EQ(held, (std::vector<std::uint8_t>({VK_RETURN, 'S'})));
}

TEST(ConsoleInputGate, WhileBlockedRumbleStopsAndTheTitlesRequestsAreKeptNotPassedOnAndResumeOnTheRelease) {
    RumbleSource pad;
    GatedConsoleInputSource gate{&pad};
    using Call = RumbleSource::Call;
    gate.set_rumble(0, 1000, 2000);
    EXPECT_EQ(pad.recorded(), (std::vector<Call>{{0, 1000, 2000}}));

    gate.set_title_input_blocked(true);  // what runs stops
    EXPECT_EQ(pad.recorded().back(), (Call{0, 0, 0}));
    const std::size_t at_block = pad.recorded().size();
    gate.set_rumble(0, 3000, 4000);  // asked while blocked: kept, not passed on
    gate.set_rumble(1, 1, 1);
    EXPECT_EQ(pad.recorded().size(), at_block);

    gate.set_title_input_blocked(false);  // the latest request of the title runs again
    const std::vector<Call> after = pad.recorded();
    EXPECT_NE(std::find(after.begin(), after.end(), (Call{0, 3000, 4000})), after.end());
    // Slot 1's request was made while blocked, so it runs now too.
    EXPECT_NE(std::find(after.begin(), after.end(), (Call{1, 1, 1})), after.end());

    // A title that had stopped its rumble before the menu opened gets nothing restarted.
    gate.set_rumble(0, 0, 0);
    gate.set_rumble(1, 0, 0);
    gate.set_title_input_blocked(true);
    gate.set_title_input_blocked(false);
    const std::size_t settled = pad.recorded().size();
    gate.set_title_input_blocked(true);
    gate.set_title_input_blocked(false);
    EXPECT_EQ(pad.recorded().size(), settled);
    // Out of range: ignored.
    gate.set_rumble(kConsoleGamepadSlots, 5, 5);
    EXPECT_EQ(pad.recorded().size(), settled);
}
