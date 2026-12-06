// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/exec/pe_parser.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"

namespace pz::exec {

namespace {

constexpr std::uint16_t kDosMagic = 0x5A4Du;               // "MZ"
constexpr std::uint32_t kPeSignature = 0x00004550u;        // "PE\0\0"
constexpr std::uint16_t kMachineAmd64 = 0x8664u;           // IMAGE_FILE_MACHINE_AMD64
constexpr std::uint16_t kOptionalMagicPe32Plus = 0x020Bu;  // IMAGE_NT_OPTIONAL_HDR64_MAGIC

constexpr std::uint16_t kFileRelocsStripped = 0x0001u;
constexpr std::uint32_t kScnMemExecute = 0x20000000u;
constexpr std::uint32_t kScnMemRead = 0x40000000u;
constexpr std::uint32_t kScnMemWrite = 0x80000000u;

constexpr std::uint8_t kRelBasedAbsolute = 0u;
constexpr std::uint8_t kRelBasedDir64 = 10u;

constexpr std::size_t kDirExport = 0;
constexpr std::size_t kDirImport = 1;
constexpr std::size_t kDirException = 3;
constexpr std::size_t kDirBaseReloc = 5;
constexpr std::size_t kDirTls = 9;
constexpr std::size_t kDirLoadConfig = 10;
constexpr std::size_t kDirDelayImport = 13;
constexpr std::size_t kDirClrRuntime = 14;

constexpr std::uint32_t kMaxSections = 256u;
constexpr std::uint32_t kMaxImageSizeBytes = 2u * 1024u * 1024u * 1024u;
constexpr std::uint32_t kMaxExportEntries = 65536u;
constexpr std::uint32_t kMaxImportModules = 4096u;
constexpr std::uint32_t kMaxImportSymbolsPerModule = 65536u;
constexpr std::size_t kMaxSymbolNameLen = 1024u;

// The exception directory (.pdata) and the base relocation directory carry no fixed count limit: a
// legitimate AMD64 image can hold millions of RUNTIME_FUNCTIONs and relocations (measured: an installed
// 386 MB browser DLL has 1,598,833 RUNTIME_FUNCTIONs and a 2.84 MB relocation directory). Their sizes are
// bounded by the image itself instead (see parse_exceptions / parse_relocations): each directory must lie
// inside one section's raw data, inside the file and inside SizeOfImage (<= kMaxImageSizeBytes), so what
// the parser allocates for them is proportional to the bytes it was given.
constexpr std::uint32_t kRuntimeFunctionBytes = 12u;  // IMAGE_RUNTIME_FUNCTION_ENTRY (x64)
constexpr std::uint32_t kRelocBlockHeaderBytes = 8u;  // IMAGE_BASE_RELOCATION: VirtualAddress, SizeOfBlock
constexpr std::uint32_t kRelocEntryBytes = 2u;        // type (4 bits) | page offset (12 bits)

template <typename T>
core::Result<T> read_pod(std::span<const std::byte> buf, std::uint64_t offset) noexcept {
    if (const auto st = core::validate_subrange(buf.size(), offset, sizeof(T)); !st.has_value()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfBounds, "PE buffer read out of bounds"));
    }
    T val{};
    std::memcpy(&val, buf.data() + static_cast<std::size_t>(offset), sizeof(T));
    return val;
}

core::Result<std::uint64_t> rva_to_file_offset(
    const ParsedPeImage& img,
    std::uint64_t file_size,
    std::uint32_t rva,
    std::uint32_t byte_count) noexcept {
    if (const auto img_st = core::validate_subrange(img.size_of_image, rva, byte_count);
        !img_st.has_value()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "PE RVA range exceeds SizeOfImage"));
    }

    // Headers region [0, size_of_headers).
    if (rva < img.size_of_headers) {
        if (const auto hdr_st = core::validate_subrange(img.size_of_headers, rva, byte_count);
            hdr_st.has_value()) {
            if (const auto f_st = core::validate_subrange(file_size, rva, byte_count);
                f_st.has_value()) {
                return static_cast<std::uint64_t>(rva);
            }
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "PE header RVA range out of file bounds"));
    }

    for (const auto& sec : img.sections) {
        const std::uint64_t sec_va = sec.virtual_address.value;
        const std::uint64_t sec_raw_end = sec_va + static_cast<std::uint64_t>(sec.raw_data_size);
        if (static_cast<std::uint64_t>(rva) >= sec_va &&
            static_cast<std::uint64_t>(rva) < sec_raw_end) {
            const std::uint64_t delta = static_cast<std::uint64_t>(rva) - sec_va;
            if (const auto sub = core::validate_subrange(sec.raw_data_size, delta, byte_count);
                !sub.has_value()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "PE RVA range extends past section raw data"));
            }
            const auto foff = core::checked_add(static_cast<std::uint64_t>(sec.raw_data_offset), delta);
            if (!foff.has_value()) {
                return std::unexpected(foff.error());
            }
            if (const auto f_st = core::validate_subrange(file_size, foff.value(), byte_count);
                !f_st.has_value()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "PE file offset exceeds file size"));
            }
            return foff.value();
        }
    }

    return std::unexpected(core::Error::make(
        core::ErrorCategory::OutOfBounds, "PE RVA does not map to raw file data"));
}

core::Result<std::string> read_rva_cstr(
    const ParsedPeImage& img,
    std::span<const std::byte> file_bytes,
    std::uint32_t rva) {
    // Locate containing section raw bounds so scanning never crosses section/EOF boundary.
    std::uint64_t file_off = 0;
    std::uint64_t max_avail = 0;

    if (rva < img.size_of_headers) {
        file_off = rva;
        const std::uint64_t hdr_lim =
            std::min<std::uint64_t>(img.size_of_headers, file_bytes.size());
        if (file_off >= hdr_lim) {
            return std::unexpected(
                core::Error::make(core::ErrorCategory::OutOfBounds, "PE string RVA out of bounds"));
        }
        max_avail = hdr_lim - file_off;
    } else {
        bool found = false;
        for (const auto& sec : img.sections) {
            const std::uint64_t sec_va = sec.virtual_address.value;
            if (static_cast<std::uint64_t>(rva) >= sec_va &&
                static_cast<std::uint64_t>(rva) < sec_va + sec.raw_data_size) {
                const std::uint64_t delta = static_cast<std::uint64_t>(rva) - sec_va;
                const auto foff =
                    core::checked_add(static_cast<std::uint64_t>(sec.raw_data_offset), delta);
                if (!foff.has_value() || foff.value() >= file_bytes.size()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds, "PE string offset out of bounds"));
                }
                file_off = foff.value();
                max_avail = std::min<std::uint64_t>(
                    sec.raw_data_size - delta, file_bytes.size() - file_off);
                found = true;
                break;
            }
        }
        if (!found) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "PE string RVA has no backing section"));
        }
    }

    const std::size_t scan_limit =
        static_cast<std::size_t>(std::min<std::uint64_t>(max_avail, kMaxSymbolNameLen));
    const std::byte* start = file_bytes.data() + static_cast<std::size_t>(file_off);
    std::size_t len = 0;
    while (len < scan_limit && start[len] != std::byte{0}) {
        ++len;
    }
    if (len == scan_limit) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "PE string is unterminated or exceeds length cap"));
    }

    std::string out(len, '\0');
    if (len > 0) {
        std::memcpy(out.data(), start, len);
    }
    return out;
}

