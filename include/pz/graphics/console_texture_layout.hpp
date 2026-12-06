// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-064: texture layouts of the console GPU (RDNA2, GFX10.3) - a texture's size and alignment, where
// each mip and array slice starts, and the byte address of each element - as a console title asks the
// console for them (the device's resource allocation info, the texture layout library xg_xs.dll).
//
// Adapted from ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-formats/src/texture.rs), whose
// algorithm follows AMD's address library (addrlib) as shipped in Mesa under src/amd/addrlib (block
// dimensions, mip placement and mip tails from gfx10addrlib.cpp / addrlib2.cpp, the 256-byte micro tile
// patterns from gfx10SwizzlePattern.h, RB+ tables). addrlib carries this notice:
//
//   Copyright (C) 2007-2026 Advanced Micro Devices, Inc. All rights reserved.
//   SPDX-License-Identifier: MIT
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
//   associated documentation files (the "Software"), to deal in the Software without restriction,
//   including without limitation the rights to use, copy, modify, merge, publish, distribute,
//   sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions: the above copyright notice and this
//   permission notice shall be included in all copies or substantial portions of the Software. THE
//   SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.
//
// Units: an element is a texel, or a 4x4 block of a block-compressed format. Mips of one array slice (or
// of one depth slab of a thick 3D texture) are stored together, smallest first: the mip tail (the small
// mips sharing one block) at offset 0, mip 0 last.
//
// Copies between linear rows and a texture's tiled memory (tile() / detile(), texture.rs `tile`, `detile`,
// `walk`) work for every addressable layout.
//
// Pipe / bank XOR modes (_T, _X: 17, 18, 21 to 27, which include the default render target and depth /
// stencil modes). Their sizes, mips and tails are those of the other modes (Gfx10Lib::
// ComputeSurfaceInfoMacroTiled does not read the pipe configuration). Their addresses XOR coordinate bits into
// the pipe and bank bits of a block by the GPU's pipe / packer configuration (GB_ADDR_CONFIG NUM_PIPES and
// NUM_PKRS), and XOR the surface's base pipe / bank XOR into address bits 8 and up. Both are inputs of every
// such layout (Desc::pipes, Desc::pipe_bank_xor): nothing here picks a configuration or a console. AMD's addrlib
// (MIT; PAL commit c5e8000, src/core/imported/addrlib: gfx10addrlib.cpp Gfx10Lib::GetSwizzlePatternInfo,
// ComputeSurfaceAddrFromCoordMacroTiled, HwlInitGlobalParams, GetBankXorBits; the RB+ tables of
// gfx10SwizzlePattern.h in src/graphics/console_texture_xor_patterns.hpp) gives each of them, single-sampled,
// for every RB+ configuration it has a table row for (valid_rb_plus()):
//   address = slice * slice size + mip offset + block index * block size
//             + (pattern(x + tail x, y + tail y, z) ^ ((pipe_bank_xor & pipe_bank_xor_mask()) << 8 & block mask))
// with the block index from the untranslated (x, y), z the array slice (2D), the depth slice (3D), and the
// pattern of address bit i the XOR of the coordinate bits its table entry names (bits of x and y above the
// block's own take part). Addressed that way: 1D / 2D in 4 KiB S_X, D_X and 64 KiB S_T, D_T, S_X, D_X, R_X,
// Z_X; 3D in 64 KiB R_X, Z_X (thin, the 2D patterns), 4 KiB S_X, 64 KiB S_X, S_T (thick) and 64 KiB D_X
// (thick; 8- and 16-byte elements only with 1 or 2 pipes). The pipe / packer configuration of the console GPUs is not stated by any
// source this project may use, so no table here maps a console to one (a recorded gap); without
// Desc::pipes and Desc::pipe_bank_xor a XOR layout keeps its sizes and answers Unsupported.
// The base pipe / bank XOR: addrlib's Gfx10Lib::HwlComputePipeBankXor derives it from a driver-chosen surface
// index (no pipe bits; bank bits from a rotation table, shifted above the pipe bits), and it reaches the
// hardware in the low bits of the descriptor's base address. The console's value is whatever the console
// runtime chose for the surface; it is an input here, never derived.
//
// Not here (Unsupported, or Invalid where addrlib refuses the description): 4 KiB R_X (addrlib has no GFX10
// pattern for it), 3D 64 KiB D_X with 8- or 16-byte elements under 4 pipes or more (addrlib has no address
// equation: more than three terms a bit), multisampled addresses in every mode (the sample bits of the 2/4/8xaa patterns and the
// FMASK layout are not ported), layout value 3 (64 KiB standard swizzle; layout_mode() has no mode for it),
// the bank rotation bits 12 to 15 of a layout value (what they hold is not established here), compression
// metadata planes (HTILE, CMASK, FMASK, DCC: no layout here has them, and nothing places them in a title's
// memory), the placement of a depth texture's stencil plane relative to its depth plane in XOR modes beyond
// the one rule make_texture() keeps for every mode (a driver's choice, not addrlib's), pipe interleaves other
// than 256 bytes (addrlib's patterns assume it), 96-bit, 1-bit, packed 4:2:2 and video formats (format() has
// none).

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

