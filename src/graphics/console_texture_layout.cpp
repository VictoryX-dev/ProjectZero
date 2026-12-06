// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: console texture layouts (GFX10.3). Adapted from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-formats/src/texture.rs), which follows AMD's addrlib (MIT; notice in
// include/pz/graphics/console_texture_layout.hpp), the tile / detile copies included (texture.rs `walk`,
// `copy_run`, `copy_runs`: the same contiguous runs per row; the fixed-size chunk fast paths are left out).
// The pipe / bank XOR modes follow AMD's addrlib as PAL carries it (MIT, PAL commit c5e8000,
// src/core/imported/addrlib/src/gfx10/gfx10addrlib.cpp: GetSwizzlePatternInfo, HwlInitGlobalParams,
// GetBankXorBits, ComputeSurfaceAddrFromCoordMacroTiled; core/addrlib.cpp ComputeOffsetFromSwizzlePattern; the
// tables in console_texture_xor_patterns.hpp).

#include "pz/graphics/console_texture_layout.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>

#include "console_texture_xor_patterns.hpp"

namespace pz::graphics::console_texture {

// For each axis, the bits inside a block that each value of the coordinate XORs in (addrlib's
// ComputeOffsetFromSwizzlePattern, split by axis: an address bit is the XOR of coordinate bits, so the in-block
// offset is the XOR of one value per axis); a coordinate counts with the bits under `mask` only (the pattern
// reads no others).
struct XorPattern {
    std::array<std::vector<std::uint32_t>, 3> axes;
    std::array<std::uint32_t, 3> mask{};
};

namespace {

using Pattern = std::array<std::vector<std::uint32_t>, 3>;

constexpr std::uint32_t kMaxMips = 16u;
// GFX10's image descriptors hold at most 16384 texels a side; the bound also keeps every size below in
// 64 bits.
constexpr std::uint32_t kMaxExtent = 1u << 14u;

// 256-byte micro tile dimensions by log2 element size, 2D and 3D; 1 KiB thick blocks.
constexpr std::uint32_t kBlock256x2D[5][2] = {{16, 16}, {16, 8}, {8, 8}, {8, 4}, {4, 4}};
constexpr std::uint32_t kBlock256x3D[5][3] = {{8, 4, 8}, {4, 4, 8}, {4, 4, 4}, {4, 2, 4}, {2, 2, 4}};
constexpr std::uint32_t kBlock1Kx3D[5][3] = {{16, 8, 8}, {8, 8, 8}, {8, 8, 4}, {8, 4, 4}, {4, 4, 4}};

// Micro tile (256 bytes) patterns by log2 of the element size: for each address bit, the element
// coordinate bit it takes ("x0", "y1", "z0"...), "--" for the bits inside an element. Thin S, thin D,
// thick S (also the D 3D modes): addrlib's GFX10_SW_256_S_RBPLUS, GFX10_SW_256_D_RBPLUS and
// GFX10_SW_4K_S3_RBPLUS. Larger blocks add bits Y, X (thin) or Y, X, Z (thick) in turn.
constexpr const char* kMicro[3][5] = {
    {"x0x1x2x3y0y1y2y3", "--x0x1x2y0y1y2x3", "----x0x1y0y1y2x2", "------x0y0y1x1x2", "--------y0y1x0x1"},
    {"x0x1x2y1y0y2x3y3", "--x0x1x2y0y1y2x3", "----x0x1y0y1x2y2", "------x0y0x1x2y1", "--------x0y0x1y1"},
    {"x0x1z0y0z1y1x2z2", "--x0z0y0z1y1x1z2", "----x0y0z0y1x1z1", "------x0z0y0x1z1", "--------z0y0x0z1"},
};

bool is_standard(std::uint32_t m) noexcept {
    return m == 1u || m == 5u || m == 9u || m == 17u || m == 21u || m == 25u;
}

bool is_display(std::uint32_t m) noexcept {
    return m == 2u || m == 6u || m == 10u || m == 18u || m == 22u || m == 26u;
}

std::uint32_t round_up(std::uint32_t v, std::uint32_t to) noexcept {
    return (v + to - 1u) / to * to;
}

std::uint32_t div_ceil(std::uint32_t v, std::uint32_t by) noexcept {
    return (v + by - 1u) / by;
}

// Elements along one side of mip `mip`, as data and copies see it.
std::uint32_t dim(std::uint32_t texels, std::uint32_t mip, std::uint32_t block) noexcept {
    return div_ceil(std::max(texels >> mip, 1u), block);
}

// Elements along one side of mip `mip` for placement: addrlib halves mip 0's elements rounding up.
std::uint32_t padded_dim(std::uint32_t texels, std::uint32_t mip, std::uint32_t block) noexcept {
    return div_ceil(div_ceil(std::max(texels, 1u), block), 1u << mip);
}

// For each axis, the address bit each coordinate bit lands on.
std::array<std::vector<std::uint32_t>, 3> address_bits(std::size_t kind, std::uint32_t element_log2,
                                                       std::uint32_t log2_block) {
    std::array<std::vector<std::uint32_t>, 3> axes;
    const char* const micro = kMicro[kind][element_log2];
    for (std::uint32_t bit = 0; bit < 8u; ++bit) {
        const char a = micro[2u * bit];
        const std::size_t axis = a == 'x' ? 0u : a == 'y' ? 1u : a == 'z' ? 2u : 3u;
        if (axis == 3u) {
            continue;
        }
        const auto index = static_cast<std::size_t>(micro[2u * bit + 1u] - '0');
        auto& to = axes[axis];
        if (to.size() <= index) {
            to.resize(index + 1u, 0u);
        }
        to[index] = bit;
    }
    static constexpr std::size_t kThin[] = {1u, 0u};
    static constexpr std::size_t kThick[] = {1u, 0u, 2u};
    const std::size_t n = kind == 2u ? 3u : 2u;
    std::size_t k = 0;
    for (std::uint32_t bit = 8u; bit < log2_block; ++bit, ++k) {
        axes[kind == 2u ? kThick[k % n] : kThin[k % n]].push_back(bit);
    }
    return axes;
}

// Byte offsets inside a block for coordinates 0..2^bits of one axis.
std::vector<std::uint32_t> spread(const std::vector<std::uint32_t>& bits) {
    std::vector<std::uint32_t> out(std::size_t{1} << bits.size());
    for (std::uint32_t c = 0; c < out.size(); ++c) {
        std::uint32_t v = 0;
        for (std::size_t i = 0; i < bits.size(); ++i) {
            v += ((c >> i) & 1u) << bits[i];
        }
        out[c] = v;
    }
    return out;
}

// The tables depend only on the micro tile kind, the block size and the element size.
const Pattern* shared_pattern(std::size_t kind, std::uint32_t element_log2, std::uint32_t log2_block) {
    // Indexed by kind, block size (256 B, 4 KiB, 64 KiB), element size.
    static Pattern patterns[3][3][5];
    static std::once_flag once[3][3][5];
    const std::size_t b = (log2_block - 8u) / 4u;
    std::call_once(once[kind][b][element_log2], [&] {
        const auto bits = address_bits(kind, element_log2, log2_block);
        for (std::size_t axis = 0; axis < 3u; ++axis) {
            patterns[kind][b][element_log2][axis] = spread(bits[axis]);
        }
    });
    return &patterns[kind][b][element_log2];
}

// addrlib's RB+ pattern table of a XOR mode (Gfx10Lib::GetSwizzlePatternInfo, single-sampled): 3D textures take
// the thick tables except in R_X and Z_X, which are thin and share the 2D ones; null where addrlib has none
// (4 KiB R_X).
const xor_patterns::PatInfo* xor_table(std::uint32_t mode, bool three_d) noexcept {
    namespace t = xor_patterns;
    switch (mode) {
    case kSw64KBRX:
        return t::k64KRX;
    case kSw64KBZX:
        return t::k64KZX;
    case kSw4KBSX:
        return three_d ? t::k4KS3X : t::k4KSX;
    case kSw64KBSX:
        return three_d ? t::k64KS3X : t::k64KSX;
    case kSw64KBST:
        return three_d ? t::k64KS3T : t::k64KST;
    case kSw64KBDX:
        return three_d ? t::k64KD3X : t::k64KDX;
    case kSw4KBDX:
        return three_d ? nullptr : t::k4KDX;
    case kSw64KBDT:
        return three_d ? nullptr : t::k64KDT;
    default:
        return nullptr;  // 4 KiB R_X
    }
}

// Gfx10Lib::HwlInitGlobalParams: the row group of configuration `c` (m_colorBaseIndex / 5).
std::uint32_t xor_group(PipeConfig c) noexcept {
    return c.pipes_log2 + (c.packers_log2 >= 2u ? 2u * c.packers_log2 - 2u : 0u);
}

// The axis tables of one row (keyed by table and row: they depend on nothing else).
const XorPattern* shared_xor_pattern(const xor_patterns::PatInfo* table, std::uint32_t row, std::uint32_t log2_block) {
    static std::mutex lock;
    static std::map<std::pair<const xor_patterns::PatInfo*, std::uint32_t>, std::unique_ptr<XorPattern>> made;
    const std::scoped_lock hold(lock);
    auto& slot = made[{table, row}];
    if (slot != nullptr) {
        return slot.get();
    }
    // Gfx10Lib::GetSwizzlePatternFromPatternInfo: address bits 0-7, 8-11, 12-15 (16-19 lie past 64 KiB).
    const xor_patterns::PatInfo& info = table[row];
    std::array<std::uint64_t, 16> full{};
    for (std::size_t i = 0; i < 8u; ++i) {
        full[i] = xor_patterns::kNibble01[info.nibble01][i];
    }
    for (std::size_t i = 0; i < 4u; ++i) {
        full[8u + i] = xor_patterns::kNibble2[info.nibble2][i];
        full[12u + i] = xor_patterns::kNibble3[info.nibble3][i];
    }
    auto p = std::make_unique<XorPattern>();
    for (std::uint32_t axis = 0; axis < 3u; ++axis) {
        std::uint32_t used = 0;
        for (std::uint32_t i = 0; i < log2_block; ++i) {
            used |= static_cast<std::uint32_t>((full[i] >> (16u * axis)) & 0xffffu);
        }
        const std::uint32_t size = used == 0u ? 1u : 1u << std::bit_width(used);
        auto& values = p->axes[axis];
        values.resize(size);
        for (std::uint32_t c = 0; c < size; ++c) {
            std::uint32_t v = 0;
            for (std::uint32_t i = 0; i < log2_block; ++i) {
                const auto bits = static_cast<std::uint32_t>((full[i] >> (16u * axis)) & 0xffffu);
                v |= static_cast<std::uint32_t>(std::popcount(bits & c) & 1) << i;
            }
            values[c] = v;
        }
        p->mask[axis] = size - 1u;
    }
    slot = std::move(p);
    return slot.get();
}

}  // namespace

std::uint32_t pipe_bank_xor_mask(std::uint32_t mode, PipeConfig c) noexcept {
    const auto log2_block = block_log2(mode);
    if (!is_xor(mode) || !log2_block.has_value() || !valid_rb_plus(c)) {
        return 0u;
    }
    // Gfx10Lib::GetBankXorBits with a 256-byte pipe interleave and 2 column bits; at most 4 bank bits.
    constexpr std::uint32_t kInterleave = 8u;
    constexpr std::uint32_t kColumn = 2u;
    const std::uint32_t lb = *log2_block;
    const std::uint32_t bank_bits =
        lb > kInterleave + c.pipes_log2 + kColumn ? std::min(lb - kInterleave - c.pipes_log2 - kColumn, 4u) : 0u;
    const std::uint32_t pipe_mask = (1u << c.pipes_log2) - 1u;
    const std::uint32_t bank_mask = ((1u << bank_bits) - 1u) << (c.pipes_log2 + kColumn);
    // ComputeSurfaceAddrFromCoordMacroTiled drops what lands past the block.
    return (pipe_mask | bank_mask) & ((1u << (lb - kInterleave)) - 1u);
}

std::optional<std::uint32_t> layout_mode(std::uint32_t layout) noexcept {
    if ((layout & ~0xf11fu) == 0u && (layout & 0x100u) != 0u) {
        return layout & 0x1fu;
    }
    return std::nullopt;
}

std::optional<std::uint32_t> block_log2(std::uint32_t mode) noexcept {
    switch (mode) {
    case 0u:
        return 0u;
    case 1u:
    case 2u:
        return 8u;
    case 5u:
    case 6u:
    case 21u:
    case 22u:
    case 23u:
        return 12u;
    case 9u:
    case 10u:
    case 17u:
    case 18u:
    case 24u:
    case 25u:
    case 26u:
    case 27u:
        return 16u;
    default:
        return std::nullopt;
    }
}

std::expected<Layout, LayoutError> Layout::make(const Desc& d) {
    const auto log2_block = block_log2(d.swizzle);
    if (!log2_block.has_value()) {
        return std::unexpected(LayoutError::Invalid);
    }
    const auto in = [](std::uint32_t v, std::uint32_t lo, std::uint32_t hi) noexcept { return v >= lo && v <= hi; };
    const bool three_d_mode = d.swizzle == 0u || d.swizzle == 5u || d.swizzle == 9u || d.swizzle == 17u ||
                              d.swizzle == 21u || (d.swizzle >= 24u && d.swizzle <= 27u);
    const bool valid = in(d.width, 1u, kMaxExtent) && in(d.height, 1u, kMaxExtent) && in(d.depth, 1u, kMaxExtent) &&
                       in(d.mips, 1u, kMaxMips) && std::has_single_bit(d.element_bytes) && d.element_bytes <= 16u &&
                       (d.block == 1u || d.block == 4u) && std::has_single_bit(d.samples) && d.samples <= 8u &&
                       (d.samples == 1u || (d.dimension == Dimension::Tex2d && d.mips == 1u && d.swizzle != kLinear)) &&
                       (d.dimension != Dimension::Tex1d || d.height == 1u) &&
                       (d.dimension != Dimension::Tex3d || three_d_mode) &&
                       (!d.pipes.has_value() || valid_rb_plus(*d.pipes)) &&
                       (!d.pipe_bank_xor.has_value() ||
                        (d.pipes.has_value() && (*d.pipe_bank_xor & ~pipe_bank_xor_mask(d.swizzle, *d.pipes)) == 0u));
    if (!valid) {
        return std::unexpected(LayoutError::Invalid);
    }
    Layout l;
    l.desc = d;
    const bool three_d = d.dimension == Dimension::Tex3d;
    const std::uint64_t bpe = d.element_bytes;
    if (*log2_block == 0u) {
        // HwlComputeSurfaceInfoLinear: rows aligned to 256 bytes, mips packed smallest first, a 3D
        // texture's depth slices each hold the chain.
        const std::uint32_t align = 256u / d.element_bytes;
        l.mips.resize(d.mips);
        std::uint64_t offset = 0;
        for (std::uint32_t i = d.mips; i-- > 0u;) {
            const std::uint32_t h = padded_dim(d.height, i, d.block);
            const std::uint32_t pitch = round_up(padded_dim(d.width, i, d.block), align);
            l.mips[i] = Mip{.width = dim(d.width, i, d.block),
                            .height = dim(d.height, i, d.block),
                            .depth = three_d ? dim(d.depth, i, 1u) : 1u,
                            .pitch = pitch,
                            .rows = h,
                            .depth_pitch = three_d ? d.depth : 1u,
                            .offset = offset,
                            .tail = std::nullopt};
            offset += std::uint64_t{pitch} * h * bpe;
        }
        l.block = {align, 1u, 1u};
        l.slices = d.depth;
        l.slice_size = offset;
        l.size = offset * d.depth;
        l.alignment = 256u;
        l.first_tail_mip = d.mips;
        return l;
    }

    const std::uint32_t lb = *log2_block;
    const auto element_log2 = static_cast<std::uint32_t>(std::countr_zero(d.element_bytes));
    const std::uint64_t block_bytes = std::uint64_t{1} << lb;
    const bool thick = three_d && (is_standard(d.swizzle) || is_display(d.swizzle));
    std::array<std::uint32_t, 3> block{};
    if (thick) {
        // ComputeThickBlockDimension
        const std::uint32_t amp = (lb - 10u) / 3u;
        const std::uint32_t rest = (lb - 10u) % 3u;
        const auto* const b = kBlock1Kx3D[element_log2];
        block = {b[0] << amp, b[1] << (amp + rest / 2u), b[2] << (amp + (rest != 0u ? 1u : 0u))};
    } else {
        // ComputeThinBlockDimension
        const auto samples_log2 = static_cast<std::uint32_t>(std::countr_zero(d.samples));
        const std::uint32_t elements_log2 = lb - element_log2 - samples_log2;
        const bool wide = (samples_log2 & 1u) == 0u || (lb & 1u) != 0u;
        const std::uint32_t w = (elements_log2 + (wide ? 1u : 0u)) / 2u;
        block = {1u << w, 1u << (elements_log2 - w), 1u};
    }
    std::uint32_t slices = round_up(d.depth, block[2]);
    const auto mip_depth = [&](std::uint32_t i) { return thick ? padded_dim(d.depth, i, 1u) : 1u; };
    const auto depth_of = [&](std::uint32_t i) { return three_d ? dim(d.depth, i, 1u) : 1u; };
    const auto width = [&](std::uint32_t i) { return dim(d.width, i, d.block); };
    const auto height = [&](std::uint32_t i) { return dim(d.height, i, d.block); };
    std::uint32_t first_tail_mip = d.mips;
    std::uint64_t slice_size = 0;
    if (d.mips == 1u) {
        const std::uint32_t pitch = round_up(width(0), block[0]);
        const std::uint32_t rows = round_up(height(0), block[1]);
        l.mips.push_back(Mip{.width = width(0),
                             .height = height(0),
                             .depth = depth_of(0),
                             .pitch = pitch,
                             .rows = rows,
                             .depth_pitch = three_d ? slices : 1u,
                             .offset = 0u,
                             .tail = std::nullopt});
        slice_size = std::uint64_t{pitch} * rows * bpe * d.samples;
    } else {
        // GetMipTailDim: the largest mip the tail takes.
        std::array<std::uint32_t, 3> tail_max = block;
        if (thick) {
            switch (lb % 3u) {
            case 0u:
                tail_max[1] >>= 1u;
                break;
            case 1u:
                tail_max[0] >>= 1u;
                break;
            default:
                tail_max[2] >>= 1u;
                break;
            }
        } else {
            tail_max[0] >>= 1u;
        }
        // GetMaxNumMipsInTail; 256-byte blocks have no tail (ComputeSurfaceInfoMicroTiled).
        const std::uint32_t effective = thick ? lb - (lb - 8u) / 3u : lb;
        const std::uint32_t max_in_tail =
            effective == 8u ? 0u : (effective <= 11u ? 1u + (1u << (effective - 9u)) : effective - 4u);
        // dsMipmapHtileFix: 8- and 16-bit depth enter the tail as 32-bit.
        std::array<std::uint32_t, 3> fixed = tail_max;
        if (d.swizzle == kSw64KBZX && element_log2 <= 1u) {
            fixed[0] /= kBlock256x2D[element_log2][0] / kBlock256x2D[2][0];
            fixed[1] /= kBlock256x2D[element_log2][1] / kBlock256x2D[2][1];
        }
        std::vector<std::uint64_t> sizes;
        for (std::uint32_t i = 0; i < d.mips; ++i) {
            const std::uint32_t w = padded_dim(d.width, i, d.block);
            const std::uint32_t h = padded_dim(d.height, i, d.block);
            if (w <= fixed[0] && h <= fixed[1] && d.mips - i <= max_in_tail) {
                first_tail_mip = i;
                slice_size += block_bytes / block[2];
                break;
            }
            const std::uint32_t pitch = round_up(w, block[0]);
            const std::uint32_t rows = round_up(h, block[1]);
            const std::uint32_t depth = round_up(mip_depth(i), block[2]);
            const std::uint64_t one = std::uint64_t{pitch} * rows * bpe;
            slice_size += one;
            sizes.push_back(one * block[2]);
            l.mips.push_back(Mip{.width = width(i),
                                 .height = height(i),
                                 .depth = depth_of(i),
                                 .pitch = pitch,
                                 .rows = rows,
                                 .depth_pitch = three_d ? depth : 1u,
                                 .offset = 0u,
                                 .tail = std::nullopt});
        }
        // Standard mips from the smallest up, after the tail block.
        std::uint64_t offset = first_tail_mip < d.mips ? block_bytes : 0u;
        for (std::uint32_t i = first_tail_mip; i-- > 0u;) {
            l.mips[i].offset = offset;
            offset += sizes[i];
        }
        const std::uint32_t micro_w = thick ? kBlock256x3D[element_log2][0] : kBlock256x2D[element_log2][0];
        const std::uint32_t micro_h = thick ? kBlock256x3D[element_log2][1] : kBlock256x2D[element_log2][1];
        std::uint32_t pitch = tail_max[0];
        std::uint32_t rows = tail_max[1];
        for (std::uint32_t i = first_tail_mip; i < d.mips; ++i) {
            const std::uint32_t m = max_in_tail - 1u - (i - first_tail_mip);
            const std::uint32_t tail_offset = m > 6u ? 16u << m : m << 8u;
            // Address bits 8.. of the offset, odd ones x, even ones y.
            const auto bits = [tail_offset](std::uint32_t from) {
                std::uint32_t v = 0;
                for (std::uint32_t b = 0; b < 6u; ++b) {
                    v |= ((tail_offset >> (from + 2u * b)) & 1u) << b;
                }
                return v;
            };
            std::uint32_t x = bits(9u);
            std::uint32_t y = bits(8u);
            if ((lb & 1u) != 0u) {
                std::swap(x, y);
                if ((element_log2 & 1u) != 0u) {
                    y = (y << 1u) | (x & 1u);
                    x >>= 1u;
                }
            }
            l.mips.push_back(Mip{.width = width(i),
                                 .height = height(i),
                                 .depth = depth_of(i),
                                 .pitch = pitch,
                                 .rows = rows,
                                 .depth_pitch = thick ? round_up(mip_depth(i), kBlock256x3D[element_log2][2]) : 1u,
                                 .offset = 0u,
                                 .tail = Tail{.offset = tail_offset, .x = x * micro_w, .y = y * micro_h}});
            pitch = std::max(pitch >> 1u, micro_w);
            rows = std::max(rows >> 1u, micro_h);
        }
    }
    // Thick layouts store each depth slab's chain together.
    slice_size *= thick ? block[2] : 1u;
    slices /= block[2];
    if (!is_xor(d.swizzle) && d.samples == 1u) {
        const std::size_t kind = thick ? 2u : (is_display(d.swizzle) ? 1u : 0u);
        l.pattern_ = shared_pattern(kind, element_log2, lb);
    } else if (d.samples == 1u && d.pipes.has_value() && d.pipe_bank_xor.has_value()) {
        // Gfx10Lib::GetSwizzlePatternInfo: row m_colorBaseIndex + log2 element bytes; InitEquationTable leaves
        // rows of more than 3 terms a bit without an address equation (3D D_X, 8 and 16 bytes).
        const xor_patterns::PatInfo* const table = xor_table(d.swizzle, three_d);
        const std::uint32_t row = 5u * xor_group(*d.pipes) + element_log2;
        if (table != nullptr && row < 75u && table[row].items <= 3u) {
            l.xor_ = shared_xor_pattern(table, row, lb);
            l.xor_bits_ = (*d.pipe_bank_xor << 8u) & static_cast<std::uint32_t>(block_bytes - 1u);
        }
    }
    l.block = block;
    l.thick = thick;
    l.slices = slices;
    l.slice_size = slice_size;
    l.size = slice_size * slices;
    l.alignment = block_bytes;
    l.first_tail_mip = first_tail_mip;
    return l;
}

bool Layout::addressable() const noexcept {
    return desc.swizzle == kLinear || pattern_ != nullptr || xor_ != nullptr;
}

std::expected<std::uint64_t, LayoutError> Layout::offset(std::uint32_t mip, std::uint32_t x, std::uint32_t y,
                                                         std::uint32_t z) const noexcept {
    if (mip >= mips.size()) {
        return std::unexpected(LayoutError::Invalid);
    }
    const Mip& m = mips[mip];
    const std::uint32_t depth = desc.dimension == Dimension::Tex3d ? m.depth : slices;
    if (x >= m.width || y >= m.height || z >= depth) {
        return std::unexpected(LayoutError::Invalid);
    }
    if (!addressable()) {
        return std::unexpected(LayoutError::Unsupported);
    }
    const std::uint32_t slice = thick ? z / block[2] : z;
    const std::uint32_t inner = thick ? z % block[2] : 0u;
    const std::uint64_t base = std::uint64_t{slice} * slice_size + m.offset;
    if (desc.swizzle == kLinear) {
        return base + (std::uint64_t{y} * m.pitch + x) * desc.element_bytes;
    }
    const auto log2 = static_cast<std::uint32_t>(std::countr_zero(alignment));
    if (xor_ != nullptr) {
        // ComputeSurfaceAddrFromCoordMacroTiled: the block from (x, y), the pattern of the tail-shifted position
        // and the whole z (array slice, or depth slice: thick patterns read z bits past the block's depth).
        const XorPattern& p = *xor_;
        const std::uint32_t tx = x + (m.tail.has_value() ? m.tail->x : 0u);
        const std::uint32_t ty = y + (m.tail.has_value() ? m.tail->y : 0u);
        const std::uint64_t blocks = std::uint64_t{y / block[1]} * (m.pitch / block[0]) + x / block[0];
        const std::uint32_t inside =
            p.axes[0][tx & p.mask[0]] ^ p.axes[1][ty & p.mask[1]] ^ p.axes[2][z & p.mask[2]] ^ xor_bits_;
        return base + (blocks << log2) + inside;
    }
    const Pattern& p = *pattern_;
    // In the tail the pattern of the shifted position gives the mip's offset inside the tail block.
    const std::uint32_t ty = y + (m.tail.has_value() ? m.tail->y : 0u);
    const std::uint32_t tx = x + (m.tail.has_value() ? m.tail->x : 0u);
    const std::uint64_t blocks = std::uint64_t{ty / block[1]} * (m.pitch / block[0]);
    const std::uint64_t row = (blocks << log2) + (p[1][ty % block[1]] | p[2][inner]);
    const std::uint64_t column = (std::uint64_t{tx / block[0]} << log2) + p[0][tx % block[0]];
    return base + row + column;
}

std::uint64_t Layout::row_part(const Mip& m, std::uint32_t y, std::uint32_t inner) const noexcept {
    const auto log2 = static_cast<std::uint32_t>(std::countr_zero(alignment));
    const Pattern& p = *pattern_;
    const std::uint32_t ty = y + (m.tail.has_value() ? m.tail->y : 0u);
    const std::uint64_t blocks = std::uint64_t{ty / block[1]} * (m.pitch / block[0]);
    return (blocks << log2) + (p[1][ty % block[1]] | p[2][inner]);
}

std::uint64_t Layout::column_part(const Mip& m, std::uint32_t x) const noexcept {
    const auto log2 = static_cast<std::uint32_t>(std::countr_zero(alignment));
    const std::uint32_t tx = x + (m.tail.has_value() ? m.tail->x : 0u);
    return (std::uint64_t{tx / block[0]} << log2) + (*pattern_)[0][tx % block[0]];
}

std::uint32_t Layout::subresource_depth(std::uint32_t mip) const noexcept {
    return mip < mips.size() ? mips[mip].depth : 0u;
}

std::uint64_t Layout::bytes_from(std::uint32_t first) const noexcept {
    if (first == 0u || slices != 1u || thick || desc.dimension == Dimension::Tex3d || desc.samples != 1u ||
        first >= mips.size()) {
        return size;
    }
    std::uint64_t most = 0;
    for (std::size_t i = first; i < mips.size(); ++i) {
        const Mip& m = mips[i];
        const std::uint64_t end =
            m.tail.has_value() ? alignment : m.offset + std::uint64_t{m.pitch} * m.rows * desc.element_bytes;
        most = std::max(most, end);
    }
    return std::min(most, size);
}

std::expected<void, LayoutError> Layout::detile(std::span<const std::uint8_t> tiled, std::uint32_t mip,
                                                std::uint32_t slice, std::span<std::uint8_t> linear,
                                                std::size_t row_pitch, std::size_t depth_pitch) const {
    return walk<true>(tiled.data(), tiled.size(), linear.data(), linear.size(), mip, slice, row_pitch, depth_pitch);
}

std::expected<void, LayoutError> Layout::tile(std::span<std::uint8_t> tiled, std::uint32_t mip, std::uint32_t slice,
                                              std::span<const std::uint8_t> linear, std::size_t row_pitch,
                                              std::size_t depth_pitch) const {
    return walk<false>(linear.data(), linear.size(), tiled.data(), tiled.size(), mip, slice, row_pitch, depth_pitch);
}

// texture.rs `walk`: the row and depth add one common base to every column, so the same contiguous runs of a
// row (tiled offset, linear offset, length) repeat on every row, mip tails included.
template <bool Detile>
std::expected<void, LayoutError> Layout::walk(const std::uint8_t* src, std::size_t src_len, std::uint8_t* dst,
                                              std::size_t dst_len, std::uint32_t mip, std::uint32_t slice,
                                              std::size_t row_pitch, std::size_t depth_pitch) const {
    if (mip >= mips.size()) {
        return std::unexpected(LayoutError::Invalid);
    }
    const Mip& m = mips[mip];
    const std::uint32_t depth = m.depth;
    std::uint32_t first = slice;
    if (desc.dimension == Dimension::Tex3d) {
        if (slice != 0u) {
            return std::unexpected(LayoutError::Invalid);
        }
        first = 0u;
    }
    if (first >= slices) {
        return std::unexpected(LayoutError::Invalid);
    }
    if (!addressable()) {
        return std::unexpected(LayoutError::Unsupported);
    }
    const std::size_t n = desc.element_bytes;
    const std::size_t bytes = std::size_t{m.width} * n;
    const auto mul_add = [](std::size_t count, std::size_t pitch, std::size_t plus) -> std::optional<std::size_t> {
        if (pitch != 0u && count > (SIZE_MAX - plus) / pitch) {
            return std::nullopt;
        }
        return count * pitch + plus;
    };
    const auto slice_bytes = mul_add(std::size_t{m.height} - 1u, row_pitch, bytes);
    if (!slice_bytes.has_value() || (depth > 1u && depth_pitch < *slice_bytes)) {
        return std::unexpected(LayoutError::TooSmall);
    }
    const auto need = mul_add(std::size_t{depth} - 1u, depth_pitch, *slice_bytes);
    const std::size_t tiled_len = Detile ? src_len : dst_len;
    const std::size_t linear_len = Detile ? dst_len : src_len;
    const std::uint64_t tiled_need = Detile ? bytes_from(mip) : size;
    if (!need.has_value() || tiled_len < tiled_need || linear_len < *need || row_pitch < bytes) {
        return std::unexpected(LayoutError::TooSmall);
    }
    if (xor_ != nullptr) {
        return walk_xor<Detile>(src, src_len, dst, dst_len, m, first, row_pitch, depth_pitch);
    }
    const bool is_linear = desc.swizzle == kLinear;
    struct Run {
        std::size_t tiled;
        std::size_t linear;
        std::size_t len;
    };
    std::vector<Run> runs;
    if (!is_linear) {
        std::size_t first_linear = 0;
        auto first_tiled = static_cast<std::size_t>(column_part(m, 0u));
        for (std::uint32_t x = 1; x < m.width; ++x) {
            const auto at_tiled = static_cast<std::size_t>(column_part(m, x));
            const std::size_t at = std::size_t{x} * n;
            if (at_tiled != first_tiled + (at - first_linear)) {
                runs.push_back(Run{first_tiled, first_linear, at - first_linear});
                first_tiled = at_tiled;
                first_linear = at;
            }
        }
        runs.push_back(Run{first_tiled, first_linear, bytes - first_linear});
    }
    // Every run is checked against both buffers before anything is written (the checks above bound them
    // already; this keeps a layout error from ever writing outside the caller's memory).
    const auto copy = [&](std::size_t tiled_at, std::size_t linear_at, std::size_t len) {
        const std::size_t from = Detile ? tiled_at : linear_at;
        const std::size_t to = Detile ? linear_at : tiled_at;
        std::memcpy(dst + to, src + from, len);
    };
    const auto fits = [&](std::size_t tiled_at, std::size_t linear_at, std::size_t len) {
        return tiled_at <= tiled_len && len <= tiled_len - tiled_at && linear_at <= linear_len &&
               len <= linear_len - linear_at;
    };
    for (int pass = 0; pass < 2; ++pass) {
        for (std::uint32_t z = 0; z < depth; ++z) {
            const std::uint32_t s = thick ? (first + z) / block[2] : first + z;
            const std::uint32_t inner = thick ? (first + z) % block[2] : 0u;
            const std::uint64_t base = std::uint64_t{s} * slice_size + m.offset;
            for (std::uint32_t y = 0; y < m.height; ++y) {
                const std::size_t linear_row = std::size_t{z} * depth_pitch + std::size_t{y} * row_pitch;
                if (is_linear) {
                    const auto tiled_row = static_cast<std::size_t>(base + std::uint64_t{y} * m.pitch * n);
                    if (pass == 0 && !fits(tiled_row, linear_row, bytes)) {
                        return std::unexpected(LayoutError::TooSmall);
                    }
                    if (pass == 1) {
                        copy(tiled_row, linear_row, bytes);
                    }
                    continue;
                }
                const auto tiled_row = static_cast<std::size_t>(base + row_part(m, y, inner));
                for (const Run& r : runs) {
                    if (pass == 0 && !fits(tiled_row + r.tiled, linear_row + r.linear, r.len)) {
                        return std::unexpected(LayoutError::TooSmall);
                    }
                    if (pass == 1) {
                        copy(tiled_row + r.tiled, linear_row + r.linear, r.len);
                    }
                }
            }
        }
    }
    return {};
}

// The XOR modes: a row's columns XOR one row value in, so no run of a row repeats on the next; each element is
// placed by itself (offset() split into a column part, computed once, and a row part).
template <bool Detile>
std::expected<void, LayoutError> Layout::walk_xor(const std::uint8_t* src, std::size_t src_len, std::uint8_t* dst,
                                                  std::size_t dst_len, const Mip& m, std::uint32_t first,
                                                  std::size_t row_pitch, std::size_t depth_pitch) const {
    const XorPattern& p = *xor_;
    const std::size_t n = desc.element_bytes;
    const std::size_t tiled_len = Detile ? src_len : dst_len;
    const std::size_t linear_len = Detile ? dst_len : src_len;
    const auto log2 = static_cast<std::uint32_t>(std::countr_zero(alignment));
    const std::uint32_t tail_x = m.tail.has_value() ? m.tail->x : 0u;
    const std::uint32_t tail_y = m.tail.has_value() ? m.tail->y : 0u;
    std::vector<std::uint64_t> column_block(m.width);
    std::vector<std::uint32_t> column_bits(m.width);
    for (std::uint32_t x = 0; x < m.width; ++x) {
        column_block[x] = std::uint64_t{x / block[0]} << log2;
        column_bits[x] = p.axes[0][(x + tail_x) & p.mask[0]];
    }
    const std::uint64_t row_blocks = m.pitch / block[0];
    for (int pass = 0; pass < 2; ++pass) {
        for (std::uint32_t z = 0; z < m.depth; ++z) {
            const std::uint32_t at_z = first + z;
            const std::uint32_t s = thick ? at_z / block[2] : at_z;
            const std::uint64_t base = std::uint64_t{s} * slice_size + m.offset;
            for (std::uint32_t y = 0; y < m.height; ++y) {
                const std::uint32_t row_bits =
                    p.axes[1][(y + tail_y) & p.mask[1]] ^ p.axes[2][at_z & p.mask[2]] ^ xor_bits_;
                const std::uint64_t row_base = base + ((std::uint64_t{y / block[1]} * row_blocks) << log2);
                const std::size_t linear_row = std::size_t{z} * depth_pitch + std::size_t{y} * row_pitch;
                for (std::uint32_t x = 0; x < m.width; ++x) {
                    const std::uint64_t at = row_base + column_block[x] + (column_bits[x] ^ row_bits);
                    const std::size_t linear_at = linear_row + std::size_t{x} * n;
                    if (pass == 0) {
                        if (at > tiled_len || n > tiled_len - at || linear_at > linear_len || n > linear_len - linear_at) {
                            return std::unexpected(LayoutError::TooSmall);
                        }
                        continue;
                    }
                    const auto tiled_at = static_cast<std::size_t>(at);
                    std::memcpy(dst + (Detile ? linear_at : tiled_at), src + (Detile ? tiled_at : linear_at), n);
                }
            }
        }
    }
    return {};
}

std::optional<Format> format(std::uint32_t f) noexcept {
    const auto in = [f](std::uint32_t lo, std::uint32_t hi) noexcept { return f >= lo && f <= hi; };
    if (in(1u, 4u)) {
        return Format{16u, 1u, false};
    }
    if (in(9u, 18u)) {
        return Format{8u, 1u, false};
    }
    if (in(19u, 22u) || in(44u, 47u)) {
        return Format{4u, 1u, true};
    }
    if (in(23u, 43u) || f == 67u || in(87u, 93u) || f == 116u || f == 117u || f == 189u || f == 191u) {
        return Format{4u, 1u, false};
    }
    if (in(48u, 59u) || f == 85u || f == 86u || f == 115u) {
        return Format{2u, 1u, false};
    }
    if (in(118u, 120u)) {
        return Format{2u, 1u, true};
    }
    if (in(60u, 65u) || f == 190u) {
        return Format{1u, 1u, false};
    }
    if (in(70u, 72u) || in(79u, 81u)) {
        return Format{8u, 4u, false};
    }
    if (in(73u, 78u) || in(82u, 84u) || in(94u, 99u)) {
        return Format{16u, 4u, false};
    }
    return std::nullopt;
}

std::expected<Texture, LayoutError> make_texture(const TextureDesc& desc) {
    const auto f = format(desc.format);
    if (!f.has_value()) {
        return std::unexpected(LayoutError::Invalid);
    }
    const std::uint32_t depth3d = desc.dimension == Dimension::Tex3d ? desc.depth_or_array : 1u;
    const std::uint32_t mips =
        desc.mips != 0u ? desc.mips
                        : static_cast<std::uint32_t>(std::bit_width(std::max({desc.width, desc.height, depth3d, 1u})));
    if (!f->stencil && desc.pipe_bank_xor[1].has_value()) {
        return std::unexpected(LayoutError::Invalid);  // a stencil plane's XOR for a format without one
    }
    const auto plane = [&](std::uint32_t bytes, std::size_t index) {
        return Desc{.dimension = desc.dimension,
                    .width = desc.width,
                    .height = desc.height,
                    .depth = desc.depth_or_array,
                    .mips = mips,
                    .element_bytes = bytes,
                    .block = f->block,
                    .samples = std::max(desc.samples, 1u),
                    .swizzle = desc.swizzle,
                    .pipes = desc.pipes,
                    .pipe_bank_xor = desc.pipe_bank_xor[index]};
    };
    Texture t;
    auto first = Layout::make(plane(f->element_bytes, 0u));
    if (!first.has_value()) {
        return std::unexpected(first.error());
    }
    t.planes.push_back(Plane{.offset = 0u, .stencil = false, .layout = std::move(*first)});
    if (f->stencil) {
        auto stencil = Layout::make(plane(1u, 1u));
        if (!stencil.has_value()) {
            return std::unexpected(stencil.error());
        }
        const std::uint64_t a = stencil->alignment;
        const std::uint64_t offset = (t.planes[0].layout.size + a - 1u) / a * a;
        t.planes.push_back(Plane{.offset = offset, .stencil = true, .layout = std::move(*stencil)});
    }
    const Plane& last = t.planes.back();
    t.size = last.offset + last.layout.size;
    t.alignment = 1u;
    for (const Plane& p : t.planes) {
        t.alignment = std::max(t.alignment, p.layout.alignment);
    }
    return t;
}

std::uint64_t contents_hash(std::span<const std::uint8_t> bytes) noexcept {
    const std::uint8_t* const p = bytes.data();
    const std::size_t n = bytes.size();
    std::uint64_t h = 0xcbf29ce484222325ull ^ n;
    std::size_t i = 0;
    for (; i + 8u <= n; i += 8u) {
        std::uint64_t w = 0;
        std::memcpy(&w, p + i, 8u);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29u;
    }
    for (; i < n; ++i) {
        h = (h ^ p[i]) * 0x100000001b3ull;
    }
    return h ^ (h >> 32u);
}

}  // namespace pz::graphics::console_texture
