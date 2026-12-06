// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/abi/import_ledger.hpp"

#include <mutex>
#include <string>
#include <utility>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/exec/pe_parser.hpp"

namespace pz::abi {

void ImportDispositionTotals::add(ImportDisposition d) noexcept {
    switch (d) {
        case ImportDisposition::Interposed:
            ++interposed;
            break;
        case ImportDisposition::HostForwarded:
            ++host_forwarded;
            break;
        case ImportDisposition::Rejected:
            ++rejected;
            break;
    }
}

std::string ImportLedger::normalize_module_name(std::string_view module_name) {
    std::string out;
    out.reserve(module_name.size());
    for (const char ch : module_name) {
        out.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
    }
    if (out.size() >= 4u && out.compare(out.size() - 4u, 4u, ".dll") == 0) {
        out.resize(out.size() - 4u);
    }
    return out;
}

std::string ImportLedger::make_key(
    std::string_view module_name, std::string_view symbol_name, std::uint16_t ordinal, bool by_ordinal) {
    std::string key = normalize_module_name(module_name);
    key.push_back('!');
    if (by_ordinal) {
        key.push_back('#');
        key.append(std::to_string(ordinal));
    } else {
        key.append(symbol_name);
    }
    return key;
}

void ImportLedger::record(const ImportRecord& rec) noexcept {
    if (rec.module_name.empty() || (!rec.by_ordinal && rec.symbol_name.empty()) ||
        (rec.by_ordinal && rec.ordinal == 0u)) {
        return;
    }
    bool conflict = false;
    try {
        std::string key = make_key(rec.module_name, rec.symbol_name, rec.ordinal, rec.by_ordinal);
        std::unique_lock lock{mutex_};
        if (const auto it = entries_.find(key); it != entries_.end()) {
            if (it->second.disposition != rec.disposition) {
                ++conflicts_;
                conflict = true;
            }
            it->second.provider.assign(rec.provider);
            it->second.disposition = rec.disposition;
            it->second.reason.assign(rec.reason);
        } else {
            if (entries_.size() >= kMaxEntries) {
                ++dropped_;
                return;
            }
            entries_.emplace(
                std::move(key),
                ImportLedgerEntry{
                    .provider = std::string{rec.provider},
                    .module_name = std::string{rec.module_name},
                    .symbol_name = rec.by_ordinal ? std::string{} : std::string{rec.symbol_name},
                    .ordinal = rec.by_ordinal ? rec.ordinal : std::uint16_t{0},
                    .by_ordinal = rec.by_ordinal,
                    .disposition = rec.disposition,
                    .reason = std::string{rec.reason},
                });
        }
    } catch (...) {
        std::unique_lock lock{mutex_};
        ++dropped_;
        return;
    }
    if (conflict) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnresolvedImportSymbol,
            core::ErrorCategory::InvalidState,
            "pz_abi::ImportLedger",
            "import recorded with two different dispositions (last one kept)",
            rec.ordinal);
    }
}

std::optional<ImportLedgerEntry> ImportLedger::find(
    std::string_view module_name, std::string_view symbol_name) const {
    const std::string key = make_key(module_name, symbol_name, 0u, false);
    std::unique_lock lock{mutex_};
    if (const auto it = entries_.find(key); it != entries_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::optional<ImportLedgerEntry> ImportLedger::find_ordinal(
    std::string_view module_name, std::uint16_t ordinal) const {
    const std::string key = make_key(module_name, {}, ordinal, true);
    std::unique_lock lock{mutex_};
    if (const auto it = entries_.find(key); it != entries_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::vector<ImportLedgerEntry> ImportLedger::entries() const {
    std::vector<ImportLedgerEntry> out;
    std::unique_lock lock{mutex_};
    out.reserve(entries_.size());
    for (const auto& [key, entry] : entries_) {
        (void)key;
        out.push_back(entry);
    }
    return out;
}

std::size_t ImportLedger::size() const noexcept {
    std::unique_lock lock{mutex_};
    return entries_.size();
}

ImportDispositionTotals ImportLedger::totals() const noexcept {
    ImportDispositionTotals t{};
    std::unique_lock lock{mutex_};
    for (const auto& [key, entry] : entries_) {
        (void)key;
        t.add(entry.disposition);
    }
    return t;
}

std::map<std::string, ImportDispositionTotals> ImportLedger::totals_per_module() const {
    std::map<std::string, ImportDispositionTotals> out;
    std::unique_lock lock{mutex_};
    for (const auto& [key, entry] : entries_) {
        out[key.substr(0u, key.find('!'))].add(entry.disposition);
    }
    return out;
}

std::size_t ImportLedger::disposition_conflicts() const noexcept {
    std::unique_lock lock{mutex_};
    return conflicts_;
}

std::size_t ImportLedger::dropped_records() const noexcept {
    std::unique_lock lock{mutex_};
    return dropped_;
}

core::Result<ImageImportReport> ImportLedger::join_image_imports(
    std::span<const std::byte> pe_image_bytes) const {
    auto parsed = exec::parse_pe_image(pe_image_bytes);
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    ImageImportReport report{};
    auto add_rows = [&](std::string_view module_name,
                        const std::vector<exec::PeImportSymbol>& symbols,
                        bool delay) {
        for (const auto& sym : symbols) {
            ImageImportRow row{};
            row.module_name = std::string{module_name};
            row.symbol_name = sym.by_ordinal ? std::string{} : sym.name;
            row.ordinal = sym.ordinal;
            row.by_ordinal = sym.by_ordinal;
            row.delay_load = delay;
            const auto entry = sym.by_ordinal ? find_ordinal(module_name, sym.ordinal)
                                              : find(module_name, sym.name);
            auto& mod_totals = report.per_module[row.module_name];
            if (entry.has_value()) {
                row.recorded = true;
                row.disposition = entry->disposition;
                row.provider = entry->provider;
                mod_totals.add(entry->disposition);
                report.totals.add(entry->disposition);
            } else {
                ++report.unrecorded;
            }
            report.rows.push_back(std::move(row));
        }
    };
    for (const auto& mod : parsed->imports) {
        add_rows(mod.module_name, mod.symbols, false);
    }
    for (const auto& mod : parsed->delay_imports) {
        add_rows(mod.module_name, mod.symbols, true);
    }
    return report;
}

void ImportLedger::clear() noexcept {
    std::unique_lock lock{mutex_};
    entries_.clear();
    conflicts_ = 0;
    dropped_ = 0;
}

}  // namespace pz::abi
