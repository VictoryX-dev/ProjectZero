// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Blocking marks (V3B-18 / V3B-20): the guest's SuspendThread stops another guest thread only at a point where
// that thread holds nothing of the host's (private_win32.cpp, suspend_at_safepoint). One such point is "inside
// a blocking kernel call of the runtime's own waits": each of those calls is made through one of the wrappers
// below, which records - for the duration of the call only - where on the thread's stack the call was made.
// A suspender reads the record of a stopped thread without any lock the stopped thread could hold (a fixed,
// process-wide table of atomics) and accepts the thread as blocked when its user-mode context is the return of
// a system call made at most `depth` bytes below that record: a callback the kernel delivers inside the wait
// (an APC, a sent message) runs deeper than that (measured natively: 0x400 bytes and more below the record),
// so a thread stopped in one is not taken for a blocked one.
//
// Rules for a wrapper: nothing but the one kernel call runs while the record is set - no lock is taken, nothing
// is allocated (the slot is claimed before the record is set, lock-free). Records nest (a wait inside a callback
// inside a wait restores the outer record when it returns).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <intrin.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace pz::abi::detail {

// Stack bytes between a wrapper's record and the stack pointer of the system call it makes, plus a margin.
// Measured natively (Windows 11 26300, release and AddressSanitizer builds), from a local of the calling frame:
// WaitForMultipleObjectsEx 0x350, WaitForSingleObjectEx 0xE8, WaitOnAddress 0xF8, SleepEx 0x108, ReadFile of a
// pipe 0xC8, MsgWaitForMultipleObjectsEx 0x148, GetMessageW 0x1A8. A callback delivered inside such a wait
// starts 0x400 (sent message) or 0x6D0 (APC) bytes below the record, and a system call it makes lies deeper
// still. A depth that grows beyond a bound (another Windows build) only makes the wait unrecognised: the
// suspender then falls back to its sampling rule.
inline constexpr std::uintptr_t kMarkDepthWaitMultiple = 0x500u;
inline constexpr std::uintptr_t kMarkDepthSingle = 0x200u;
inline constexpr std::uintptr_t kMarkDepthMessageWait = 0x300u;

struct BlockingMarkSlot {
    std::atomic<std::uint32_t> tid{0};      // owning thread (0: free)
    std::atomic<std::uintptr_t> sp{0};      // record of the innermost marked call in progress (0: none)
    std::atomic<std::uintptr_t> depth{0};   // its bound
    std::atomic<std::uint32_t> holds_nothing{0};  // inside a HoldsNothingMark stretch (below; X12)
};

inline constexpr std::size_t kBlockingMarkSlots = 4096u;
inline BlockingMarkSlot g_blocking_marks[kBlockingMarkSlots];

// The calling thread's slot, claimed on first use; released when the thread ends.
struct BlockingMarkOwner {
    BlockingMarkSlot* slot{nullptr};
    ~BlockingMarkOwner() {
        if (slot != nullptr) {
            slot->sp.store(0u, std::memory_order_relaxed);
            slot->depth.store(0u, std::memory_order_relaxed);
            slot->holds_nothing.store(0u, std::memory_order_relaxed);
            slot->tid.store(0u, std::memory_order_release);
        }
    }
};
inline thread_local BlockingMarkOwner t_blocking_mark_owner;

[[nodiscard]] inline BlockingMarkSlot* blocking_mark_slot() noexcept {
    BlockingMarkOwner& o = t_blocking_mark_owner;
    if (o.slot != nullptr) {
        return o.slot;
    }
    const std::uint32_t me = ::GetCurrentThreadId();
    const std::size_t start = (me >> 2u) % kBlockingMarkSlots;
    for (std::size_t i = 0; i < kBlockingMarkSlots; ++i) {
        BlockingMarkSlot& s = g_blocking_marks[(start + i) % kBlockingMarkSlots];
        std::uint32_t expected = s.tid.load(std::memory_order_relaxed);
        if (expected == me) {
            // Left by an earlier thread with this id that ended without releasing it (never expected).
            s.sp.store(0u, std::memory_order_relaxed);
            s.holds_nothing.store(0u, std::memory_order_relaxed);
            o.slot = &s;
            return o.slot;
        }
        if (expected == 0u && s.tid.compare_exchange_strong(expected, me, std::memory_order_acq_rel)) {
            s.sp.store(0u, std::memory_order_relaxed);
            s.holds_nothing.store(0u, std::memory_order_relaxed);
            o.slot = &s;
            return o.slot;
        }
    }
    return nullptr;  // table full: this thread's waits are not recognised (the suspender's fallback applies)
}

// The slot of thread `tid`, or nullptr. Lock-free; call only while that thread is suspended (its record is
// then stable).
[[nodiscard]] inline BlockingMarkSlot* find_blocking_mark_slot(std::uint32_t tid) noexcept {
    if (tid == 0u) {
        return nullptr;
    }
    const std::size_t start = (tid >> 2u) % kBlockingMarkSlots;
    for (std::size_t i = 0; i < kBlockingMarkSlots; ++i) {
        BlockingMarkSlot& s = g_blocking_marks[(start + i) % kBlockingMarkSlots];
        if (s.tid.load(std::memory_order_acquire) == tid) {
            return &s;
        }
    }
    return nullptr;
}

