// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/exec/win32_shim_abi.hpp"

namespace pz::app {

struct AuditedImportModuleSummary {
    std::string module_name{};
    std::uint32_t total_symbols{0};
    std::uint32_t resolved_symbols{0};
    std::uint32_t unresolved_symbols{0};
    std::vector<std::string> sample_unresolved{};
    bool is_delay_import{false};
};

struct PeAuditReport {
    std::filesystem::path binary_path{};
    bool readable{false};
    bool pe_parsed{false};
    std::uint64_t file_size_bytes{0};
    std::uint64_t fnv1a64_digest{0};
    std::uint64_t preferred_image_base{0};
    std::uint32_t size_of_image{0};
    std::uint32_t entry_point_rva{0};
    std::uint16_t subsystem{0};
    std::uint16_t dll_characteristics{0};
    bool has_cfg{false};
    std::uint32_t guard_flags{0};
    std::uint32_t section_count{0};
    std::uint32_t pdata_function_count{0};
    bool has_tls{false};
    bool has_delay_imports{false};
    std::uint32_t total_import_modules{0};
    std::uint32_t total_import_symbols{0};
    std::uint32_t resolved_symbol_count{0};
    std::uint32_t unresolved_symbol_count{0};
    std::vector<AuditedImportModuleSummary> import_modules{};
    std::string failure_reason{};
};

struct StandaloneD3d12ComparisonResult {
    bool native_succeeded{false};
    bool pz_succeeded{false};
    bool checksums_match{false};
    std::uint32_t native_exit_code{1};
    std::uint64_t native_checksum{0};
    std::uint64_t pz_checksum{0};
    std::uint64_t d3d12_dxgi_resolved_imports{0};
    std::string detail{};
};

class IndependentBinaryAuditor {
public:
    [[nodiscard]] static core::Result<PeAuditReport> audit_host_binary_readonly(
        const std::filesystem::path& exe_path,
        exec::Win32ShimContext& shim_ctx,
        bool emit_diagnostics = true) noexcept;

    [[nodiscard]] static core::Status export_audit_json(
        const std::vector<PeAuditReport>& reports,
        const std::filesystem::path& out_path) noexcept;

    [[nodiscard]] static core::Result<StandaloneD3d12ComparisonResult> run_standalone_d3d12_comparison(
        const std::filesystem::path& standalone_exe_path) noexcept;
};

}  // namespace pz::app
