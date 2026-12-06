// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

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

// One import request that reached a module-level resolver (ADR-054).
struct ModuleImportRequest {
    std::string_view module_name{};
    std::string_view symbol_name{};  // Empty when by_ordinal.
    std::uint16_t ordinal{0};
    bool by_ordinal{false};
};

// How a module-level resolver key is matched against an import's module name.
enum class ModuleResolverMatch : std::uint8_t {
    ExactName,   // ASCII case-insensitive, ".dll" suffix optional on either side.
    NamePrefix,  // ASCII case-insensitive prefix, e.g. "api-ms-win-crt-".
};

// A module-level resolver classifies a whole DLL from a policy table. It is invoked without any
// HostImportRegistry lock held, so it may call resolve()/register_*() on the same registry.
// Returning an error rejects the import; the error is propagated to the caller unchanged.
using ModuleResolverFn = std::function<core::Result<core::HostVirtAddr>(const ModuleImportRequest&)>;

class HostImportRegistry {
public:
    HostImportRegistry() = default;

    // Bounded: at most kMaxModuleResolvers resolvers per registry.
    static constexpr std::size_t kMaxModuleResolvers = 256u;

    // Registers a module-level resolver. Resolution order is: exact symbols/ordinals, then
    // registered forwarders, then module resolvers (exact-name resolvers before prefix
    // resolvers; the longest matching prefix wins). A resolver is consulted for the module at
    // which the exact/forwarder lookup ended unresolved, so forwarder chains may end in one.
    // Registering the same (key, match) again replaces the previous resolver.
    [[nodiscard]] core::Status register_module_resolver(
        std::string_view module_key,
        ModuleResolverMatch match,
        ModuleResolverFn resolver);

    [[nodiscard]] std::size_t registered_module_resolver_count() const noexcept;

    // True if any exact symbol, ordinal, forwarder or module resolver covers `module_name`.
    [[nodiscard]] bool knows_module(std::string_view module_name) const noexcept;

    // Enumerates exact registrations (used to report pre-existing bindings into an import ledger).
    // The callback must not call back into this registry.
    void for_each_symbol(
        const std::function<void(std::string_view module, std::string_view symbol)>& fn) const;
    void for_each_ordinal(
        const std::function<void(std::string_view module, std::uint16_t ordinal)>& fn) const;
    void for_each_forwarder(
        const std::function<void(std::string_view module, std::string_view symbol, std::uint16_t ordinal)>& fn) const;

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

    // Where an exact/forwarder walk ended unresolved (the candidate for a module resolver).
    struct UnresolvedTail {
        bool valid{false};
        std::string module_name{};
        std::string symbol_name{};
        std::uint16_t ordinal{0};
        bool by_ordinal{false};
    };

    struct ModuleResolverEntry {
        std::string key{};
        ModuleResolverMatch match{ModuleResolverMatch::ExactName};
        std::shared_ptr<const ModuleResolverFn> fn{};
    };

    [[nodiscard]] core::Result<core::HostVirtAddr> resolve_internal_unlocked(
        std::string_view module_name,
        std::string_view symbol_name,
        std::uint16_t ordinal,
        bool by_ordinal,
        std::uint32_t depth_remaining,
        UnresolvedTail* tail = nullptr) const noexcept;

    [[nodiscard]] std::shared_ptr<const ModuleResolverFn> find_module_resolver_unlocked(
        std::string_view module_name) const noexcept;

    [[nodiscard]] core::Result<core::HostVirtAddr> resolve_with_resolvers(
        std::string_view module_name,
        std::string_view symbol_name,
        std::uint16_t ordinal,
        bool by_ordinal) const noexcept;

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
    std::vector<ModuleResolverEntry> module_resolvers_{};
    std::size_t total_count_{0};
    std::size_t total_ordinal_count_{0};
    std::size_t total_forwarder_count_{0};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::exec