// Sets the record around one kernel call. `record` is the address of the wrapper's return-address slot (a real
// stack address in every build, never a sanitizer's fake stack).
class BlockingMark {
public:
    BlockingMark(void* record, std::uintptr_t depth) noexcept : slot_(blocking_mark_slot()) {
        if (slot_ != nullptr) {
            prev_sp_ = slot_->sp.load(std::memory_order_relaxed);
            prev_depth_ = slot_->depth.load(std::memory_order_relaxed);
            slot_->depth.store(depth, std::memory_order_relaxed);
            slot_->sp.store(reinterpret_cast<std::uintptr_t>(record), std::memory_order_release);
        }
    }
    ~BlockingMark() {
        if (slot_ != nullptr) {
            slot_->sp.store(prev_sp_, std::memory_order_release);
            slot_->depth.store(prev_depth_, std::memory_order_relaxed);
        }
    }
    BlockingMark(const BlockingMark&) = delete;
    BlockingMark& operator=(const BlockingMark&) = delete;

private:
    BlockingMarkSlot* slot_;
    std::uintptr_t prev_sp_{0};
    std::uintptr_t prev_depth_{0};
};

// X12 (V3B-26): a stretch in which the calling thread holds nothing of the host's - the back-off of the guest's
// SuspendThread / ResumeThread between two attempts at the suspension table's lock (private_win32.cpp). A suspender
// accepts a thread stopped inside one as stopped at a safe point. Rules: construct it only on a path entered from
// guest code with no runtime lock held, after every lock taken on the way was released; inside it nothing but
// processor yields, SwitchToThread, a marked sleep and a clock read runs (no lock, no allocation); it ends before
// the next attempt at any lock. The flag is a sequentially consistent store on both edges and the suspender reads
// it only once the thread has stopped (GetThreadContext returned), so a stopped thread reads as flagged exactly
// when it stopped between the two stores.
class HoldsNothingMark {
public:
    HoldsNothingMark() noexcept : slot_(blocking_mark_slot()) {
        if (slot_ != nullptr) {
            slot_->holds_nothing.store(1u, std::memory_order_seq_cst);
        }
    }
    ~HoldsNothingMark() {
        if (slot_ != nullptr) {
            slot_->holds_nothing.store(0u, std::memory_order_seq_cst);
        }
    }
    HoldsNothingMark(const HoldsNothingMark&) = delete;
    HoldsNothingMark& operator=(const HoldsNothingMark&) = delete;

private:
    BlockingMarkSlot* slot_;
};

// ---- The marked kernel calls (each a small frame of its own, so the record lies just above the call) ---------

__declspec(noinline) inline DWORD marked_wait_multiple(DWORD n, const HANDLE* hs, BOOL all, DWORD ms,
                                                      BOOL alertable) noexcept {
    const BlockingMark mark{_AddressOfReturnAddress(), kMarkDepthWaitMultiple};
    return ::WaitForMultipleObjectsEx(n, hs, all, ms, alertable);
}

__declspec(noinline) inline DWORD marked_wait_single(HANDLE h, DWORD ms, BOOL alertable) noexcept {
    const BlockingMark mark{_AddressOfReturnAddress(), kMarkDepthSingle};
    return ::WaitForSingleObjectEx(h, ms, alertable);
}

__declspec(noinline) inline DWORD marked_sleep(DWORD ms, BOOL alertable) noexcept {
    const BlockingMark mark{_AddressOfReturnAddress(), kMarkDepthSingle};
    return ::SleepEx(ms, alertable);
}

using MarkedWaitOnAddressFn = BOOL(WINAPI*)(volatile VOID*, PVOID, SIZE_T, DWORD);
__declspec(noinline) inline BOOL marked_wait_on_address(MarkedWaitOnAddressFn fn, volatile VOID* addr, PVOID cmp,
                                                        SIZE_T size, DWORD ms) noexcept {
    const BlockingMark mark{_AddressOfReturnAddress(), kMarkDepthSingle};
    return fn(addr, cmp, size, ms);
}

__declspec(noinline) inline BOOL marked_read_file(HANDLE h, LPVOID b, DWORD n, LPDWORD r, LPOVERLAPPED ov) noexcept {
    const BlockingMark mark{_AddressOfReturnAddress(), kMarkDepthSingle};
    return ::ReadFile(h, b, n, r, ov);
}

__declspec(noinline) inline BOOL marked_read_console_w(HANDLE h, LPVOID b, DWORD n, LPDWORD r,
                                                       PCONSOLE_READCONSOLE_CONTROL c) noexcept {
    const BlockingMark mark{_AddressOfReturnAddress(), kMarkDepthSingle};
    return ::ReadConsoleW(h, b, n, r, c);
}

__declspec(noinline) inline BOOL marked_read_console_input_w(HANDLE h, PINPUT_RECORD b, DWORD n, LPDWORD r) noexcept {
    const BlockingMark mark{_AddressOfReturnAddress(), kMarkDepthSingle};
    return ::ReadConsoleInputW(h, b, n, r);
}

__declspec(noinline) inline DWORD marked_msg_wait(DWORD n, const HANDLE* hs, DWORD ms, DWORD wake_mask,
                                                 DWORD flags) noexcept {
    const BlockingMark mark{_AddressOfReturnAddress(), kMarkDepthMessageWait};
    return ::MsgWaitForMultipleObjectsEx(n, hs, ms, wake_mask, flags);
}

}  // namespace pz::abi::detail
