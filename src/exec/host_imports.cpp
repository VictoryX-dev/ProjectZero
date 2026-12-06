// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/exec/host_imports.hpp"

#include <charconv>
#include <expected>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>

#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::exec {

namespace {

constexpr std::uint32_t kMaxForwarderDepth = 8u;

[[nodiscard]] bool ends_with_dll_icase(std::string_view name) noexcept {
    if (name.size() < 4u) {
        return false;
    }
    const std::string_view suffix = name.substr(name.size() - 4u);
    return detail::AsciiICaseLess::to_lower(suffix[0]) == '.' &&
           detail::AsciiICaseLess::to_lower(suffix[1]) == 'd' &&
           detail::AsciiICaseLess::to_lower(suffix[2]) == 'l' &&
           detail::AsciiICaseLess::to_lower(suffix[3]) == 'l';
}

[[nodiscard]] std::string_view strip_dll_suffix(std::string_view name) noexcept {
    return ends_with_dll_icase(name) ? name.substr(0u, name.size() - 4u) : name;
}

[[nodiscard]] bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (detail::AsciiICaseLess::to_lower(a[i]) != detail::AsciiICaseLess::to_lower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool istarts_with_ascii(std::string_view text, std::string_view prefix) noexcept {
    return text.size() >= prefix.size() && iequals_ascii(text.substr(0u, prefix.size()), prefix);
}

[[nodiscard]] bool module_names_equal(std::string_view a, std::string_view b) noexcept {
    return iequals_ascii(strip_dll_suffix(a), strip_dll_suffix(b));
}

template <typename MapT>
[[nodiscard]] auto find_module_tolerant(const MapT& map, std::string_view module_name) {
    auto it = map.find(module_name);
    if (it != map.end()) {
        return it;
    }
    try {
        if (ends_with_dll_icase(module_name)) {
            const std::string_view stripped = module_name.substr(0u, module_name.size() - 4u);
            return map.find(stripped);
        }
        std::string with_dll;
        with_dll.reserve(module_name.size() + 4u);
        with_dll.append(module_name);
        with_dll.append(".dll");
        return map.find(with_dll);
    } catch (...) {
        return map.end();
    }
}

}  // namespace

core::Status HostImportRegistry::register_symbol(
    std::string_view module_name,
    std::string_view symbol_name,
    core::HostVirtAddr function_address) {
    if (module_name.empty() || symbol_name.empty() || function_address.value() == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "module_name, symbol_name, and function_address must be non-empty/non-null"));
    }

    std::unique_lock lock(mutex_);
    auto mod_it = modules_.find(module_name);
    if (mod_it == modules_.end()) {
        mod_it = modules_.emplace(std::string{module_name}, SymbolMap{}).first;
    }

    auto& sym_map = mod_it->second;
    const auto sym_it = sym_map.find(symbol_name);
    if (sym_it == sym_map.end()) {
        sym_map.emplace(std::string{symbol_name}, function_address);
        ++total_count_;
    } else {
        sym_it->second = function_address;
    }

    return core::Status{};
}

core::Status HostImportRegistry::register_ordinal(
    std::string_view module_name,
    std::uint16_t ordinal,
    core::HostVirtAddr function_address) {
    if (module_name.empty() || ordinal == 0u || function_address.value() == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "module_name, ordinal, and function_address must be non-empty/non-zero"));
    }

    std::unique_lock lock(mutex_);
    auto mod_it = module_ordinals_.find(module_name);
    if (mod_it == module_ordinals_.end()) {
        mod_it = module_ordinals_.emplace(std::string{module_name}, OrdinalMap{}).first;
    }

    auto& ord_map = mod_it->second;
    const auto ord_it = ord_map.find(ordinal);
    if (ord_it == ord_map.end()) {
        ord_map.emplace(ordinal, function_address);
        ++total_ordinal_count_;
    } else {
        ord_it->second = function_address;
    }

    return core::Status{};
}