namespace pz::graphics::console_texture {

// Swizzle modes by their hardware number (addrlib's ADDR_SW_* order).
inline constexpr std::uint32_t kLinear = 0u;
inline constexpr std::uint32_t kSw256BS = 1u;
inline constexpr std::uint32_t kSw256BD = 2u;
inline constexpr std::uint32_t kSw4KBS = 5u;
inline constexpr std::uint32_t kSw4KBD = 6u;
inline constexpr std::uint32_t kSw64KBS = 9u;
inline constexpr std::uint32_t kSw64KBD = 10u;
inline constexpr std::uint32_t kSw64KBST = 17u;
inline constexpr std::uint32_t kSw64KBDT = 18u;
inline constexpr std::uint32_t kSw4KBSX = 21u;
inline constexpr std::uint32_t kSw4KBDX = 22u;
inline constexpr std::uint32_t kSw4KBRX = 23u;
inline constexpr std::uint32_t kSw64KBZX = 24u;
inline constexpr std::uint32_t kSw64KBSX = 25u;
inline constexpr std::uint32_t kSw64KBDX = 26u;
inline constexpr std::uint32_t kSw64KBRX = 27u;

// The swizzle mode in a console texture layout value (D3D12_RESOURCE_DESC::Layout on the console):
// 0x100 plus the mode, with a bank rotation in bits 12 to 15 (render targets only; left out). nullopt for
// every other value (0 to 3: the library's pick, row major, 64 KiB undefined or standard swizzle).
[[nodiscard]] std::optional<std::uint32_t> layout_mode(std::uint32_t layout) noexcept;

// log2 of the block size in bytes (0 for linear); nullopt for modes GFX10 does not have.
[[nodiscard]] std::optional<std::uint32_t> block_log2(std::uint32_t mode) noexcept;

// Pipe and bank XOR modes (_T, _X): their addresses depend on the GPU's pipe configuration.
[[nodiscard]] constexpr bool is_xor(std::uint32_t mode) noexcept {
    return mode >= 16u;
}

// A GPU's pipe and packer configuration (GB_ADDR_CONFIG NUM_PIPES and NUM_PKRS), log2.
struct PipeConfig {
    std::uint32_t pipes_log2{0};
    std::uint32_t packers_log2{0};
    [[nodiscard]] bool operator==(const PipeConfig&) const noexcept = default;
};

// The RB+ configurations addrlib has XOR patterns for: at most 64 pipes and 32 packers, packers <= pipes <=
// packers * 4 (17 configurations over its 15 table row groups: 1 or 2 packers share rows).
[[nodiscard]] constexpr bool valid_rb_plus(PipeConfig c) noexcept {
    return c.pipes_log2 <= 6u && c.packers_log2 <= 5u && c.packers_log2 <= c.pipes_log2 &&
           c.pipes_log2 - c.packers_log2 <= 2u;
}

// The bits of a base pipe / bank XOR that mode `mode` takes under configuration `c` (addrlib's pipe mask |
// bank mask, in units of 256 bytes: log2 pipes pipe bits, then, past 2 column bits, up to 4 bank bits the block
// has room for; only those landing inside the block); 0 for the modes without XOR and for an invalid
// configuration.
[[nodiscard]] std::uint32_t pipe_bank_xor_mask(std::uint32_t mode, PipeConfig c) noexcept;

// The bits of a base pipe / bank XOR that any XOR mode takes under configuration `c`: the mask of the 64 KiB modes
// (pipe_bank_xor_mask() of a 4 KiB mode is a subset of it); 0 for an invalid configuration. A value supplied once
// for every layout (a diagnostic setting) is checked against this; each layout still against its own mode's mask.
[[nodiscard]] constexpr std::uint32_t widest_pipe_bank_xor_mask(PipeConfig c) noexcept {
    if (!valid_rb_plus(c)) {
        return 0u;
    }
    // pipe_bank_xor_mask() of a 64 KiB block: 8 bits past the 256-byte interleave, at most 4 bank bits.
    const std::uint32_t room = 16u - 8u - 2u;  // block bits past the interleave and the 2 column bits
    const std::uint32_t bank_bits = room > c.pipes_log2 ? (room - c.pipes_log2 < 4u ? room - c.pipes_log2 : 4u) : 0u;
    const std::uint32_t pipe_mask = (1u << c.pipes_log2) - 1u;
    const std::uint32_t bank_mask = ((1u << bank_bits) - 1u) << (c.pipes_log2 + 2u);
    return (pipe_mask | bank_mask) & 0xffu;
}

enum class Dimension : std::uint8_t { Tex1d, Tex2d, Tex3d };

enum class LayoutError : std::uint8_t {
    Invalid,      // the description makes no texture, or a coordinate lies outside it
    Unsupported,  // a valid layout whose addressing is not implemented here
    TooSmall,     // a copy's tiled or linear memory (or its row / depth pitch) cannot hold the subresource
};

// One plane of a texture.
struct Desc {
    Dimension dimension{Dimension::Tex2d};
    std::uint32_t width{0};  // texels
    std::uint32_t height{0};
    std::uint32_t depth{0};  // depth of a 3D texture, else the array size
    std::uint32_t mips{0};
    std::uint32_t element_bytes{0};  // 1, 2, 4, 8 or 16
    std::uint32_t block{1};          // texels per element side: 1, or 4 for block compression
    std::uint32_t samples{1};        // 1, 2, 4 or 8
    std::uint32_t swizzle{kLinear};
    // XOR modes only (see the top of this file): the GPU's configuration (valid_rb_plus()) and the surface's
    // base pipe / bank XOR (bits of pipe_bank_xor_mask() only; a value for a mode without XOR must be 0, and
    // one without `pipes` is Invalid). A XOR layout lacking either is not addressable.
    std::optional<PipeConfig> pipes{};
    std::optional<std::uint32_t> pipe_bank_xor{};
};

struct Tail {
    std::uint32_t offset{0};  // byte offset inside the tail block
    std::uint32_t x{0};       // element position the mip starts at inside it
    std::uint32_t y{0};
    [[nodiscard]] bool operator==(const Tail&) const noexcept = default;
};

// Where one mip lives inside a slice.
struct Mip {
    std::uint32_t width{0};  // elements (depth 1 unless the texture is 3D)
    std::uint32_t height{0};
    std::uint32_t depth{0};
    std::uint32_t pitch{0};  // padded size in elements: whole blocks, or the tail's share of one
    std::uint32_t rows{0};
    std::uint32_t depth_pitch{0};
    std::uint64_t offset{0};     // byte offset of its first block in the slice (0 in the tail)
    std::optional<Tail> tail{};  // in the mip tail
};

struct XorPattern;

class Layout {
public:
    // Invalid for a description that makes no texture: zero or more than 16384 texels a side, a bad
    // element size, more than 16 mips, a mode the dimension cannot use, multisampling other than 2D
    // single-mip tiled, a configuration addrlib has no RB+ patterns for, a pipe / bank XOR outside its mask.
    [[nodiscard]] static std::expected<Layout, LayoutError> make(const Desc& desc);