core::Status parse_exports(
    ParsedPeImage& img,
    std::span<const std::byte> file_bytes) {
    const auto& dir = img.data_directories[kDirExport];
    if (dir.empty()) {
        return core::Status{};
    }
    if (dir.size < 40u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PE export directory truncated"));
    }

    const auto off_res = rva_to_file_offset(img, file_bytes.size(), dir.virtual_address.value, 40u);
    if (!off_res.has_value()) {
        return std::unexpected(off_res.error());
    }
    const std::uint64_t off = off_res.value();

    const auto base_ord = read_pod<std::uint32_t>(file_bytes, off + 16u);
    const auto num_funcs = read_pod<std::uint32_t>(file_bytes, off + 20u);
    const auto num_names = read_pod<std::uint32_t>(file_bytes, off + 24u);
    const auto addr_funcs = read_pod<std::uint32_t>(file_bytes, off + 28u);
    const auto addr_names = read_pod<std::uint32_t>(file_bytes, off + 32u);
    const auto addr_ords = read_pod<std::uint32_t>(file_bytes, off + 36u);
    if (!base_ord || !num_funcs || !num_names || !addr_funcs || !addr_names || !addr_ords) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfBounds, "failed to read export directory"));
    }

    if (num_funcs.value() > kMaxExportEntries || num_names.value() > kMaxExportEntries) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PE export table exceeds safety cap"));
    }
    if (num_funcs.value() == 0u) {
        if (num_names.value() > 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "PE export names present with zero functions"));
        }
        return core::Status{};
    }

    const auto funcs_bytes = core::checked_mul<std::uint64_t>(num_funcs.value(), 4ULL);
    if (!funcs_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::ArithmeticOverflow, "PE export function table size overflow"));
    }
    const auto funcs_off = rva_to_file_offset(
        img, file_bytes.size(), addr_funcs.value(), static_cast<std::uint32_t>(funcs_bytes.value()));
    if (!funcs_off) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "PE export function table out of bounds"));
    }

    const std::uint64_t exp_start = dir.virtual_address.value;
    const std::uint64_t exp_end = exp_start + dir.size;
    std::vector<bool> covered_func(num_funcs.value(), false);
    img.exports.reserve(num_funcs.value());

    if (num_names.value() > 0u) {
        const auto names_bytes = core::checked_mul<std::uint64_t>(num_names.value(), 4ULL);
        const auto ords_bytes = core::checked_mul<std::uint64_t>(num_names.value(), 2ULL);
        if (!names_bytes || !ords_bytes) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::ArithmeticOverflow, "PE export name/ordinal table size overflow"));
        }
        const auto names_off = rva_to_file_offset(
            img, file_bytes.size(), addr_names.value(), static_cast<std::uint32_t>(names_bytes.value()));
        const auto ords_off = rva_to_file_offset(
            img, file_bytes.size(), addr_ords.value(), static_cast<std::uint32_t>(ords_bytes.value()));
        if (!names_off || !ords_off) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "PE export subtables out of bounds"));
        }

        for (std::uint32_t i = 0; i < num_names.value(); ++i) {
            const auto name_rva = read_pod<std::uint32_t>(file_bytes, names_off.value() + (i * 4ULL));
            const auto ord_idx = read_pod<std::uint16_t>(file_bytes, ords_off.value() + (i * 2ULL));
            if (!name_rva || !ord_idx || ord_idx.value() >= num_funcs.value()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "PE export ordinal index out of bounds"));
            }

            const auto fn_rva =
                read_pod<std::uint32_t>(file_bytes, funcs_off.value() + (ord_idx.value() * 4ULL));
            if (!fn_rva) {
                return std::unexpected(fn_rva.error());
            }

            auto name_str = read_rva_cstr(img, file_bytes, name_rva.value());
            if (!name_str.has_value()) {
                return std::unexpected(name_str.error());
            }

            const bool forwarded =
                (fn_rva.value() >= exp_start && static_cast<std::uint64_t>(fn_rva.value()) < exp_end);
            std::string fwd_target{};
            if (forwarded) {
                img.features.has_forwarded_exports = true;
                auto fwd_str = read_rva_cstr(img, file_bytes, fn_rva.value());
                if (!fwd_str.has_value()) {
                    return std::unexpected(fwd_str.error());
                }
                fwd_target = std::move(fwd_str.value());
            } else if (fn_rva.value() >= img.size_of_image) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "PE export target RVA exceeds SizeOfImage"));
            }

            covered_func[ord_idx.value()] = true;
            img.exports.push_back(PeExportSymbol{
                .name = std::move(name_str.value()),
                .ordinal = static_cast<std::uint16_t>(base_ord.value() + ord_idx.value()),
                .target_rva = Rva{fn_rva.value()},
                .is_forwarded = forwarded,
                .forwarder_target = std::move(fwd_target),
            });
        }
    }

    // Also include ordinal-only (NONAME) exports from AddressOfFunctions so guest DLLs
    // exporting symbols solely by ordinal can be linked via HostImportRegistry::register_ordinal.
    for (std::uint32_t f = 0; f < num_funcs.value(); ++f) {
        if (covered_func[f]) {
            continue;
        }
        const auto fn_rva = read_pod<std::uint32_t>(file_bytes, funcs_off.value() + (f * 4ULL));
        if (!fn_rva) {
            return std::unexpected(fn_rva.error());
        }
        if (fn_rva.value() == 0u) {
            continue;
        }
        const bool forwarded =
            (fn_rva.value() >= exp_start && static_cast<std::uint64_t>(fn_rva.value()) < exp_end);
        std::string fwd_target{};
        if (forwarded) {
            img.features.has_forwarded_exports = true;
            auto fwd_str = read_rva_cstr(img, file_bytes, fn_rva.value());
            if (!fwd_str.has_value()) {
                return std::unexpected(fwd_str.error());
            }
            fwd_target = std::move(fwd_str.value());
        } else if (fn_rva.value() >= img.size_of_image) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "PE ordinal export target RVA exceeds SizeOfImage"));
        }
        img.exports.push_back(PeExportSymbol{
            .name = {},
            .ordinal = static_cast<std::uint16_t>(base_ord.value() + f),
            .target_rva = Rva{fn_rva.value()},
            .is_forwarded = forwarded,
            .forwarder_target = std::move(fwd_target),
        });
    }

    img.features.has_exports = !img.exports.empty();
    return core::Status{};
}

