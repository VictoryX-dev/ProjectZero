// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/console_shader.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <utility>

#ifdef PZ_HAS_ZLIB
#include <zlib.h>
#endif

namespace pz::graphics {
namespace {

using core::Error;
using core::ErrorCategory;

// ---- Container layout (ReVIctory victory-shader dxbc.rs) -------------------------------
constexpr std::size_t kDxbcHeaderSize = 0x20;
constexpr std::size_t kMaxParts = 256;
// ---- DXIL program header (ReVIctory dxil.rs) ------------------------------------------
constexpr std::size_t kProgramHeaderSize = 24;
constexpr std::uint32_t kStandardBitcodeOffset = 16;
// ---- XDAT index (ReVIctory native.rs, module documentation) ---------------------------
constexpr std::size_t kXdatOffset = 0x18;
constexpr std::size_t kXdatEntriesOffset = kXdatOffset + 12;
constexpr std::size_t kXdatEntrySize = 12;
constexpr std::size_t kMaxXdatEntries = 64;
// ---- XBCH / FSSM (ReVIctory native.rs) ------------------------------------------------
constexpr std::uint32_t kFssmVersion = 0x101;
constexpr std::uint32_t kXbchVersion = 3;
constexpr std::size_t kXbchHeader = 0x18;  // "XBCH", u32 version, u64 packed size, u64 unpacked size
constexpr std::size_t kFssmHeader = 0x10;
constexpr std::uint64_t kGraphicsSlotCount = 6;
constexpr std::uint64_t kAbsentRecord = 0xDEAD'BEEF'DEAD'BEEFULL;
constexpr std::uint64_t kRecordSize = 0x54;
constexpr std::size_t kRecordFlags = 0x14;
constexpr std::uint32_t kFlagWave32 = 1u << 5;
constexpr std::size_t kRecordLayout = 0x28;
constexpr std::size_t kRecordUsed = 0x30;
constexpr std::size_t kRecordCounts = 0x38;
constexpr std::uint64_t kTableEntrySize = 20;

struct StageSlot {
    const char* name;
    std::size_t at;
};
constexpr StageSlot kSlots[] = {
    {"LS", 0x08}, {"HS", 0x10}, {"ES", 0x18}, {"GS", 0x20},
    {"VS", 0x28}, {"PS", 0x30}, {"MS", 0x48}, {"CS", 0x60},
};

[[nodiscard]] constexpr std::uint32_t fourcc(char a, char b, char c, char d) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(a)) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 8u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 16u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(d)) << 24u);
}

[[nodiscard]] std::optional<std::uint32_t> u32_at(std::span<const std::byte> d, std::uint64_t at) noexcept {
    if (at > d.size() || d.size() - at < 4u) {
        return std::nullopt;
    }
    std::uint32_t v = 0;
    std::memcpy(&v, d.data() + at, 4);
    return v;
}

[[nodiscard]] std::optional<std::uint64_t> u64_at(std::span<const std::byte> d, std::uint64_t at) noexcept {
    if (at > d.size() || d.size() - at < 8u) {
        return std::nullopt;
    }
    std::uint64_t v = 0;
    std::memcpy(&v, d.data() + at, 8);
    return v;
}

[[nodiscard]] std::optional<std::span<const std::byte>> slice(
    std::span<const std::byte> d, std::uint64_t off, std::uint64_t len) noexcept {
    if (off > d.size() || len > d.size() - off) {
        return std::nullopt;
    }
    return d.subspan(static_cast<std::size_t>(off), static_cast<std::size_t>(len));
}

void put_u32(std::vector<std::byte>& out, std::uint32_t v) {
    const auto* p = reinterpret_cast<const std::byte*>(&v);
    out.insert(out.end(), p, p + 4);
}

struct Part {
    std::uint32_t fourcc{0};
    std::span<const std::byte> payload{};
};

struct ParsedContainer {
    std::span<const std::byte> digest{};  // 16 bytes
    std::uint16_t version_major{0};
    std::uint16_t version_minor{0};
    std::vector<Part> parts{};
};

