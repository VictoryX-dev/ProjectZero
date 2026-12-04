// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <pz/exec/execution_context.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <vector>

namespace pz::exec {

namespace {

// Pack slot handle as: bits [0..8] = (index + 1) in [1..256], bits [9..31] = generation (>= 1).
constexpr std::uint32_t kIndexMask = 0x1FFu;
constexpr std::uint32_t kGenShift  = 9u;
constexpr std::uint32_t kMaxGen    = (1u << (32u - kGenShift)) - 1u;

[[nodiscard]] constexpr std::uint32_t encode_slot(std::size_t index, std::uint32_t generation) noexcept {
    return (generation << kGenShift) | static_cast<std::uint32_t>(index + 1u);
}

[[nodiscard]] constexpr bool decode_slot(
    GuestTlsSlot slot,
    std::size_t& out_index,
    std::uint32_t& out_gen) noexcept {
    if (!slot.is_valid()) {
        return false;
    }
    const std::uint32_t raw = slot.value();
    const std::uint32_t idx1 = raw & kIndexMask;
    const std::uint32_t gen = raw >> kGenShift;
    if (idx1 == 0u || idx1 > GuestTlsManager::kMaxSlots || gen == 0u) {
        return false;
    }
    out_index = static_cast<std::size_t>(idx1 - 1u);
    out_gen = gen;
    return true;
}

struct TlsCell {
    std::uint32_t generation{0};
    std::uint64_t value{0};
};

struct ThreadExecState {
    std::vector<ExecutionFrameInfo> frames{};
    std::array<TlsCell, GuestTlsManager::kMaxSlots> tls_cells{};
};

void WINAPI on_thread_fls_destroy(PVOID data) {
    auto* state = static_cast<ThreadExecState*>(data);
    delete state;
}

class FlsSlotHolder {
public:
    FlsSlotHolder() noexcept : fls_index_(FlsAlloc(on_thread_fls_destroy)) {}

    ~FlsSlotHolder() noexcept {
        if (fls_index_ != FLS_OUT_OF_INDEXES) {
            FlsFree(fls_index_);
            fls_index_ = FLS_OUT_OF_INDEXES;
        }
    }

    FlsSlotHolder(const FlsSlotHolder&) = delete;
    FlsSlotHolder& operator=(const FlsSlotHolder&) = delete;

    [[nodiscard]] ThreadExecState* get_existing() const noexcept {
        if (fls_index_ == FLS_OUT_OF_INDEXES) {
            return nullptr;
        }
        return static_cast<ThreadExecState*>(FlsGetValue(fls_index_));
    }

    [[nodiscard]] ThreadExecState* get_or_create() const noexcept {
        if (fls_index_ == FLS_OUT_OF_INDEXES) {
            return nullptr;
        }
        auto* state = static_cast<ThreadExecState*>(FlsGetValue(fls_index_));
        if (state != nullptr) {
            return state;
        }
        auto* created = new (std::nothrow) ThreadExecState{};
        if (created == nullptr) {
            return nullptr;
        }
        if (FlsSetValue(fls_index_, created) == 0) {
            delete created;
            return nullptr;
        }
        return created;
    }

private:
    DWORD fls_index_{FLS_OUT_OF_INDEXES};
};

[[nodiscard]] FlsSlotHolder& fls_holder() noexcept {
    static FlsSlotHolder holder{};
    return holder;
}

}  // namespace

core::Result<GuestTlsSlot> GuestTlsManager::allocate_slot() noexcept {
    std::lock_guard lock(mutex_);
    for (std::size_t i = 0; i < kMaxSlots; ++i) {
        if (!slots_[i].allocated) {
            slots_[i].allocated = true;
            if (slots_[i].generation == 0u || slots_[i].generation >= kMaxGen) {
                slots_[i].generation = 1u;
            }
            return GuestTlsSlot{encode_slot(i, slots_[i].generation)};
        }
    }
    return std::unexpected(core::Error::make(
        core::ErrorCategory::OutOfMemory,
        "all GuestTlsManager slots are exhausted"));
}

core::Status GuestTlsManager::free_slot(GuestTlsSlot slot) noexcept {
    std::size_t index = 0;
    std::uint32_t gen = 0;
    if (!decode_slot(slot, index, gen)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid GuestTlsSlot"));
    }

    std::lock_guard lock(mutex_);
    auto& meta = slots_[index];
    if (!meta.allocated || meta.generation != gen) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GuestTlsSlot is not allocated or stale generation"));
    }
    meta.allocated = false;
    meta.generation = (meta.generation >= kMaxGen) ? 1u : (meta.generation + 1u);
    return {};
}