core::Status parse_imports(
    ParsedPeImage& img,
    std::span<const std::byte> file_bytes) {
    const auto& dir = img.data_directories[kDirImport];
    if (dir.empty()) {
        return core::Status{};
    }
    if (dir.size < 20u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PE import directory truncated"));
    }

    const auto desc_base_off =
        rva_to_file_offset(img, file_bytes.size(), dir.virtual_address.value, dir.size);
    if (!desc_base_off.has_value()) {
        return std::unexpected(desc_base_off.error());
    }

    const std::uint32_t max_descs = std::min<std::uint32_t>(dir.size / 20u, kMaxImportModules);
    for (std::uint32_t d = 0; d < max_descs; ++d) {
        const std::uint64_t doff = desc_base_off.value() + (static_cast<std::uint64_t>(d) * 20ULL);
        const auto orig_ft = read_pod<std::uint32_t>(file_bytes, doff + 0u);
        const auto ts = read_pod<std::uint32_t>(file_bytes, doff + 4u);
        const auto fwd = read_pod<std::uint32_t>(file_bytes, doff + 8u);
        const auto name_rva = read_pod<std::uint32_t>(file_bytes, doff + 12u);
        const auto first_thunk = read_pod<std::uint32_t>(file_bytes, doff + 16u);
        if (!orig_ft || !ts || !fwd || !name_rva || !first_thunk) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "failed to read import descriptor"));
        }

        if (orig_ft.value() == 0u && ts.value() == 0u && fwd.value() == 0u &&
            name_rva.value() == 0u && first_thunk.value() == 0u) {
            break;
        }
        if (name_rva.value() == 0u || first_thunk.value() == 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "malformed PE import descriptor"));
        }

        auto mod_name = read_rva_cstr(img, file_bytes, name_rva.value());
        if (!mod_name.has_value() || mod_name.value().empty()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "invalid PE import module name"));
        }

        const std::uint32_t lookup_rva =
            (orig_ft.value() != 0u) ? orig_ft.value() : first_thunk.value();

        PeImportModule mod{};
        mod.module_name = std::move(mod_name.value());

        for (std::uint32_t t = 0; t < kMaxImportSymbolsPerModule; ++t) {
            const auto delta = core::checked_mul<std::uint64_t>(t, 8ULL);
            const auto thunk_rva_res = core::checked_add<std::uint64_t>(lookup_rva, delta.value());
            const auto iat_rva_res = core::checked_add<std::uint64_t>(first_thunk.value(), delta.value());
            if (!delta || !thunk_rva_res || !iat_rva_res ||
                thunk_rva_res.value() > 0xFFFFFFFFULL || iat_rva_res.value() > 0xFFFFFFFFULL) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::ArithmeticOverflow, "PE import thunk RVA overflow"));
            }

            const auto thunk_foff = rva_to_file_offset(
                img, file_bytes.size(), static_cast<std::uint32_t>(thunk_rva_res.value()), 8u);
            if (!thunk_foff.has_value()) {
                return std::unexpected(thunk_foff.error());
            }

            const auto thunk_val = read_pod<std::uint64_t>(file_bytes, thunk_foff.value());
            if (!thunk_val) {
                return std::unexpected(thunk_val.error());
            }
            if (thunk_val.value() == 0ULL) {
                break;
            }

            // Ensure IAT slot itself lies inside the mapped image.
            if (const auto iat_st = core::validate_subrange(img.size_of_image, iat_rva_res.value(), 8ULL);
                !iat_st.has_value()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "PE IAT slot RVA exceeds SizeOfImage"));
            }

            PeImportSymbol sym{};
            sym.iat_rva = Rva{static_cast<std::uint32_t>(iat_rva_res.value())};

            if ((thunk_val.value() & 0x8000'0000'0000'0000ULL) != 0ULL) {
                sym.by_ordinal = true;
                sym.ordinal = static_cast<std::uint16_t>(thunk_val.value() & 0xFFFFULL);
                img.features.has_ordinal_imports = true;
            } else {
                const std::uint64_t hint_name_rva = thunk_val.value() & 0x7FFF'FFFFULL;
                if (hint_name_rva != thunk_val.value()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds, "PE import hint/name RVA exceeds 31 bits"));
                }
                const auto name_rva_plus_2 = core::checked_add<std::uint64_t>(hint_name_rva, 2ULL);
                if (!name_rva_plus_2 || name_rva_plus_2.value() > 0xFFFFFFFFULL) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::ArithmeticOverflow, "PE import name RVA overflow"));
                }
                // Verify 2-byte hint is readable before reading name string.
                const auto hint_off = rva_to_file_offset(
                    img, file_bytes.size(), static_cast<std::uint32_t>(hint_name_rva), 2u);
                if (!hint_off.has_value()) {
                    return std::unexpected(hint_off.error());
                }
                auto sym_name = read_rva_cstr(
                    img, file_bytes, static_cast<std::uint32_t>(name_rva_plus_2.value()));
                if (!sym_name.has_value() || sym_name.value().empty()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument, "invalid PE imported symbol name"));
                }
                sym.by_ordinal = false;
                sym.name = std::move(sym_name.value());
            }

            mod.symbols.push_back(std::move(sym));
        }

        img.imports.push_back(std::move(mod));
    }

    img.features.has_imports = !img.imports.empty();
    return core::Status{};
}

core::Status parse_exceptions(
    ParsedPeImage& img,
    std::span<const std::byte> file_bytes) {
    const auto& dir = img.data_directories[kDirException];
    if (dir.empty()) {
        return core::Status{};
    }
    if ((dir.size % kRuntimeFunctionBytes) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "PE .pdata exception directory size must be a multiple of 12"));
    }

    // One range check for the whole table: [RVA, RVA + size) must lie inside one section's raw data,
    // inside the file and inside SizeOfImage (the RVA + size sum is taken in 64 bits, so it cannot wrap).
    // That bounds the entry count by the image itself: count = size / 12 <= min(file size, SizeOfImage) / 12,
    // and the entries vector (12 bytes per PeRuntimeFunction) is never larger than the directory bytes it is
    // read from. A legitimate image never meets the bound as a limit: its table is by definition a directory
    // inside its own sections, and its entries (begin < end <= SizeOfImage, sorted and non-overlapping, as
    // validate_unwind_metadata requires before registration) number at most SizeOfImage anyway.
    const auto foff = rva_to_file_offset(img, file_bytes.size(), dir.virtual_address.value, dir.size);
    if (!foff.has_value()) {
        return std::unexpected(foff.error());
    }

    const std::uint32_t count = dir.size / kRuntimeFunctionBytes;
    const std::uint32_t image_size = img.size_of_image;
    const std::byte* entry = file_bytes.data() + static_cast<std::size_t>(foff.value());
    img.runtime_functions.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i, entry += kRuntimeFunctionBytes) {
        std::uint32_t field[3];  // BeginAddress, EndAddress, UnwindInfoAddress (little endian, as on AMD64)
        std::memcpy(field, entry, sizeof(field));
        const std::uint32_t begin = field[0];
        const std::uint32_t end = field[1];
        const std::uint32_t unwind = field[2];

        if (begin == 0u && end == 0u && unwind == 0u) {
            continue;
        }
        if (begin >= end || end > image_size || unwind >= image_size) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "invalid RUNTIME_FUNCTION RVA bounds"));
        }

        img.runtime_functions.push_back(PeRuntimeFunction{
            .begin_rva = Rva{begin},
            .end_rva = Rva{end},
            .unwind_info_rva = Rva{unwind},
        });
    }

    img.features.has_exceptions = !img.runtime_functions.empty();
    return core::Status{};
}