[[nodiscard]] core::Result<ParsedContainer> parse_container(std::span<const std::byte> data) noexcept {
    if (data.size() < kDxbcHeaderSize || std::memcmp(data.data(), "DXBC", 4) != 0) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "not a DXBC container"));
    }
    ParsedContainer pc;
    pc.digest = data.subspan(4, 16);
    std::uint16_t vmaj = 0;
    std::uint16_t vmin = 0;
    std::memcpy(&vmaj, data.data() + 0x14, 2);
    std::memcpy(&vmin, data.data() + 0x16, 2);
    pc.version_major = vmaj;
    pc.version_minor = vmin;
    const std::uint32_t total = *u32_at(data, 0x18);
    if (total > data.size() || total < kDxbcHeaderSize) {
        return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "container size disagrees with data"));
    }
    data = data.first(total);
    const std::uint32_t count = *u32_at(data, 0x1C);
    if (count > kMaxParts) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "implausible part count"));
    }
    const std::uint64_t table_end = kDxbcHeaderSize + 4ull * count;
    if (table_end > data.size()) {
        return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "part offset table out of bounds"));
    }
    try {
        pc.parts.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t offset = *u32_at(data, kDxbcHeaderSize + 4ull * i);
            if (offset < table_end) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "part offset inside the header"));
            }
            const auto fc = u32_at(data, offset);
            const auto size = u32_at(data, offset + 4ull);
            if (!fc || !size) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "part header out of bounds"));
            }
            const auto body = slice(data, offset + 8ull, *size);
            if (!body) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "part data out of bounds"));
            }
            pc.parts.push_back(Part{*fc, *body});
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory parsing container"));
    }
    return pc;
}

[[nodiscard]] ConsoleAdditionKind classify_kind(std::uint32_t raw) noexcept {
    switch (raw) {
        case 0x07: return ConsoleAdditionKind::ProgramAndBitcode;
        case 0x0a: return ConsoleAdditionKind::CompilerOptions;
        case 0x0c: return ConsoleAdditionKind::PrecompiledRaw;
        case 0x0d: return ConsoleAdditionKind::PrecompiledPacked;
        case 0x0e: return ConsoleAdditionKind::Table0e;
        case 0x10: return ConsoleAdditionKind::ShaderHash;
        case 0x12: return ConsoleAdditionKind::Blob12;
        default: return ConsoleAdditionKind::Unknown;
    }
}

struct ParsedShader {
    ParsedContainer container{};
    ConsoleShaderDescription desc{};
    std::span<const std::byte> dxil_payload{};  // whole DXIL part payload
    std::span<const std::byte> bitcode{};
};

