// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/error.hpp>
#include <pz/core/platform_caps.hpp>
#include <pz/core/types.hpp>

namespace pz::exec {

struct ProcessMitigationReport {
    core::CapabilityState dynamic_code_prohibited{core::CapabilityState::Unknown};
    bool dynamic_code_thread_opt_out{false};
    core::CapabilityState cfg_enabled{core::CapabilityState::Unknown};
    bool cfg_export_suppression{false};
    bool cfg_strict_mode{false};
    core::CapabilityState cet_user_shadow_stack{core::CapabilityState::Unknown};
    bool cet_strict_mode{false};
    core::CapabilityState microsoft_signed_only{core::CapabilityState::Unknown};
    core::CapabilityState vbs_state{core::CapabilityState::Unknown};
};

[[nodiscard]] ProcessMitigationReport query_process_mitigations() noexcept;

[[nodiscard]] core::Status flush_instruction_cache(
    core::HostVirtAddr base,
    core::ByteSize size) noexcept;

}  // namespace pz::exec