core::Status HostImportRegistry::register_forwarder(
    std::string_view module_name,
    std::string_view symbol_name,
    std::string_view target_module,
    std::string_view target_symbol_or_ordinal,
    std::uint16_t export_ordinal) {
    if (module_name.empty() || target_module.empty() || target_symbol_or_ordinal.empty() ||
        (symbol_name.empty() && export_ordinal == 0u)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "forwarder registration requires non-empty module/target and symbol or ordinal"));
    }

    ForwarderEntry entry{};
    entry.target_module = std::string{target_module};
    if (target_symbol_or_ordinal.front() == '#') {
        const std::string_view num_sv = target_symbol_or_ordinal.substr(1u);
        std::uint32_t parsed_ord = 0;
        const auto [ptr, ec] =
            std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), parsed_ord);
        if (ec != std::errc{} || ptr != num_sv.data() + num_sv.size() ||
            parsed_ord == 0u || parsed_ord > 65535u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "invalid ordinal forwarder target syntax"));
        }
        entry.target_by_ordinal = true;
        entry.target_ordinal = static_cast<std::uint16_t>(parsed_ord);
    } else {
        entry.target_by_ordinal = false;
        entry.target_symbol = std::string{target_symbol_or_ordinal};
    }

    std::unique_lock lock(mutex_);
    if (!symbol_name.empty()) {
        auto mod_it = forwarder_names_.find(module_name);
        if (mod_it == forwarder_names_.end()) {
            mod_it = forwarder_names_.emplace(std::string{module_name}, ForwarderNameMap{}).first;
        }
        auto& fmap = mod_it->second;
        const auto fit = fmap.find(symbol_name);
        if (fit == fmap.end()) {
            fmap.emplace(std::string{symbol_name}, entry);
            ++total_forwarder_count_;
        } else {
            fit->second = entry;
        }
    }
    if (export_ordinal != 0u) {
        auto mod_it = forwarder_ordinals_.find(module_name);
        if (mod_it == forwarder_ordinals_.end()) {
            mod_it =
                forwarder_ordinals_.emplace(std::string{module_name}, ForwarderOrdinalMap{}).first;
        }
        auto& omap = mod_it->second;
        const auto oit = omap.find(export_ordinal);
        if (oit == omap.end()) {
            omap.emplace(export_ordinal, std::move(entry));
            if (symbol_name.empty()) {
                ++total_forwarder_count_;
            }
        } else {
            oit->second = std::move(entry);
        }
    }
    return core::Status{};
}