[[nodiscard]] core::Result<ParsedShader> parse_shader(std::span<const std::byte> data) noexcept {
    auto pc = parse_container(data);
    if (!pc) {
        return std::unexpected(pc.error());
    }
    ParsedShader ps;
    ps.container = std::move(*pc);
    auto& d = ps.desc;
    d.container_version_major = ps.container.version_major;
    d.container_version_minor = ps.container.version_minor;
    d.part_count = static_cast<std::uint32_t>(ps.container.parts.size());

    std::optional<std::size_t> dxil_index;
    for (std::size_t i = 0; i < ps.container.parts.size(); ++i) {
        if (ps.container.parts[i].fourcc == fourcc('D', 'X', 'I', 'L') && !dxil_index) {
            dxil_index = i;
        }
        if (ps.container.parts[i].fourcc == fourcc('A', 'C', 'C', 'C')) {
            d.has_accc_part = true;
        }
    }
    if (!dxil_index) {
        return std::unexpected(Error::make(
            ErrorCategory::UnsupportedFeature,
            d.has_accc_part ? "container has no DXIL part (ACCC native-only container: not eligible for the bitcode path)"
                            : "container has no DXIL part"));
    }
    d.dxil_part_index = static_cast<std::uint32_t>(*dxil_index);
    const auto part = ps.container.parts[*dxil_index].payload;
    if (part.size() < kProgramHeaderSize) {
        return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "DXIL part shorter than its program header"));
    }
    const std::uint32_t version = *u32_at(part, 0);
    const std::uint64_t size = 4ull * *u32_at(part, 4);
    if (size > part.size() || size < kProgramHeaderSize) {
        return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "program size disagrees with part size"));
    }
    const auto program = part.first(static_cast<std::size_t>(size));
    if (std::memcmp(program.data() + 8, "DXIL", 4) != 0) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "missing DXIL magic in program header"));
    }
    d.program_kind = static_cast<std::uint16_t>(version >> 16u);
    d.shader_model_major = (version >> 4u) & 0xFu;
    d.shader_model_minor = version & 0xFu;
    d.dxil_version = *u32_at(program, 12);
    const std::uint32_t boff = *u32_at(program, 16);
    const std::uint32_t blen = *u32_at(program, 20);
    d.program_size_bytes = static_cast<std::uint32_t>(size);
    d.bitcode_offset_in_part = boff;  // relative to "DXIL" (part offset 8), as in dxil.rs
    d.bitcode_size = blen;
    const std::uint64_t start = 8ull + boff;
    if (start < kProgramHeaderSize) {
        return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "bitcode offset overlaps the program header"));
    }
    const auto bitcode = slice(program, start, blen);
    if (!bitcode) {
        return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "bitcode out of bounds"));
    }
    static constexpr unsigned char kMagic[4] = {0x42, 0x43, 0xC0, 0xDE};
    if (blen < 4 || std::memcmp(bitcode->data(), kMagic, 4) != 0) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "bitcode lacks LLVM magic"));
    }
    ps.bitcode = *bitcode;
    ps.dxil_payload = program;
    // Report offsets relative to the part payload (program start == part start).
    d.bitcode_offset_in_part = static_cast<std::uint32_t>(start);

    const std::uint64_t bitcode_end = start + blen;
    const std::uint64_t prefix_len = start - kProgramHeaderSize;
    const std::uint64_t trailer_len = size - bitcode_end;

    bool trailer_zero_pad = trailer_len < 4;
    for (std::uint64_t i = bitcode_end; i < size && trailer_zero_pad; ++i) {
        trailer_zero_pad = program[static_cast<std::size_t>(i)] == std::byte{0};
    }
    d.console_layout = !(prefix_len == 0 && trailer_zero_pad && boff == kStandardBitcodeOffset);

    // Intervals [begin,end) of the part that something accounts for.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> covered;
    try {
        d.has_xdat_index = prefix_len >= 4 && std::memcmp(program.data() + kXdatOffset, "XDAT", 4) == 0;
        if (d.has_xdat_index) {
            const auto count = u32_at(program, kXdatOffset + 4);
            const auto second = u32_at(program, kXdatOffset + 8);
            if (!count || !second) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "XDAT header out of bounds"));
            }
            if (*count > kMaxXdatEntries) {
                return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "implausible XDAT entry count"));
            }
            d.xdat_second_word = *second;
            const std::uint64_t index_end = kXdatEntriesOffset + kXdatEntrySize * *count;
            if (index_end > start) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "XDAT index runs into the bitcode"));
            }
            covered.emplace_back(kXdatOffset, index_end);
            for (std::uint32_t i = 0; i < *count; ++i) {
                const std::uint64_t at = kXdatEntriesOffset + kXdatEntrySize * i;
                const std::uint32_t kind = *u32_at(program, at);
                const std::uint32_t off = *u32_at(program, at + 4);
                const std::uint32_t sz = *u32_at(program, at + 8);
                if (!slice(program, off, sz)) {
                    return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "XDAT entry out of bounds"));
                }
                ConsoleAddition a;
                a.kind = classify_kind(kind);
                a.raw_kind = kind;
                a.offset = off;
                a.size = sz;
                d.additions.push_back(a);
                covered.emplace_back(off, std::uint64_t{off} + sz);
                if (a.kind == ConsoleAdditionKind::CompilerOptions) {
                    d.has_compiler_options = true;
                }
                if (a.kind == ConsoleAdditionKind::PrecompiledRaw || a.kind == ConsoleAdditionKind::PrecompiledPacked) {
                    d.has_precompiled_programs = true;
                }
            }
        }
        // Non-zero bytes around the bitcode that no entry accounts for are still additions.
        auto scan = [&](std::uint64_t from, std::uint64_t to) {
            std::uint64_t i = from;
            while (i < to) {
                const bool in_cover = std::any_of(covered.begin(), covered.end(),
                    [&](const auto& c) { return i >= c.first && i < c.second; });
                if (in_cover || program[static_cast<std::size_t>(i)] == std::byte{0}) {
                    ++i;
                    continue;
                }
                std::uint64_t j = i;
                while (j < to && program[static_cast<std::size_t>(j)] != std::byte{0} &&
                       !std::any_of(covered.begin(), covered.end(),
                           [&](const auto& c) { return j >= c.first && j < c.second; })) {
                    ++j;
                }
                ConsoleAddition a;
                a.kind = ConsoleAdditionKind::Unindexed;
                a.raw_kind = 0xFFFF'FFFFu;
                a.offset = static_cast<std::uint32_t>(i);
                a.size = static_cast<std::uint32_t>(j - i);
                d.additions.push_back(a);
                i = j;
            }
        };
        scan(kProgramHeaderSize, start);
        scan(bitcode_end, size);
        // The reference also accepts "xbop" in the trailer without an index.
        if (!d.has_compiler_options) {
            for (const auto& a : d.additions) {
                if (a.kind == ConsoleAdditionKind::Unindexed && a.offset >= bitcode_end && a.size >= 4) {
                    const auto blob = program.subspan(a.offset, a.size);
                    for (std::size_t k = 0; k + 4 <= blob.size(); ++k) {
                        if (std::memcmp(blob.data() + k, "xbop", 4) == 0) {
                            d.has_compiler_options = true;
                        }
                    }
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory reading console shader"));
    }
    if (!d.additions.empty()) {
        d.console_layout = true;
    }
    return ps;
}

[[nodiscard]] bool resource_matches_class(IrResourceKind k, std::uint8_t console_type) noexcept {
    switch (console_type) {
        case 0: return k == IrResourceKind::Texture2D || k == IrResourceKind::Texture2DArray ||
                       k == IrResourceKind::StructuredBuffer || k == IrResourceKind::ByteAddressBuffer;
        case 1: return k == IrResourceKind::Sampler;
        case 2: return k == IrResourceKind::ConstantBuffer;
        case 3: return k == IrResourceKind::RWTexture2D || k == IrResourceKind::RWStructuredBuffer ||
                       k == IrResourceKind::RWByteAddressBuffer;
        default: return false;
    }
}

[[nodiscard]] std::uint8_t console_type_of(IrResourceKind k) noexcept {
    switch (k) {
        case IrResourceKind::ConstantBuffer: return 2;
        case IrResourceKind::Sampler: return 1;
        case IrResourceKind::RWTexture2D:
        case IrResourceKind::RWStructuredBuffer:
        case IrResourceKind::RWByteAddressBuffer: return 3;
        default: return 0;
    }
}

[[nodiscard]] const char* class_name(std::uint8_t t) noexcept {
    switch (t) {
        case 0: return "SRV";
        case 1: return "sampler";
        case 2: return "CBV";
        case 3: return "UAV";
        default: return "other";
    }
}

}  // namespace

