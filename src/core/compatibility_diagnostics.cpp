// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/core/compatibility_diagnostics.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "pz/core/time.hpp"

namespace pz::core {

namespace {

void append_json_escaped(std::string& out, std::string_view text) {
    out.push_back('"');
    for (const char ch : text) {
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20u) {
                    char buf[8]{};
                    (void)std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(ch)));
                    out += buf;
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    out.push_back('"');
}

}  // namespace

CompatibilityDiagnostics& CompatibilityDiagnostics::instance() noexcept {
    static CompatibilityDiagnostics g_instance{};
    return g_instance;
}

void CompatibilityDiagnostics::record(
    DiagnosticCategory category,
    ErrorCategory error_category,
    std::string_view subsystem,
    std::string_view detail,
    std::uint64_t code_or_rva,
    std::span<const std::uint8_t> raw_bytes) noexcept {
    const std::size_t idx = static_cast<std::size_t>(category);
    if (idx < kCategoryCount) {
        category_counts_[idx].fetch_add(1ULL, std::memory_order_relaxed);
    }
    const std::uint64_t seq = total_records_.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
    const std::uint64_t ts = MonotonicClock::now().nanoseconds;

    CompatibilityDiagnosticRecord rec{};
    rec.sequence_id = seq;
    rec.timestamp_ns = ts;
    rec.category = category;
    rec.error_category = error_category;
    rec.code_or_rva = code_or_rva;
    const std::size_t copy_n = (std::min<std::size_t>)(raw_bytes.size(), rec.raw_bytes.size());
    if (copy_n > 0u) {
        std::memcpy(rec.raw_bytes.data(), raw_bytes.data(), copy_n);
        rec.raw_byte_count = static_cast<std::uint8_t>(copy_n);
    }
    try {
        rec.subsystem.assign(subsystem.begin(), subsystem.end());
        rec.detail.assign(detail.begin(), detail.end());
    } catch (...) {
        // Keep atomic counters accurate even under extreme OOM.
    }

    std::scoped_lock lock(mutex_);
    if (ring_size_ == kRingCapacity) {
        ++ring_dropped_;
    } else {
        ++ring_size_;
    }
    ring_[ring_head_] = std::move(rec);
    ring_head_ = (ring_head_ + 1u) % kRingCapacity;
}

std::uint64_t CompatibilityDiagnostics::category_count(
    DiagnosticCategory category) const noexcept {
    const std::size_t idx = static_cast<std::size_t>(category);
    if (idx >= kCategoryCount) {
        return 0ULL;
    }
    return category_counts_[idx].load(std::memory_order_acquire);
}

std::uint64_t CompatibilityDiagnostics::total_count() const noexcept {
    return total_records_.load(std::memory_order_acquire);
}

CompatibilityDiagnosticsSummary CompatibilityDiagnostics::summary() const noexcept {
    CompatibilityDiagnosticsSummary out{};
    for (std::size_t i = 0; i < kCategoryCount; ++i) {
        out.category_counts[i] = category_counts_[i].load(std::memory_order_acquire);
    }
    out.total_records = total_records_.load(std::memory_order_acquire);
    std::scoped_lock lock(mutex_);
    out.ring_retained = static_cast<std::uint32_t>(ring_size_);
    out.ring_dropped = ring_dropped_;
    return out;
}

std::vector<CompatibilityDiagnosticRecord> CompatibilityDiagnostics::snapshot_records() const {
    std::vector<CompatibilityDiagnosticRecord> out{};
    std::scoped_lock lock(mutex_);
    out.reserve(ring_size_);
    const std::size_t start = (ring_size_ == kRingCapacity) ? ring_head_ : 0u;
    for (std::size_t i = 0; i < ring_size_; ++i) {
        out.push_back(ring_[(start + i) % kRingCapacity]);
    }
    return out;
}

std::string CompatibilityDiagnostics::export_diagnostics_json() const {
    const CompatibilityDiagnosticsSummary sum = summary();
    const auto records = snapshot_records();

    std::string json{};
    json.reserve(512u + records.size() * 192u);
    json += "{\n  \"total_records\": ";
    json += std::to_string(sum.total_records);
    json += ",\n  \"ring_retained\": ";
    json += std::to_string(sum.ring_retained);
    json += ",\n  \"ring_dropped\": ";
    json += std::to_string(sum.ring_dropped);
    json += ",\n  \"category_counts\": {\n";
    for (std::size_t i = 0; i < kCategoryCount; ++i) {
        json += "    ";
        append_json_escaped(json, to_string(static_cast<DiagnosticCategory>(i)));
        json += ": ";
        json += std::to_string(sum.category_counts[i]);
        if (i + 1u < kCategoryCount) {
            json += ",";
        }
        json += "\n";
    }
    json += "  },\n  \"records\": [\n";
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        json += "    {\"seq\": ";
        json += std::to_string(r.sequence_id);
        json += ", \"timestamp_ns\": ";
        json += std::to_string(r.timestamp_ns);
        json += ", \"category\": ";
        append_json_escaped(json, to_string(r.category));
        json += ", \"error_category\": ";
        append_json_escaped(json, to_string(r.error_category));
        json += ", \"subsystem\": ";
        append_json_escaped(json, r.subsystem);
        json += ", \"detail\": ";
        append_json_escaped(json, r.detail);
        json += ", \"code_or_rva\": ";
        json += std::to_string(r.code_or_rva);
        if (r.raw_byte_count > 0u) {
            json += ", \"raw_bytes_hex\": \"";
            for (std::uint8_t b = 0; b < r.raw_byte_count; ++b) {
                char hex[4]{};
                (void)std::snprintf(hex, sizeof(hex), "%02X", static_cast<unsigned>(r.raw_bytes[b]));
                json += hex;
            }
            json += "\"";
        }
        json += "}";
        if (i + 1u < records.size()) {
            json += ",";
        }
        json += "\n";
    }
    json += "  ]\n}\n";
    return json;
}

void CompatibilityDiagnostics::clear() noexcept {
    std::scoped_lock lock(mutex_);
    for (auto& c : category_counts_) {
        c.store(0ULL, std::memory_order_relaxed);
    }
    total_records_.store(0ULL, std::memory_order_release);
    for (auto& slot : ring_) {
        slot = CompatibilityDiagnosticRecord{};
    }
    ring_head_ = 0u;
    ring_size_ = 0u;
    ring_dropped_ = 0ULL;
}

}  // namespace pz::core
