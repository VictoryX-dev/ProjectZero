// SPDX-License-Identifier: GPL-3.0-or-later
// Frame-rate limiter of the presentation boundary (graphics.fpsLimit in the shared configuration).
//
// One limiter serves every swap chain of a guest process: before a host Present it waits until at
// least 1/N s have passed since the previous host Present was released (returned). The wait is a
// high-resolution waitable timer for all but the last short stretch, which is spun (never more than
// kMaxSpin, and never more than half of what remains), so a limited guest does not burn a core. It
// ends at once when the guest process is asked to exit (the exit-requested event of
// GuestProcessServices) and the present then goes on. A limit of 0 is "no limit": wait() returns
// without touching a clock.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace pz::abi {

class FrameLimiter {
public:
    using Clock = std::chrono::steady_clock;

    // What one wait() did.
    struct Outcome {
        bool waited{false};       // the present was early and was held back
        bool interrupted{false};  // ... and the exit request ended the wait before its time
        std::chrono::nanoseconds waited_for{0};  // time spent in wait(), 0 if it did not wait
    };

    static constexpr std::chrono::nanoseconds kMaxSpin = std::chrono::microseconds{1500};

    FrameLimiter() = default;
    FrameLimiter(const FrameLimiter&) = delete;
    FrameLimiter& operator=(const FrameLimiter&) = delete;

    // Sets the limit (frames per second, 0: none) and forgets the previous present.
    void configure(std::uint32_t fps_limit) noexcept {
        std::lock_guard lk{mu_};
        fps_ = fps_limit;
        interval_ = fps_limit == 0u ? std::chrono::nanoseconds{0}
                                    : std::chrono::nanoseconds{1'000'000'000ll / static_cast<long long>(fps_limit)};
        have_last_ = false;
    }

    [[nodiscard]] std::uint32_t fps_limit() const noexcept {
        std::lock_guard lk{mu_};
        return fps_;
    }

    // Holds the caller until 1/N s after the previous released present. `exit_event`: a HANDLE
    // (may be null) that, once signalled, ends the wait early.
    [[nodiscard]] Outcome wait(void* exit_event) noexcept {
        Outcome out{};
        Clock::time_point target{};
        {
            std::lock_guard lk{mu_};
            if (fps_ == 0u || !have_last_) {
                return out;
            }
            target = last_ + interval_;
        }
        const Clock::time_point begin = Clock::now();
        if (begin >= target) {
            return out;
        }
        out.waited = true;
        const HANDLE exit_h = static_cast<HANDLE>(exit_event);
        bool exit_seen = false;

        // The coarse part on a waitable timer; the last stretch is spun.
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(target - begin);
        const auto spin = std::min<std::chrono::nanoseconds>(kMaxSpin, remaining / 2);
        const auto coarse = remaining - spin;
        if (coarse > std::chrono::microseconds{100}) {
            HANDLE timer =
                CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (timer == nullptr) {
                timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            }
            if (timer != nullptr) {
                LARGE_INTEGER due{};
                due.QuadPart = -std::max<long long>(1, coarse.count() / 100);  // relative, 100 ns units
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
                    const HANDLE handles[2] = {timer, exit_h};
                    const DWORD n = exit_h != nullptr ? 2u : 1u;
                    exit_seen = WaitForMultipleObjects(n, handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 1u;
                }
                CloseHandle(timer);
            } else if (exit_h != nullptr) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(coarse).count();
                exit_seen = WaitForSingleObject(exit_h, static_cast<DWORD>(ms)) == WAIT_OBJECT_0;
            } else {
                Sleep(static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(coarse).count()));
            }
        }
        // The final stretch (the coarse wait may also have ended a little late: then nothing is left).
        while (!exit_seen && Clock::now() < target) {
            if (exit_h != nullptr && WaitForSingleObject(exit_h, 0) == WAIT_OBJECT_0) {
                exit_seen = true;
                break;
            }
            YieldProcessor();
        }
        out.interrupted = exit_seen && Clock::now() < target;
        out.waited_for = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin);
        return out;
    }

    // The host Present returned: the next frame's interval starts here.
    void released() noexcept {
        std::lock_guard lk{mu_};
        last_ = Clock::now();
        have_last_ = true;
    }

private:
    mutable std::mutex mu_;
    std::uint32_t fps_{0};
    std::chrono::nanoseconds interval_{0};
    Clock::time_point last_{};
    bool have_last_{false};
};

}  // namespace pz::abi