core::Result<ConsoleShaderDescription> read_console_shader(std::span<const std::byte> container) noexcept {
    auto ps = parse_shader(container);
    if (!ps) {
        return std::unexpected(ps.error());
    }
    try {
        return std::move(ps->desc);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory reading console shader"));
    }
}

core::Result<std::vector<std::byte>> rebuild_standard_container(std::span<const std::byte> container) noexcept {
    auto ps = parse_shader(container);
    if (!ps) {
        return std::unexpected(ps.error());
    }
    try {
        if (!ps->desc.console_layout) {
            // Unchanged: exactly the input bytes (trimmed to the declared container size).
            const std::uint32_t total = *u32_at(container, 0x18);
            return std::vector<std::byte>(container.begin(), container.begin() + total);
        }
        // New DXIL part payload: standard program header, the original bitcode, zero padding to 4.
        std::vector<std::byte> dxil;
        const std::uint32_t blen = static_cast<std::uint32_t>(ps->bitcode.size());
        const std::uint32_t padded = (blen + 3u) & ~3u;
        const std::uint32_t program_dwords = (static_cast<std::uint32_t>(kProgramHeaderSize) + padded) / 4u;
        dxil.reserve(kProgramHeaderSize + padded);
        put_u32(dxil, *u32_at(ps->dxil_payload, 0));
        put_u32(dxil, program_dwords);
        put_u32(dxil, fourcc('D', 'X', 'I', 'L'));
        put_u32(dxil, ps->desc.dxil_version);
        put_u32(dxil, kStandardBitcodeOffset);
        put_u32(dxil, blen);
        dxil.insert(dxil.end(), ps->bitcode.begin(), ps->bitcode.end());
        dxil.resize(kProgramHeaderSize + padded, std::byte{0});

        const auto& parts = ps->container.parts;
        std::uint64_t total = kDxbcHeaderSize + 4ull * parts.size();
        auto part_size = [&](std::size_t i) -> std::uint64_t {
            return i == ps->desc.dxil_part_index ? dxil.size() : parts[i].payload.size();
        };
        for (std::size_t i = 0; i < parts.size(); ++i) {
            total += 8ull + part_size(i);
        }
        if (total > std::numeric_limits<std::uint32_t>::max()) {
            return std::unexpected(Error::make(ErrorCategory::ArithmeticOverflow, "rebuilt container too large"));
        }
        std::vector<std::byte> out;
        out.reserve(static_cast<std::size_t>(total));
        const char magic[4] = {'D', 'X', 'B', 'C'};
        out.insert(out.end(), reinterpret_cast<const std::byte*>(magic), reinterpret_cast<const std::byte*>(magic) + 4);
        out.insert(out.end(), ps->container.digest.begin(), ps->container.digest.end());
        const std::uint16_t vmaj = ps->container.version_major;
        const std::uint16_t vmin = ps->container.version_minor;
        out.insert(out.end(), reinterpret_cast<const std::byte*>(&vmaj), reinterpret_cast<const std::byte*>(&vmaj) + 2);
        out.insert(out.end(), reinterpret_cast<const std::byte*>(&vmin), reinterpret_cast<const std::byte*>(&vmin) + 2);
        put_u32(out, static_cast<std::uint32_t>(total));
        put_u32(out, static_cast<std::uint32_t>(parts.size()));
        std::uint64_t offset = kDxbcHeaderSize + 4ull * parts.size();
        for (std::size_t i = 0; i < parts.size(); ++i) {
            put_u32(out, static_cast<std::uint32_t>(offset));
            offset += 8ull + part_size(i);
        }
        for (std::size_t i = 0; i < parts.size(); ++i) {
            put_u32(out, parts[i].fourcc);
            put_u32(out, static_cast<std::uint32_t>(part_size(i)));
            if (i == ps->desc.dxil_part_index) {
                out.insert(out.end(), dxil.begin(), dxil.end());
            } else {
                out.insert(out.end(), parts[i].payload.begin(), parts[i].payload.end());
            }
        }
        return out;
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory rebuilding container"));
    }
}

