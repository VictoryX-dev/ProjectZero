// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"

namespace pz::exec {

struct Rva {
    std::uint32_t value{0};

    constexpr explicit Rva(std::uint32_t v = 0) noexcept : value(v) {}
    [[nodiscard]] constexpr auto operator<=>(const Rva&) const noexcept = default;
};

struct PeDataDirectory {
    Rva virtual_address{0};
    std::uint32_t size{0};

    [[nodiscard]] constexpr bool empty() const noexcept {
        return virtual_address.value == 0 || size == 0;
    }
};

struct PeSectionDesc {
    char name[9]{};
    Rva virtual_address{0};
    std::uint32_t virtual_size{0};
    std::uint32_t raw_data_offset{0};
    std::uint32_t raw_data_size{0};
    std::uint32_t characteristics{0};
    bool readable{false};
    bool writable{false};
    bool executable{false};
};

struct PeRelocationEntry {
    Rva target_rva{0};
    std::uint8_t type{0};  // IMAGE_REL_BASED_DIR64 = 10
};

struct PeImportSymbol {
    std::string name{};
    std::uint16_t ordinal{0};
    bool by_ordinal{false};
    Rva iat_rva{0};
};

struct PeImportModule {
    std::string module_name{};
    std::vector<PeImportSymbol> symbols{};
};

struct PeDelayImportModule {
    std::uint32_t attributes{0};
    std::string module_name{};
    Rva iat_rva{0};
    Rva int_rva{0};
    std::vector<PeImportSymbol> symbols{};
};

struct PeExportSymbol {
    std::string name{};
    std::uint16_t ordinal{0};
    Rva target_rva{0};
    bool is_forwarded{false};
    std::string forwarder_target{};
};

struct PeRuntimeFunction {
    Rva begin_rva{0};
    Rva end_rva{0};
    Rva unwind_info_rva{0};
};

struct PeTlsMetadata {
    bool present{false};
    std::uint64_t start_address_of_raw_data{0};
    std::uint64_t end_address_of_raw_data{0};
    std::uint64_t address_of_index{0};
    std::uint64_t address_of_callbacks{0};
    std::uint32_t size_of_zero_fill{0};
    std::uint32_t characteristics{0};
    std::uint32_t alignment_bytes{16};
    std::uint64_t raw_template_bytes{0};
    std::uint64_t total_tls_bytes{0};
    bool has_callbacks{false};
    bool well_formed_for_static_tls{false};
    std::string_view tls_rejection_reason{};
};

struct PeLoadConfigMetadata {
    bool present{false};
    std::uint32_t size{0};
    std::uint64_t security_cookie_va{0};
    std::uint64_t guard_cf_check_function_pointer{0};
    std::uint32_t guard_flags{0};
};

struct PeFeatureSupport {
    bool supported_for_execution{true};
    bool supported_with_extended_loader{true};
    std::string_view unsupported_reason{};
    bool relocs_stripped{false};
    bool has_relocations{false};
    bool has_imports{false};
    bool has_exports{false};
    bool has_exceptions{false};
    bool has_static_tls{false};
    bool has_tls_callbacks{false};
    bool has_delay_imports{false};
    bool has_clr_runtime{false};
    bool has_wx_section{false};
    bool has_forwarded_exports{false};
    bool has_ordinal_imports{false};
};

struct ParsedPeImage {
    bool is_dll{false};
    std::uint64_t preferred_image_base{0};
    std::uint32_t size_of_image{0};
    std::uint32_t size_of_headers{0};
    Rva entry_point_rva{0};
    std::uint32_t section_alignment{0};
    std::uint32_t file_alignment{0};
    std::uint16_t subsystem{0};
    std::uint16_t dll_characteristics{0};
    std::array<PeDataDirectory, 16> data_directories{};
    std::vector<PeSectionDesc> sections{};
    std::vector<PeRelocationEntry> relocations{};
    std::vector<PeImportModule> imports{};
    std::vector<PeDelayImportModule> delay_imports{};
    std::vector<PeExportSymbol> exports{};
    std::vector<PeRuntimeFunction> runtime_functions{};
    PeTlsMetadata tls{};
    PeLoadConfigMetadata load_config{};
    PeFeatureSupport features{};
};

[[nodiscard]] core::Result<ParsedPeImage> parse_pe_image(
    std::span<const std::byte> file_bytes) noexcept;

}  // namespace pz::exec
