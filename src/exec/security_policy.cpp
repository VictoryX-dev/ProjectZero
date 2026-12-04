// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <pz/core/platform_caps.hpp>
#include <pz/exec/security_policy.hpp>

#include <cstdint>
#include <cstring>

namespace pz::exec {

namespace {

using GetProcessMitigationPolicyFn = BOOL(WINAPI*)(
    HANDLE hProcess,
    PROCESS_MITIGATION_POLICY MitigationPolicy,
    PVOID lpBuffer,
    SIZE_T dwLength);

[[nodiscard]] GetProcessMitigationPolicyFn resolve_get_mitigation_policy() noexcept {
    static const auto fn = []() noexcept -> GetProcessMitigationPolicyFn {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (k32 == nullptr) {
            return nullptr;
        }
        FARPROC proc = GetProcAddress(k32, "GetProcessMitigationPolicy");
        if (proc == nullptr) {
            return nullptr;
        }
        GetProcessMitigationPolicyFn out = nullptr;
        static_assert(sizeof(out) == sizeof(proc));
        std::memcpy(&out, &proc, sizeof(out));
        return out;
    }();
    return fn;
}

}  // namespace

ProcessMitigationReport query_process_mitigations() noexcept {
    ProcessMitigationReport report{};
    report.vbs_state = core::platform_capabilities().vbs_state;

    const auto get_policy = resolve_get_mitigation_policy();
    if (get_policy == nullptr) {
        return report;
    }

    const HANDLE self = GetCurrentProcess();

    {
        PROCESS_MITIGATION_DYNAMIC_CODE_POLICY policy{};
        if (get_policy(self, ProcessDynamicCodePolicy, &policy, sizeof(policy)) != 0) {
            report.dynamic_code_prohibited =
                (policy.ProhibitDynamicCode != 0)
                    ? core::CapabilityState::Enabled
                    : core::CapabilityState::Disabled;
            report.dynamic_code_thread_opt_out = (policy.AllowThreadOptOut != 0);
        }
    }

    {
        PROCESS_MITIGATION_CONTROL_FLOW_GUARD_POLICY policy{};
        if (get_policy(self, ProcessControlFlowGuardPolicy, &policy, sizeof(policy)) != 0) {
            report.cfg_enabled =
                (policy.EnableControlFlowGuard != 0)
                    ? core::CapabilityState::Enabled
                    : core::CapabilityState::Disabled;
            report.cfg_export_suppression = (policy.EnableExportSuppression != 0);
            report.cfg_strict_mode = (policy.StrictMode != 0);
        }
    }

    {
        PROCESS_MITIGATION_USER_SHADOW_STACK_POLICY policy{};
        if (get_policy(self, ProcessUserShadowStackPolicy, &policy, sizeof(policy)) != 0) {
            report.cet_user_shadow_stack =
                (policy.EnableUserShadowStack != 0)
                    ? core::CapabilityState::Enabled
                    : core::CapabilityState::Disabled;
            report.cet_strict_mode = (policy.EnableUserShadowStackStrictMode != 0);
        }
    }

    {
        PROCESS_MITIGATION_BINARY_SIGNATURE_POLICY policy{};
        if (get_policy(self, ProcessSignaturePolicy, &policy, sizeof(policy)) != 0) {
            report.microsoft_signed_only =
                (policy.MicrosoftSignedOnly != 0)
                    ? core::CapabilityState::Enabled
                    : core::CapabilityState::Disabled;
        }
    }

    return report;
}

core::Status flush_instruction_cache(core::HostVirtAddr base, core::ByteSize size) noexcept {
    if (base.value() == 0 || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "flush_instruction_cache requires non-null base and non-zero size"));
    }

    if (FlushInstructionCache(
            GetCurrentProcess(),
            base.as_ptr(),
            static_cast<SIZE_T>(size.value())) == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "FlushInstructionCache failed",
            static_cast<std::uint32_t>(GetLastError())));
    }
    return {};
}

}  // namespace pz::exec