bool console_shader_has_inflate() noexcept {
#ifdef PZ_HAS_ZLIB
    return true;
#else
    return false;
#endif
}

// XBCH layout and the size cap: ReVIctory native.rs (unpack, inflate_zlib_exact, MAX_UNPACKED).
core::Result<std::vector<std::byte>> unpack_xbch_blob(std::span<const std::byte> xbch) noexcept {
#ifndef PZ_HAS_ZLIB
    (void)xbch;
    return std::unexpected(Error::make(ErrorCategory::UnsupportedFeature,
        "XBCH blob cannot be unpacked: this build has no inflate (zlib) support"));
#else
    if (xbch.size() < kXbchHeader) {
        return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "XBCH blob shorter than its 24-byte header"));
    }
    if (std::memcmp(xbch.data(), "XBCH", 4) != 0) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "native blob lacks XBCH magic"));
    }
    if (*u32_at(xbch, 4) != kXbchVersion) {
        return std::unexpected(Error::make(ErrorCategory::UnsupportedFeature, "unknown XBCH version"));
    }
    const std::uint64_t packed = *u64_at(xbch, 8);
    const std::uint64_t unpacked = *u64_at(xbch, 16);
    if (unpacked > kConsoleMaxUnpackedBlobSize) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument,
            "XBCH declared unpacked size is above the 16 MiB limit"));
    }
    if (packed > xbch.size() - kXbchHeader) {
        return std::unexpected(Error::make(ErrorCategory::OutOfBounds,
            "XBCH declared packed size runs past the end of the blob"));
    }
    for (std::size_t i = kXbchHeader + static_cast<std::size_t>(packed); i < xbch.size(); ++i) {
        if (xbch[i] != std::byte{0}) {
            return std::unexpected(Error::make(ErrorCategory::InvalidArgument,
                "XBCH blob has non-zero trailing bytes after its packed stream"));
        }
    }
    std::vector<std::byte> out;
    try {
        out.resize(static_cast<std::size_t>(unpacked) + 1u);  // one spare byte detects oversized output
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory unpacking XBCH blob"));
    }
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) {
        return std::unexpected(Error::make(ErrorCategory::InvalidState, "zlib inflate could not be initialised"));
    }
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<std::byte*>(xbch.data() + kXbchHeader));
    zs.avail_in = static_cast<uInt>(packed);
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    int rc = Z_OK;
    for (;;) {
        const uInt in_before = zs.avail_in;
        const uInt out_before = zs.avail_out;
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK || (zs.avail_in == in_before && zs.avail_out == out_before)) {
            break;
        }
    }
    const std::uint64_t produced = zs.total_out;
    const std::uint64_t consumed = zs.total_in;
    inflateEnd(&zs);
    switch (rc) {
        case Z_STREAM_END:
            break;
        case Z_DATA_ERROR:
        case Z_NEED_DICT:
            return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "XBCH zlib stream is corrupt"));
        case Z_MEM_ERROR:
            return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory inflating XBCH stream"));
        default:  // Z_OK without progress or Z_BUF_ERROR
            if (produced > unpacked) {
                return std::unexpected(Error::make(ErrorCategory::InvalidArgument,
                    "XBCH zlib stream inflates to more than its stated unpacked size"));
            }
            return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "XBCH zlib stream is truncated"));
    }
    if (produced > unpacked) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument,
            "XBCH zlib stream inflates to more than its stated unpacked size"));
    }
    if (produced < unpacked) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument,
            "XBCH zlib stream inflates to less than its stated unpacked size"));
    }
    if (consumed != packed) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument,
            "XBCH packed region has data after the end of the zlib stream"));
    }
    out.resize(static_cast<std::size_t>(unpacked));
    return out;