core::Status GuestTlsManager::set_thread_value(GuestTlsSlot slot, std::uint64_t value) noexcept {
    std::size_t index = 0;
    std::uint32_t gen = 0;
    if (!decode_slot(slot, index, gen)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid GuestTlsSlot"));
    }

    {
        std::lock_guard lock(mutex_);
        const auto& meta = slots_[index];
        if (!meta.allocated || meta.generation != gen) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "GuestTlsSlot is not allocated or stale generation"));
        }
    }

    ThreadExecState* state = fls_holder().get_or_create();
    if (state == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to initialize FLS thread execution state"));
    }

    state->tls_cells[index].generation = gen;
    state->tls_cells[index].value = value;
    return {};
}

core::Result<std::uint64_t> GuestTlsManager::get_thread_value(GuestTlsSlot slot) const noexcept {
    std::size_t index = 0;
    std::uint32_t gen = 0;
    if (!decode_slot(slot, index, gen)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid GuestTlsSlot"));
    }

    {
        std::lock_guard lock(mutex_);
        const auto& meta = slots_[index];
        if (!meta.allocated || meta.generation != gen) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "GuestTlsSlot is not allocated or stale generation"));
        }
    }

    const ThreadExecState* state = fls_holder().get_existing();
    if (state == nullptr) {
        return std::uint64_t{0};
    }

    const auto& cell = state->tls_cells[index];
    if (cell.generation != gen) {
        return std::uint64_t{0};
    }
    return cell.value;
}

ScopedExecutionFrame::ScopedExecutionFrame(ModuleHandle module, core::GuestVirtAddr target) noexcept {
    ThreadExecState* state = fls_holder().get_or_create();
    if (state == nullptr) {
        return;
    }

    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);

    const auto new_depth = static_cast<std::uint32_t>(state->frames.size() + 1u);
    ExecutionFrameInfo info{};
    info.module = module;
    info.target_entry = target;
    info.call_depth = new_depth;
    info.host_stack_low = core::HostVirtAddr{static_cast<std::uint64_t>(low)};
    info.host_stack_high = core::HostVirtAddr{static_cast<std::uint64_t>(high)};

    try {
        state->frames.push_back(info);
        depth_ = new_depth;
        pushed_ = true;
    } catch (...) {
        depth_ = 0;
        pushed_ = false;
    }
}

ScopedExecutionFrame::~ScopedExecutionFrame() noexcept {
    if (!pushed_) {
        return;
    }
    ThreadExecState* state = fls_holder().get_existing();
    if (state != nullptr && !state->frames.empty()) {
        state->frames.pop_back();
    }
}

std::uint32_t ExecutionContext::current_thread_depth() noexcept {
    const ThreadExecState* state = fls_holder().get_existing();
    if (state == nullptr) {
        return 0;
    }
    return static_cast<std::uint32_t>(state->frames.size());
}

core::Result<ExecutionFrameInfo> ExecutionContext::current_frame() noexcept {
    const ThreadExecState* state = fls_holder().get_existing();
    if (state == nullptr || state->frames.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "no active guest execution frame on current thread"));
    }
    return state->frames.back();
}

GuestTlsManager& ExecutionContext::guest_tls() noexcept {
    static GuestTlsManager manager{};
    return manager;
}

}  // namespace pz::exec