    Desc desc{};
    std::array<std::uint32_t, 3> block{};  // block dimensions in elements (linear: pitch alignment, 1, 1)
    bool thick{false};                     // 3D blocks span block[2] depth slices
    std::uint32_t slices{0};               // array slices, depth slabs (thick), or depth slices
    std::uint64_t slice_size{0};           // bytes of one slice: its whole mip chain
    std::uint64_t size{0};
    std::uint64_t alignment{0};
    std::uint32_t first_tail_mip{0};  // mips.size() without a tail
    std::vector<Mip> mips;

    // Whether offset() and the copies work: single-sampled linear and modes without pipe or bank XOR, and the XOR
    // modes addrlib addresses (top of this file) given Desc::pipes and Desc::pipe_bank_xor.
    [[nodiscard]] bool addressable() const noexcept;
    // Byte offset of element (x, y) of mip `mip` in array slice or depth slice `z`.
    [[nodiscard]] std::expected<std::uint64_t, LayoutError> offset(std::uint32_t mip, std::uint32_t x, std::uint32_t y,
                                                                    std::uint32_t z) const noexcept;

    // Depth slices a subresource of mip `mip` covers: the mip's depth for 3D textures, else 1; 0 past the
    // last mip.
    [[nodiscard]] std::uint32_t subresource_depth(std::uint32_t mip) const noexcept;
    // The bytes from the layout's start that mip `first` and the smaller ones take (smaller mips lie nearer
    // the start, so a title streaming textures may hold only those); the whole size where slices follow
    // each other, for 3D and multisampled layouts and for mip 0.
    [[nodiscard]] std::uint64_t bytes_from(std::uint32_t first) const noexcept;