#endif
}

core::Result<std::vector<ConsoleProgramTables>> decode_fssm_blob(std::span<const std::byte> fssm) noexcept {
    if (fssm.size() < kFssmHeader || std::memcmp(fssm.data(), "FSSM", 4) != 0) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "native blob lacks FSSM magic"));
    }
    if (*u32_at(fssm, 4) != kFssmVersion) {
        return std::unexpected(Error::make(ErrorCategory::UnsupportedFeature, "unknown FSSM version"));
    }
    const auto payload = fssm.subspan(kFssmHeader);
    if (*u64_at(fssm, 8) != payload.size()) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "FSSM payload size disagrees"));
    }
    const auto slots = u64_at(payload, 0);
    if (!slots || *slots != kGraphicsSlotCount) {
        return std::unexpected(Error::make(ErrorCategory::InvalidArgument, "unexpected FSSM slot count"));
    }
    std::vector<ConsoleProgramTables> out;
    try {
        for (const auto& slot : kSlots) {
            const auto start = u64_at(payload, slot.at);
            if (!start) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "FSSM slot table out of bounds"));
            }
            if (*start == kAbsentRecord) {
                continue;
            }
            const auto record = slice(payload, *start, kRecordSize);
            if (!record) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "FSSM record out of bounds"));
            }
            ConsoleProgramTables t;
            t.hw_stage = slot.name;
            t.code_size = *u64_at(*record, 8);
            if (!slice(payload, *u64_at(*record, 0), t.code_size)) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "native code out of bounds"));
            }
            t.wave64 = (*u32_at(*record, kRecordFlags) & kFlagWave32) == 0;
            const std::uint32_t layout_count = *u32_at(*record, kRecordCounts);
            const std::uint32_t used_count = *u32_at(*record, kRecordCounts + 4);
            const auto layout = slice(payload, *u64_at(*record, kRecordLayout), kTableEntrySize * layout_count);
            const auto used = slice(payload, *u64_at(*record, kRecordUsed), kTableEntrySize * used_count);
            // A zero count never needs a valid offset (reference: empty table).
            if ((layout_count != 0 && !layout) || (used_count != 0 && !used)) {
                return std::unexpected(Error::make(ErrorCategory::OutOfBounds, "FSSM root table out of bounds"));
            }
            for (std::uint32_t i = 0; i < layout_count; ++i) {
                const auto e = layout->subspan(kTableEntrySize * i, kTableEntrySize);
                ConsoleRootLayoutEntry r;
                r.root_type = *u32_at(e, 0);
                r.table_offset_dwords = *u32_at(e, 4);
                r.user_sgprs = *u32_at(e, 8);
                r.base_register = *u32_at(e, 12);
                r.first_user_data_dword = static_cast<std::uint8_t>(e[16]);
                r.root_slot = static_cast<std::uint8_t>(e[17]);
                t.root_layout.push_back(r);
            }
            for (std::uint32_t i = 0; i < used_count; ++i) {
                const auto e = used->subspan(kTableEntrySize * i, kTableEntrySize);
                ConsoleUsedResource r;
                r.resource_type = static_cast<std::uint8_t>(e[0]);
                r.root_type = static_cast<std::uint8_t>(e[1]);
                r.table_offset_dwords = *u32_at(e, 4);
                r.lower_bound = *u32_at(e, 8);
                r.stride = *u32_at(e, 12);
                r.descriptor_dwords = static_cast<std::uint8_t>(e[16]);
                r.first_user_data_dword = static_cast<std::uint8_t>(e[17]);
                r.root_slot = static_cast<std::uint8_t>(e[18]);
                t.used_resources.push_back(r);
            }
            out.push_back(std::move(t));
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory decoding FSSM"));
    }
    return out;
}