core::Result<core::HostVirtAddr> HostImportRegistry::resolve_internal_unlocked(
    std::string_view module_name,
    std::string_view symbol_name,
    std::uint16_t ordinal,
    bool by_ordinal,
    std::uint32_t depth_remaining,
    UnresolvedTail* tail) const noexcept {
    auto note_tail = [&]() noexcept {
        if (tail == nullptr) {
            return;
        }
        try {
            tail->module_name.assign(module_name);
            tail->symbol_name.assign(by_ordinal ? std::string_view{} : symbol_name);
            tail->ordinal = by_ordinal ? ordinal : std::uint16_t{0};
            tail->by_ordinal = by_ordinal;
            tail->valid = true;
        } catch (...) {
            tail->valid = false;
        }
    };
    if (!by_ordinal) {
        if (const auto mod_it = find_module_tolerant(modules_, module_name);
            mod_it != modules_.end()) {
            if (const auto sym_it = mod_it->second.find(symbol_name);
                sym_it != mod_it->second.end()) {
                return sym_it->second;
            }
        }
        if (const auto fmod_it = find_module_tolerant(forwarder_names_, module_name);
            fmod_it != forwarder_names_.end()) {
            if (const auto fit = fmod_it->second.find(symbol_name);
                fit != fmod_it->second.end()) {
                if (depth_remaining == 0u) {
                    core::CompatibilityDiagnostics::instance().record(
                        core::DiagnosticCategory::UnsupportedPeFeature,
                        core::ErrorCategory::InvalidArgument,
                        "pz_exec::HostImportRegistry",
                        "PE forwarded export cycle or depth > 8 exceeded");
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "PE forwarded export cycle or max depth (8) exceeded"));
                }
                const ForwarderEntry& fe = fit->second;
                return resolve_internal_unlocked(
                    fe.target_module,
                    fe.target_symbol,
                    fe.target_ordinal,
                    fe.target_by_ordinal,
                    depth_remaining - 1u,
                    tail);
            }
        }
        note_tail();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "import symbol is not registered in HostImportRegistry"));
    }

    if (const auto mod_it = find_module_tolerant(module_ordinals_, module_name);
        mod_it != module_ordinals_.end()) {
        if (const auto ord_it = mod_it->second.find(ordinal); ord_it != mod_it->second.end()) {
            return ord_it->second;
        }
    }
    if (const auto fmod_it = find_module_tolerant(forwarder_ordinals_, module_name);
        fmod_it != forwarder_ordinals_.end()) {
        if (const auto fit = fmod_it->second.find(ordinal); fit != fmod_it->second.end()) {
            if (depth_remaining == 0u) {
                core::CompatibilityDiagnostics::instance().record(
                    core::DiagnosticCategory::UnsupportedPeFeature,
                    core::ErrorCategory::InvalidArgument,
                    "pz_exec::HostImportRegistry",
                    "PE ordinal forwarded export cycle or depth > 8 exceeded",
                    ordinal);
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "PE forwarded export cycle or max depth (8) exceeded"));
            }
            const ForwarderEntry& fe = fit->second;
            return resolve_internal_unlocked(
                fe.target_module,
                fe.target_symbol,
                fe.target_ordinal,
                fe.target_by_ordinal,
                depth_remaining - 1u,
                tail);
        }
    }
    note_tail();
    return std::unexpected(core::Error::make(
        core::ErrorCategory::UnsupportedFeature,
        "import ordinal is not registered in HostImportRegistry"));
}

std::shared_ptr<const ModuleResolverFn> HostImportRegistry::find_module_resolver_unlocked(
    std::string_view module_name) const noexcept {
    for (const auto& entry : module_resolvers_) {
        if (entry.match == ModuleResolverMatch::ExactName && module_names_equal(entry.key, module_name)) {
            return entry.fn;
        }
    }
    const ModuleResolverEntry* best = nullptr;
    for (const auto& entry : module_resolvers_) {
        if (entry.match == ModuleResolverMatch::NamePrefix &&
            istarts_with_ascii(module_name, entry.key) &&
            (best == nullptr || entry.key.size() > best->key.size())) {
            best = &entry;
        }
    }
    return (best != nullptr) ? best->fn : nullptr;
}

core::Result<core::HostVirtAddr> HostImportRegistry::resolve_with_resolvers(
    std::string_view module_name,
    std::string_view symbol_name,
    std::uint16_t ordinal,
    bool by_ordinal) const noexcept {
    UnresolvedTail tail{};
    std::shared_ptr<const ModuleResolverFn> resolver{};
    {
        std::shared_lock lock(mutex_);
        auto direct = resolve_internal_unlocked(
            module_name, symbol_name, ordinal, by_ordinal, kMaxForwarderDepth, &tail);
        if (direct.has_value() || !tail.valid || module_resolvers_.empty()) {
            return direct;
        }
        resolver = find_module_resolver_unlocked(tail.module_name);
        if (!resolver) {
            return direct;
        }
    }
    // Lock released: the resolver may load host DLLs, record ledger entries or re-enter resolve().
    const ModuleImportRequest request{
        .module_name = tail.module_name,
        .symbol_name = tail.symbol_name,
        .ordinal = tail.ordinal,
        .by_ordinal = tail.by_ordinal,
    };
    try {
        return (*resolver)(request);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "module resolver threw an exception"));
    }
}