core::Status parse_relocations(
    ParsedPeImage& img,
    std::span<const std::byte> file_bytes) {
    const auto& dir = img.data_directories[kDirBaseReloc];
    if (dir.empty()) {
        return core::Status{};
    }

    // One range check for the whole directory: it must lie inside one section's raw data, inside the file
    // and inside SizeOfImage. Every relocation the parser records comes from one 2-byte entry that follows
    // an 8-byte block header inside the directory, so the count is at most (size - 8) / 2: the vector is
    // reserved to that bound once (8 bytes per PeRelocationEntry, at most 4x the directory bytes it is read
    // from) instead of growing entry by entry. A legitimate image cannot exceed it, by construction.
    const auto base_foff =
        rva_to_file_offset(img, file_bytes.size(), dir.virtual_address.value, dir.size);
    if (!base_foff.has_value()) {
        return std::unexpected(base_foff.error());
    }
    const std::byte* const dir_bytes = file_bytes.data() + static_cast<std::size_t>(base_foff.value());
    if (dir.size >= kRelocBlockHeaderBytes) {
        img.relocations.reserve((dir.size - kRelocBlockHeaderBytes) / kRelocEntryBytes);
    }

    std::uint32_t cursor = 0;
    while (cursor < dir.size) {
        if (dir.size - cursor < kRelocBlockHeaderBytes) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "truncated PE base relocation block header"));
        }

        std::uint32_t header[2];  // VirtualAddress (page RVA), SizeOfBlock
        std::memcpy(header, dir_bytes + cursor, sizeof(header));
        const std::uint32_t page_rva = header[0];
        const std::uint32_t block_size = header[1];

        if (block_size == 0u) {
            break;
        }
        // block_size <= dir.size - cursor keeps the whole block inside the directory and cursor from wrapping.
        if (block_size < kRelocBlockHeaderBytes || (block_size & 1u) != 0u || block_size > dir.size - cursor) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "invalid PE base relocation block size"));
        }

        const std::uint32_t entry_count = (block_size - kRelocBlockHeaderBytes) / kRelocEntryBytes;
        const std::byte* const entries = dir_bytes + cursor + kRelocBlockHeaderBytes;
        for (std::uint32_t i = 0; i < entry_count; ++i) {
            std::uint16_t raw_entry = 0;
            std::memcpy(&raw_entry, entries + static_cast<std::size_t>(i) * kRelocEntryBytes, sizeof(raw_entry));

            const auto type = static_cast<std::uint8_t>(raw_entry >> 12u);
            const std::uint32_t rel_off = static_cast<std::uint32_t>(raw_entry & 0x0FFFu);

            if (type == kRelBasedAbsolute) {
                continue;
            }
            if (type != kRelBasedDir64) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::UnsupportedFeature,
                    "unsupported PE relocation type (only ABSOLUTE and DIR64 supported)"));
            }

            // Taken in 64 bits: page_rva + 0xFFF cannot wrap, and the 8 target bytes must lie in SizeOfImage.
            const std::uint64_t target = static_cast<std::uint64_t>(page_rva) + rel_off;
            if (target > 0xFFFFFFFFULL ||
                !core::validate_subrange(img.size_of_image, target, 8ULL).has_value()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "PE DIR64 relocation target out of image bounds"));
            }

            img.relocations.push_back(PeRelocationEntry{
                .target_rva = Rva{static_cast<std::uint32_t>(target)},
                .type = type,
            });
        }

        cursor += block_size;
    }

    img.features.has_relocations = !img.relocations.empty();
    return core::Status{};
}

