// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Subsystem 12 (ADR-054): concrete import ledger. Every (module, symbol) a provider offers,
// forwards or rejects is recorded here exactly once with its disposition; the ledger can be
// joined against the import table of a PE image to report what that image actually binds.

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/core/error.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::abi {

struct ImportLedgerEntry {
    std::string provider{};
    std::string module_name{};  // As first recorded (original spelling).
    std::string symbol_name{};  // Empty when by_ordinal.
    std::uint16_t ordinal{0};
    bool by_ordinal{false};
    ImportDisposition disposition{ImportDisposition::Rejected};
    std::string reason{};  // ImportRecord::reason of the last record (empty when none was stated)
};

struct ImportDispositionTotals {
    std::size_t interposed{0};
    std::size_t host_forwarded{0};
    std::size_t rejected{0};

    [[nodiscard]] std::size_t total() const noexcept { return interposed + host_forwarded + rejected; }
    void add(ImportDisposition d) noexcept;
};

// One import of a PE image joined with its ledger record.
struct ImageImportRow {
    std::string module_name{};
    std::string symbol_name{};
    std::uint16_t ordinal{0};
    bool by_ordinal{false};
    bool delay_load{false};
    bool recorded{false};  // False: the ledger has no record for this import.
    ImportDisposition disposition{ImportDisposition::Rejected};
    std::string provider{};
};

struct ImageImportReport {
    std::vector<ImageImportRow> rows{};
    // Keyed by the module name as spelled in the image's import table.
    std::map<std::string, ImportDispositionTotals> per_module{};
    ImportDispositionTotals totals{};
    std::size_t unrecorded{0};
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

// Thread-safe, bounded (kMaxEntries distinct keys). Lock level 5.66 (leaf: acquires nothing
// but CompatibilityDiagnostics, 5.80). Module names compare ASCII case-insensitively with an
// optional ".dll" suffix; symbol names compare exactly.
class ImportLedger final : public ImportLedgerSink {
public:
    static constexpr std::size_t kMaxEntries = 16384u;

    ImportLedger() = default;
    ~ImportLedger() override = default;
    ImportLedger(const ImportLedger&) = delete;
    ImportLedger& operator=(const ImportLedger&) = delete;

    // Records (or replaces) the entry for (module, symbol|ordinal). A later record with a different
    // disposition replaces the earlier one and is counted as a disposition conflict.
    void record(const ImportRecord& rec) noexcept override;

    [[nodiscard]] std::optional<ImportLedgerEntry> find(
        std::string_view module_name, std::string_view symbol_name) const;
    [[nodiscard]] std::optional<ImportLedgerEntry> find_ordinal(
        std::string_view module_name, std::uint16_t ordinal) const;

    [[nodiscard]] std::vector<ImportLedgerEntry> entries() const;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] ImportDispositionTotals totals() const noexcept;
    // Keyed by normalized module name (lower case, no ".dll").
    [[nodiscard]] std::map<std::string, ImportDispositionTotals> totals_per_module() const;
    [[nodiscard]] std::size_t disposition_conflicts() const noexcept;
    [[nodiscard]] std::size_t dropped_records() const noexcept;

    // Joins the ledger with the eager and delay-load import tables of `pe_image_bytes`.
    [[nodiscard]] core::Result<ImageImportReport> join_image_imports(
        std::span<const std::byte> pe_image_bytes) const;

    void clear() noexcept;

    [[nodiscard]] static std::string normalize_module_name(std::string_view module_name);

private:
    [[nodiscard]] static std::string make_key(
        std::string_view module_name, std::string_view symbol_name, std::uint16_t ordinal, bool by_ordinal);

    mutable memory::ContentionMutex mutex_{};
    std::map<std::string, ImportLedgerEntry, std::less<>> entries_{};
    std::size_t conflicts_{0};
    std::size_t dropped_{0};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::abi
