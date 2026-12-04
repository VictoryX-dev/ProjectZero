// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/error.hpp>
#include <pz/core/types.hpp>
#include <pz/exec/module_loader.hpp>
#include <pz/memory/os_memory_interface.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace pz::exec {

struct GuestTlsSlotTag {};
using GuestTlsSlot = core::StrongId<GuestTlsSlotTag, std::uint32_t>;

class GuestTlsManager {
public:
    static constexpr std::size_t kMaxSlots = 256;

    GuestTlsManager() noexcept = default;
    ~GuestTlsManager() noexcept = default;

    GuestTlsManager(const GuestTlsManager&) = delete;
    GuestTlsManager& operator=(const GuestTlsManager&) = delete;

    [[nodiscard]] core::Result<GuestTlsSlot> allocate_slot() noexcept;
    [[nodiscard]] core::Status free_slot(GuestTlsSlot slot) noexcept;
    [[nodiscard]] core::Status set_thread_value(GuestTlsSlot slot, std::uint64_t value) noexcept;
    [[nodiscard]] core::Result<std::uint64_t> get_thread_value(GuestTlsSlot slot) const noexcept;

private:
    struct SlotMeta {
        bool allocated{false};
        std::uint32_t generation{1};
    };

    mutable memory::ContentionMutex mutex_{};
    std::array<SlotMeta, kMaxSlots> slots_{};
};

struct ExecutionFrameInfo {
    ModuleHandle module{};
    core::GuestVirtAddr target_entry{0};
    std::uint32_t call_depth{0};
    core::HostVirtAddr host_stack_low{0};
    core::HostVirtAddr host_stack_high{0};
};

class ScopedExecutionFrame {
public:
    explicit ScopedExecutionFrame(ModuleHandle module, core::GuestVirtAddr target) noexcept;
    ~ScopedExecutionFrame() noexcept;

    ScopedExecutionFrame(const ScopedExecutionFrame&) = delete;
    ScopedExecutionFrame& operator=(const ScopedExecutionFrame&) = delete;

    [[nodiscard]] std::uint32_t depth() const noexcept { return depth_; }

private:
    std::uint32_t depth_{0};
    bool pushed_{false};
};

class ExecutionContext {
public:
    [[nodiscard]] static std::uint32_t current_thread_depth() noexcept;
    [[nodiscard]] static core::Result<ExecutionFrameInfo> current_frame() noexcept;
    [[nodiscard]] static GuestTlsManager& guest_tls() noexcept;
};

}  // namespace pz::exec
