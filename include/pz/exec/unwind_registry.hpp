// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/error.hpp>
#include <pz/core/types.hpp>
#include <pz/exec/pe_parser.hpp>
#include <pz/memory/os_memory_interface.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>

namespace pz::exec {

struct UnwindTableTag {};
using UnwindTableHandle = core::StrongId<UnwindTableTag, std::uint64_t>;

[[nodiscard]] core::Status validate_unwind_metadata(
    std::span<const std::byte> mapped_image_bytes,
    const ParsedPeImage& parsed) noexcept;

class UnwindRegistry {
public:
    UnwindRegistry() = default;
    ~UnwindRegistry() noexcept;

    UnwindRegistry(const UnwindRegistry&) = delete;
    UnwindRegistry& operator=(const UnwindRegistry&) = delete;

    [[nodiscard]] core::Result<UnwindTableHandle> register_table(
        core::HostVirtAddr mapped_image_base,
        core::ByteSize mapped_image_size,
        std::span<const PeRuntimeFunction> functions) noexcept;

    [[nodiscard]] core::Status unregister_table(UnwindTableHandle handle) noexcept;
    [[nodiscard]] bool verify_os_lookup(core::HostVirtAddr code_address) const noexcept;
    [[nodiscard]] std::size_t active_table_count() const noexcept;

private:
    struct RuntimeFunctionRaw {
        std::uint32_t begin_address{0};
        std::uint32_t end_address{0};
        std::uint32_t unwind_data{0};
    };

    struct RegisteredTable {
        core::HostVirtAddr image_base{0};
        core::ByteSize image_size{0};
        std::unique_ptr<RuntimeFunctionRaw[]> table_storage{};
        std::uint32_t entry_count{0};
    };

    mutable memory::ContentionMutex mutex_{};  // Level 5.5 leaf lock (ADR-017)
    std::uint64_t next_id_{1};
    std::unordered_map<std::uint64_t, RegisteredTable> tables_{};
};

}  // namespace pz::exec