core::Result<core::HostVirtAddr> HostImportRegistry::resolve(
    std::string_view module_name,
    std::string_view symbol_name) const noexcept {
    if (module_name.empty() || symbol_name.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "module_name and symbol_name must be non-empty"));
    }
    return resolve_with_resolvers(module_name, symbol_name, 0u, false);
}

core::Result<core::HostVirtAddr> HostImportRegistry::resolve_ordinal(
    std::string_view module_name,
    std::uint16_t ordinal) const noexcept {
    if (module_name.empty() || ordinal == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "module_name and ordinal must be non-empty/non-zero"));
    }
    return resolve_with_resolvers(module_name, {}, ordinal, true);
}

core::Status HostImportRegistry::register_module_resolver(
    std::string_view module_key,
    ModuleResolverMatch match,
    ModuleResolverFn resolver) {
    if (module_key.empty() || !resolver) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "module resolver requires a non-empty key and a callable"));
    }
    auto fn = std::make_shared<const ModuleResolverFn>(std::move(resolver));
    std::unique_lock lock(mutex_);
    for (auto& entry : module_resolvers_) {
        if (entry.match == match && iequals_ascii(entry.key, module_key)) {
            entry.fn = std::move(fn);
            return core::Status{};
        }
    }
    if (module_resolvers_.size() >= kMaxModuleResolvers) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "HostImportRegistry module resolver table is full"));
    }
    module_resolvers_.push_back(ModuleResolverEntry{
        .key = std::string{module_key},
        .match = match,
        .fn = std::move(fn),
    });
    return core::Status{};
}

std::size_t HostImportRegistry::registered_module_resolver_count() const noexcept {
    std::shared_lock lock(mutex_);
    return module_resolvers_.size();
}

bool HostImportRegistry::knows_module(std::string_view module_name) const noexcept {
    if (module_name.empty()) {
        return false;
    }
    std::shared_lock lock(mutex_);
    if (find_module_tolerant(modules_, module_name) != modules_.end() ||
        find_module_tolerant(module_ordinals_, module_name) != module_ordinals_.end() ||
        find_module_tolerant(forwarder_names_, module_name) != forwarder_names_.end() ||
        find_module_tolerant(forwarder_ordinals_, module_name) != forwarder_ordinals_.end()) {
        return true;
    }
    return find_module_resolver_unlocked(module_name) != nullptr;
}

void HostImportRegistry::for_each_symbol(
    const std::function<void(std::string_view, std::string_view)>& fn) const {
    std::shared_lock lock(mutex_);
    for (const auto& [mod, syms] : modules_) {
        for (const auto& [sym, addr] : syms) {
            (void)addr;
            fn(mod, sym);
        }
    }
}

void HostImportRegistry::for_each_ordinal(
    const std::function<void(std::string_view, std::uint16_t)>& fn) const {
    std::shared_lock lock(mutex_);
    for (const auto& [mod, ords] : module_ordinals_) {
        for (const auto& [ord, addr] : ords) {
            (void)addr;
            fn(mod, ord);
        }
    }
}

void HostImportRegistry::for_each_forwarder(
    const std::function<void(std::string_view, std::string_view, std::uint16_t)>& fn) const {
    std::shared_lock lock(mutex_);
    for (const auto& [mod, fwds] : forwarder_names_) {
        for (const auto& [sym, entry] : fwds) {
            (void)entry;
            fn(mod, sym, std::uint16_t{0});
        }
    }
    for (const auto& [mod, fwds] : forwarder_ordinals_) {
        for (const auto& [ord, entry] : fwds) {
            (void)entry;
            fn(mod, std::string_view{}, ord);
        }
    }
}

std::size_t HostImportRegistry::registered_count() const noexcept {
    std::shared_lock lock(mutex_);
    return total_count_;
}

std::size_t HostImportRegistry::registered_ordinal_count() const noexcept {
    std::shared_lock lock(mutex_);
    return total_ordinal_count_;
}

std::size_t HostImportRegistry::registered_forwarder_count() const noexcept {
    std::shared_lock lock(mutex_);
    return total_forwarder_count_;
}

}  // namespace pz::exec