core::Status parse_tls(
    ParsedPeImage& img,
    std::span<const std::byte> file_bytes) {
    const auto& dir = img.data_directories[kDirTls];
    if (dir.empty()) {
        return core::Status{};
    }
    if (dir.size < 40u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PE64 TLS directory truncated"));
    }

    const auto foff = rva_to_file_offset(img, file_bytes.size(), dir.virtual_address.value, 40u);
    if (!foff.has_value()) {
        return std::unexpected(foff.error());
    }

    const auto start_raw = read_pod<std::uint64_t>(file_bytes, foff.value() + 0u);
    const auto end_raw = read_pod<std::uint64_t>(file_bytes, foff.value() + 8u);
    const auto addr_idx = read_pod<std::uint64_t>(file_bytes, foff.value() + 16u);
    const auto addr_cb = read_pod<std::uint64_t>(file_bytes, foff.value() + 24u);
    const auto zero_fill = read_pod<std::uint32_t>(file_bytes, foff.value() + 32u);
    const auto chars = read_pod<std::uint32_t>(file_bytes, foff.value() + 36u);
    if (!start_raw || !end_raw || !addr_idx || !addr_cb || !zero_fill || !chars) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfBounds, "failed to read PE64 TLS directory"));
    }

    img.tls.present = true;
    img.tls.start_address_of_raw_data = start_raw.value();
    img.tls.end_address_of_raw_data = end_raw.value();
    img.tls.address_of_index = addr_idx.value();
    img.tls.address_of_callbacks = addr_cb.value();
    img.tls.size_of_zero_fill = zero_fill.value();
    img.tls.characteristics = chars.value();
    img.features.has_static_tls = true;

    // Decode IMAGE_SCN_ALIGN_* bits [23:20] (default 16 when 0).
    const std::uint32_t align_code = (chars.value() >> 20u) & 0x0Fu;
    std::uint32_t decoded_align = 16u;
    if (align_code != 0u) {
        if (align_code > 14u) {
            img.tls.well_formed_for_static_tls = false;
            img.tls.tls_rejection_reason = "PE static TLS alignment bits out of valid range";
            return core::Status{};
        }
        decoded_align = 1u << (align_code - 1u);
    }
    img.tls.alignment_bytes = decoded_align;

    // Inspect callbacks first so has_tls_callbacks is always populated accurately.
    std::uint32_t valid_callback_count = 0;
    bool callbacks_valid = true;
    std::string_view callbacks_err{};
    if (addr_cb.value() != 0ULL) {
        if (addr_cb.value() < img.preferred_image_base) {
            callbacks_valid = false;
            callbacks_err = "PE TLS AddressOfCallBacks precedes PreferredImageBase";
        } else {
            const std::uint64_t cb_rva = addr_cb.value() - img.preferred_image_base;
            if (cb_rva > 0xFFFFFFFFULL || cb_rva >= img.size_of_image) {
                callbacks_valid = false;
                callbacks_err = "PE TLS AddressOfCallBacks out of image bounds";
            } else {
                bool found_null = false;
                for (std::uint32_t ci = 0; ci <= 64u; ++ci) {
                    const std::uint64_t entry_rva = cb_rva + static_cast<std::uint64_t>(ci) * 8ULL;
                    if (entry_rva > 0xFFFFFFFFULL) {
                        callbacks_valid = false;
                        callbacks_err = "PE TLS callback table overflows RVA space";
                        break;
                    }
                    const auto cb_foff = rva_to_file_offset(
                        img, file_bytes.size(), static_cast<std::uint32_t>(entry_rva), 8u);
                    if (!cb_foff.has_value()) {
                        callbacks_valid = false;
                        callbacks_err = "PE TLS callback table out of file bounds";
                        break;
                    }
                    const auto cb_va = read_pod<std::uint64_t>(file_bytes, cb_foff.value());
                    if (!cb_va.has_value()) {
                        callbacks_valid = false;
                        callbacks_err = "failed to read PE TLS callback VA";
                        break;
                    }
                    if (cb_va.value() == 0ULL) {
                        found_null = true;
                        break;
                    }
                    if (ci == 64u) {
                        callbacks_valid = false;
                        callbacks_err = "PE TLS callback table exceeds 64-entry safety cap";
                        break;
                    }
                    img.tls.has_callbacks = true;
                    img.features.has_tls_callbacks = true;

                    if (cb_va.value() < img.preferred_image_base) {
                        callbacks_valid = false;
                        callbacks_err = "PE TLS callback VA precedes PreferredImageBase";
                        break;
                    }
                    const std::uint64_t target_rva = cb_va.value() - img.preferred_image_base;
                    const PeSectionDesc* target_sec = nullptr;
                    for (const auto& s : img.sections) {
                        const std::uint64_t eff_sz =
                            std::max<std::uint64_t>(s.virtual_size, s.raw_data_size);
                        if (target_rva >= s.virtual_address.value &&
                            target_rva < static_cast<std::uint64_t>(s.virtual_address.value) + eff_sz) {
                            target_sec = &s;
                            break;
                        }
                    }
                    if (target_sec == nullptr || !target_sec->executable || target_sec->writable) {
                        callbacks_valid = false;
                        callbacks_err = "PE TLS callback VA does not target an ExecuteRead section";
                        break;
                    }
                    ++valid_callback_count;
                }
                if (callbacks_valid && !found_null) {
                    callbacks_valid = false;
                    callbacks_err = "PE TLS callback table not null-terminated";
                }
            }
        }
    }
    (void)valid_callback_count;

    // Validate ADR-032 well-formed static-TLS layout criteria strictly.
    auto reject_tls = [&](std::string_view reason) noexcept -> core::Status {
        img.tls.well_formed_for_static_tls = false;
        img.tls.tls_rejection_reason = reason;
        return core::Status{};
    };

    if (decoded_align > 64u || !core::is_power_of_two(decoded_align)) {
        return reject_tls("PE static TLS alignment exceeds 64-byte donor slot cap");
    }

    // Rule 3: AddressOfIndex MUST map inside a writable, non-executable section (4-byte in bounds).
    if (addr_idx.value() < img.preferred_image_base) {
        return reject_tls("PE TLS AddressOfIndex precedes PreferredImageBase");
    }
    const std::uint64_t idx_rva = addr_idx.value() - img.preferred_image_base;
    const PeSectionDesc* idx_sec = nullptr;
    for (const auto& s : img.sections) {
        const std::uint64_t eff_sz = std::max<std::uint64_t>(s.virtual_size, s.raw_data_size);
        if (idx_rva >= s.virtual_address.value &&
            core::validate_subrange(eff_sz, idx_rva - s.virtual_address.value, 4ULL).has_value()) {
            idx_sec = &s;
            break;
        }
    }
    if (idx_sec == nullptr || !idx_sec->writable || idx_sec->executable) {
        return reject_tls("PE TLS AddressOfIndex must reside in a writable non-executable section");
    }

    // Rule 4: Callbacks must all be valid if present.
    if (!callbacks_valid) {
        return reject_tls(callbacks_err);
    }

    // Rule 1: Validate [StartAddressOfRawData, EndAddressOfRawData) + SizeOfZeroFill.
    if (start_raw.value() == 0ULL && end_raw.value() == 0ULL && zero_fill.value() == 0u) {
        // Callback-only TLS directory (0 bytes template, valid AddressOfIndex & callbacks).
        img.tls.raw_template_bytes = 0;
        img.tls.total_tls_bytes = 0;
        img.tls.well_formed_for_static_tls = true;
        return core::Status{};
    }

    if (end_raw.value() < start_raw.value()) {
        return reject_tls("PE TLS EndAddressOfRawData precedes StartAddressOfRawData");
    }
    if (start_raw.value() < img.preferred_image_base) {
        return reject_tls("PE TLS raw template lies outside the image (below PreferredImageBase)");
    }
    const std::uint64_t start_rva = start_raw.value() - img.preferred_image_base;
    const std::uint64_t raw_bytes = end_raw.value() - start_raw.value();
    const auto end_rva_res = core::checked_add<std::uint64_t>(start_rva, raw_bytes);
    if (!end_rva_res.has_value() || end_rva_res.value() > img.size_of_image) {
        return reject_tls("PE TLS raw template lies outside the image (beyond SizeOfImage)");
    }
    const std::uint64_t end_rva = end_rva_res.value();
    const auto total_res = core::checked_add<std::uint64_t>(raw_bytes, zero_fill.value());
    if (!total_res.has_value()) {
        return reject_tls("PE static TLS total size overflow");
    }
    const std::uint64_t total_bytes = total_res.value();
    img.tls.raw_template_bytes = raw_bytes;
    img.tls.total_tls_bytes = total_bytes;

    if (total_bytes > 65536ULL) {
        return reject_tls("PE static TLS template exceeds 64 KiB donor slot capacity");
    }

    // ADR-060 item 1: [StartAddressOfRawData, EndAddressOfRawData) must lie wholly inside ONE
    // non-executable section, at any offset and under any section name (the reference toolchain
    // merges .tls/.tls$/.tls$ZZZ into .rdata). The section containing StartAddressOfRawData is the
    // only candidate (sections never overlap), so the template either fits inside it or spans a
    // section boundary / unmapped gap and is rejected.
    const PeSectionDesc* tls_sec = nullptr;
    std::uint64_t tls_sec_end = 0;
    for (const auto& s : img.sections) {
        const std::uint64_t sec_start = s.virtual_address.value;
        const auto sec_end_res = core::checked_add<std::uint64_t>(
            sec_start, std::max<std::uint64_t>(s.virtual_size, s.raw_data_size));
        if (!sec_end_res.has_value()) {
            continue;
        }
        if (start_rva >= sec_start && start_rva < sec_end_res.value()) {
            tls_sec = &s;
            tls_sec_end = sec_end_res.value();
            break;
        }
    }
    if (tls_sec == nullptr) {
        return reject_tls("PE TLS raw template does not start inside any section of the image");
    }
    if (tls_sec->executable) {
        return reject_tls("PE TLS raw template lies inside an executable section");
    }
    if (end_rva > tls_sec_end) {
        return reject_tls("PE TLS raw template spans more than one section");
    }

    img.tls.well_formed_for_static_tls = true;
    return core::Status{};
}

