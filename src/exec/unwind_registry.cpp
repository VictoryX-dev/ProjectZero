// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <pz/core/checked_math.hpp>
#include <pz/exec/unwind_registry.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>

namespace pz::exec {

namespace {

constexpr std::uint8_t kUnwFlagEhandler  = 0x01u;
constexpr std::uint8_t kUnwFlagUhandler  = 0x02u;
constexpr std::uint8_t kUnwFlagChainInfo = 0x04u;

constexpr std::uint8_t kUwopPushNonvol     = 0u;
constexpr std::uint8_t kUwopAllocLarge     = 1u;
constexpr std::uint8_t kUwopAllocSmall     = 2u;
constexpr std::uint8_t kUwopSetFpReg       = 3u;
constexpr std::uint8_t kUwopSaveNonvol     = 4u;
constexpr std::uint8_t kUwopSaveNonvolFar  = 5u;
constexpr std::uint8_t kUwopEpilog         = 6u;  // Version 2
constexpr std::uint8_t kUwopSpareCode      = 7u;  // Version 2 (3 slots) or reserved
constexpr std::uint8_t kUwopSaveXmm128     = 8u;
constexpr std::uint8_t kUwopSaveXmm128Far  = 9u;
constexpr std::uint8_t kUwopPushMachFrame  = 10u;

[[nodiscard]] std::uint32_t read_u32_le(std::span<const std::byte> bytes, std::uint64_t offset) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, bytes.data() + offset, sizeof(v));
    return v;
}

