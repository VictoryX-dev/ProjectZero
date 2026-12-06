// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: console texture layouts (pz/graphics/console_texture_layout.hpp). The expected values are the
// ones ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-formats/src/texture.rs) checks its
// layouts against: sizes, first tail mips and address hashes computed with AMD's addrlib (Mesa
// src/amd/addrlib at ed09d38, Navi 21 settings, no pipe-bank XOR), and hand-checked addresses. The pipe / bank
// XOR modes are checked against addresses derived by hand from addrlib's tables and address function (PAL
// c5e8000; the derivation is next to the test) and for self-consistency in every RB+ configuration; no address
// here comes from a console.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "pz/graphics/console_texture_layout.hpp"

namespace {

using namespace pz::graphics::console_texture;

Desc desc2d(std::uint32_t w, std::uint32_t h, std::uint32_t mips, std::uint32_t bpe, std::uint32_t swizzle) {
    return Desc{.dimension = Dimension::Tex2d,
                .width = w,
                .height = h,
                .depth = 1u,
                .mips = mips,
                .element_bytes = bpe,
                .block = 1u,
                .samples = 1u,
                .swizzle = swizzle};
}

// A layout in a pipe / bank XOR mode with its configuration and base pipe / bank XOR.
Desc xor2d(std::uint32_t w, std::uint32_t h, std::uint32_t mips, std::uint32_t bpe, std::uint32_t swizzle,
           PipeConfig pipes, std::uint32_t pipe_bank_xor) {
    Desc d = desc2d(w, h, mips, bpe, swizzle);
    d.pipes = pipes;
    d.pipe_bank_xor = pipe_bank_xor;
    return d;
}

Layout make(const Desc& d) {
    auto l = Layout::make(d);
    EXPECT_TRUE(l.has_value());
    return l.has_value() ? *l : Layout{};
}

TEST(ConsoleTextureLayout, ModesInLayoutValues) {
    EXPECT_EQ(layout_mode(0x100u), 0u);
    EXPECT_EQ(layout_mode(0x11bu), 0x1bu);
    EXPECT_EQ(layout_mode(0x311bu), 0x1bu);
    EXPECT_EQ(layout_mode(0xf118u), 0x18u);
    for (const std::uint32_t no : {0u, 1u, 2u, 3u, 0x1bu, 0x200u, 0x1011bu, 0x31bu}) {
        EXPECT_FALSE(layout_mode(no).has_value()) << no;
    }
    EXPECT_TRUE(format(189u).has_value());
    EXPECT_TRUE(format(191u).has_value());
    EXPECT_EQ(format(190u)->element_bytes, 1u);
    EXPECT_FALSE(format(6u).has_value());  // 96-bit
}

TEST(ConsoleTextureLayout, LinearLayoutsRequireOneSample) {
    const Desc linear = desc2d(256u, 256u, 1u, 4u, kLinear);
    const Layout single = make(linear);
    EXPECT_TRUE(single.addressable());
    EXPECT_EQ(single.size, 256u * 256u * 4u);
    for (const std::uint32_t samples : {2u, 4u, 8u}) {
        Desc ms = linear;
        ms.samples = samples;
        EXPECT_EQ(Layout::make(ms).error(), LayoutError::Invalid);
        ms.swizzle = kSw64KBRX;
        const Layout tiled = make(ms);
        EXPECT_EQ(tiled.size, single.size * samples);
        EXPECT_FALSE(tiled.addressable());
        EXPECT_EQ(tiled.offset(0u, 0u, 0u, 0u).error(), LayoutError::Unsupported);
    }
}

TEST(ConsoleTextureLayout, ExtentsPastTheHardwareLimitAreInvalid) {
    for (const std::uint32_t swizzle : {kLinear, kSw64KBDX}) {
        const Layout largest = make(desc2d(16384u, 16384u, 15u, 16u, swizzle));
        EXPECT_GE(largest.size, 16384ull * 16384ull * 16ull);
        EXPECT_EQ(Layout::make(desc2d(16385u, 1u, 1u, 16u, swizzle)).error(), LayoutError::Invalid);
        EXPECT_EQ(Layout::make(desc2d(1u, 16385u, 1u, 16u, swizzle)).error(), LayoutError::Invalid);
        EXPECT_EQ(Layout::make(desc2d(UINT32_MAX, UINT32_MAX, 1u, 16u, swizzle)).error(), LayoutError::Invalid);
        Desc deep = desc2d(1u, 1u, 1u, 16u, swizzle);
        deep.depth = UINT32_MAX;
        EXPECT_EQ(Layout::make(deep).error(), LayoutError::Invalid);
    }
    EXPECT_EQ(Layout::make(desc2d(4u, 4u, 1u, 4u, 3u)).error(), LayoutError::Invalid);  // not a GFX10 mode
}

TEST(ConsoleTextureLayout, BlocksHoldTheirSizeInElements) {
    for (const std::uint32_t log2 : {8u, 12u, 16u}) {
        const std::uint32_t swizzle = log2 == 8u ? kSw256BS : log2 == 12u ? kSw4KBS : kSw64KBD;
        for (std::uint32_t e = 0; e < 5u; ++e) {
            const Layout l = make(desc2d(1u, 1u, 1u, 1u << e, swizzle));
            EXPECT_EQ(std::uint64_t{l.block[0]} * l.block[1] * l.block[2] << e, std::uint64_t{1} << log2) << log2 << " " << e;
        }
    }
    const Layout l = make(desc2d(64u, 64u, 1u, 16u, kSw64KBD));
    EXPECT_EQ(l.block[0], 64u);
    EXPECT_EQ(l.block[1], 64u);
    EXPECT_EQ(l.size, 65536u);
    EXPECT_EQ(l.alignment, 65536u);
}

// In a 64 KiB D block of 4-byte elements x bits go to address bits 2, 3, 6, 9, 11, 13, 15 and y bits to
// 4, 5, 7, 8, 10, 12, 14; a 4 KiB S block of 16-byte elements is 16x16 with y first.
TEST(ConsoleTextureLayout, HandCheckedAddresses) {
    const Layout d = make(desc2d(128u, 128u, 1u, 4u, kSw64KBD));
    EXPECT_EQ(d.offset(0u, 1u, 0u, 0u), 1u << 2u);
    EXPECT_EQ(d.offset(0u, 4u, 0u, 0u), 1u << 6u);
    EXPECT_EQ(d.offset(0u, 0u, 4u, 0u), 1u << 7u);
    EXPECT_EQ(d.offset(0u, 0u, 8u, 0u), 1u << 8u);
    EXPECT_EQ(d.offset(0u, 64u, 64u, 0u), (1u << 15u) | (1u << 14u));
    const Layout s = make(desc2d(32u, 32u, 1u, 16u, kSw4KBS));
    EXPECT_EQ(s.block[0], 16u);
    EXPECT_EQ(s.block[1], 16u);
    EXPECT_EQ(s.offset(0u, 0u, 1u, 0u), 1u << 4u);
    EXPECT_EQ(s.offset(0u, 1u, 0u, 0u), 1u << 6u);
    EXPECT_EQ(s.offset(0u, 16u, 0u, 0u), 4096u);
    EXPECT_EQ(s.offset(0u, 0u, 16u, 0u), 8192u);
    EXPECT_EQ(s.offset(0u, 32u, 0u, 0u).error(), LayoutError::Invalid);
}

// A 256x256 BC7 chain in 64 KiB D: one tail block holding mips 1-8, then mip 0; mip 1 sits at x = 32
// elements, 32 KiB into the tail.
TEST(ConsoleTextureLayout, MipTailComesFirst) {
    const Layout l = make(desc2d(64u, 64u, 9u, 16u, kSw64KBD));
    EXPECT_EQ(l.first_tail_mip, 1u);
    EXPECT_EQ(l.size, 2u * 65536u);
    EXPECT_EQ(l.mips[0].offset, 65536u);
    ASSERT_TRUE(l.mips[1].tail.has_value());
    EXPECT_EQ(*l.mips[1].tail, (Tail{.offset = 32768u, .x = 32u, .y = 0u}));
    EXPECT_EQ(l.offset(1u, 0u, 0u, 0u), 32768u);
    // 4 KiB blocks hold fewer tail mips: 16x16 BC7 mips stay outside.
    const Layout k = make(desc2d(64u, 64u, 9u, 16u, kSw4KBS));
    EXPECT_EQ(k.first_tail_mip, 3u);
    EXPECT_EQ(k.mips[2].offset, 4096u);
    EXPECT_EQ(k.mips[1].offset, 8192u);
    EXPECT_EQ(k.mips[0].offset, 8192u + 16384u);
}

// 16x16x64 in 64 KiB S blocks of 32x32x16 is four slabs of one block, each with its own tail.
TEST(ConsoleTextureLayout, DeepVolumesKeepTheirChainInEachSlabsTail) {
    Desc d = desc2d(16u, 16u, 4u, 4u, kSw64KBS);
    d.dimension = Dimension::Tex3d;
    d.depth = 64u;
    const Layout l = make(d);
    EXPECT_EQ(l.block, (std::array<std::uint32_t, 3>{32u, 32u, 16u}));
    EXPECT_EQ(l.first_tail_mip, 0u);
    EXPECT_EQ(l.size, 4u * 65536u);
    struct Case {
        std::uint32_t mip, x, y, z;
        std::uint64_t address;
    };
    for (const Case c : {Case{0, 0, 0, 0, 32768}, Case{0, 0, 0, 15, 42128}, Case{0, 0, 0, 16, 65536 + 32768},
                         Case{0, 15, 15, 63, 3 * 65536 + 49148}, Case{1, 0, 0, 0, 16384}, Case{1, 0, 0, 16, 65536 + 16384},
                         Case{1, 0, 0, 31, 65536 + 25744}, Case{2, 0, 0, 0, 4096}, Case{3, 1, 1, 7, 3740}}) {
        EXPECT_EQ(l.offset(c.mip, c.x, c.y, c.z), c.address) << c.mip << " " << c.x << " " << c.y << " " << c.z;
    }
}

// addrlib's surface size, first mip in the tail and an FNV-1a hash of the address of every element (mips
// in order, then slices, rows and columns; 8 little-endian bytes each).
TEST(ConsoleTextureLayout, LayoutsMatchAddrlib) {
    struct Case {
        std::uint32_t swizzle;
        Dimension dimension;
        std::uint32_t bpe, block, w, h, d, mips;
        std::uint64_t size;
        std::uint32_t first_tail;
        std::uint64_t hash;
    };
    using enum Dimension;
    const Case cases[] = {
        {kSw256BS, Tex2d, 1, 1, 83, 31, 1, 6, 5120, 6, 0x435e9cad96ffdd81ull},
        {kSw256BD, Tex2d, 16, 4, 109, 71, 1, 6, 13824, 6, 0xbc2bb84fc5287cb3ull},
        {kSw4KBS, Tex2d, 8, 1, 250, 175, 1, 8, 495616, 4, 0x1e8772404dcdc56eull},
        {kSw4KBS, Tex2d, 16, 1, 70, 70, 3, 4, 479232, 4, 0xf9486d1d511cd75cull},
        {kSw4KBD, Tex2d, 1, 1, 33, 17, 1, 6, 8192, 1, 0xaae10e3f15a1892eull},
        {kSw64KBS, Tex2d, 2, 1, 40, 9, 1, 3, 65536, 0, 0xf7a37fe641c2d565ull},
        {kSw64KBS, Tex2d, 4, 1, 100, 60, 6, 7, 786432, 1, 0xe6b750a0b65e09a3ull},
        {kSw64KBS, Tex2d, 8, 1, 65, 33, 1, 7, 131072, 1, 0xdf0a7ddb9b9341eeull},
        {kSw64KBD, Tex2d, 16, 4, 256, 256, 1, 9, 131072, 1, 0xe569763003d83e28ull},
        {kSw64KBD, Tex2d, 4, 1, 100, 60, 1, 7, 131072, 1, 0xb1db1641adaf77a6ull},
        {kSw64KBD, Tex2d, 1, 1, 255, 129, 2, 8, 262144, 1, 0xd70642f59a015115ull},
        {kLinear, Tex2d, 4, 1, 30, 20, 1, 5, 10240, 5, 0x819a9c1281e640f2ull},
        {kLinear, Tex2d, 2, 1, 17, 9, 3, 5, 15360, 5, 0xbf1a74f17803df62ull},
        {kLinear, Tex1d, 4, 1, 1000, 1, 1, 10, 9216, 10, 0xd37ef9aca5decab4ull},
        {kSw4KBS, Tex3d, 4, 1, 64, 32, 16, 7, 188416, 3, 0xf06bd42a718390e6ull},
        {kSw4KBS, Tex3d, 4, 1, 4, 4, 16, 5, 8192, 0, 0xbf87001bad72d375ull},
        {kSw4KBS, Tex3d, 1, 1, 1, 1, 17, 2, 8192, 0, 0xcdf44ee333e5e03dull},
        {kSw64KBS, Tex3d, 4, 1, 16, 16, 64, 4, 262144, 0, 0x5d1aa7afc371e8e5ull},
        {kSw64KBS, Tex3d, 1, 1, 8, 8, 128, 4, 262144, 0, 0x8fecf01065426225ull},
        {kSw64KBS, Tex3d, 16, 1, 33, 17, 40, 6, 1966080, 3, 0xec9cfd44b89c2fd5ull},
        {kLinear, Tex3d, 4, 1, 9, 7, 5, 3, 16640, 3, 0x6d5b351d4a3d7b5aull},
    };
    for (const Case& c : cases) {
        const Desc d{.dimension = c.dimension,
                     .width = c.w,
                     .height = c.h,
                     .depth = c.d,
                     .mips = c.mips,
                     .element_bytes = c.bpe,
                     .block = c.block,
                     .samples = 1u,
                     .swizzle = c.swizzle};
        const Layout l = make(d);
        std::uint64_t h = 0xcbf29ce484222325ull;
        bool all = true;
        for (std::uint32_t mip = 0; mip < l.mips.size(); ++mip) {
            const Mip& m = l.mips[mip];
            const std::uint32_t slices = c.dimension == Tex3d ? m.depth : c.d;
            for (std::uint32_t z = 0; z < slices; ++z) {
                for (std::uint32_t y = 0; y < m.height; ++y) {
                    for (std::uint32_t x = 0; x < m.width; ++x) {
                        const auto at = l.offset(mip, x, y, z);
                        all = all && at.has_value();
                        const std::uint64_t v = at.value_or(0u);
                        for (unsigned b = 0; b < 8u; ++b) {
                            h = (h ^ ((v >> (8u * b)) & 0xffu)) * 0x100000001b3ull;
                        }
                    }
                }
            }
        }
        EXPECT_TRUE(all);
        EXPECT_EQ(l.size, c.size) << "mode " << c.swizzle << " " << c.w << "x" << c.h << "x" << c.d;
        EXPECT_EQ(l.first_tail_mip, c.first_tail) << "mode " << c.swizzle << " " << c.w << "x" << c.h << "x" << c.d;
        EXPECT_EQ(h, c.hash) << "mode " << c.swizzle << " " << c.w << "x" << c.h << "x" << c.d;
    }
}

// Every element of every mip and slice lands on its own address inside the texture.
TEST(ConsoleTextureLayout, AddressesAreABijection) {
    Desc array = desc2d(70u, 70u, 4u, 16u, kSw4KBS);
    array.depth = 3u;
    Desc volume = desc2d(64u, 32u, 7u, 4u, kSw4KBS);
    volume.dimension = Dimension::Tex3d;
    volume.depth = 16u;
    Desc bc = desc2d(109u, 71u, 6u, 16u, kSw256BD);
    bc.block = 4u;
    for (const Desc& d : {desc2d(64u, 64u, 7u, 16u, kSw64KBD), desc2d(100u, 60u, 7u, 4u, kSw64KBD),
                          desc2d(33u, 17u, 6u, 1u, kSw4KBD), desc2d(40u, 9u, 3u, 2u, kSw64KBS), bc, array, volume}) {
        const Layout l = make(d);
        std::vector<bool> seen(l.size, false);
        const std::uint32_t slices = d.dimension == Dimension::Tex3d ? 1u : d.depth;
        for (std::uint32_t slice = 0; slice < slices; ++slice) {
            for (std::uint32_t mip = 0; mip < d.mips; ++mip) {
                const Mip& m = l.mips[mip];
                for (std::uint32_t z = 0; z < m.depth; ++z) {
                    for (std::uint32_t y = 0; y < m.height; ++y) {
                        for (std::uint32_t x = 0; x < m.width; ++x) {
                            const auto at = l.offset(mip, x, y, slice + z);
                            ASSERT_TRUE(at.has_value());
                            ASSERT_LE(*at + d.element_bytes, l.size);
                            ASSERT_EQ(*at % d.element_bytes, 0u);
                            ASSERT_FALSE(seen[*at]) << "mode " << d.swizzle << " mip " << mip;
                            seen[*at] = true;
                        }
                    }
                }
            }
        }
    }
}

TEST(ConsoleTextureLayout, DepthStencilIsTwoPlanes) {
    // D24_UNORM_S8_UINT (45), 64 KiB Z: a 32-bit depth plane, then the 8-bit stencil at its alignment.
    const auto t = make_texture(TextureDesc{.dimension = Dimension::Tex2d,
                                            .width = 1920u,
                                            .height = 1080u,
                                            .depth_or_array = 1u,
                                            .mips = 1u,
                                            .format = 45u,
                                            .samples = 1u,
                                            .swizzle = kSw64KBZX});
    ASSERT_TRUE(t.has_value());
    ASSERT_EQ(t->planes.size(), 2u);
    EXPECT_FALSE(t->planes[0].stencil);
    EXPECT_TRUE(t->planes[1].stencil);
    EXPECT_EQ(t->planes[1].offset % 65536u, 0u);
    EXPECT_EQ(t->planes[1].offset, t->planes[0].layout.size);
    EXPECT_EQ(t->size, t->planes[1].offset + t->planes[1].layout.size);
    EXPECT_EQ(t->alignment, 65536u);
    // A full chain (mips 0): log2 of the largest side, plus one.
    const auto chain = make_texture(TextureDesc{.dimension = Dimension::Tex2d,
                                                .width = 1024u,
                                                .height = 512u,
                                                .depth_or_array = 1u,
                                                .mips = 0u,
                                                .format = 28u,
                                                .samples = 1u,
                                                .swizzle = kSw64KBD});
    ASSERT_TRUE(chain.has_value());
    EXPECT_EQ(chain->planes[0].layout.mips.size(), 11u);
    EXPECT_EQ(make_texture(TextureDesc{.width = 4u, .height = 4u, .depth_or_array = 1u, .mips = 1u, .format = 6u}).error(),
              LayoutError::Invalid);
}

// ---- tile / detile (texture.rs `tile`, `detile`, `walk`) ------------------------------------------------

// A byte no period of a layout could hide behind.
std::uint8_t pattern_byte(std::size_t i, std::uint32_t seed) {
    std::uint32_t x = static_cast<std::uint32_t>(i) * 2654435761u ^ seed;
    x ^= x >> 15;
    x *= 0x2c1b3c6du;
    x ^= x >> 12;
    return static_cast<std::uint8_t>(x >> 8);
}

// Every subresource of `l`: linear rows (padded pitches) tiled into a zeroed texture land where offset()
// says each element lives, and come back unchanged; every byte of the texture written belongs to exactly
// one element (nothing else in the texture changed).
void expect_round_trip(const Layout& l) {
    ASSERT_TRUE(l.addressable());
    std::vector<std::uint8_t> tiled(l.size, 0u);
    std::vector<std::uint8_t> owned(l.size, 0u);
    const std::uint32_t n = l.desc.element_bytes;
    const bool three_d = l.desc.dimension == Dimension::Tex3d;
    const std::uint32_t subslices = three_d ? 1u : (l.thick ? l.slices * l.block[2] : l.slices);
    for (std::uint32_t mip = 0; mip < l.mips.size(); ++mip) {
        const Mip& m = l.mips[mip];
        const std::size_t row = std::size_t{m.width} * n + 8u;
        const std::size_t depth_pitch = row * m.height + 16u;
        const std::uint32_t depth = l.subresource_depth(mip);
        for (std::uint32_t slice = 0; slice < subslices; ++slice) {
            const std::uint32_t seed = mip * 131u + slice;
            std::vector<std::uint8_t> linear(depth_pitch * depth, 0u);
            for (std::size_t i = 0; i < linear.size(); ++i) {
                linear[i] = pattern_byte(i, seed);
            }
            ASSERT_TRUE(l.tile(tiled, mip, slice, linear, row, depth_pitch).has_value()) << mip << " " << slice;
            for (std::uint32_t z = 0; z < depth; ++z) {
                for (std::uint32_t y = 0; y < m.height; ++y) {
                    for (std::uint32_t x = 0; x < m.width; ++x) {
                        const auto at = l.offset(mip, x, y, three_d ? z : slice);
                        ASSERT_TRUE(at.has_value());
                        for (std::uint32_t k = 0; k < n; ++k) {
                            const std::size_t li = z * depth_pitch + y * row + std::size_t{x} * n + k;
                            ASSERT_EQ(tiled[*at + k], linear[li]) << "mip " << mip << " (" << x << ", " << y << ", " << z << ")";
                            ASSERT_EQ(owned[*at + k], 0u) << "a byte written twice";
                            owned[*at + k] = 1u;
                        }
                    }
                }
            }
            std::vector<std::uint8_t> back(linear.size(), 0u);
            ASSERT_TRUE(l.detile(tiled, mip, slice, back, row, depth_pitch).has_value());
            for (std::uint32_t z = 0; z < depth; ++z) {
                for (std::uint32_t y = 0; y < m.height; ++y) {
                    const std::size_t at = z * depth_pitch + y * row;
                    ASSERT_TRUE(std::equal(back.begin() + at, back.begin() + at + std::size_t{m.width} * n, linear.begin() + at))
                        << "mip " << mip << " row " << y;
                }
            }
        }
    }
    // Bytes no element owns (padding) were left as they were.
    for (std::size_t i = 0; i < tiled.size(); ++i) {
        if (owned[i] == 0u) {
            ASSERT_EQ(tiled[i], 0u) << i;
        }
    }
}

TEST(ConsoleTextureLayout, CopiesRoundTripInEveryAddressableMode) {
    for (const std::uint32_t mode : {kLinear, kSw256BS, kSw256BD, kSw4KBS, kSw4KBD, kSw64KBS, kSw64KBD}) {
        for (const std::uint32_t bpe : {1u, 4u, 16u}) {
            Desc d = desc2d(100u, 60u, 7u, bpe, mode);
            d.depth = 2u;  // two array slices
            SCOPED_TRACE(testing::Message() << "mode " << mode << " bpe " << bpe);
            expect_round_trip(make(d));
        }
    }
}

TEST(ConsoleTextureLayout, CopiesRoundTripBlockCompressedAndVolumes) {
    // 256x256 BC7 (16-byte 4x4 blocks), full chain, 64 KiB display: the case ReVIctory copies through xg.
    const auto bc7 = make_texture(TextureDesc{.dimension = Dimension::Tex2d,
                                              .width = 256u,
                                              .height = 256u,
                                              .depth_or_array = 1u,
                                              .mips = 0u,
                                              .format = 98u,
                                              .samples = 1u,
                                              .swizzle = kSw64KBD});
    ASSERT_TRUE(bc7.has_value());
    expect_round_trip(bc7->planes[0].layout);
    // Thick 3D blocks (64 KiB standard and 4 KiB standard) and a linear volume.
    for (const std::uint32_t mode : {kSw64KBS, kSw4KBS, kLinear}) {
        Desc v = desc2d(40u, 24u, 3u, 4u, mode);
        v.dimension = Dimension::Tex3d;
        v.depth = 20u;
        SCOPED_TRACE(testing::Message() << "volume mode " << mode);
        expect_round_trip(make(v));
    }
}

TEST(ConsoleTextureLayout, CopiesRefuseWhatTheyCannotDo) {
    const Layout xor_mode = make(desc2d(64u, 64u, 1u, 4u, kSw64KBRX));
    std::vector<std::uint8_t> tiled(xor_mode.size);
    std::vector<std::uint8_t> linear(64u * 64u * 4u);
    EXPECT_EQ(xor_mode.tile(tiled, 0u, 0u, linear, 256u, 0u).error(), LayoutError::Unsupported);
    EXPECT_EQ(xor_mode.detile(tiled, 0u, 0u, linear, 256u, 0u).error(), LayoutError::Unsupported);

    const Layout l = make(desc2d(64u, 64u, 2u, 4u, kSw4KBS));
    std::vector<std::uint8_t> t(l.size, 0x11u);
    // A row pitch shorter than a row, linear memory too small, tiled memory too small, no such mip or slice.
    EXPECT_EQ(l.tile(t, 0u, 0u, linear, 255u, 0u).error(), LayoutError::TooSmall);
    EXPECT_EQ(l.tile(t, 0u, 0u, std::span<const std::uint8_t>{linear}.first(linear.size() - 1u), 256u, 0u).error(),
              LayoutError::TooSmall);
    EXPECT_EQ(l.tile(std::span<std::uint8_t>{t}.first(t.size() - 1u), 0u, 0u, linear, 256u, 0u).error(),
              LayoutError::TooSmall);
    EXPECT_EQ(l.tile(t, 2u, 0u, linear, 256u, 0u).error(), LayoutError::Invalid);
    EXPECT_EQ(l.tile(t, 0u, 1u, linear, 256u, 0u).error(), LayoutError::Invalid);
    // Nothing was written by a refused copy.
    EXPECT_TRUE(std::all_of(t.begin(), t.end(), [](std::uint8_t v) { return v == 0x11u; }));
    // Mip 1 of a single slice reads only the bytes it and the smaller mips take.
    EXPECT_LE(l.bytes_from(1u), l.size);
    EXPECT_EQ(l.bytes_from(0u), l.size);
    std::vector<std::uint8_t> mip1(32u * 32u * 4u);
    EXPECT_TRUE(l.detile(std::span<const std::uint8_t>{t}.first(l.bytes_from(1u)), 1u, 0u, mip1, 128u, 0u).has_value());
}

// The recorded gaps. Without a pipe configuration and base pipe / bank XOR (no console's configuration is known
// here; see the header) every pipe / bank XOR mode, every element size, and both planes of the default depth /
// stencil layout keep their sizes but answer Unsupported for addresses and copies, writing nothing. With them,
// what addrlib does not address stays Unsupported too (the end of this test).
TEST(ConsoleTextureLayout, XorModesAndTheirDepthStencilPlanesAreRecordedGaps) {
    for (const std::uint32_t mode : {kSw64KBST, kSw64KBDT, kSw4KBSX, kSw4KBDX, kSw4KBRX, kSw64KBZX, kSw64KBSX,
                                     kSw64KBDX, kSw64KBRX}) {
        EXPECT_TRUE(is_xor(mode));
        for (std::uint32_t bpe = 1u; bpe <= 16u; bpe <<= 1u) {
            SCOPED_TRACE(testing::Message() << "mode " << mode << " bpe " << bpe);
            const Layout l = make(desc2d(96u, 40u, 3u, bpe, mode));
            EXPECT_GT(l.size, 0u);
            EXPECT_FALSE(l.addressable());
            EXPECT_EQ(l.offset(0u, 0u, 0u, 0u).error(), LayoutError::Unsupported);
            EXPECT_EQ(l.offset(0u, 96u, 0u, 0u).error(), LayoutError::Invalid);
            std::vector<std::uint8_t> tiled(l.size, 0x5au);
            std::vector<std::uint8_t> linear(96u * 40u * bpe, 0xa5u);
            EXPECT_EQ(l.tile(tiled, 0u, 0u, linear, 96u * bpe, 0u).error(), LayoutError::Unsupported);
            EXPECT_EQ(l.detile(tiled, 0u, 0u, linear, 96u * bpe, 0u).error(), LayoutError::Unsupported);
            EXPECT_TRUE(std::all_of(tiled.begin(), tiled.end(), [](std::uint8_t v) { return v == 0x5au; }));
            EXPECT_TRUE(std::all_of(linear.begin(), linear.end(), [](std::uint8_t v) { return v == 0xa5u; }));
        }
    }
    // D24S8 (DXGI 45) and D32S8 (20) in the default depth mode: a depth and a stencil plane, neither addressable.
    for (const std::uint32_t dxgi : {20u, 45u}) {
        const auto t = make_texture(TextureDesc{.dimension = Dimension::Tex2d,
                                                .width = 640u,
                                                .height = 360u,
                                                .depth_or_array = 1u,
                                                .mips = 1u,
                                                .format = dxgi,
                                                .samples = 1u,
                                                .swizzle = kSw64KBZX});
        ASSERT_TRUE(t.has_value());
        ASSERT_EQ(t->planes.size(), 2u);
        for (const Plane& p : t->planes) {
            EXPECT_FALSE(p.layout.addressable()) << dxgi << (p.stencil ? " stencil" : " depth");
            EXPECT_EQ(p.layout.offset(0u, 1u, 1u, 0u).error(), LayoutError::Unsupported);
        }
    }
    // Multisampled layouts in a mode without XOR are not addressed either.
    Desc ms = desc2d(64u, 64u, 1u, 4u, kSw64KBD);
    ms.samples = 4u;
    const Layout msl = make(ms);
    EXPECT_FALSE(msl.addressable());
    EXPECT_EQ(msl.offset(0u, 0u, 0u, 0u).error(), LayoutError::Unsupported);

    // With a configuration and a base pipe / bank XOR: what addrlib has no address for stays Unsupported -
    // 4 KiB R_X (no GFX10 pattern), 3D 64 KiB D_X of 8- and 16-byte elements (no equation), multisampled R_X /
    // Z_X (the 2/4/8xaa patterns are not ported) - and a configuration without the surface's XOR, or the
    // reverse, does not make an address.
    for (const PipeConfig c : {PipeConfig{5u, 3u}, PipeConfig{3u, 2u}}) {
        SCOPED_TRACE(testing::Message() << "pipes log2 " << c.pipes_log2 << " packers log2 " << c.packers_log2);
        std::vector<Layout> gaps{make(xor2d(64u, 64u, 1u, 4u, kSw4KBRX, c, 0u))};
        for (const std::uint32_t bpe : {8u, 16u}) {
            Desc v = xor2d(32u, 32u, 2u, bpe, kSw64KBDX, c, 0u);
            v.dimension = Dimension::Tex3d;
            v.depth = 8u;
            gaps.push_back(make(v));
        }
        for (const std::uint32_t mode : {kSw64KBRX, kSw64KBZX}) {
            Desc m = xor2d(64u, 64u, 1u, 4u, mode, c, 0u);
            m.samples = 4u;
            gaps.push_back(make(m));
        }
        Desc no_xor = xor2d(64u, 64u, 1u, 4u, kSw64KBRX, c, 0u);
        no_xor.pipe_bank_xor.reset();
        gaps.push_back(make(no_xor));
        for (const Layout& l : gaps) {
            SCOPED_TRACE(testing::Message() << "mode " << l.desc.swizzle << " bpe " << l.desc.element_bytes);
            EXPECT_GT(l.size, 0u);
            EXPECT_FALSE(l.addressable());
            EXPECT_EQ(l.offset(0u, 0u, 0u, 0u).error(), LayoutError::Unsupported);
            std::vector<std::uint8_t> tiled(l.size, 0x5au);
            std::vector<std::uint8_t> linear(std::size_t{l.mips[0].width} * l.mips[0].height * l.mips[0].depth *
                                                 l.desc.element_bytes,
                                             0xa5u);
            const std::size_t row = std::size_t{l.mips[0].width} * l.desc.element_bytes;
            EXPECT_EQ(l.tile(tiled, 0u, 0u, linear, row, row * l.mips[0].height).error(), LayoutError::Unsupported);
            EXPECT_TRUE(std::all_of(tiled.begin(), tiled.end(), [](std::uint8_t v) { return v == 0x5au; }));
        }
    }
    Desc no_config = desc2d(64u, 64u, 1u, 4u, kSw64KBRX);
    no_config.pipe_bank_xor = 0u;
    EXPECT_EQ(Layout::make(no_config).error(), LayoutError::Invalid);
}

// ---- pipe / bank XOR modes (addrlib's RB+ patterns, console_texture_xor_patterns.hpp) -----------------------

// Every RB+ configuration addrlib has XOR patterns for (17 over its 15 row groups: 1 to 64 pipes, 1 to 32
// packers, packers <= pipes <= 4 * packers; one or two packers share rows).
std::vector<PipeConfig> rb_plus_configurations() {
    std::vector<PipeConfig> out;
    for (std::uint32_t pipes = 0; pipes <= 6u; ++pipes) {
        for (std::uint32_t packers = 0; packers <= pipes; ++packers) {
            if (valid_rb_plus(PipeConfig{pipes, packers})) {
                out.push_back(PipeConfig{pipes, packers});
            }
        }
    }
    return out;
}

// The two configurations the hand-checked vectors below use: 32 pipes / 8 packers and 8 pipes / 4 packers (rows
// "32 pipes (8 PKRs)" and "8 pipes (4 PKRs)" of addrlib's tables; nothing here says which GPU has either).
constexpr PipeConfig kP32K8{5u, 3u};
constexpr PipeConfig kP8K4{3u, 2u};

// Every element of every mip and slice of `l` lands on its own element-aligned address inside the layout.
void expect_bijection(const Layout& l) {
    ASSERT_TRUE(l.addressable());
    std::vector<bool> seen(l.size, false);
    const bool three_d = l.desc.dimension == Dimension::Tex3d;
    const std::uint32_t slices = three_d ? 1u : l.desc.depth;
    for (std::uint32_t slice = 0; slice < slices; ++slice) {
        for (std::uint32_t mip = 0; mip < l.mips.size(); ++mip) {
            const Mip& m = l.mips[mip];
            for (std::uint32_t z = 0; z < m.depth; ++z) {
                for (std::uint32_t y = 0; y < m.height; ++y) {
                    for (std::uint32_t x = 0; x < m.width; ++x) {
                        const auto at = l.offset(mip, x, y, slice + z);
                        ASSERT_TRUE(at.has_value());
                        ASSERT_LE(*at + l.desc.element_bytes, l.size);
                        ASSERT_EQ(*at % l.desc.element_bytes, 0u);
                        ASSERT_FALSE(seen[*at]) << "mip " << mip << " (" << x << ", " << y << ", " << slice + z << ")";
                        seen[*at] = true;
                    }
                }
            }
        }
    }
}

// Hand-derived from addrlib's tables (gfx10SwizzlePattern.h, PAL c5e8000) and its address function
// (ComputeSurfaceAddrFromCoordMacroTiled): address bit i of a block is the XOR of the coordinate bits entry i
// names. SW_64K_R_X_1xaa_RBPLUS, 4-byte elements:
//   32 pipes / 8 packers, row 47 = {3, 39, 307, 674}:
//     bits 0-7  (NIBBLE01[39])  -  -  X0 X1 Y0 Y1 X2 Y2
//     bits 8-11 (NIBBLE2[307])  Y4^X7^Y7  Z2^X4^Y4  Z1^Y5^X6  Z0^X5^Y6
//     bits 12-15 (NIBBLE3[674]) X6^X8^Y8  X3  Y3  Y6^X7
//   8 pipes / 4 packers, row 27 = {3, 39, 297, 376}:
//     bits 0-7 the same; bits 8-11 (NIBBLE2[297]) Y4^X6^Y6  Z1^X4^Y4  Z0^X5^Y5  X3
//     bits 12-15 (NIBBLE3[376]) Y3  X5^Y8  X6^Y7  Y6^X7
// A 256x256 two-slice layout is 2x2 blocks of 128x128 a slice (262144 bytes). So:
//   (3, 5, 0): X0 X1 -> bits 2, 3; Y0 Y2 -> bits 4, 7: 0x9c in both.
//   (8, 0, 0): X3 -> bit 13 (0x2000) | bit 11 (0x800).
//   (0, 16, 0): Y4 -> bits 8 and 9 in both: 0x300.
//   (64, 0, 0): X6 -> bits 10, 12 (0x1400) | bits 8, 14 (0x4100).
//   (128, 0, 0): block 1 (0x10000), X7 -> bits 8, 15 (0x8100) | bit 15 (0x8000).
//   (0, 128, 0): block 2 (0x20000), Y7 -> bit 8 (0x100) | bit 14 (0x4000).
//   (0, 0, 1): slice 1 (0x40000), Z0 -> bit 11 (0x800) | bit 10 (0x400).
// SW_64K_Z_X_1xaa_RBPLUS, 4-byte elements, 32 / 8 row 47 = {3, 10, 306, 393}: bits 0-7 - - X0 Y0 X1 Y1 X2 Y2,
// so (0, 1) -> 8; 1-byte elements, row 45 = {3, 8, ...}: bits 0-7 X0 Y0 X1 Y1 X2 Y2 X3 Y3, so (0, 1) -> 2.
// SW_4K_S_X_RBPLUS, 4-byte elements (blocks of 32x32): 32 / 8 row 47 bits 8-11 Y3^X6  X3^Y6  Z2^Y4^X5  Z1^X4^Y5;
// 8 / 4 row 27 bits 8-11 Y3^X5  Z1^X3^Y5  Z0^X4^Y4  X4. On a 64x64 layout: (16, 0) X4 -> bit 11 (0x800) |
// bits 10, 11 (0xc00); (32, 0) block 1 (0x1000), X5 -> bit 10 (0x400) | bit 8 (0x100).
// Mip tail: 64x64 4-byte R_X with 7 mips is one tail block; mip 0 sits at element x 64 (addrlib's tail offset
// 32 KiB, mipX 8 micro tiles of 8), mip 1 at y 64: mip 0 (0, 0) = X6 -> 0x1400 | 0x4100; mip 1 (0, 0) = Y6 ->
// bits 11, 15 (0x8800) | bits 8, 15 (0x8100).
// Base pipe / bank XOR: shifted to bit 8 and XORed in; masks (pipe bits | bank bits past 2 column bits):
// 32 / 8 in 64 KiB: 5 pipe bits, 16 - 8 - 5 - 2 = 1 bank bit at 7: 0x9f; 8 / 4: 3 pipe bits, 3 bank bits at
// 5: 0xe7; 32 / 8 in 4 KiB: the 4 bits inside the block, 0xf.
TEST(ConsoleTextureLayout, XorAddressesFollowAddrlibsPatternsByHand) {
    struct Case {
        std::uint32_t x, y, z;
        std::uint64_t p32, p8;
    };
    Desc rx = xor2d(256u, 256u, 1u, 4u, kSw64KBRX, kP32K8, 0u);
    rx.depth = 2u;
    Desc rx8 = rx;
    rx8.pipes = kP8K4;
    const Layout a = make(rx);
    const Layout b = make(rx8);
    ASSERT_TRUE(a.addressable());
    ASSERT_TRUE(b.addressable());
    EXPECT_EQ(a.size, 2u * 262144u);
    EXPECT_EQ(a.size, b.size);
    for (const Case c : {Case{3, 5, 0, 0x9c, 0x9c}, Case{8, 0, 0, 0x2000, 0x800}, Case{0, 16, 0, 0x300, 0x300},
                         Case{64, 0, 0, 0x1400, 0x4100}, Case{128, 0, 0, 0x18100, 0x18000},
                         Case{0, 128, 0, 0x20100, 0x24000}, Case{0, 0, 1, 0x40800, 0x40400}}) {
        EXPECT_EQ(a.offset(0u, c.x, c.y, c.z), c.p32) << c.x << " " << c.y << " " << c.z;
        EXPECT_EQ(b.offset(0u, c.x, c.y, c.z), c.p8) << c.x << " " << c.y << " " << c.z;
    }
    EXPECT_EQ(make(xor2d(64u, 64u, 1u, 4u, kSw64KBZX, kP32K8, 0u)).offset(0u, 0u, 1u, 0u), 8u);
    EXPECT_EQ(make(xor2d(64u, 64u, 1u, 1u, kSw64KBZX, kP32K8, 0u)).offset(0u, 0u, 1u, 0u), 2u);
    const Layout s32 = make(xor2d(64u, 64u, 1u, 4u, kSw4KBSX, kP32K8, 0u));
    const Layout s8 = make(xor2d(64u, 64u, 1u, 4u, kSw4KBSX, kP8K4, 0u));
    EXPECT_EQ(s32.offset(0u, 16u, 0u, 0u), 0x800u);
    EXPECT_EQ(s8.offset(0u, 16u, 0u, 0u), 0xc00u);
    EXPECT_EQ(s32.offset(0u, 32u, 0u, 0u), 0x1400u);
    EXPECT_EQ(s8.offset(0u, 32u, 0u, 0u), 0x1100u);
    const Layout t32 = make(xor2d(64u, 64u, 7u, 4u, kSw64KBRX, kP32K8, 0u));
    const Layout t8 = make(xor2d(64u, 64u, 7u, 4u, kSw64KBRX, kP8K4, 0u));
    EXPECT_EQ(t32.first_tail_mip, 0u);
    EXPECT_EQ(t32.size, 65536u);
    EXPECT_EQ(*t32.mips[0].tail, (Tail{.offset = 32768u, .x = 64u, .y = 0u}));
    EXPECT_EQ(*t32.mips[1].tail, (Tail{.offset = 16384u, .x = 0u, .y = 64u}));
    EXPECT_EQ(t32.offset(0u, 0u, 0u, 0u), 0x1400u);
    EXPECT_EQ(t8.offset(0u, 0u, 0u, 0u), 0x4100u);
    EXPECT_EQ(t32.offset(1u, 0u, 0u, 0u), 0x8800u);
    EXPECT_EQ(t8.offset(1u, 0u, 0u, 0u), 0x8100u);
    EXPECT_EQ(pipe_bank_xor_mask(kSw64KBRX, kP32K8), 0x9fu);
    EXPECT_EQ(pipe_bank_xor_mask(kSw64KBZX, kP8K4), 0xe7u);
    EXPECT_EQ(pipe_bank_xor_mask(kSw4KBSX, kP32K8), 0xfu);
    EXPECT_EQ(pipe_bank_xor_mask(kSw64KBD, kP32K8), 0u);
}

TEST(ConsoleTextureLayout, XorBasePipeBankXorIsAnInputPlacedAboveThePipeInterleave) {
    for (const PipeConfig c : rb_plus_configurations()) {
        for (const std::uint32_t mode : {kSw4KBDX, kSw64KBRX, kSw64KBZX}) {
            SCOPED_TRACE(testing::Message() << "mode " << mode << " pipes " << c.pipes_log2 << "/" << c.packers_log2);
            const std::uint32_t mask = pipe_bank_xor_mask(mode, c);
            const Layout plain = make(xor2d(100u, 60u, 1u, 4u, mode, c, 0u));
            const Layout xored = make(xor2d(100u, 60u, 1u, 4u, mode, c, mask));
            for (const auto& [x, y] : {std::pair{0u, 0u}, std::pair{37u, 11u}, std::pair{99u, 59u}}) {
                EXPECT_EQ(*xored.offset(0u, x, y, 0u), *plain.offset(0u, x, y, 0u) ^ (std::uint64_t{mask} << 8u));
            }
            if (mask != 0u) {
                // A bit outside the mask (the lowest one) is refused, not dropped.
                const std::uint32_t outside = ~mask & (mask + 1u);
                EXPECT_EQ(Layout::make(xor2d(100u, 60u, 1u, 4u, mode, c, outside)).error(), LayoutError::Invalid);
            }
        }
    }
    // A mode without XOR takes none; configurations addrlib has no RB+ patterns for are refused.
    EXPECT_EQ(Layout::make(xor2d(64u, 64u, 1u, 4u, kSw64KBD, kP32K8, 1u)).error(), LayoutError::Invalid);
    for (const PipeConfig bad : {PipeConfig{7u, 5u}, PipeConfig{2u, 3u}, PipeConfig{5u, 2u}, PipeConfig{6u, 6u}}) {
        EXPECT_EQ(Layout::make(xor2d(64u, 64u, 1u, 4u, kSw64KBRX, bad, 0u)).error(), LayoutError::Invalid);
        EXPECT_EQ(pipe_bank_xor_mask(kSw64KBRX, bad), 0u);
    }
}

TEST(ConsoleTextureLayout, XorAddressesAreABijectionInEveryRbPlusConfiguration) {
    const auto configurations = rb_plus_configurations();
    ASSERT_EQ(configurations.size(), 17u);
    for (const PipeConfig c : configurations) {
        for (const std::uint32_t mode : {kSw4KBSX, kSw4KBDX, kSw64KBST, kSw64KBDT, kSw64KBSX, kSw64KBDX, kSw64KBRX,
                                         kSw64KBZX}) {
            for (std::uint32_t bpe = 1u; bpe <= 16u; bpe <<= 1u) {
                SCOPED_TRACE(testing::Message() << "2D mode " << mode << " bpe " << bpe << " pipes " << c.pipes_log2
                                                << "/" << c.packers_log2);
                Desc d = xor2d(70u, 40u, 4u, bpe, mode, c, pipe_bank_xor_mask(mode, c));
                d.depth = 2u;
                expect_bijection(make(d));
            }
        }
        for (const std::uint32_t mode : {kSw64KBRX, kSw64KBZX, kSw4KBSX, kSw64KBSX, kSw64KBST, kSw64KBDX}) {
            for (std::uint32_t bpe = 1u; bpe <= (mode == kSw64KBDX ? 4u : 16u); bpe <<= 1u) {
                SCOPED_TRACE(testing::Message() << "3D mode " << mode << " bpe " << bpe << " pipes " << c.pipes_log2
                                                << "/" << c.packers_log2);
                Desc v = xor2d(20u, 12u, 3u, bpe, mode, c, pipe_bank_xor_mask(mode, c) & 1u);
                v.dimension = Dimension::Tex3d;
                v.depth = 9u;
                expect_bijection(make(v));
            }
        }
    }
}

// Pipe interleave bits (0-7) come from the same table entries in both configurations; above them the pipe and bank
// bits differ.
TEST(ConsoleTextureLayout, XorConfigurationsShareThePipeInterleaveAndDifferAboveIt) {
    for (const std::uint32_t mode : {kSw4KBSX, kSw4KBDX, kSw64KBST, kSw64KBDT, kSw64KBSX, kSw64KBDX, kSw64KBRX,
                                     kSw64KBZX}) {
        for (std::uint32_t bpe = 1u; bpe <= 16u; bpe <<= 1u) {
            SCOPED_TRACE(testing::Message() << "mode " << mode << " bpe " << bpe);
            const Layout a = make(xor2d(256u, 256u, 1u, bpe, mode, kP32K8, 0u));
            const Layout b = make(xor2d(256u, 256u, 1u, bpe, mode, kP8K4, 0u));
            ASSERT_EQ(a.size, b.size);
            std::size_t differ = 0;
            for (std::uint32_t y = 0; y < 256u; ++y) {
                for (std::uint32_t x = 0; x < 256u; ++x) {
                    const std::uint64_t pa = *a.offset(0u, x, y, 0u);
                    const std::uint64_t pb = *b.offset(0u, x, y, 0u);
                    ASSERT_EQ(pa & 0xffu, pb & 0xffu) << x << " " << y;
                    differ += pa != pb ? 1u : 0u;
                }
            }
            EXPECT_GT(differ, 0u);
        }
    }
}

TEST(ConsoleTextureLayout, XorCopiesRoundTrip) {
    for (const PipeConfig c : {kP32K8, kP8K4}) {
        for (const std::uint32_t mode : {kSw4KBSX, kSw4KBDX, kSw64KBST, kSw64KBDT, kSw64KBSX, kSw64KBDX, kSw64KBRX,
                                         kSw64KBZX}) {
            for (const std::uint32_t bpe : {1u, 4u, 16u}) {
                Desc d = xor2d(100u, 60u, 7u, bpe, mode, c, pipe_bank_xor_mask(mode, c));
                d.depth = 2u;
                SCOPED_TRACE(testing::Message() << "mode " << mode << " bpe " << bpe << " pipes " << c.pipes_log2);
                expect_round_trip(make(d));
            }
        }
        for (const std::uint32_t mode : {kSw64KBRX, kSw64KBSX, kSw4KBSX, kSw64KBDX}) {
            Desc v = xor2d(40u, 24u, 3u, 4u, mode, c, 1u);
            v.dimension = Dimension::Tex3d;
            v.depth = 20u;
            SCOPED_TRACE(testing::Message() << "volume mode " << mode << " pipes " << c.pipes_log2);
            expect_round_trip(make(v));
        }
        // 256x256 BC7, full chain, 64 KiB S_X.
        const auto bc7 = make_texture(TextureDesc{.dimension = Dimension::Tex2d,
                                                  .width = 256u,
                                                  .height = 256u,
                                                  .depth_or_array = 1u,
                                                  .mips = 0u,
                                                  .format = 98u,
                                                  .samples = 1u,
                                                  .swizzle = kSw64KBSX,
                                                  .pipes = c,
                                                  .pipe_bank_xor = {0x1u, std::nullopt}});
        ASSERT_TRUE(bc7.has_value());
        expect_round_trip(bc7->planes[0].layout);
    }
}

// D32S8 (DXGI 20) and D24S8 (45) in Z_X: a 4-byte depth plane and a 1-byte stencil plane, each with addrlib's
// pattern for its own element size (by hand above: (0, 1) is 8 bytes into the depth plane, 2 into the stencil
// plane) and its own base pipe / bank XOR.
TEST(ConsoleTextureLayout, XorDepthStencilPlanesTakeTheirOwnPatterns) {
    for (const std::uint32_t dxgi : {20u, 45u}) {
        TextureDesc td{.dimension = Dimension::Tex2d,
                       .width = 640u,
                       .height = 360u,
                       .depth_or_array = 1u,
                       .mips = 1u,
                       .format = dxgi,
                       .samples = 1u,
                       .swizzle = kSw64KBZX,
                       .pipes = kP32K8,
                       .pipe_bank_xor = {0u, 0u}};
        const auto t = make_texture(td);
        ASSERT_TRUE(t.has_value());
        ASSERT_EQ(t->planes.size(), 2u);
        const Layout& depth = t->planes[0].layout;
        const Layout& stencil = t->planes[1].layout;
        EXPECT_EQ(depth.desc.element_bytes, 4u);
        EXPECT_EQ(stencil.desc.element_bytes, 1u);
        EXPECT_EQ(depth.offset(0u, 0u, 1u, 0u), 8u);
        EXPECT_EQ(stencil.offset(0u, 0u, 1u, 0u), 2u);
        for (const Plane& p : t->planes) {
            SCOPED_TRACE(testing::Message() << dxgi << (p.stencil ? " stencil" : " depth"));
            expect_round_trip(p.layout);
        }
        // Each plane takes its own XOR; a plane without one is not addressed.
        td.pipe_bank_xor = {0x80u, 0x1u};
        const auto own = make_texture(td);
        ASSERT_TRUE(own.has_value());
        EXPECT_EQ(own->planes[0].layout.offset(0u, 0u, 0u, 0u), 0x8000u);
        EXPECT_EQ(own->planes[1].layout.offset(0u, 0u, 0u, 0u), 0x100u);
        td.pipe_bank_xor = {0u, std::nullopt};
        const auto half = make_texture(td);
        ASSERT_TRUE(half.has_value());
        EXPECT_TRUE(half->planes[0].layout.addressable());
        EXPECT_FALSE(half->planes[1].layout.addressable());
    }
    // A stencil plane's XOR for a format without a stencil plane is refused.
    EXPECT_EQ(make_texture(TextureDesc{.width = 64u,
                                       .height = 64u,
                                       .depth_or_array = 1u,
                                       .mips = 1u,
                                       .format = 28u,
                                       .swizzle = kSw64KBRX,
                                       .pipes = kP32K8,
                                       .pipe_bank_xor = {0u, 0u}})
                  .error(),
              LayoutError::Invalid);
}

// A configuration given with a mode without XOR changes nothing (addrlib's patterns for those modes do not depend
// on it).
TEST(ConsoleTextureLayout, ModesWithoutXorIgnoreThePipeConfiguration) {
    for (const std::uint32_t mode : {kLinear, kSw256BS, kSw4KBD, kSw64KBS, kSw64KBD}) {
        Desc d = desc2d(100u, 60u, 7u, 4u, mode);
        d.depth = 2u;
        Desc with = d;
        with.pipes = kP32K8;
        with.pipe_bank_xor = 0u;
        const Layout a = make(d);
        const Layout b = make(with);
        ASSERT_EQ(a.size, b.size);
        for (std::uint32_t mip = 0; mip < a.mips.size(); ++mip) {
            for (std::uint32_t y = 0; y < a.mips[mip].height; ++y) {
                for (std::uint32_t x = 0; x < a.mips[mip].width; ++x) {
                    ASSERT_EQ(a.offset(mip, x, y, 1u), b.offset(mip, x, y, 1u)) << mode;
                }
            }
        }
    }
}

// widest_pipe_bank_xor_mask() (what a diagnostic setting supplying one base XOR for every layout is checked
// against): the 64 KiB XOR modes' mask in every RB+ configuration, every other XOR mode's mask a subset of it, 0 for
// a configuration addrlib has no patterns for. Configurations here are every one in range, none of them a console's.
TEST(ConsoleTextureLayout, WidestPipeBankXorMaskCoversEveryXorMode) {
    std::uint32_t valid = 0;
    for (std::uint32_t pipes = 0; pipes <= 7u; ++pipes) {
        for (std::uint32_t packers = 0; packers <= 6u; ++packers) {
            const PipeConfig c{.pipes_log2 = pipes, .packers_log2 = packers};
            const std::uint32_t widest = widest_pipe_bank_xor_mask(c);
            if (!valid_rb_plus(c)) {
                EXPECT_EQ(widest, 0u) << pipes << " " << packers;
                continue;
            }
            ++valid;
            EXPECT_EQ(widest, pipe_bank_xor_mask(kSw64KBRX, c)) << pipes << " " << packers;
            for (const std::uint32_t mode : {kSw64KBST, kSw64KBDT, kSw4KBSX, kSw4KBDX, kSw4KBRX, kSw64KBZX, kSw64KBSX,
                                             kSw64KBDX, kSw64KBRX}) {
                EXPECT_EQ(pipe_bank_xor_mask(mode, c) & ~widest, 0u) << mode << " " << pipes << " " << packers;
            }
        }
    }
    EXPECT_EQ(valid, 17u);
    static_assert(widest_pipe_bank_xor_mask(PipeConfig{.pipes_log2 = 0u, .packers_log2 = 0u}) == 0x3cu);
}

}  // namespace
