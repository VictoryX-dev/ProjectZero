// SPDX-License-Identifier: GPL-3.0-or-later
// Private runtime (ADR-062): the per-guest tracked heap (GetProcessHeap / Heap*) of the private runtime.
#include "private_internal.hpp"

#include <cstdio>
#include <mutex>

namespace pz::abi::detail::priv {

// ---- Heap ------------------------------------------------------------------------------------------------

namespace {

bool guest_heap(HANDLE h) noexcept {
    PrivateRuntimeState* const st = cur();
    return st != nullptr && h != nullptr && h == st->heap;
}

}  // namespace

HANDLE WINAPI p_GetProcessHeap() noexcept {
    PrivateRuntimeState* const st = cur();
    return (st != nullptr) ? st->heap : nullptr;
}

namespace {

// The guest heap is an NT heap (HeapCreate). The NT heap fails fast (STATUS_HEAP_CORRUPTION,
// RtlReportCriticalFailure) on a double/wild/interior free, which would end the whole host
// process. Every block handed out is therefore tracked; a pointer that is not a live block never
// reaches the NT heap: the guest process ends with STATUS_HEAP_CORRUPTION, as it would natively.
// (Metadata overwritten by guest buffer overruns is still detected by the NT heap itself.)
constexpr std::uint32_t kStatusHeapCorruption = 0xC0000374u;

bool live_block(PrivateRuntimeState& st, const void* p) noexcept {
    std::lock_guard lock{st.heap_mutex};
    return st.live_blocks.contains(const_cast<void*>(p));
}

void track_block(PrivateRuntimeState& st, void* p) noexcept {
    std::lock_guard lock{st.heap_mutex};
    try {
        st.live_blocks.insert(p);
    } catch (...) {
    }
}

[[noreturn]] void guest_heap_corruption(const char* api, const void* p) noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        char buf[96];
        (void)std::snprintf(buf, sizeof buf, "pointer %p is not a live guest heap block", p);
        rt->record_refusal("KERNEL32.dll", api, buf);
        if (!rt->claim_exit(ExitCause::UnhandledFault, kStatusHeapCorruption, kStatusHeapCorruption, /*signal=*/false)) {
            rt->replace_exit_status(ExitCause::UnhandledFault, kStatusHeapCorruption, kStatusHeapCorruption);
        }
        rt->signal_exit();
    }
    end_current_guest_thread(kStatusHeapCorruption);
}

// V3B-8: every guest heap entry point (HeapAlloc/HeapReAlloc/HeapFree/HeapSize, and so the
// private ucrtbase's malloc/calloc/realloc/free/_msize and aligned families built on them) is a
// cancellation point, as every lock acquisition is: a guest thread looping over malloc/free ends
// at exit like natively (ExitProcess ends it wherever it is). Checked on entry, before the heap
// lock or the NT heap is touched, so no thread ends holding either or halfway through an
// operation. The exit owner keeps working (its atexit handlers and destructors free memory), and a
// thread without an exit anchor (e.g. delivering DLL_PROCESS_DETACH) is never ended here.
void heap_cancellation_point() noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && rt->exit_requested() &&
        rt->exit_owner_tid.load(std::memory_order_acquire) != ::GetCurrentThreadId()) {
        exit_thread_if_cancelled();
    }
}

}  // namespace

// Gate G4 evidence (services.heap_calls): an allocation, reallocation or free on the guest heap is
// one heap service call (note_service_call: relaxed atomics only, no lock). These are what the
// private ucrtbase's malloc / calloc / realloc / free / operator new / delete and aligned families
// reach. HeapSize, HeapValidate, HeapCompact, HeapWalk and HeapQueryInformation are queries, not
// services, and are not counted; neither is a call on a handle that is not the guest heap.
LPVOID WINAPI p_HeapAlloc(HANDLE h, DWORD f, SIZE_T n) noexcept {
    heap_cancellation_point();
    if (!guest_heap(h)) {
        set_err(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    note_service_call(ServiceKind::Heap);
    void* const p = ::HeapAlloc(h, f, n);
    if (p != nullptr) {
        track_block(*cur(), p);
    }
    return p;
}

LPVOID WINAPI p_HeapReAlloc(HANDLE h, DWORD f, LPVOID p, SIZE_T n) noexcept {
    heap_cancellation_point();
    if (!guest_heap(h)) {
        set_err(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    note_service_call(ServiceKind::Heap);
    PrivateRuntimeState& st = *cur();
    // The block leaves the live set before the NT heap may release it: once HeapReAlloc moved it,
    // another guest thread can be handed the same address by HeapAlloc (and track it) before this
    // thread updates the set, and erasing `p` afterwards would drop that thread's live block (a
    // false corruption verdict on its free).
    bool known = false;
    {
        std::lock_guard lock{st.heap_mutex};
        known = st.live_blocks.erase(p) != 0u;
    }
    if (!known) {
        guest_heap_corruption("HeapReAlloc", p);
    }
    void* const q = ::HeapReAlloc(h, f, p, n);
    // On failure the original block is still live.
    track_block(st, q != nullptr ? q : p);
    return q;
}

BOOL WINAPI p_HeapFree(HANDLE h, DWORD f, LPVOID p) noexcept {
    heap_cancellation_point();
    if (!guest_heap(h)) {
        set_err(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (p == nullptr) {
        return TRUE;
    }
    note_service_call(ServiceKind::Heap);
    PrivateRuntimeState& st = *cur();
    bool known = false;
    {
        std::lock_guard lock{st.heap_mutex};
        known = st.live_blocks.erase(p) != 0u;
    }
    if (!known) {
        guest_heap_corruption("HeapFree", p);
    }
    return ::HeapFree(h, f, p);
}

SIZE_T WINAPI p_HeapSize(HANDLE h, DWORD f, LPCVOID p) noexcept {
    heap_cancellation_point();
    if (!guest_heap(h)) {
        set_err(ERROR_INVALID_HANDLE);
        return static_cast<SIZE_T>(-1);
    }
    if (!live_block(*cur(), p)) {
        guest_heap_corruption("HeapSize", p);
    }
    return ::HeapSize(h, f, p);
}

BOOL WINAPI p_HeapValidate(HANDLE h, DWORD f, LPCVOID p) noexcept {
    if (!guest_heap(h) || (p != nullptr && !live_block(*cur(), p))) {
        return FALSE;
    }
    return ::HeapValidate(h, f, p);
}

SIZE_T WINAPI p_HeapCompact(HANDLE h, DWORD f) noexcept {
    return guest_heap(h) ? ::HeapCompact(h, f) : 0u;
}

BOOL WINAPI p_HeapWalk(HANDLE h, LPPROCESS_HEAP_ENTRY e) noexcept {
    if (!guest_heap(h)) {
        set_err(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    return ::HeapWalk(h, e);
}

BOOL WINAPI p_HeapQueryInformation(HANDLE h, HEAP_INFORMATION_CLASS c, PVOID info, SIZE_T len, PSIZE_T ret) noexcept {
    if (!guest_heap(h)) {
        set_err(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    return ::HeapQueryInformation(h, c, info, len, ret);
}

}  // namespace pz::abi::detail::priv
