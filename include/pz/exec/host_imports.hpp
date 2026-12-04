// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <type_traits>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::exec {

namespace detail {

struct AsciiICaseLess {
    using is_transparent = void;

    static constexpr char to_lower(char ch) noexcept {
        return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    }

    [[nodiscard]] constexpr bool operator()(std::string_view a, std::string_view b) const noexcept {
        const std::size_t n = (a.size() < b.size()) ? a.size() : b.size();
        for (std::size_t i = 0; i < n; ++i) {
            const char ca = to_lower(a[i]);
            const char cb = to_lower(b[i]);
            if (ca != cb) {
                return ca < cb;
            }
        }
        return a.size() < b.size();
    }
};

}  // namespace detail

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class HostImportRegistry {
public:
    HostImportRegistry() = default;

    [[nodiscard]] core::Status register_symbol(
        std::string_view module_name,
        std::string_view symbol_name,
        core::HostVirtAddr function_address);

    template <typename FnPtr>
        requires std::is_pointer_v<FnPtr>
    [[nodiscard]] core::Status register_typed(
        std::string_view module_name,
        std::string_view symbol_name,
        FnPtr fn) {
        return register_symbol(
            module_name,
            symbol_name,
            core::HostVirtAddr{reinterpret_cast<std::uintptr_t>(fn)});
    }

    [[nodiscard]] core::Result<core::HostVirtAddr> resolve(
        std::string_view module_name,
        std::string_view symbol_name) const noexcept;

    [[nodiscard]] core::Status register_ordinal(
        std::string_view module_name,
        std::uint16_t ordinal,
        core::HostVirtAddr function_address);

    template <typename FnPtr>
        requires std::is_pointer_v<FnPtr>
    [[nodiscard]] core::Status register_typed_ordinal(
        std::string_view module_name,
        std::uint16_t ordinal,
        FnPtr fn) {
        return register_ordinal(
            module_name,
            ordinal,
            core::HostVirtAddr{reinterpret_cast<std::uintptr_t>(fn)});
    }

    [[nodiscard]] core::Result<core::HostVirtAddr> resolve_ordinal(
        std::string_view module_name,
        std::uint16_t ordinal) const noexcept;

    // Registers a PE export forwarder entry (e.g., "external_forwarder_api.dll"!"ExtApiInit" ->
    // "external_render_bridge.dll"!"ExtBridgeInit" or "#<ordinal>"). Resolution follows chains up
    // to max_forward_depth (default 8) and rejects cycles deterministically with InvalidArgument.
    [[nodiscard]] core::Status register_forwarder(
        std::string_view module_name,
        std::string_view symbol_name,
        std::string_view target_module,
        std::string_view target_symbol_or_ordinal,
        std::uint16_t export_ordinal = 0);

    [[nodiscard]] std::size_t registered_count() const noexcept;
    [[nodiscard]] std::size_t registered_ordinal_count() const noexcept;
    [[nodiscard]] std::size_t registered_forwarder_count() const noexcept;

private:
    struct ForwarderEntry {
        std::string target_module{};
        std::string target_symbol{};
        std::uint16_t target_ordinal{0};
        bool target_by_ordinal{false};
    };

    [[nodiscard]] core::Result<core::HostVirtAddr> resolve_internal_unlocked(
        std::string_view module_name,
        std::string_view symbol_name,
        std::uint16_t ordinal,
        bool by_ordinal,
        std::uint32_t depth_remaining) const noexcept;

    using SymbolMap = std::map<std::string, core::HostVirtAddr, std::less<>>;
    using ModuleMap = std::map<std::string, SymbolMap, detail::AsciiICaseLess>;
    using OrdinalMap = std::map<std::uint16_t, core::HostVirtAddr>;
    using ModuleOrdinalMap = std::map<std::string, OrdinalMap, detail::AsciiICaseLess>;
    using ForwarderNameMap = std::map<std::string, ForwarderEntry, std::less<>>;
    using ModuleForwarderNameMap = std::map<std::string, ForwarderNameMap, detail::AsciiICaseLess>;
    using ForwarderOrdinalMap = std::map<std::uint16_t, ForwarderEntry>;
    using ModuleForwarderOrdinalMap = std::map<std::string, ForwarderOrdinalMap, detail::AsciiICaseLess>;

    mutable memory::ContentionSharedMutex mutex_{};
    ModuleMap modules_{};
    ModuleOrdinalMap module_ordinals_{};
    ModuleForwarderNameMap forwarder_names_{};
    ModuleForwarderOrdinalMap forwarder_ordinals_{};
    std::size_t total_count_{0};
    std::size_t total_ordinal_count_{0};
    std::size_t total_forwarder_count_{0};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::exec