core::Status parse_load_config(
    ParsedPeImage& img,
    std::span<const std::byte> file_bytes) {
    const auto& dir = img.data_directories[kDirLoadConfig];
    if (dir.empty()) {
        return core::Status{};
    }
    if (dir.size < 4u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PE Load Config directory truncated"));
    }

    const auto foff = rva_to_file_offset(img, file_bytes.size(), dir.virtual_address.value, 4u);
    if (!foff.has_value()) {
        return std::unexpected(foff.error());
    }
    const auto lc_size = read_pod<std::uint32_t>(file_bytes, foff.value());
    if (!lc_size) {
        return std::unexpected(lc_size.error());
    }

    const std::uint32_t readable_size = std::min(lc_size.value(), dir.size);
    const auto full_foff =
        rva_to_file_offset(img, file_bytes.size(), dir.virtual_address.value, readable_size);
    if (!full_foff.has_value()) {
        return std::unexpected(full_foff.error());
    }

    img.load_config.present = true;
    img.load_config.size = lc_size.value();
    if (readable_size >= 96u) {
        if (const auto cookie = read_pod<std::uint64_t>(file_bytes, full_foff.value() + 88u);
            cookie.has_value()) {
            img.load_config.security_cookie_va = cookie.value();
        }
    }
    if (readable_size >= 120u) {
        if (const auto cf = read_pod<std::uint64_t>(file_bytes, full_foff.value() + 112u);
            cf.has_value()) {
            img.load_config.guard_cf_check_function_pointer = cf.value();
        }
    }
    if (readable_size >= 148u) {
        if (const auto gf = read_pod<std::uint32_t>(file_bytes, full_foff.value() + 144u);
            gf.has_value()) {
            img.load_config.guard_flags = gf.value();
        }
    }

    return core::Status{};
}

core::Status parse_delay_imports(
    ParsedPeImage& img,
    std::span<const std::byte> file_bytes) {
    const auto& dir = img.data_directories[kDirDelayImport];
    if (dir.empty()) {
        return core::Status{};
    }
    img.features.has_delay_imports = true;
    if (dir.size < 32u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PE delay-import directory truncated"));
    }

    const auto desc_base_off =
        rva_to_file_offset(img, file_bytes.size(), dir.virtual_address.value, dir.size);
    if (!desc_base_off.has_value()) {
        return std::unexpected(desc_base_off.error());
    }

    const std::uint32_t max_descs = std::min<std::uint32_t>(dir.size / 32u, kMaxImportModules);
    std::size_t total_symbols = 0;

    for (std::uint32_t d = 0; d < max_descs; ++d) {
        const std::uint64_t off = desc_base_off.value() + (static_cast<std::uint64_t>(d) * 32ULL);
        const auto attrs = read_pod<std::uint32_t>(file_bytes, off + 0u);
        const auto name_rva = read_pod<std::uint32_t>(file_bytes, off + 4u);
        const auto iat_rva = read_pod<std::uint32_t>(file_bytes, off + 12u);
        const auto int_rva = read_pod<std::uint32_t>(file_bytes, off + 16u);
        if (!attrs || !name_rva || !iat_rva || !int_rva) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "failed to read PE delay-import descriptor"));
        }
        if (name_rva.value() == 0u && iat_rva.value() == 0u && int_rva.value() == 0u) {
            break;
        }
        // Only RVA-based delay descriptors (dlattrRva == 1) are valid in PE32+ x64.
        if ((attrs.value() & 1u) == 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "legacy VA-based PE delay-import descriptors (dlattrRva == 0) are unsupported"));
        }
        if (name_rva.value() == 0u || iat_rva.value() == 0u || int_rva.value() == 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "PE delay-import descriptor missing DLL name, rvaIAT, or rvaINT"));
        }

        auto mod_name = read_rva_cstr(img, file_bytes, name_rva.value());
        if (!mod_name.has_value()) {
            return std::unexpected(mod_name.error());
        }

        PeDelayImportModule mod{};
        mod.attributes = attrs.value();
        mod.module_name = std::move(mod_name.value());
        mod.iat_rva = Rva{iat_rva.value()};
        mod.int_rva = Rva{int_rva.value()};

        constexpr std::uint32_t kMaxDelayImportSymbols = 4096u;
        for (std::uint32_t t = 0; t < kMaxDelayImportSymbols; ++t) {
            const auto thunk_rva_res =
                core::checked_add<std::uint64_t>(int_rva.value(), static_cast<std::uint64_t>(t) * 8ULL);
            const auto iat_slot_res =
                core::checked_add<std::uint64_t>(iat_rva.value(), static_cast<std::uint64_t>(t) * 8ULL);
            if (!thunk_rva_res || !iat_slot_res ||
                thunk_rva_res.value() > 0xFFFFFFFFULL || iat_slot_res.value() > 0xFFFFFFFFULL) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "PE delay-import thunk RVA overflow"));
            }

            const auto thunk_foff = rva_to_file_offset(
                img, file_bytes.size(), static_cast<std::uint32_t>(thunk_rva_res.value()), 8u);
            if (!thunk_foff.has_value()) {
                return std::unexpected(thunk_foff.error());
            }
            const auto thunk = read_pod<std::uint64_t>(file_bytes, thunk_foff.value());
            if (!thunk) {
                return std::unexpected(thunk.error());
            }
            if (thunk.value() == 0ULL) {
                break;
            }

            if (++total_symbols > kMaxDelayImportSymbols) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "PE delay-import symbol count exceeds cap"));
            }

            PeImportSymbol sym{};
            sym.iat_rva = Rva{static_cast<std::uint32_t>(iat_slot_res.value())};
            constexpr std::uint64_t kOrdinalFlag64 = 0x8000'0000'0000'0000ULL;
            if ((thunk.value() & kOrdinalFlag64) != 0ULL) {
                sym.by_ordinal = true;
                sym.ordinal = static_cast<std::uint16_t>(thunk.value() & 0xFFFFULL);
                img.features.has_ordinal_imports = true;
            } else {
                const std::uint64_t ibn_rva = thunk.value() & 0x7FFF'FFFFULL;
                if (ibn_rva + 2ULL >= img.size_of_image) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds,
                        "PE delay-import IMAGE_IMPORT_BY_NAME RVA out of bounds"));
                }
                auto sym_name = read_rva_cstr(img, file_bytes, static_cast<std::uint32_t>(ibn_rva + 2ULL));
                if (!sym_name.has_value()) {
                    return std::unexpected(sym_name.error());
                }
                sym.name = std::move(sym_name.value());
            }
            mod.symbols.push_back(std::move(sym));
        }

        img.delay_imports.push_back(std::move(mod));
    }

    return core::Status{};
}

}  // namespace