core::Result<ConsolePrecompiledTables> decode_precompiled_tables(
    std::span<const std::byte> container, const ConsoleShaderDescription& description) noexcept {
    auto ps = parse_shader(container);
    if (!ps) {
        return std::unexpected(ps.error());
    }
    ConsolePrecompiledTables out;
    try {
        for (const auto& a : ps->desc.additions) {
            if (a.kind == ConsoleAdditionKind::PrecompiledPacked) {
                if (!console_shader_has_inflate()) {
                    ++out.packed_blobs_left_undecoded;
                    continue;
                }
                const auto blob = ps->dxil_payload.subspan(a.offset, a.size);
                auto plain = unpack_xbch_blob(blob);
                core::Result<std::vector<ConsoleProgramTables>> programs = std::unexpected(Error{});
                if (plain) {
                    programs = decode_fssm_blob(*plain);
                } else {
                    programs = std::unexpected(plain.error());
                }
                if (!programs) {
                    ++out.packed_blobs_left_undecoded;
                    out.packed_blob_failures.push_back(
                        ConsolePackedBlobFailure{a.offset, a.size, std::string(programs.error().message)});
                    continue;
                }
                ++out.packed_blobs_decoded;
                for (auto& p : *programs) {
                    out.programs.push_back(std::move(p));
                }
            } else if (a.kind == ConsoleAdditionKind::PrecompiledRaw) {
                auto programs = decode_fssm_blob(ps->dxil_payload.subspan(a.offset, a.size));
                if (!programs) {
                    return std::unexpected(programs.error());
                }
                for (auto& p : *programs) {
                    out.programs.push_back(std::move(p));
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory decoding tables"));
    }
    (void)description;
    return out;
}

std::vector<std::string> compare_tables_with_bindings(
    const ConsolePrecompiledTables& tables, const DxilShaderMetadata& metadata) {
    std::vector<std::string> diffs;
    for (const auto& prog : tables.programs) {
        for (const auto& u : prog.used_resources) {
            const bool found = std::any_of(metadata.bound_resources.begin(), metadata.bound_resources.end(),
                [&](const DxilBoundResource& b) {
                    if (!resource_matches_class(b.kind, u.resource_type)) {
                        return false;
                    }
                    if (u.lower_bound < b.shader_register) {
                        return false;
                    }
                    return b.unbounded || u.lower_bound - b.shader_register < b.bind_count;
                });
            if (!found) {
                diffs.push_back(std::string("precompiled ") + prog.hw_stage + " program uses " +
                                class_name(u.resource_type) + " register " + std::to_string(u.lower_bound) +
                                " that the bitcode does not bind");
            }
        }
    }
    for (const auto& b : metadata.bound_resources) {
        const std::uint8_t type = console_type_of(b.kind);
        const bool used = std::any_of(tables.programs.begin(), tables.programs.end(), [&](const ConsoleProgramTables& p) {
            return std::any_of(p.used_resources.begin(), p.used_resources.end(), [&](const ConsoleUsedResource& u) {
                return u.resource_type == type && u.lower_bound >= b.shader_register &&
                       (b.unbounded || u.lower_bound - b.shader_register < b.bind_count);
            });
        });
        if (!used && !tables.programs.empty()) {
            diffs.push_back(std::string("bitcode binds ") + class_name(type) + " register " +
                            std::to_string(b.shader_register) + " (" + b.name +
                            ") that no precompiled program lists as used");
        }
    }
    return diffs;
}

// ---- Backend ------------------------------------------------------------------------

BitcodePassthroughBackend::BitcodePassthroughBackend(std::unique_ptr<ExternalDxilIngestor> ingestor) noexcept
    : ingestor_(std::move(ingestor)) {}

core::Result<std::unique_ptr<BitcodePassthroughBackend>> BitcodePassthroughBackend::create(
    const D3d12DeviceContext* device) noexcept {
    auto ing = ExternalDxilIngestor::create(device);
    if (!ing) {
        return std::unexpected(ing.error());
    }
    try {
        return std::unique_ptr<BitcodePassthroughBackend>(new BitcodePassthroughBackend(std::move(*ing)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory creating backend"));
    }
}

std::string_view BitcodePassthroughBackend::name() const noexcept { return "bitcode-passthrough"; }
std::uint32_t BitcodePassthroughBackend::version() const noexcept { return 1; }

std::string BitcodePassthroughBackend::last_refusal() const {
    std::lock_guard lock(refusal_mutex_);
    return last_refusal_;
}

core::Result<ConsoleShaderResult> BitcodePassthroughBackend::translate(
    std::span<const std::byte> console_container) noexcept {
    auto parsed = parse_shader(console_container);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    auto rebuilt = rebuild_standard_container(console_container);
    if (!rebuilt) {
        return std::unexpected(rebuilt.error());
    }
    bool signed_by_validator = false;
    if (parsed->desc.console_layout) {
        // A rebuilt container carries a digest that no longer describes it: the real validator
        // validates and signs it (no hand-computed digest, no fallback when it cannot run).
        std::string why;
        auto signed_container = validate_and_sign_dxil_container(*rebuilt, &why);
        if (!signed_container) {
            try {
                std::lock_guard lock(refusal_mutex_);
                last_refusal_ = "rebuilt container could not be signed: " + why;
            } catch (...) {
            }
            return std::unexpected(Error::make(
                ErrorCategory::UnsupportedFeature,
                "not eligible for the bitcode path: the rebuilt standard container could not be validated and signed (see last_refusal())",
                signed_container.error().os_code));
        }
        *rebuilt = std::move(*signed_container);
        signed_by_validator = true;
    }
    auto ingested = ingestor_->ingest_dxil_bytes(*rebuilt, "console-bitcode");
    if (!ingested) {
        try {
            std::lock_guard lock(refusal_mutex_);
            last_refusal_ = std::string(ingested.error().message);
        } catch (...) {
        }
        return std::unexpected(Error::make(
            ErrorCategory::UnsupportedFeature,
            "not eligible for the bitcode path: the existing DXIL validation of the unmodified bitcode refused it (see last_refusal())",
            ingested.error().os_code));
    }
    try {
        ConsoleShaderResult r;
        r.host_dxil = std::move(ingested->dxil_bytes);
        r.metadata = std::move(ingested->metadata);
        r.backend_id = std::string(name());
        r.backend_version = version();
        r.binding_source = ConsoleBindingSource::BitcodeMetadata;
        r.description = parsed->desc;
        const auto program = parsed->dxil_payload;
        for (const auto& a : r.description.additions) {
            char kind_hex[16];
            std::snprintf(kind_hex, sizeof(kind_hex), "%X", a.raw_kind);
            r.notes.push_back(std::string("console addition kind 0x") + kind_hex + " (" +
                              std::to_string(a.size) + " bytes at part offset " + std::to_string(a.offset) +
                              ") removed from the host container; listed in description.additions");
            if (a.kind == ConsoleAdditionKind::CompilerOptions) {
                const auto blob = program.subspan(a.offset, a.size);
                r.compiler_options.assign(blob.begin(), blob.end());
            }
        }
        if (r.description.has_compiler_options && r.compiler_options.empty()) {
            r.notes.push_back("compiler options (xbop) found only as unindexed trailer bytes; not interpreted");
        } else if (r.description.has_compiler_options) {
            r.notes.push_back("compiler options (xbop) are surfaced raw in compiler_options; not interpreted");
        }
        if (r.description.has_precompiled_programs) {
            auto tables = decode_precompiled_tables(console_container, r.description);
            if (!tables) {
                r.notes.push_back("precompiled program tables could not be decoded: " +
                                  std::string(tables.error().message));
            } else {
                r.precompiled = std::move(*tables);
                r.precompiled_tables_decoded = !r.precompiled.programs.empty();
                if (r.precompiled.packed_blobs_decoded != 0) {
                    r.notes.push_back(std::to_string(r.precompiled.packed_blobs_decoded) +
                                      " zlib-packed precompiled program blob(s) (XBCH) decoded; their tables are "
                                      "compared with the bitcode bindings");
                }
                for (const auto& f : r.precompiled.packed_blob_failures) {
                    r.notes.push_back("zlib-packed precompiled program blob (XBCH, " + std::to_string(f.size) +
                                      " bytes at part offset " + std::to_string(f.offset) +
                                      ") could not be decoded: " + f.reason +
                                      "; its tables are not compared with the bitcode bindings");
                }
                if (r.precompiled.packed_blobs_left_undecoded > r.precompiled.packed_blob_failures.size()) {
                    r.notes.push_back(std::to_string(r.precompiled.packed_blobs_left_undecoded -
                                                     r.precompiled.packed_blob_failures.size()) +
                                      " zlib-packed precompiled program blob(s) (XBCH) left undecoded: this build "
                                      "has no inflate (zlib) support; root-layout and used-resource tables of "
                                      "those programs are not compared with the bitcode bindings");
                }
                r.binding_differences = compare_tables_with_bindings(r.precompiled, r.metadata);
            }
        }
        if (signed_by_validator) {
            r.notes.push_back("rebuilt standard container validated and signed in place by the DXIL validator");
        }
        r.notes.push_back("resource bindings come from the bitcode's own metadata (ExternalDxilIngestor)");
        return r;
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(ErrorCategory::OutOfMemory, "out of memory building console shader result"));
    }
}

PipelineCacheKey console_shader_cache_key(
    std::span<const std::byte> console_container, std::string_view backend_id, std::uint32_t backend_version) noexcept {
    DualHash128 h;
    h.feed_pod(static_cast<std::uint64_t>(console_container.size()));
    h.feed_bytes(console_container.data(), console_container.size());
    h.feed_string(backend_id);
    h.feed_pod(backend_version);
    return h.finalize();
}

}  // namespace pz::graphics