[[nodiscard]] core::Status validate_unwind_info_chain(
    std::span<const std::byte> image_bytes,
    std::uint32_t unwind_data_rva,
    std::uint32_t func_begin_rva,
    std::uint32_t func_end_rva,
    std::uint32_t depth) noexcept {
    constexpr std::uint32_t kMaxChainDepth = 16;
    if (depth > kMaxChainDepth) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "UNWIND_INFO chain depth exceeded maximum"));
    }

    const std::uint64_t image_size = static_cast<std::uint64_t>(image_bytes.size());

    // Low bit set in RUNTIME_FUNCTION.UnwindData indicates a chained RUNTIME_FUNCTION RVA.
    if ((unwind_data_rva & 1u) != 0u) {
        const std::uint32_t target_rf_rva = unwind_data_rva & ~1u;
        if ((target_rf_rva & 3u) != 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "chained RUNTIME_FUNCTION RVA must be 4-byte aligned"));
        }
        if (auto st = core::validate_subrange(image_size, target_rf_rva, 12u); !st) {
            return std::unexpected(st.error());
        }
        const std::uint32_t ch_begin = read_u32_le(image_bytes, target_rf_rva);
        const std::uint32_t ch_end = read_u32_le(image_bytes, target_rf_rva + 4u);
        const std::uint32_t ch_unwind = read_u32_le(image_bytes, target_rf_rva + 8u);
        if (ch_begin >= ch_end || ch_end > image_size) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "chained RUNTIME_FUNCTION bounds invalid"));
        }
        return validate_unwind_info_chain(image_bytes, ch_unwind, ch_begin, ch_end, depth + 1u);
    }

    if ((unwind_data_rva & 3u) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "UNWIND_INFO RVA must be 4-byte aligned"));
    }

    if (auto st = core::validate_subrange(image_size, unwind_data_rva, 4u); !st) {
        return std::unexpected(st.error());
    }

    const auto b0 = static_cast<std::uint8_t>(image_bytes[unwind_data_rva]);
    const auto size_of_prolog = static_cast<std::uint8_t>(image_bytes[unwind_data_rva + 1u]);
    const auto count_of_codes = static_cast<std::uint8_t>(image_bytes[unwind_data_rva + 2u]);

    const std::uint8_t version = b0 & 0x07u;
    const std::uint8_t flags = static_cast<std::uint8_t>((b0 >> 3u) & 0x1Fu);

    if (version != 1u && version != 2u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "unsupported x64 UNWIND_INFO version"));
    }

    if (size_of_prolog > (func_end_rva - func_begin_rva)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "UNWIND_INFO SizeOfProlog exceeds RUNTIME_FUNCTION range"));
    }

    const std::uint32_t aligned_code_slots = (static_cast<std::uint32_t>(count_of_codes) + 1u) & ~1u;
    const std::uint64_t codes_offset = static_cast<std::uint64_t>(unwind_data_rva) + 4u;
    const std::uint64_t codes_bytes = static_cast<std::uint64_t>(aligned_code_slots) * 2u;
    if (auto st = core::validate_subrange(image_size, codes_offset, codes_bytes); !st) {
        return std::unexpected(st.error());
    }

    // Walk UNWIND_CODE entries to ensure multi-slot opcodes do not overrun CountOfCodes.
    std::uint32_t slot = 0;
    while (slot < count_of_codes) {
        const std::uint64_t entry_off = codes_offset + static_cast<std::uint64_t>(slot) * 2u;
        const auto code_op_info = static_cast<std::uint8_t>(image_bytes[entry_off + 1u]);
        const std::uint8_t op = code_op_info & 0x0Fu;
        const std::uint8_t info = static_cast<std::uint8_t>((code_op_info >> 4u) & 0x0Fu);

        std::uint32_t slots_needed = 1u;
        switch (op) {
            case kUwopPushNonvol:
            case kUwopAllocSmall:
            case kUwopSetFpReg:
            case kUwopPushMachFrame:
                slots_needed = 1u;
                break;
            case kUwopAllocLarge:
                if (info > 1u) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "UWOP_ALLOC_LARGE OpInfo must be 0 or 1"));
                }
                slots_needed = (info == 0u) ? 2u : 3u;
                break;
            case kUwopSaveNonvol:
            case kUwopSaveXmm128:
                slots_needed = 2u;
                break;
            case kUwopSaveNonvolFar:
            case kUwopSaveXmm128Far:
                slots_needed = 3u;
                break;
            case kUwopEpilog:
                if (version < 2u) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "UWOP_EPILOG requires UNWIND_INFO version 2"));
                }
                slots_needed = 1u;
                break;
            case kUwopSpareCode:
                if (version < 2u) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "UWOP_SPARE_CODE requires UNWIND_INFO version 2"));
                }
                slots_needed = 3u;
                break;
            default:
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "unknown x64 UNWIND_CODE opcode"));
        }

        if (slot + slots_needed > count_of_codes) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "multi-slot UNWIND_CODE exceeds CountOfCodes"));
        }
        slot += slots_needed;
    }

    const std::uint64_t tail_offset = codes_offset + codes_bytes;

    if ((flags & kUnwFlagChainInfo) != 0u) {
        if ((flags & (kUnwFlagEhandler | kUnwFlagUhandler)) != 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "UNWIND_INFO cannot combine UNW_FLAG_CHAININFO with handler flags"));
        }
        if (auto st = core::validate_subrange(image_size, tail_offset, 12u); !st) {
            return std::unexpected(st.error());
        }
        const std::uint32_t ch_begin = read_u32_le(image_bytes, tail_offset);
        const std::uint32_t ch_end = read_u32_le(image_bytes, tail_offset + 4u);
        const std::uint32_t ch_unwind = read_u32_le(image_bytes, tail_offset + 8u);
        if (ch_begin >= ch_end || ch_end > image_size) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "UNW_FLAG_CHAININFO RUNTIME_FUNCTION bounds invalid"));
        }
        return validate_unwind_info_chain(image_bytes, ch_unwind, ch_begin, ch_end, depth + 1u);
    }

    if ((flags & (kUnwFlagEhandler | kUnwFlagUhandler)) != 0u) {
        if (auto st = core::validate_subrange(image_size, tail_offset, 4u); !st) {
            return std::unexpected(st.error());
        }
        const std::uint32_t handler_rva = read_u32_le(image_bytes, tail_offset);
        if (handler_rva == 0u || handler_rva >= image_size) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "UNWIND_INFO ExceptionHandler RVA out of image bounds"));
        }
    }

    return {};
}

}  // namespace

core::Status validate_unwind_metadata(
    std::span<const std::byte> mapped_image_bytes,
    const ParsedPeImage& parsed) noexcept {
    if (parsed.runtime_functions.empty()) {
        return {};
    }

    const std::uint64_t image_size = static_cast<std::uint64_t>(mapped_image_bytes.size());
    std::uint32_t prev_end = 0;

    for (std::size_t i = 0; i < parsed.runtime_functions.size(); ++i) {
        const auto& rf = parsed.runtime_functions[i];
        if (rf.begin_rva.value >= rf.end_rva.value) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "RUNTIME_FUNCTION begin_rva must be strictly less than end_rva"));
        }
        if (static_cast<std::uint64_t>(rf.end_rva.value) > image_size) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "RUNTIME_FUNCTION end_rva exceeds mapped image size"));
        }
        if (i > 0 && rf.begin_rva.value < prev_end) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "RUNTIME_FUNCTION table must be sorted and non-overlapping"));
        }
        prev_end = rf.end_rva.value;

        if (auto st = validate_unwind_info_chain(
                mapped_image_bytes,
                rf.unwind_info_rva.value,
                rf.begin_rva.value,
                rf.end_rva.value,
                0u);
            !st) {
            return st;
        }
    }

    return {};
}

