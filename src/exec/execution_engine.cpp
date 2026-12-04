// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/exec/execution_engine.hpp>

#include <cstdint>
#include <cstring>
#include <span>

#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::exec {

namespace detail {

struct SehInvokeRawResult {
    bool faulted{false};
    std::uint32_t exception_code{0};
    std::uint64_t return_value{0};
    std::uint32_t unwound_frame_count{0};
    bool guest_frame_observed_in_walk{false};
    std::uint64_t faulting_rva{0};
    std::uint8_t faulting_instruction_bytes[16]{};
    std::uint8_t faulting_instruction_byte_count{0};
    bool is_unsupported_cpu_instruction{false};
};

SehInvokeRawResult invoke_with_seh_guard_pod(
    void* target_fn,
    std::uint64_t arg0,
    std::uint64_t arg1,
    std::uintptr_t module_base,
    std::uintptr_t module_end) noexcept;

}  // namespace detail

ExecutionEngine::ExecutionEngine(
    ModuleLoader& loader,
    memory::GuestVaManager& va_mgr) noexcept
    : loader_(loader), va_mgr_(va_mgr) {}

core::Result<AbiVerifiedCallResult> ExecutionEngine::invoke_abi_verified(
    ModuleHandle module,
    core::GuestVirtAddr fn_guest_addr,
    std::span<const std::uint64_t> args) noexcept {
    auto lease_res = loader_.acquire_execution_lease(module);
    if (!lease_res.has_value()) {
        return std::unexpected(lease_res.error());
    }
    if (loader_.has_any_static_tls_modules()) {
        if (const auto tls_st = loader_.ensure_current_thread_tls(module); !tls_st.has_value()) {
            return std::unexpected(tls_st.error());
        }
    }

    const auto host_res = va_mgr_.translate(
        fn_guest_addr, core::ByteSize{1}, platform::vm::PageAccess::ExecuteRead);
    if (!host_res.has_value()) {
        return std::unexpected(host_res.error());
    }

    ScopedExecutionFrame frame{module, fn_guest_addr};
    return call_win64_abi_verified(host_res.value(), args);
}

core::Result<SehCallResult> ExecutionEngine::invoke_seh_guarded(
    ModuleHandle module,
    core::GuestVirtAddr fn_guest_addr,
    std::uint64_t arg0,
    std::uint64_t arg1) noexcept {
    auto lease_res = loader_.acquire_execution_lease(module);
    if (!lease_res.has_value()) {
        return std::unexpected(lease_res.error());
    }
    if (loader_.has_any_static_tls_modules()) {
        if (const auto tls_st = loader_.ensure_current_thread_tls(module); !tls_st.has_value()) {
            return std::unexpected(tls_st.error());
        }
    }

    core::Result<LoadedModuleInfo> mod_info = std::unexpected(
        core::Error::make(core::ErrorCategory::OutOfMemory, "query_module failed"));
    try {
        mod_info = loader_.query_module(module);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory querying module info for SEH-guarded invocation"));
    }
    if (!mod_info.has_value()) {
        return std::unexpected(mod_info.error());
    }

    const auto host_res = va_mgr_.translate(
        fn_guest_addr, core::ByteSize{1}, platform::vm::PageAccess::ExecuteRead);
    if (!host_res.has_value()) {
        return std::unexpected(host_res.error());
    }

    const auto mod_base = static_cast<std::uintptr_t>(mod_info->actual_host_base.value());
    const auto mod_end = mod_base + static_cast<std::uintptr_t>(mod_info->mapped_size.value());

    ScopedExecutionFrame frame{module, fn_guest_addr};
    const auto raw = detail::invoke_with_seh_guard_pod(
        host_res.value().as_ptr(),
        arg0,
        arg1,
        mod_base,
        mod_end);

    SehCallResult out{};
    out.faulted = raw.faulted;
    out.exception_code = raw.exception_code;
    out.return_value = raw.return_value;
    out.unwound_frame_count = raw.unwound_frame_count;
    out.guest_frame_observed_in_walk = raw.guest_frame_observed_in_walk;
    out.faulting_rva = raw.faulting_rva;
    out.faulting_instruction_byte_count = raw.faulting_instruction_byte_count;
    std::memcpy(
        out.faulting_instruction_bytes.data(),
        raw.faulting_instruction_bytes,
        sizeof(raw.faulting_instruction_bytes));
    out.is_unsupported_cpu_instruction = raw.is_unsupported_cpu_instruction;

    if (out.faulted && out.is_unsupported_cpu_instruction) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedCpuInstruction,
            core::ErrorCategory::UnsupportedFeature,
            "pz_exec::ExecutionEngine",
            (out.exception_code == 0xC0000096u)
                ? "guest executed privileged CPU instruction (EXCEPTION_PRIV_INSTRUCTION)"
                : "guest executed illegal/unsupported CPU instruction (EXCEPTION_ILLEGAL_INSTRUCTION)",
            out.faulting_rva,
            std::span<const std::uint8_t>(
                out.faulting_instruction_bytes.data(),
                out.faulting_instruction_byte_count));
    }

    return out;
}

core::Result<SehCallResult> ExecutionEngine::invoke_entry_point_seh_guarded(
    ModuleHandle module,
    std::uint64_t arg0,
    std::uint64_t arg1) noexcept {
    core::Result<LoadedModuleInfo> mod_info = std::unexpected(
        core::Error::make(core::ErrorCategory::OutOfMemory, "query_module failed"));
    try {
        mod_info = loader_.query_module(module);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM querying module entry point"));
    }
    if (!mod_info.has_value()) {
        return std::unexpected(mod_info.error());
    }
    if (mod_info->entry_point.value() == 0ULL) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "module has no PE AddressOfEntryPoint"));
    }
    return invoke_seh_guarded(module, mod_info->entry_point, arg0, arg1);
}

}  // namespace pz::exec
