// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <cstdint>

namespace pz::exec::detail {

struct SehInvokeRawResult {
    bool faulted{false};
    std::uint32_t exception_code{0};
    std::uint64_t return_value{0};
    std::uint32_t unwound_frame_count{0};
    bool guest_frame_observed_in_walk{false};
};

namespace {

LONG seh_exception_filter(
    EXCEPTION_POINTERS* ep,
    std::uintptr_t module_base,
    std::uintptr_t module_end,
    SehInvokeRawResult* out) noexcept {
    if (out != nullptr) {
        out->faulted = true;
        if (ep != nullptr && ep->ExceptionRecord != nullptr) {
            out->exception_code = static_cast<std::uint32_t>(ep->ExceptionRecord->ExceptionCode);
        }

        // 1. Walk faulting CONTEXT directly with RtlLookupFunctionEntry + RtlVirtualUnwind
        //    so Windows unwinds through dynamically registered guest .pdata tables.
        std::uint32_t frames_walked = 0;
        bool observed_guest = false;

        if (ep != nullptr && ep->ContextRecord != nullptr) {
            ULONG_PTR stack_low = 0;
            ULONG_PTR stack_high = 0;
            GetCurrentThreadStackLimits(&stack_low, &stack_high);

            CONTEXT ctx = *ep->ContextRecord;
            constexpr std::uint32_t kMaxWalkFrames = 64;
            for (std::uint32_t step = 0; step < kMaxWalkFrames; ++step) {
                const auto rip = static_cast<std::uintptr_t>(ctx.Rip);
                if (rip == 0) {
                    break;
                }
                ++frames_walked;
                if (rip >= module_base && rip < module_end) {
                    observed_guest = true;
                }

                DWORD64 image_base = 0;
                PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
                const DWORD64 prev_rip = ctx.Rip;
                const DWORD64 prev_rsp = ctx.Rsp;

                if (rf != nullptr) {
                    PVOID handler_data = nullptr;
                    DWORD64 establisher_frame = 0;
                    RtlVirtualUnwind(
                        UNW_FLAG_NHANDLER,
                        image_base,
                        ctx.Rip,
                        rf,
                        &ctx,
                        &handler_data,
                        &establisher_frame,
                        nullptr);
                } else {
                    // Leaf frame: return address sits at [RSP] if RSP is within thread stack limits.
                    const auto rsp_val = static_cast<ULONG_PTR>(ctx.Rsp);
                    if (rsp_val < stack_low || rsp_val + sizeof(DWORD64) > stack_high) {
                        break;
                    }
                    ctx.Rip = *reinterpret_cast<const DWORD64*>(static_cast<std::uintptr_t>(ctx.Rsp));
                    ctx.Rsp += sizeof(DWORD64);
                }

                if (ctx.Rip == prev_rip && ctx.Rsp == prev_rsp) {
                    break;
                }
            }
        }

        // 2. Also capture live backtrace from filter to cross-verify stack walk visibility.
        void* backtrace[64]{};
        const USHORT captured = RtlCaptureStackBackTrace(0, 64, backtrace, nullptr);
        for (USHORT i = 0; i < captured; ++i) {
            const auto addr = reinterpret_cast<std::uintptr_t>(backtrace[i]);
            if (addr >= module_base && addr < module_end) {
                observed_guest = true;
            }
        }
        if (frames_walked == 0 && captured > 0) {
            frames_walked = static_cast<std::uint32_t>(captured);
        }

        out->unwound_frame_count = frames_walked;
        out->guest_frame_observed_in_walk = observed_guest;
    }

    return EXCEPTION_EXECUTE_HANDLER;
}

}  // namespace

// Pure POD function: zero C++ objects with destructors inside __try/__except (MSVC C2712-safe).
SehInvokeRawResult invoke_with_seh_guard_pod(
    void* target_fn,
    std::uint64_t arg0,
    std::uint64_t arg1,
    std::uintptr_t module_base,
    std::uintptr_t module_end) noexcept {
    SehInvokeRawResult res{};
    using GuestFn = std::uint64_t (*)(std::uint64_t, std::uint64_t);
    auto fn = reinterpret_cast<GuestFn>(target_fn);

    __try {
        res.return_value = fn(arg0, arg1);
    } __except (seh_exception_filter(GetExceptionInformation(), module_base, module_end, &res)) {
        res.faulted = true;
    }

    return res;
}

}  // namespace pz::exec::detail