UnwindRegistry::~UnwindRegistry() noexcept {
    std::lock_guard lock(mutex_);
    for (auto& [id, entry] : tables_) {
        if (entry.table_storage) {
            (void)RtlDeleteFunctionTable(
                reinterpret_cast<PRUNTIME_FUNCTION>(entry.table_storage.get()));
        }
    }
    tables_.clear();
}

core::Result<UnwindTableHandle> UnwindRegistry::register_table(
    core::HostVirtAddr mapped_image_base,
    core::ByteSize mapped_image_size,
    std::span<const PeRuntimeFunction> functions) noexcept {
    static_assert(sizeof(RuntimeFunctionRaw) == sizeof(RUNTIME_FUNCTION));
    static_assert(alignof(RuntimeFunctionRaw) == alignof(RUNTIME_FUNCTION));

    if (mapped_image_base.value() == 0 || mapped_image_size.is_zero() || functions.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "register_table requires non-null image base, non-zero size, and non-empty functions"));
    }
    if (functions.size() > static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "RUNTIME_FUNCTION entry count exceeds Win32 DWORD limit"));
    }

    const std::uint64_t img_size = mapped_image_size.value();
    std::uint32_t prev_end = 0;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const auto& f = functions[i];
        if (f.begin_rva.value >= f.end_rva.value || f.end_rva.value > img_size) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "RUNTIME_FUNCTION range out of bounds"));
        }
        if (i > 0 && f.begin_rva.value < prev_end) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "RUNTIME_FUNCTION entries must be sorted and non-overlapping"));
        }
        prev_end = f.end_rva.value;
    }

    std::unique_ptr<RuntimeFunctionRaw[]> storage;
    try {
        storage = std::make_unique<RuntimeFunctionRaw[]>(functions.size());
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate RUNTIME_FUNCTION table storage"));
    }

    for (std::size_t i = 0; i < functions.size(); ++i) {
        storage[i].begin_address = functions[i].begin_rva.value;
        storage[i].end_address = functions[i].end_rva.value;
        storage[i].unwind_data = functions[i].unwind_info_rva.value;
    }

    const auto entry_count = static_cast<std::uint32_t>(functions.size());
    auto* const raw_table = storage.get();
    if (RtlAddFunctionTable(
            reinterpret_cast<PRUNTIME_FUNCTION>(raw_table),
            static_cast<DWORD>(entry_count),
            static_cast<DWORD64>(mapped_image_base.value())) == FALSE) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "RtlAddFunctionTable failed"));
    }

    std::lock_guard lock(mutex_);
    const std::uint64_t id = next_id_++;
    RegisteredTable rec{};
    rec.image_base = mapped_image_base;
    rec.image_size = mapped_image_size;
    rec.table_storage = std::move(storage);
    rec.entry_count = entry_count;

    try {
        tables_.emplace(id, std::move(rec));
    } catch (...) {
        (void)RtlDeleteFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(raw_table));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to record registered unwind table"));
    }

    return UnwindTableHandle{id};
}

core::Status UnwindRegistry::unregister_table(UnwindTableHandle handle) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid UnwindTableHandle"));
    }

    RegisteredTable removed{};
    {
        std::lock_guard lock(mutex_);
        auto it = tables_.find(handle.value());
        if (it == tables_.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "UnwindTableHandle not found or already unregistered"));
        }
        removed = std::move(it->second);
        tables_.erase(it);
    }

    if (removed.table_storage) {
        if (RtlDeleteFunctionTable(
                reinterpret_cast<PRUNTIME_FUNCTION>(removed.table_storage.get())) == FALSE) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "RtlDeleteFunctionTable failed"));
        }
    }

    return {};
}

bool UnwindRegistry::verify_os_lookup(core::HostVirtAddr code_address) const noexcept {
    if (code_address.value() == 0) {
        return false;
    }
    DWORD64 image_base = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(
        static_cast<DWORD64>(code_address.value()),
        &image_base,
        nullptr);
    return rf != nullptr;
}

std::size_t UnwindRegistry::active_table_count() const noexcept {
    std::lock_guard lock(mutex_);
    return tables_.size();
}

}  // namespace pz::exec
