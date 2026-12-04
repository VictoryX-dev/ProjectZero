// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/kernel/kernel_object.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>

namespace pz::kernel {

namespace {

std::atomic<std::uint64_t> g_next_object_id{1};

using WaitOnAddressFn = BOOL(WINAPI*)(
    volatile VOID* Address,
    PVOID CompareAddress,
    SIZE_T AddressSize,
    DWORD dwMilliseconds);
using WakeByAddressSingleFn = VOID(WINAPI*)(PVOID Address);
using WakeByAddressAllFn = VOID(WINAPI*)(PVOID Address);

struct SynchApiTable {
    WaitOnAddressFn wait_on_address{nullptr};
    WakeByAddressSingleFn wake_single{nullptr};
    WakeByAddressAllFn wake_all{nullptr};
};

template <typename FnPtr>
void resolve_proc(HMODULE mod, const char* name, FnPtr& out) noexcept {
    if (mod == nullptr || out != nullptr) {
        return;
    }
    const FARPROC proc = GetProcAddress(mod, name);
    if (proc != nullptr) {
        std::memcpy(&out, &proc, sizeof(out));
    }
}

const SynchApiTable& get_synch_apis() noexcept {
    static const SynchApiTable table = []() noexcept {
        SynchApiTable t{};
        HMODULE kernel_base = GetModuleHandleW(L"KernelBase.dll");
        resolve_proc(kernel_base, "WaitOnAddress", t.wait_on_address);
        resolve_proc(kernel_base, "WakeByAddressSingle", t.wake_single);
        resolve_proc(kernel_base, "WakeByAddressAll", t.wake_all);

        if (t.wait_on_address == nullptr || t.wake_single == nullptr || t.wake_all == nullptr) {
            HMODULE synch_mod = GetModuleHandleW(L"api-ms-win-core-synch-l1-2-0.dll");
            if (synch_mod == nullptr) {
                synch_mod = LoadLibraryW(L"api-ms-win-core-synch-l1-2-0.dll");
            }
            resolve_proc(synch_mod, "WaitOnAddress", t.wait_on_address);
            resolve_proc(synch_mod, "WakeByAddressSingle", t.wake_single);
            resolve_proc(synch_mod, "WakeByAddressAll", t.wake_all);
        }
        return t;
    }();
    return table;
}

}  // namespace

KernelObject::KernelObject(KernelObjectType type) noexcept
    : type_(type),
      object_id_(g_next_object_id.fetch_add(1, std::memory_order_relaxed)) {}

void KernelObject::retain() const noexcept {
    ref_count_.fetch_add(1, std::memory_order_relaxed);
}

void KernelObject::release() const noexcept {
    if (ref_count_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete this;
    }
}

std::uint64_t KernelObject::ref_count() const noexcept {
    return ref_count_.load(std::memory_order_acquire);
}

void WaitRegistration::wake() noexcept {
    wake_epoch.fetch_add(1, std::memory_order_release);
    detail::wake_by_address_single_raw(&wake_epoch);
}

WaitableObject::WaitableObject(KernelObjectType type) noexcept : KernelObject(type) {}

void WaitableObject::attach_waiter_unlocked(WaitRegistration* reg) {
    if (reg == nullptr) {
        return;
    }
    waiters_.push_back(reg);
}

void WaitableObject::detach_waiter_unlocked(WaitRegistration* reg) noexcept {
    if (reg == nullptr) {
        return;
    }
    const auto it = std::find(waiters_.begin(), waiters_.end(), reg);
    if (it != waiters_.end()) {
        waiters_.erase(it);
    }
}

void WaitableObject::notify_waiters_unlocked(bool wake_all) noexcept {
    if (waiters_.empty()) {
        return;
    }
    if (wake_all) {
        for (WaitRegistration* reg : waiters_) {
            if (reg != nullptr) {
                reg->wake();
            }
        }
        return;
    }

    // Wake wait_all waiters (which may or may not succeed) and at least one
    // non-wait_all waiter so an unsatisfied wait_all cannot starve a wait_single/wait_any.
    for (WaitRegistration* reg : waiters_) {
        if (reg == nullptr) {
            continue;
        }
        reg->wake();
        if (!reg->is_wait_all) {
            break;
        }
    }
}

namespace detail {

bool wait_on_address_raw(
    volatile void* address,
    void* compare_address,
    std::size_t address_size,
    std::uint32_t timeout_ms,
    std::uint32_t& out_os_error) noexcept {
    out_os_error = 0;
    const auto& apis = get_synch_apis();
    if (apis.wait_on_address == nullptr) {
        out_os_error = ERROR_PROC_NOT_FOUND;
        return false;
    }
    const BOOL ok = apis.wait_on_address(
        address,
        compare_address,
        static_cast<SIZE_T>(address_size),
        static_cast<DWORD>(timeout_ms));
    if (!ok) {
        out_os_error = static_cast<std::uint32_t>(GetLastError());
        return false;
    }
    return true;
}

void wake_by_address_single_raw(void* address) noexcept {
    const auto& apis = get_synch_apis();
    if (apis.wake_single != nullptr && address != nullptr) {
        apis.wake_single(address);
    }
}

void wake_by_address_all_raw(void* address) noexcept {
    const auto& apis = get_synch_apis();
    if (apis.wake_all != nullptr && address != nullptr) {
        apis.wake_all(address);
    }
}

std::uint64_t current_host_thread_key() noexcept {
    return (1ULL << 63u) | static_cast<std::uint64_t>(GetCurrentThreadId());
}

}  // namespace detail

}  // namespace pz::kernel