core::Result<ParsedPeImage> parse_pe_image(std::span<const std::byte> file_bytes) noexcept {
    try {
        if (file_bytes.size() < 64u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "PE file smaller than DOS header"));
        }

        const auto dos_magic = read_pod<std::uint16_t>(file_bytes, 0u);
        const auto e_lfanew = read_pod<std::uint32_t>(file_bytes, 0x3Cu);
        if (!dos_magic || !e_lfanew || dos_magic.value() != kDosMagic) {
            return std::unexpected(
                core::Error::make(core::ErrorCategory::InvalidArgument, "invalid DOS MZ signature"));
        }
        if (e_lfanew.value() < 64u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "e_lfanew points inside DOS header"));
        }

        const auto pe_sig = read_pod<std::uint32_t>(file_bytes, e_lfanew.value());
        if (!pe_sig || pe_sig.value() != kPeSignature) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "invalid PE signature"));
        }

        const std::uint64_t coff_off = static_cast<std::uint64_t>(e_lfanew.value()) + 4ULL;
        if (const auto st = core::validate_subrange(file_bytes.size(), coff_off, 20ULL);
            !st.has_value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "COFF header out of bounds"));
        }

        const auto machine = read_pod<std::uint16_t>(file_bytes, coff_off + 0u);
        const auto num_sections = read_pod<std::uint16_t>(file_bytes, coff_off + 2u);
        const auto opt_hdr_size = read_pod<std::uint16_t>(file_bytes, coff_off + 16u);
        const auto coff_chars = read_pod<std::uint16_t>(file_bytes, coff_off + 18u);
        if (!machine || !num_sections || !opt_hdr_size || !coff_chars) {
            return std::unexpected(
                core::Error::make(core::ErrorCategory::OutOfBounds, "failed to read COFF header"));
        }

        if (machine.value() != kMachineAmd64) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "only AMD64 (0x8664) PE32+ images are supported"));
        }
        if (num_sections.value() == 0u || num_sections.value() > kMaxSections) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "invalid PE section count"));
        }
        if (opt_hdr_size.value() < 112u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "PE32+ optional header too small"));
        }

        const std::uint64_t opt_off = coff_off + 20ULL;
        if (const auto st =
                core::validate_subrange(file_bytes.size(), opt_off, opt_hdr_size.value());
            !st.has_value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "PE optional header exceeds file bounds"));
        }

        const auto opt_magic = read_pod<std::uint16_t>(file_bytes, opt_off + 0u);
        if (!opt_magic || opt_magic.value() != kOptionalMagicPe32Plus) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "only PE32+ (0x020B) optional header format is supported"));
        }

        ParsedPeImage img{};
        img.is_dll = (coff_chars.value() & 0x2000u) != 0u;
        img.features.relocs_stripped = (coff_chars.value() & kFileRelocsStripped) != 0u;

        const auto ep_rva = read_pod<std::uint32_t>(file_bytes, opt_off + 16u);
        const auto image_base = read_pod<std::uint64_t>(file_bytes, opt_off + 24u);
        const auto sec_align = read_pod<std::uint32_t>(file_bytes, opt_off + 32u);
        const auto file_align = read_pod<std::uint32_t>(file_bytes, opt_off + 36u);
        const auto size_of_image = read_pod<std::uint32_t>(file_bytes, opt_off + 56u);
        const auto size_of_headers = read_pod<std::uint32_t>(file_bytes, opt_off + 60u);
        const auto subsystem = read_pod<std::uint16_t>(file_bytes, opt_off + 68u);
        const auto dll_chars = read_pod<std::uint16_t>(file_bytes, opt_off + 70u);
        const auto num_dirs = read_pod<std::uint32_t>(file_bytes, opt_off + 108u);
        if (!ep_rva || !image_base || !sec_align || !file_align || !size_of_image ||
            !size_of_headers || !subsystem || !dll_chars || !num_dirs) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "failed to read PE32+ optional header"));
        }

        if (!core::is_power_of_two(sec_align.value()) || sec_align.value() < 4096u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "PE SectionAlignment must be a power of two >= 4096"));
        }
        if (!core::is_power_of_two(file_align.value()) || file_align.value() < 512u ||
            file_align.value() > sec_align.value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "PE FileAlignment must be a power of two in [512, SectionAlignment]"));
        }
        if (image_base.value() != 0ULL && !core::is_aligned(image_base.value(), 65536ULL)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "PE ImageBase must be 64 KiB aligned"));
        }
        if (size_of_image.value() == 0u || size_of_image.value() > kMaxImageSizeBytes ||
            !core::is_aligned(size_of_image.value(), sec_align.value())) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "PE SizeOfImage invalid or not aligned to SectionAlignment"));
        }
        if (size_of_headers.value() == 0u || size_of_headers.value() >= size_of_image.value() ||
            size_of_headers.value() > file_bytes.size()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "PE SizeOfHeaders invalid or exceeds file size"));
        }
        if (ep_rva.value() != 0u && ep_rva.value() >= size_of_image.value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "PE AddressOfEntryPoint exceeds SizeOfImage"));
        }

        if (num_dirs.value() > 16u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "PE NumberOfRvaAndSizes exceeds 16"));
        }
        const std::uint64_t dirs_bytes = static_cast<std::uint64_t>(num_dirs.value()) * 8ULL;
        if (112ULL + dirs_bytes > opt_hdr_size.value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "PE data directory table overflows SizeOfOptionalHeader"));
        }

        img.preferred_image_base = image_base.value();
        img.size_of_image = size_of_image.value();
        img.size_of_headers = size_of_headers.value();
        img.entry_point_rva = Rva{ep_rva.value()};
        img.section_alignment = sec_align.value();
        img.file_alignment = file_align.value();
        img.subsystem = subsystem.value();
        img.dll_characteristics = dll_chars.value();

        for (std::uint32_t d = 0; d < num_dirs.value(); ++d) {
            const std::uint64_t doff = opt_off + 112ULL + (static_cast<std::uint64_t>(d) * 8ULL);
            const auto va = read_pod<std::uint32_t>(file_bytes, doff);
            const auto sz = read_pod<std::uint32_t>(file_bytes, doff + 4u);
            if (!va || !sz) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "failed to read PE data directory"));
            }
            if (va.value() != 0u && sz.value() != 0u) {
                // Skip certificate directory (index 4) which uses file offset rather than RVA.
                if (d != 4u) {
                    if (const auto st =
                            core::validate_subrange(img.size_of_image, va.value(), sz.value());
                        !st.has_value()) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfBounds,
                            "PE data directory extends beyond SizeOfImage"));
                    }
                }
            }
            img.data_directories[d] = PeDataDirectory{.virtual_address = Rva{va.value()}, .size = sz.value()};
        }

        // Section headers immediately follow the optional header.
        const std::uint64_t sec_table_off = opt_off + static_cast<std::uint64_t>(opt_hdr_size.value());
        const std::uint64_t sec_table_bytes = static_cast<std::uint64_t>(num_sections.value()) * 40ULL;
        if (const auto st = core::validate_subrange(file_bytes.size(), sec_table_off, sec_table_bytes);
            !st.has_value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "PE section header table exceeds file size"));
        }
        if (sec_table_off + sec_table_bytes > img.size_of_headers) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "PE section header table exceeds SizeOfHeaders"));
        }

        img.sections.reserve(num_sections.value());
        std::uint64_t prev_sec_end = img.size_of_headers;

        for (std::uint16_t s = 0; s < num_sections.value(); ++s) {
            const std::uint64_t soff = sec_table_off + (static_cast<std::uint64_t>(s) * 40ULL);

            PeSectionDesc sec{};
            std::memcpy(sec.name, file_bytes.data() + static_cast<std::size_t>(soff), 8u);
            sec.name[8] = '\0';

            const auto vsize = read_pod<std::uint32_t>(file_bytes, soff + 8u);
            const auto vaddr = read_pod<std::uint32_t>(file_bytes, soff + 12u);
            const auto raw_sz = read_pod<std::uint32_t>(file_bytes, soff + 16u);
            const auto raw_off = read_pod<std::uint32_t>(file_bytes, soff + 20u);
            const auto chars = read_pod<std::uint32_t>(file_bytes, soff + 36u);
            if (!vsize || !vaddr || !raw_sz || !raw_off || !chars) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "failed to read PE section header"));
            }

            if (!core::is_aligned(vaddr.value(), img.section_alignment)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::AlignmentViolation,
                    "PE section VirtualAddress not aligned to SectionAlignment"));
            }
            if (static_cast<std::uint64_t>(vaddr.value()) < prev_sec_end) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "PE sections overlap or are not strictly ordered by VirtualAddress"));
            }

            const std::uint64_t effective_vsize =
                std::max<std::uint64_t>(vsize.value(), raw_sz.value());
            if (effective_vsize == 0ULL) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "PE section has zero virtual and raw size"));
            }
            const auto aligned_span = core::align_up(effective_vsize, img.section_alignment);
            if (!aligned_span.has_value()) {
                return std::unexpected(aligned_span.error());
            }
            if (const auto st = core::validate_subrange(
                    img.size_of_image, vaddr.value(), aligned_span.value());
                !st.has_value()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "PE section extends beyond SizeOfImage"));
            }

            if (raw_sz.value() > 0u) {
                if (const auto st =
                        core::validate_subrange(file_bytes.size(), raw_off.value(), raw_sz.value());
                    !st.has_value()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds,
                        "PE section raw data exceeds file bounds"));
                }
            }

            sec.virtual_address = Rva{vaddr.value()};
            sec.virtual_size = vsize.value();
            sec.raw_data_offset = raw_off.value();
            sec.raw_data_size = raw_sz.value();
            sec.characteristics = chars.value();
            sec.readable = (chars.value() & kScnMemRead) != 0u;
            sec.writable = (chars.value() & kScnMemWrite) != 0u;
            sec.executable = (chars.value() & kScnMemExecute) != 0u;

            if (sec.writable && sec.executable) {
                img.features.has_wx_section = true;
            }

            prev_sec_end = static_cast<std::uint64_t>(vaddr.value()) + aligned_span.value();
            img.sections.push_back(sec);
        }

        // Parse data directories.
        if (const auto st = parse_exports(img, file_bytes); !st.has_value()) {
            return std::unexpected(st.error());
        }
        if (const auto st = parse_imports(img, file_bytes); !st.has_value()) {
            return std::unexpected(st.error());
        }
        if (const auto st = parse_exceptions(img, file_bytes); !st.has_value()) {
            return std::unexpected(st.error());
        }
        if (const auto st = parse_relocations(img, file_bytes); !st.has_value()) {
            return std::unexpected(st.error());
        }
        if (const auto st = parse_tls(img, file_bytes); !st.has_value()) {
            return std::unexpected(st.error());
        }
        if (const auto st = parse_load_config(img, file_bytes); !st.has_value()) {
            return std::unexpected(st.error());
        }
        if (const auto st = parse_delay_imports(img, file_bytes); !st.has_value()) {
            return std::unexpected(st.error());
        }

        if (!img.data_directories[kDirClrRuntime].empty()) {
            img.features.has_clr_runtime = true;
        }

        // Evaluate execution feature support matrix cleanly and deterministically.
        // M3 regression guard: keep supported_for_execution == false for delay imports,
        // forwarded exports, and ordinal imports, while marking supported_with_extended_loader == true
        // so opt-in ModuleLoadOptions can load and bind them safely (ADR-039, ADR-045).
        if (img.features.has_wx_section) {
            img.features.supported_for_execution = false;
            img.features.supported_with_extended_loader = false;
            img.features.unsupported_reason = "PE contains writable and executable (W+X) section";
        } else if (img.features.has_clr_runtime) {
            img.features.supported_for_execution = false;
            img.features.supported_with_extended_loader = false;
            img.features.unsupported_reason = "CLR/.NET managed PE images are unsupported";
        } else if (img.features.has_static_tls && !img.tls.well_formed_for_static_tls) {
            img.features.supported_for_execution = false;
            img.features.supported_with_extended_loader = false;
            img.features.unsupported_reason =
                img.tls.tls_rejection_reason.empty()
                    ? "PE static TLS (.tls) layout is malformed or unsupported"
                    : img.tls.tls_rejection_reason;
        } else if (img.features.has_delay_imports) {
            img.features.supported_for_execution = false;
            img.features.supported_with_extended_loader = true;
            img.features.unsupported_reason = "PE delay-load imports require allow_delay_imports=true";
        } else if (img.features.has_forwarded_exports) {
            img.features.supported_for_execution = false;
            img.features.supported_with_extended_loader = true;
            img.features.unsupported_reason = "PE forwarded exports require allow_forwarded_exports=true";
        } else if (img.features.has_ordinal_imports) {
            img.features.supported_for_execution = false;
            img.features.supported_with_extended_loader = true;
            img.features.unsupported_reason = "PE ordinal-based imports require allow_ordinal_imports=true";
        }

        return img;
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "out of memory while parsing PE image"));
    }
}

}  // namespace pz::exec
