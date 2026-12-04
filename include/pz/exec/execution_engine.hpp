// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/error.hpp>
#include <pz/core/types.hpp>
#include <pz/exec/execution_context.hpp>
#include <pz/exec/module_loader.hpp>
#include <pz/exec/win64_abi.hpp>
#include <pz/memory/guest_va_manager.hpp>
#include <pz/platform/virtual_memory.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <type_traits>

namespace pz::exec {

struct SehCallResult {
    bool faulted{false};
    std::uint32_t exception_code{0};
    std::uint64_t return_value{0};
    std::uint32_t unwound_frame_count{0};
    bool guest_frame_observed_in_walk{false};
    std::uint64_t faulting_rva{0};
    std::array<std::uint8_t, 16> faulting_instruction_bytes{};
    std::uint8_t faulting_instruction_byte_count{0};
    bool is_unsupported_cpu_instruction{false};
};

class ExecutionEngine {
public:
    ExecutionEngine(ModuleLoader& loader, memory::GuestVaManager& va_mgr) noexcept;

    template <typename Ret, typename... Args>
    [[nodiscard]] core::Result<Ret> invoke(
        ModuleHandle module,
        core::GuestVirtAddr fn_guest_addr,
        Args... args) noexcept {
        auto lease_res = loader_.acquire_execution_lease(module);
        if (!lease_res.has_value()) {
            return std::unexpected(lease_res.error());
        }
        if (loader_.has_any_static_tls_modules()) {
            if (const auto tls_st = loader_.ensure_current_thread_tls(module);
                !tls_st.has_value()) {
                return std::unexpected(tls_st.error());
            }
        }
        const auto host_res = va_mgr_.translate(
            fn_guest_addr, core::ByteSize{1}, platform::vm::PageAccess::ExecuteRead);
        if (!host_res.has_value()) {
            return std::unexpected(host_res.error());
        }
        ScopedExecutionFrame frame{module, fn_guest_addr};
        using FnType = Ret (*)(Args...);
        const auto fn = reinterpret_cast<FnType>(host_res.value().as_ptr());
        if constexpr (std::is_void_v<Ret>) {
            fn(args...);
            return core::Result<void>{};
        } else {
            return fn(args...);
        }
    }

    [[nodiscard]] core::Result<AbiVerifiedCallResult> invoke_abi_verified(
        ModuleHandle module,
        core::GuestVirtAddr fn_guest_addr,
        std::span<const std::uint64_t> args) noexcept;

    [[nodiscard]] core::Result<SehCallResult> invoke_seh_guarded(
        ModuleHandle module,
        core::GuestVirtAddr fn_guest_addr,
        std::uint64_t arg0 = 0,
        std::uint64_t arg1 = 0) noexcept;

    [[nodiscard]] core::Result<SehCallResult> invoke_entry_point_seh_guarded(
        ModuleHandle module,
        std::uint64_t arg0 = 0,
        std::uint64_t arg1 = 0) noexcept;

private:
    ModuleLoader& loader_;
    memory::GuestVaManager& va_mgr_;
};

}  // namespace pz::exec