    // Copies one subresource - mip `mip` of array slice `slice` (3D: every depth slice of the mip, `slice` 0)
    // - out of tiled memory (at least bytes_from(mip) bytes) into linear rows `row_pitch` bytes apart, depth
    // slices `depth_pitch` apart. Nothing is written when the answer is an error.
    [[nodiscard]] std::expected<void, LayoutError> detile(std::span<const std::uint8_t> tiled, std::uint32_t mip,
                                                          std::uint32_t slice, std::span<std::uint8_t> linear,
                                                          std::size_t row_pitch, std::size_t depth_pitch) const;
    // The reverse: linear rows into tiled memory (at least `size` bytes).
    [[nodiscard]] std::expected<void, LayoutError> tile(std::span<std::uint8_t> tiled, std::uint32_t mip,
                                                        std::uint32_t slice, std::span<const std::uint8_t> linear,
                                                        std::size_t row_pitch, std::size_t depth_pitch) const;

private:
    [[nodiscard]] std::uint64_t row_part(const Mip& m, std::uint32_t y, std::uint32_t inner) const noexcept;
    [[nodiscard]] std::uint64_t column_part(const Mip& m, std::uint32_t x) const noexcept;
    template <bool Detile>
    [[nodiscard]] std::expected<void, LayoutError> walk(const std::uint8_t* src, std::size_t src_len, std::uint8_t* dst,
                                                        std::size_t dst_len, std::uint32_t mip, std::uint32_t slice,
                                                        std::size_t row_pitch, std::size_t depth_pitch) const;
    template <bool Detile>
    [[nodiscard]] std::expected<void, LayoutError> walk_xor(const std::uint8_t* src, std::size_t src_len,
                                                            std::uint8_t* dst, std::size_t dst_len, const Mip& m,
                                                            std::uint32_t first, std::size_t row_pitch,
                                                            std::size_t depth_pitch) const;

    // For each axis, the byte offset inside a block of each coordinate; null for linear and XOR modes.
    const std::array<std::vector<std::uint32_t>, 3>* pattern_{nullptr};
    // XOR modes: for each axis, the bits inside a block each coordinate XORs in; null unless addressable.
    const XorPattern* xor_{nullptr};
    std::uint32_t xor_bits_{0};  // the base pipe / bank XOR, placed in the block
};

struct Format {
    std::uint32_t element_bytes{0};
    std::uint32_t block{1};
    bool stencil{false};  // a depth format with a stencil plane
};

// By DXGI format number (and the console's own 189 to 191). nullopt for 96-bit, 1-bit, packed 4:2:2 and
// video formats.
[[nodiscard]] std::optional<Format> format(std::uint32_t dxgi) noexcept;

// A texture as the console allocates it: a D3D12-style description with a swizzle mode.
struct TextureDesc {
    Dimension dimension{Dimension::Tex2d};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t depth_or_array{0};
    std::uint32_t mips{0};  // 0: the full chain
    std::uint32_t format{0};
    std::uint32_t samples{1};
    std::uint32_t swizzle{kLinear};
    // XOR modes (Desc::pipes, Desc::pipe_bank_xor): the configuration, and each plane's own base pipe / bank XOR
    // (depth or colour, then stencil).
    std::optional<PipeConfig> pipes{};
    std::array<std::optional<std::uint32_t>, 2> pipe_bank_xor{};
};

struct Plane {
    std::uint64_t offset{0};  // from the start of the texture
    bool stencil{false};
    Layout layout{};
};

// Every data plane of a texture (depth, then stencil), placed one after the other.
struct Texture {
    std::vector<Plane> planes;
    std::uint64_t size{0};
    std::uint64_t alignment{0};
};

[[nodiscard]] std::expected<Texture, LayoutError> make_texture(const TextureDesc& desc);

// The change detection of a texture's memory the title fills (the console runtime's upload of title textures;
// ReVIctory texture.rs: memory that is not watched is hashed whole at each submission). A 64-bit FNV-style
// hash of every byte, 8 at a time.
[[nodiscard]] std::uint64_t contents_hash(std::span<const std::uint8_t> bytes) noexcept;

}  // namespace pz::graphics::console_texture
