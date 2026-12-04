// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/exec/host_imports.hpp"

#include <expected>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>

namespace pz::exec {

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

core::Result<core::HostVirtAddr> HostImportRegistry::resolve(
    std::string_view module_name,
    std::string_view symbol_name) const noexcept {
    if (module_name.empty() || symbol_name.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "module_name and symbol_name must be non-empty"));
    }

    std::shared_lock lock(mutex_);
    const auto mod_it = modules_.find(module_name);
    if (mod_it == modules_.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "import module is not registered in HostImportRegistry"));
    }

    const auto sym_it = mod_it->second.find(symbol_name);
    if (sym_it == mod_it->second.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "import symbol is not registered in HostImportRegistry"));
    }

    return sym_it->second;
}

std::size_t HostImportRegistry::registered_count() const noexcept {
    std::shared_lock lock(mutex_);
    return total_count_;
}

}  // namespace pz::exec
