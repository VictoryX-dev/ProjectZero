// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-064: the GFX10 RB+ pipe / bank XOR swizzle patterns of the console texture layouts (single-sampled), for
// pz/graphics/console_texture_layout.hpp. Ported from AMD's address library as PAL carries it (MIT, PAL commit
// c5e8000, src/core/imported/addrlib/src/gfx10/gfx10SwizzlePattern.h: the ADDR_SW_PATINFO tables named at each
// table below and the entries of GFX10_SW_PATTERN_NIBBLE01 / 2 / 3 / 4 they use, renumbered; generated from that
// file, not edited by hand). addrlib carries this notice:
//
//   Copyright (c) 2007-2025 Advanced Micro Devices, Inc. All Rights Reserved.
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
//   associated documentation files (the "Software"), to deal in the Software without restriction,
//   including without limitation the rights to use, copy, modify, merge, publish, distribute,
//   sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions: the above copyright notice and this
//   permission notice shall be included in all copies or substantial portions of the Software. THE
//   SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT
//   LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
//   NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
//   WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//   SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// Each table has 75 rows: 15 pipe / packer configurations (the row comments) times 5 element sizes (1 to 16
// bytes). addrlib picks row (colour base index + log2 element bytes), the colour base index being
// 5 * (log2 pipes + (log2 packers >= 2 ? 2 * log2 packers - 2 : 0)) (Gfx10Lib::HwlInitGlobalParams).
// A row is {items, nibble 0-1, nibble 2, nibble 3, nibble 4}: address bits 0-7, 8-11, 12-15 and 16-19 of a
// block are the entries of the nibble tables; each entry sets, for each of x, y, z and sample, the coordinate
// bits whose XOR is that address bit (ADDR_BIT_SETTING: x in bits 0-15, y 16-31, z 32-47, sample 48-63).
// `items` is the most terms of one bit (addrlib's maxItemCount); addrlib has no address equation for a row
// with more than 3 (Gfx10Lib::InitEquationTable).

#include <cstdint>

namespace pz::graphics::console_texture::xor_patterns {

struct PatInfo {
    std::uint8_t items;
    std::uint16_t nibble01;
    std::uint16_t nibble2;
    std::uint16_t nibble3;
    std::uint16_t nibble4;
};

// addrlib's InitBit(c, index): coordinate c (x 0, y 1, z 2, sample 3), bit index.
constexpr std::uint64_t bit(unsigned c, unsigned index) {
    return std::uint64_t{1} << ((c << 4u) + index);
}

constexpr std::uint64_t X0 = bit(0, 0), X1 = bit(0, 1), X2 = bit(0, 2), X3 = bit(0, 3), X4 = bit(0, 4),
                        X5 = bit(0, 5), X6 = bit(0, 6), X7 = bit(0, 7), X8 = bit(0, 8), X9 = bit(0, 9),
                        X10 = bit(0, 10), X11 = bit(0, 11);
constexpr std::uint64_t Y0 = bit(1, 0), Y1 = bit(1, 1), Y2 = bit(1, 2), Y3 = bit(1, 3), Y4 = bit(1, 4),
                        Y5 = bit(1, 5), Y6 = bit(1, 6), Y7 = bit(1, 7), Y8 = bit(1, 8), Y9 = bit(1, 9),
                        Y10 = bit(1, 10), Y11 = bit(1, 11);
constexpr std::uint64_t Z0 = bit(2, 0), Z1 = bit(2, 1), Z2 = bit(2, 2), Z3 = bit(2, 3), Z4 = bit(2, 4),
                        Z5 = bit(2, 5), Z6 = bit(2, 6), Z7 = bit(2, 7), Z8 = bit(2, 8);
constexpr std::uint64_t S0 = bit(3, 0), S1 = bit(3, 1), S2 = bit(3, 2);

// clang-format off
// addrlib GFX10_SW_PATTERN_NIBBLE01, the entries the tables below use
constexpr std::uint64_t kNibble01[23][8] = {
    {X0, X1, X2, X3, Y0, Y1, Y2, Y3},  // 0 (addrlib 0)
    {0, X0, X1, X2, Y0, Y1, Y2, X3},  // 1 (addrlib 1)
    {0, 0, X0, X1, Y0, Y1, Y2, X2},  // 2 (addrlib 2)
    {0, 0, 0, X0, Y0, Y1, X1, X2},  // 3 (addrlib 3)
    {0, 0, 0, 0, Y0, Y1, X0, X1},  // 4 (addrlib 4)
    {X0, X1, X2, Y1, Y0, Y2, X3, Y3},  // 5 (addrlib 5)
    {0, 0, X0, X1, Y0, Y1, X2, Y2},  // 6 (addrlib 39)
    {0, 0, 0, X0, Y0, X1, X2, Y1},  // 7 (addrlib 6)
    {0, 0, 0, 0, X0, Y0, X1, Y1},  // 8 (addrlib 7)
    {X0, Y0, X1, Y1, X2, Y2, X3, Y3},  // 9 (addrlib 8)
    {0, X0, Y0, X1, Y1, X2, Y2, X3},  // 10 (addrlib 9)
    {0, 0, X0, Y0, X1, Y1, X2, Y2},  // 11 (addrlib 10)
    {0, 0, 0, X0, Y0, X1, Y1, X2},  // 12 (addrlib 11)
    {X0, X1, Z0, Y0, Z1, Y1, X2, Z2},  // 13 (addrlib 29)
    {0, X0, Z0, Y0, Z1, Y1, X1, Z2},  // 14 (addrlib 30)
    {0, 0, X0, Y0, Z0, Y1, X1, Z1},  // 15 (addrlib 31)
    {0, 0, 0, X0, Z0, Y0, X1, Z1},  // 16 (addrlib 32)
    {0, 0, 0, 0, Z0, Y0, X0, Z1},  // 17 (addrlib 33)
    {X0, X1, Z0, Y0, Y1, Z1, X2, Z2},  // 18 (addrlib 34)
    {0, X0, Z0, Y0, X1, Z1, Y1, Z2},  // 19 (addrlib 35)
    {0, 0, X0, Y0, X1, Z0, Y1, Z1},  // 20 (addrlib 36)
    {0, 0, 0, X0, Y0, Z0, X1, Z1},  // 21 (addrlib 37)
    {0, 0, 0, 0, X0, Z0, Y0, Z1},  // 22 (addrlib 38)
};

// addrlib GFX10_SW_PATTERN_NIBBLE2, the entries the tables below use
constexpr std::uint64_t kNibble2[271][4] = {
    {0, 0, 0, 0},  // 0 (addrlib 0)
    {Y4, X4, Y5, X5},  // 1 (addrlib 1)
    {Y3, X4, Y4, X5},  // 2 (addrlib 2)
    {Y3, X3, Y4, X4},  // 3 (addrlib 3)
    {Y2, X3, Y3, X4},  // 4 (addrlib 4)
    {Y2, X2, Y3, X3},  // 5 (addrlib 5)
    {Z0^X4^Y4, X4, Y5, X5},  // 6 (addrlib 6)
    {Z0^Y3^X4, X4, Y4, X5},  // 7 (addrlib 7)
    {Z0^X3^Y3, X3, Y4, X4},  // 8 (addrlib 8)
    {Z0^Y2^X3, X3, Y3, X4},  // 9 (addrlib 9)
    {Z0^X2^Y2, X2, Y3, X3},  // 10 (addrlib 10)
    {Y4^X5, Z0^X4^Y5, Y5, X5},  // 11 (addrlib 210)
    {Y3^X5, Z0^X4^Y4, Y4, X5},  // 12 (addrlib 211)
    {Y3^X4, Z0^X3^Y4, Y4, X4},  // 13 (addrlib 212)
    {Y2^X4, Z0^X3^Y3, Y3, X4},  // 14 (addrlib 213)
    {Y2^X3, Z0^X2^Y3, Y3, X3},  // 15 (addrlib 214)
    {Y4^X6, X4^Y6, Z0^X5^Y5, X5},  // 16 (addrlib 215)
    {Y3^X6, X4^Y5, Z0^Y4^X5, X5},  // 17 (addrlib 216)
    {Y3^X5, X3^Y5, Z0^X4^Y4, X4},  // 18 (addrlib 217)
    {Y2^X5, X3^Y4, Z0^Y3^X4, X4},  // 19 (addrlib 218)
    {Y2^X4, X2^Y4, Z0^X3^Y3, X3},  // 20 (addrlib 219)
    {Z1^Y4^X5, Z0^X4^Y5, Y5, X5},  // 21 (addrlib 11)
    {Z1^Y3^X5, Z0^X4^Y4, Y4, X5},  // 22 (addrlib 12)
    {Z1^Y3^X4, Z0^X3^Y4, Y4, X4},  // 23 (addrlib 13)
    {Z1^Y2^X4, Z0^X3^Y3, Y3, X4},  // 24 (addrlib 14)
    {Z1^Y2^X3, Z0^X2^Y3, Y3, X3},  // 25 (addrlib 15)
    {Y4^X6, Z1^X4^Y6, Z0^X5^Y5, X5},  // 26 (addrlib 220)
    {Y3^X6, Z1^X4^Y5, Z0^Y4^X5, X5},  // 27 (addrlib 221)
    {Y3^X5, Z1^X3^Y5, Z0^X4^Y4, X4},  // 28 (addrlib 222)
    {Y2^X5, Z1^X3^Y4, Z0^Y3^X4, X4},  // 29 (addrlib 223)
    {Y2^X4, Z1^X2^Y4, Z0^X3^Y3, X3},  // 30 (addrlib 224)
    {Y4^X7, X4^Y7, Z1^Y5^X6, Z0^X5^Y6},  // 31 (addrlib 225)
    {Y3^X7, X4^Y6, Z1^Y4^X6, Z0^X5^Y5},  // 32 (addrlib 226)
    {Y3^X6, X3^Y6, Z1^Y4^X5, Z0^X4^Y5},  // 33 (addrlib 227)
    {Y2^X6, X3^Y5, Z1^Y3^X5, Z0^X4^Y4},  // 34 (addrlib 228)
    {Y2^X5, X2^Y5, Z1^Y3^X4, Z0^X3^Y4},  // 35 (addrlib 229)
    {Z2^Y4^X6, Z1^X4^Y6, Z0^X5^Y5, X5},  // 36 (addrlib 16)
    {Z2^Y3^X6, Z1^X4^Y5, Z0^Y4^X5, X5},  // 37 (addrlib 17)
    {Z2^Y3^X5, Z1^X3^Y5, Z0^X4^Y4, X4},  // 38 (addrlib 18)
    {Y2^Z2^X5, Z1^X3^Y4, Z0^Y3^X4, X4},  // 39 (addrlib 19)
    {Y2^Z2^X4, Z1^X2^Y4, Z0^X3^Y3, X3},  // 40 (addrlib 20)
    {Y4^X7, Z2^X4^Y7, Z1^Y5^X6, Z0^X5^Y6},  // 41 (addrlib 230)
    {Y3^X7, Z2^X4^Y6, Z1^Y4^X6, Z0^X5^Y5},  // 42 (addrlib 231)
    {Y3^X6, Z2^X3^Y6, Z1^Y4^X5, Z0^X4^Y5},  // 43 (addrlib 232)
    {Y2^X6, Z2^X3^Y5, Z1^Y3^X5, Z0^X4^Y4},  // 44 (addrlib 233)
    {Y2^X5, X2^Z2^Y5, Z1^Y3^X4, Z0^X3^Y4},  // 45 (addrlib 234)
    {Y4^X7, X4^Y7, Z2^Y5^X6, Z1^X5^Y6},  // 46 (addrlib 235)
    {Y3^X7, X4^Y6, Z2^Y4^X6, Z1^X5^Y5},  // 47 (addrlib 236)
    {Y3^X6, X3^Y6, Z2^Y4^X5, Z1^X4^Y5},  // 48 (addrlib 237)
    {Y2^X6, X3^Y5, Z2^Y3^X5, Z1^X4^Y4},  // 49 (addrlib 238)
    {Y2^X5, X2^Y5, Z2^Y3^X4, Z1^X3^Y4},  // 50 (addrlib 239)
    {Z3^Y4^X7, Z2^X4^Y7, Z1^Y5^X6, Z0^X5^Y6},  // 51 (addrlib 21)
    {Y3^Z3^X7, Z2^X4^Y6, Z1^Y4^X6, Z0^X5^Y5},  // 52 (addrlib 22)
    {Y3^Z3^X6, Z2^X3^Y6, Z1^Y4^X5, Z0^X4^Y5},  // 53 (addrlib 23)
    {Y2^Z3^X6, Z2^X3^Y5, Z1^Y3^X5, Z0^X4^Y4},  // 54 (addrlib 24)
    {Y2^Z3^X5, X2^Z2^Y5, Z1^Y3^X4, Z0^X3^Y4},  // 55 (addrlib 25)
    {Y4^X7, Z3^X4^Y7, Z2^Y5^X6, Z1^X5^Y6},  // 56 (addrlib 240)
    {Y3^X7, Z3^X4^Y6, Z2^Y4^X6, Z1^X5^Y5},  // 57 (addrlib 241)
    {Y3^X6, X3^Z3^Y6, Z2^Y4^X5, Z1^X4^Y5},  // 58 (addrlib 242)
    {Y2^X6, X3^Z3^Y5, Z2^Y3^X5, Z1^X4^Y4},  // 59 (addrlib 243)
    {Y2^X5, X2^Z3^Y5, Z2^Y3^X4, Z1^X3^Y4},  // 60 (addrlib 244)
    {Y4^X7, X4^Y7, Z3^Y5^X6, Z2^X5^Y6},  // 61 (addrlib 245)
    {Y3^X7, X4^Y6, Z3^Y4^X6, Z2^X5^Y5},  // 62 (addrlib 246)
    {Y3^X6, X3^Y6, Z3^Y4^X5, Z2^X4^Y5},  // 63 (addrlib 247)
    {Y2^X6, X3^Y5, Y3^Z3^X5, Z2^X4^Y4},  // 64 (addrlib 248)
    {Y2^X5, X2^Y5, Y3^Z3^X4, Z2^X3^Y4},  // 65 (addrlib 249)
    {X4^Y4, X4, Y5, X5},  // 66 (addrlib 36)
    {Y3^X4, X4, Y4, X5},  // 67 (addrlib 37)
    {X3^Y3, X3, Y4, X4},  // 68 (addrlib 38)
    {Y2^X3, X3, Y3, X4},  // 69 (addrlib 39)
    {X2^Y2, X2, Y3, X3},  // 70 (addrlib 40)
    {Y4^X5, X4^Y5, Y5, X5},  // 71 (addrlib 41)
    {Y3^X5, X4^Y4, Y4, X5},  // 72 (addrlib 42)
    {Y3^X4, X3^Y4, Y4, X4},  // 73 (addrlib 43)
    {Y2^X4, X3^Y3, Y3, X4},  // 74 (addrlib 44)
    {Y2^X3, X2^Y3, Y3, X3},  // 75 (addrlib 45)
    {Y4^X6, X4^Y6, X5^Y5, X5},  // 76 (addrlib 46)
    {Y3^X6, X4^Y5, Y4^X5, X5},  // 77 (addrlib 47)
    {Y3^X5, X3^Y5, X4^Y4, X4},  // 78 (addrlib 48)
    {Y2^X5, X3^Y4, Y3^X4, X4},  // 79 (addrlib 49)
    {Y2^X4, X2^Y4, X3^Y3, X3},  // 80 (addrlib 50)
    {Y4^X7, X4^Y7, Y5^X6, X5^Y6},  // 81 (addrlib 51)
    {Y3^X7, X4^Y6, Y4^X6, X5^Y5},  // 82 (addrlib 52)
    {Y3^X6, X3^Y6, Y4^X5, X4^Y5},  // 83 (addrlib 53)
    {Y2^X6, X3^Y5, Y3^X5, X4^Y4},  // 84 (addrlib 54)
    {Y2^X5, X2^Y5, Y3^X4, X3^Y4},  // 85 (addrlib 55)
    {Y4, X4, Y5^X7, X5^Y7},  // 86 (addrlib 56)
    {Y3, X4, Y4^X7, X5^Y6},  // 87 (addrlib 57)
    {Y3, X3, Y4^X6, X4^Y6},  // 88 (addrlib 58)
    {Y2, X3, Y3^X6, X4^Y5},  // 89 (addrlib 59)
    {Y2, X2, Y3^X5, X3^Y5},  // 90 (addrlib 60)
    {Y4^X8, X4^Y8, Z2^Y5^X7, Z1^X5^Y7},  // 91 (addrlib 250)
    {Y3^X8, X4^Y7, Z2^Y4^X7, Z1^X5^Y6},  // 92 (addrlib 251)
    {Y3^X7, X3^Y7, Z2^Y4^X6, Z1^X4^Y6},  // 93 (addrlib 252)
    {Y2^X7, X3^Y6, Z2^Y3^X6, Z1^X4^Y5},  // 94 (addrlib 253)
    {Y2^X6, X2^Y6, Z2^Y3^X5, Z1^X3^Y5},  // 95 (addrlib 254)
    {Y4^X8, Z3^X4^Y8, Z2^Y5^X7, Z1^X5^Y7},  // 96 (addrlib 255)
    {Y3^X8, Z3^X4^Y7, Z2^Y4^X7, Z1^X5^Y6},  // 97 (addrlib 256)
    {Y3^X7, X3^Z3^Y7, Z2^Y4^X6, Z1^X4^Y6},  // 98 (addrlib 257)
    {Y2^X7, X3^Z3^Y6, Z2^Y3^X6, Z1^X4^Y5},  // 99 (addrlib 258)
    {Y2^X6, X2^Z3^Y6, Z2^Y3^X5, Z1^X3^Y5},  // 100 (addrlib 259)
    {Y4^X9, X4^Y9, Z3^Y5^X8, Z2^X5^Y8},  // 101 (addrlib 260)
    {Y3^X9, X4^Y8, Z3^Y4^X8, Z2^X5^Y7},  // 102 (addrlib 261)
    {Y3^X8, X3^Y8, Z3^Y4^X7, Z2^X4^Y7},  // 103 (addrlib 262)
    {Y2^X8, X3^Y7, Y3^Z3^X7, Z2^X4^Y6},  // 104 (addrlib 263)
    {Y2^X7, X2^Y7, Y3^Z3^X6, Z2^X3^Y6},  // 105 (addrlib 264)
    {Y4^Z4^X8, Z3^X4^Y8, Z2^Y5^X7, Z1^X5^Y7},  // 106 (addrlib 26)
    {Y3^Z4^X8, Z3^X4^Y7, Z2^Y4^X7, Z1^X5^Y6},  // 107 (addrlib 27)
    {Y3^Z4^X7, X3^Z3^Y7, Z2^Y4^X6, Z1^X4^Y6},  // 108 (addrlib 28)
    {Y2^Z4^X7, X3^Z3^Y6, Z2^Y3^X6, Z1^X4^Y5},  // 109 (addrlib 29)
    {Y2^Z4^X6, X2^Z3^Y6, Z2^Y3^X5, Z1^X3^Y5},  // 110 (addrlib 30)
    {Y4^X9, X4^Z4^Y9, Z3^Y5^X8, Z2^X5^Y8},  // 111 (addrlib 265)
    {Y3^X9, X4^Z4^Y8, Z3^Y4^X8, Z2^X5^Y7},  // 112 (addrlib 266)
    {Y3^X8, X3^Z4^Y8, Z3^Y4^X7, Z2^X4^Y7},  // 113 (addrlib 267)
    {Y2^X8, X3^Z4^Y7, Y3^Z3^X7, Z2^X4^Y6},  // 114 (addrlib 268)
    {Y2^X7, X2^Z4^Y7, Y3^Z3^X6, Z2^X3^Y6},  // 115 (addrlib 269)
    {X4, Y4, X5^Y10, Y5^X10},  // 116 (addrlib 347)
    {Y3, X4, Y4^X10, X5^Y9},  // 117 (addrlib 348)
    {X3, Y3, X4^Y9, Y4^X9},  // 118 (addrlib 349)
    {Y2, X3, Y3^X9, X4^Y8},  // 119 (addrlib 350)
    {X2, Y2, X3^Y8, Y3^X8},  // 120 (addrlib 351)
    {Z0^X4^Y4, Y4, X5, Y5^X10},  // 121 (addrlib 352)
    {Z0^X4^Y4, Y3, Y4, X5^Y9},  // 122 (addrlib 353)
    {Z0^X4^Y4, X3, Y3, Y4^X9},  // 123 (addrlib 354)
    {Z0^X4^Y4, Y2, X3, Y3^X9},  // 124 (addrlib 355)
    {Z0^X4^Y4, X2, Y2, Y3^X8},  // 125 (addrlib 356)
    {Y4^X5^Y5, Z0^X4^Y4, X5, Y5},  // 126 (addrlib 280)
    {Y4^X5^Y5, Z0^X4^Y4, Y3, X5},  // 127 (addrlib 281)
    {Y4^X5^Y5, Z0^X4^Y4, X3, Y3},  // 128 (addrlib 282)
    {Y4^X5^Y5, Z0^X4^Y4, Y2, X3},  // 129 (addrlib 283)
    {Y4^X5^Y5, Z0^X4^Y4, X2, Y2},  // 130 (addrlib 284)
    {Y4^X5^Y5, Z0^X4^Y4, X5^X6^Y6, Y5},  // 131 (addrlib 394)
    {Y4^X5^Y5, Z0^X4^Y4, X5^X6^Y6, Y3},  // 132 (addrlib 395)
    {Y4^X5^Y5, Z0^X4^Y4, X5^X6^Y6, X3},  // 133 (addrlib 396)
    {Y4^X5^Y5, Z0^X4^Y4, X5^X6^Y6, Y2},  // 134 (addrlib 397)
    {Y4^X5^Y5, Z0^X4^Y4, X5^X6^Y6, X2},  // 135 (addrlib 398)
    {Y4^X6^Y6, Z1^X4^Y4, X5, X6},  // 136 (addrlib 290)
    {Y4^X6^Y6, Z1^X4^Y4, Y3, X5},  // 137 (addrlib 291)
    {Y4^X6^Y6, Z1^X4^Y4, X3, Y3},  // 138 (addrlib 292)
    {Y4^X6^Y6, Z1^X4^Y4, Y2, X3},  // 139 (addrlib 293)
    {Y4^X6^Y6, Z1^X4^Y4, X2, Y2},  // 140 (addrlib 294)
    {Y4^X6^Y6, Z1^X4^Y4, Z0^X5^Y5, X5},  // 141 (addrlib 295)
    {Y4^X6^Y6, Z1^X4^Y4, Z0^X5^Y5, Y3},  // 142 (addrlib 296)
    {Y4^X6^Y6, Z1^X4^Y4, Z0^X5^Y5, X3},  // 143 (addrlib 297)
    {Y4^X6^Y6, Z1^X4^Y4, Z0^X5^Y5, Y2},  // 144 (addrlib 298)
    {Y4^X6^Y6, Z1^X4^Y4, Z0^X5^Y5, X2},  // 145 (addrlib 299)
    {Y4^X6^Y6, Z1^X4^Y4, Z0^X5^Y5, X5^X7^Y7},  // 146 (addrlib 399)
    {Y4^X7^Y7, Z2^X4^Y4, Z1^Y5^X6, X6},  // 147 (addrlib 400)
    {Y4^X7^Y7, Z2^X4^Y4, Z1^Y5^X6, Y3},  // 148 (addrlib 401)
    {Y4^X7^Y7, Z2^X4^Y4, Z1^Y5^X6, X3},  // 149 (addrlib 402)
    {Y4^X7^Y7, Z2^X4^Y4, Z1^Y5^X6, Y2},  // 150 (addrlib 304)
    {Y4^X7^Y7, Z2^X4^Y4, Z1^Y5^X6, X2},  // 151 (addrlib 305)
    {Y4^X7^Y7, Z2^X4^Y4, Z1^Y5^X6, Z0^X5^Y6},  // 152 (addrlib 307)
    {Y4^X8^Y8, Z3^X4^Y4, Z2^Y5^X7, Z1^X5^Y7},  // 153 (addrlib 309)
    {Y4^X8^Y8, Z2^X4^Y4, Z1^Y5^X7, Z0^X5^Y7},  // 154 (addrlib 323)
    {Y4^X9^Y9, X4^Y4^Z4, Z3^Y5^X8, Z2^X5^Y8},  // 155 (addrlib 311)
    {Y4^X9^Y9, Z3^X4^Y4, Z2^Y5^X8, Z1^X5^Y8},  // 156 (addrlib 318)
    {Y4^X9^Y9, Z2^X4^Y4, Z1^Y5^X8, Z0^X5^Y8},  // 157 (addrlib 324)
    {Y4^X5^Y5, Z0^X4^Y4, X5^Y5, Y5},  // 158 (addrlib 285)
    {Y4^X5^Y5, Z0^X4^Y4, X5^Y5, Y3},  // 159 (addrlib 286)
    {Y4^X5^Y5, Z0^X4^Y4, X5^Y5, X3},  // 160 (addrlib 287)
    {Y4^X5^Y5, Z0^X4^Y4, X5^Y5, Y2},  // 161 (addrlib 288)
    {Y4^X5^Y5, Z0^X4^Y4, X5^Y5, X2},  // 162 (addrlib 289)
    {Y4^X6^Y6, Z1^X4^Y4, Z0^X5^Y5, X5^Y6},  // 163 (addrlib 300)
    {Y4^X7^Y7, Z1^X4^Y4, Z0^Y5^X6, X6},  // 164 (addrlib 301)
    {Y4^X7^Y7, Z1^X4^Y4, Z0^Y5^X6, Y3},  // 165 (addrlib 302)
    {Y4^X7^Y7, Z1^X4^Y4, Z0^Y5^X6, X3},  // 166 (addrlib 303)
    {Y4^X7^Y7, Z1^X4^Y4, Z0^Y5^X6, X5^Y6},  // 167 (addrlib 306)
    {Y4^X8^Y8, Z1^X4^Y4, Z0^Y5^X7, X5^Y7},  // 168 (addrlib 308)
    {Y4^X9^Y9, Z1^X4^Y4, Z0^Y5^X8, X5^Y8},  // 169 (addrlib 310)
    {Y2, X3, Z3, Y3},  // 170 (addrlib 131)
    {Y2, X2, Z3, Y3},  // 171 (addrlib 132)
    {Y2, X2, Z2, Y3},  // 172 (addrlib 133)
    {Y1, X2, Z2, Y2},  // 173 (addrlib 134)
    {Y1, X1, Z2, Y2},  // 174 (addrlib 135)
    {Y2^X3^Z3, X3, Z3, Y3},  // 175 (addrlib 136)
    {X2^Y2^Z3, X2, Z3, Y3},  // 176 (addrlib 137)
    {X2^Y2^Z2, X2, Z2, Y3},  // 177 (addrlib 138)
    {Y1^X2^Z2, X2, Z2, Y2},  // 178 (addrlib 139)
    {X1^Y1^Z2, X1, Z2, Y2},  // 179 (addrlib 140)
    {Y2^X4^Z4, X3^Y3^Z3, Z3, Y3},  // 180 (addrlib 141)
    {Y2^X3^Z4, X2^Y3^Z3, Z3, Y3},  // 181 (addrlib 142)
    {Y2^X3^Z3, X2^Z2^Y3, Z2, Y3},  // 182 (addrlib 143)
    {Y1^X3^Z3, X2^Y2^Z2, Z2, Y2},  // 183 (addrlib 144)
    {Y1^X2^Z3, X1^Y2^Z2, Z2, Y2},  // 184 (addrlib 145)
    {Y2^X5^Z5, X3^Y4^Z4, Y3^Z3^X4, Y3},  // 185 (addrlib 146)
    {Y2^X4^Z5, X2^Y4^Z4, X3^Y3^Z3, Y3},  // 186 (addrlib 147)
    {Y2^X4^Z4, X2^Z3^Y4, Z2^X3^Y3, Y3},  // 187 (addrlib 148)
    {Y1^X4^Z4, X2^Y3^Z3, Y2^Z2^X3, Y2},  // 188 (addrlib 149)
    {Y1^X3^Z4, X1^Y3^Z3, X2^Y2^Z2, Y2},  // 189 (addrlib 150)
    {Y2^X6^Z6, X3^Y5^Z5, Z3^Y4^X5, Y3^X4^Z4},  // 190 (addrlib 151)
    {Y2^X5^Z6, X2^Y5^Z5, Z3^X4^Y4, X3^Y3^Z4},  // 191 (addrlib 152)
    {Y2^X5^Z5, X2^Z4^Y5, Z2^X4^Y4, X3^Y3^Z3},  // 192 (addrlib 153)
    {Y1^X5^Z5, X2^Y4^Z4, Z2^Y3^X4, Y2^X3^Z3},  // 193 (addrlib 154)
    {Y1^X4^Z5, X1^Y4^Z4, Z2^X3^Y3, X2^Y2^Z3},  // 194 (addrlib 155)
    {Y2^X7^Z7, X3^Y6^Z6, Z3^Y5^X6, Y3^X5^Z5},  // 195 (addrlib 156)
    {Y2^X6^Z7, X2^Y6^Z6, Z3^X5^Y5, Y3^X4^Z5},  // 196 (addrlib 157)
    {Y2^X6^Z6, X2^Z5^Y6, Z2^X5^Y5, Y3^X4^Z4},  // 197 (addrlib 158)
    {Y1^X6^Z6, X2^Y5^Z5, Z2^Y4^X5, Y2^X4^Z4},  // 198 (addrlib 159)
    {Y1^X5^Z6, X1^Y5^Z5, Z2^X4^Y4, Y2^X3^Z4},  // 199 (addrlib 160)
    {Y2^X8^Z8, X3^Y7^Z7, Z3^Y6^X7, Y3^X6^Z6},  // 200 (addrlib 161)
    {Y2^X7^Z8, X2^Y7^Z7, Z3^X6^Y6, Y3^X5^Z6},  // 201 (addrlib 162)
    {Y2^X7^Z7, X2^Z6^Y7, Z2^X6^Y6, Y3^X5^Z5},  // 202 (addrlib 163)
    {Y1^X7^Z7, X2^Y6^Z6, Z2^Y5^X6, Y2^X5^Z5},  // 203 (addrlib 164)
    {Y1^X6^Z7, X1^Y6^Z6, Z2^X5^Y5, Y2^X4^Z5},  // 204 (addrlib 165)
    {Y2^X5, X3^Y4^Z4, Y3^Z3^X4, Y3},  // 205 (addrlib 166)
    {Y2^X4, X2^Y4^Z4, X3^Y3^Z3, Y3},  // 206 (addrlib 167)
    {Y2^X4, X2^Z3^Y4, Z2^X3^Y3, Y3},  // 207 (addrlib 168)
    {Y1^X4, X2^Y3^Z3, Y2^Z2^X3, Y2},  // 208 (addrlib 169)
    {Y1^X3, X1^Y3^Z3, X2^Y2^Z2, Y2},  // 209 (addrlib 170)
    {Y2, X3, Z3^Y4^X5, Y3^X4^Z4},  // 210 (addrlib 171)
    {Y2, X2, Z3^X4^Y4, X3^Y3^Z4},  // 211 (addrlib 172)
    {Y2, X2, Z2^X4^Y4, X3^Y3^Z3},  // 212 (addrlib 173)
    {Y1, X2, Z2^Y3^X4, Y2^X3^Z3},  // 213 (addrlib 174)
    {Y1, X1, Z2^X3^Y3, X2^Y2^Z3},  // 214 (addrlib 175)
    {Y2, X3, Z3, Y3^X5},  // 215 (addrlib 176)
    {Y2, X2, Z3, Y3^X4},  // 216 (addrlib 177)
    {Y2, X2, Z2, Y3^X4},  // 217 (addrlib 178)
    {Y1, X2, Z2, Y2^X4},  // 218 (addrlib 179)
    {Y1, X1, Z2, Y2^X3},  // 219 (addrlib 180)
    {X4^Y4, Y2, Z3, Y3},  // 220 (addrlib 459)
    {X4^Y4, Y2, Z2, Y3},  // 221 (addrlib 460)
    {X4^Y4, Y1, Z2, Y2},  // 222 (addrlib 461)
    {Y1^X4^Y4, X1, Z2, Y2},  // 223 (addrlib 462)
    {Y4^X5^Y5, X4^Y4, Y2, Z3},  // 224 (addrlib 463)
    {Y4^X5^Y5, X4^Y4, Y2, Z2},  // 225 (addrlib 464)
    {Z3^Y4^X5^Y5, X4^Y4, Y1, Z2},  // 226 (addrlib 465)
    {Z3^Y4^X5^Y5, Y1^X4^Y4, X1, Z2},  // 227 (addrlib 466)
    {Y4^X5^Y5, X4^Y4, Z3^X5, Y2},  // 228 (addrlib 467)
    {Y4^X5^Y5, X4^Y4, Z2^X5, Y2},  // 229 (addrlib 468)
    {Z3^Y4^X5^Y5, X4^Y4, Z2^X5, Y1},  // 230 (addrlib 469)
    {Z3^Y4^X5^Y5, Y1^X4^Y4, Z2^X5, X1},  // 231 (addrlib 470)
    {Y4^X6^Y6, X4^Y4, Y2, Y3},  // 232 (addrlib 471)
    {Y4^X6^Y6, X4^Y4, Z3, Y3},  // 233 (addrlib 472)
    {Y4^X6^Y6, X4^Y4, Z2, Y3},  // 234 (addrlib 473)
    {Z3^Y4^X6^Y6, X4^Y4, Z2, Y2},  // 235 (addrlib 474)
    {Z3^Y4^X6^Y6, Y1^X4^Y4, Z2, Y2},  // 236 (addrlib 475)
    {Y4^X6^Y6, X4^Y4, X5^Y5, Y2},  // 237 (addrlib 476)
    {Y4^X6^Y6, X4^Y4, Y2^X5^Y5, Z3},  // 238 (addrlib 477)
    {Y4^X6^Y6, X4^Y4, Y2^X5^Y5, Z2},  // 239 (addrlib 478)
    {Z3^Y4^X6^Y6, X4^Y4, Y1^X5^Y5, Z2},  // 240 (addrlib 479)
    {Z3^Y4^X6^Y6, Y1^X4^Y4, X1^X5^Y5, Z2},  // 241 (addrlib 480)
    {Y4^X6^Y6, X4^Y4, X5^Y5, Z3^X6},  // 242 (addrlib 481)
    {Y4^X6^Y6, X4^Y4, Y2^X5^Y5, Z3^X6},  // 243 (addrlib 482)
    {Y4^X6^Y6, X4^Y4, Y2^X5^Y5, Z2^X6},  // 244 (addrlib 483)
    {Z3^Y4^X6^Y6, X4^Y4, Y1^X5^Y5, Z2^X6},  // 245 (addrlib 484)
    {Z3^Y4^X6^Y6, Y1^X4^Y4, X1^X5^Y5, Z2^X6},  // 246 (addrlib 485)
    {Y4^X7^Y7, X4^Y4, Y2^Y5^X6, Y3},  // 247 (addrlib 486)
    {Z3^Y4^X7^Y7, X4^Y4, Y1^Y5^X6, Y2},  // 248 (addrlib 487)
    {Z3^Y4^X7^Y7, Y1^X4^Y4, X1^Y5^X6, Y2},  // 249 (addrlib 488)
    {Y4^X7^Y7, X4^Y4, Y2^Y5^X6, X5^Y6},  // 250 (addrlib 489)
    {Y4^X7^Y7, X4^Y4, Y2^Y5^X6, Z3^X5^Y6},  // 251 (addrlib 490)
    {Y4^X7^Y7, X4^Y4, Y2^Y5^X6, Z2^X5^Y6},  // 252 (addrlib 491)
    {Z3^Y4^X7^Y7, X4^Y4, Y1^Y5^X6, Z2^X5^Y6},  // 253 (addrlib 492)
    {Z3^Y4^X7^Y7, Y1^X4^Y4, X1^Y5^X6, Z2^X5^Y6},  // 254 (addrlib 493)
    {Y4^X7^Y7, X4^Y4, Y2^Y5^X6, Y3^X5^Y6},  // 255 (addrlib 494)
    {Z3^Y4^X7^Y7, X4^Y4, Y1^Y5^X6, Y2^X5^Y6},  // 256 (addrlib 495)
    {Z3^Y4^X7^Y7, Y1^X4^Y4, X1^Y5^X6, Y2^X5^Y6},  // 257 (addrlib 496)
    {Y4^X8^Y8, X4^Y4, Y2^Y5^X7, X5^Y7},  // 258 (addrlib 497)
    {Y4^X8^Y8, X4^Y4, Y2^Y5^X7, Z3^X5^Y7},  // 259 (addrlib 498)
    {Y4^X8^Y8, X4^Y4, Y2^Y5^X7, Z2^X5^Y7},  // 260 (addrlib 499)
    {Z3^Y4^X8^Y8, X4^Y4, Y1^Y5^X7, Z2^X5^Y7},  // 261 (addrlib 500)
    {Z3^Y4^X8^Y8, Y1^X4^Y4, X1^Y5^X7, Z2^X5^Y7},  // 262 (addrlib 501)
    {Y4^X8^Y8, X4^Y4, Y2^Y5^X7, Y3^X5^Y7},  // 263 (addrlib 502)
    {Z3^Y4^X8^Y8, X4^Y4, Y1^Y5^X7, Y2^X5^Y7},  // 264 (addrlib 503)
    {Z3^Y4^X8^Y8, Y1^X4^Y4, X1^Y5^X7, Y2^X5^Y7},  // 265 (addrlib 504)
    {Y4^X9^Y9, X4^Y4, Y2^Y5^X8, X5^Y8},  // 266 (addrlib 505)
    {Y4^X9^Y9, X4^Y4, Y2^Y5^X8, Z3^X5^Y8},  // 267 (addrlib 506)
    {Y4^X9^Y9, X4^Y4, Y2^Y5^X8, Z2^X5^Y8},  // 268 (addrlib 507)
    {Z3^Y4^X9^Y9, X4^Y4, Y1^Y5^X8, Z2^X5^Y8},  // 269 (addrlib 508)
    {Z3^Y4^X9^Y9, Y1^X4^Y4, X1^Y5^X8, Z2^X5^Y8},  // 270 (addrlib 509)
};

// addrlib GFX10_SW_PATTERN_NIBBLE3, the entries the tables below use
constexpr std::uint64_t kNibble3[179][4] = {
    {0, 0, 0, 0},  // 0 (addrlib 0)
    {Y6, X6, Y7, X7},  // 1 (addrlib 1)
    {Y5, X6, Y6, X7},  // 2 (addrlib 2)
    {Y5, X5, Y6, X6},  // 3 (addrlib 3)
    {Y4, X5, Y5, X6},  // 4 (addrlib 4)
    {Y4, X4, Y5, X5},  // 5 (addrlib 5)
    {X6^Y6, X6, Y7, X7},  // 6 (addrlib 16)
    {Y5^X6, X6, Y6, X7},  // 7 (addrlib 17)
    {X5^Y5, X5, Y6, X6},  // 8 (addrlib 18)
    {Y4^X5, X5, Y5, X6},  // 9 (addrlib 19)
    {X4^Y4, X4, Y5, X5},  // 10 (addrlib 20)
    {Y6^X7, X6^Y7, Y7, X7},  // 11 (addrlib 21)
    {Y5^X7, X6^Y6, Y6, X7},  // 12 (addrlib 22)
    {Y5^X6, X5^Y6, Y6, X6},  // 13 (addrlib 23)
    {Y4^X6, X5^Y5, Y5, X6},  // 14 (addrlib 24)
    {Y4^X5, X4^Y5, Y5, X5},  // 15 (addrlib 25)
    {Z0^X6^Y6, X6, Y7, X7},  // 16 (addrlib 6)
    {Z0^Y5^X6, X6, Y6, X7},  // 17 (addrlib 7)
    {Z0^X5^Y5, X5, Y6, X6},  // 18 (addrlib 8)
    {Z0^Y4^X5, X5, Y5, X6},  // 19 (addrlib 9)
    {Z0^X4^Y4, X4, Y5, X5},  // 20 (addrlib 10)
    {Z1^Y6^X7, Z0^X6^Y7, Y7, X7},  // 21 (addrlib 11)
    {Z1^Y5^X7, Z0^X6^Y6, Y6, X7},  // 22 (addrlib 12)
    {Z1^Y5^X6, Z0^X5^Y6, Y6, X6},  // 23 (addrlib 13)
    {Z1^Y4^X6, Z0^X5^Y5, Y5, X6},  // 24 (addrlib 14)
    {Z1^Y4^X5, Z0^X4^Y5, Y5, X5},  // 25 (addrlib 15)
    {X6^Y9, Y6^X9, X7^Y8, Y7^X8},  // 26 (addrlib 193)
    {Y5^X9, X6^Y8, Y6^X8, X7^Y7},  // 27 (addrlib 366)
    {X5^Y8, Y5^X8, X6^Y7, Y6^X7},  // 28 (addrlib 195)
    {Y4^X8, X5^Y7, Y5^X7, X6^Y6},  // 29 (addrlib 367)
    {X4^Y7, Y4^X7, X5^Y6, Y5^X6},  // 30 (addrlib 368)
    {X6^Y8, Y5^X9, X7^Y7, Y6^X8},  // 31 (addrlib 194)
    {X5^Y7, Y4^X8, X6^Y6, Y5^X7},  // 32 (addrlib 369)
    {X3^Y7, Y4^X7, X5^Y6, Y5^X6},  // 33 (addrlib 370)
    {Y3^X8, X5^Y7, X6^Y6, Y5^X7},  // 34 (addrlib 196)
    {Y3^X7, X3^Y7, X5^Y6, Y5^X6},  // 35 (addrlib 197)
    {X6, Y6^X9, X7^Y8, Y7^X8},  // 36 (addrlib 219)
    {Y5, X6^Y8, X7^Y7, Y6^X8},  // 37 (addrlib 371)
    {Y3, Y5^X8, X6^Y7, Y6^X7},  // 38 (addrlib 372)
    {X3, Y3^X8, X6^Y6, Y5^X7},  // 39 (addrlib 373)
    {Y2, Y3^X7, X3^Y6, Y5^X6},  // 40 (addrlib 374)
    {Y6^X9, X7^Y8, Y7^X8, Z0^X5^Y5},  // 41 (addrlib 203)
    {X6^Y8, Y6^X8, X7^Y7, Z0^X5^Y5},  // 42 (addrlib 204)
    {X5^Y8, X6^Y7, Y6^X7, Z0^X5^Y5},  // 43 (addrlib 205)
    {Y3^X7, X5^Y7, X6^Y6, Z0^X5^Y5},  // 44 (addrlib 206)
    {X3^Y7, Y3^X6, X5^Y6, Z0^X5^Y5},  // 45 (addrlib 207)
    {X5, X6^Y8, Y6^X8, X7^Y7},  // 46 (addrlib 375)
    {Y3, X5^Y8, X6^Y7, Y6^X7},  // 47 (addrlib 376)
    {X3, Y3^X7, X5^Y7, X6^Y6},  // 48 (addrlib 377)
    {Y2, X3^Y7, Y3^X6, X5^Y6},  // 49 (addrlib 378)
    {X6, Y6, X7^Y8, Y7^X8},  // 50 (addrlib 379)
    {Y3, X6, Y6^X8, X7^Y7},  // 51 (addrlib 380)
    {X3, Y3, X6^Y7, Y6^X7},  // 52 (addrlib 381)
    {Y2, X3, Y3^X7, X6^Y6},  // 53 (addrlib 382)
    {X2, Y2, X3^Y6, Y3^X6},  // 54 (addrlib 383)
    {Y6, X7^Y8, Y7^X8, Z0^X5^Y6},  // 55 (addrlib 669)
    {X6, X7^Y7, Y6^X8, Z0^X5^Y6},  // 56 (addrlib 670)
    {Y3, X6^Y7, Y6^X7, Z0^X5^Y6},  // 57 (addrlib 671)
    {X3, Y3^X7, X6^Y6, Z0^X5^Y6},  // 58 (addrlib 387)
    {Y2, Y3^X6, X3^Y6, Z0^X5^Y6},  // 59 (addrlib 388)
    {Y3, X6, X7^Y7, Y6^X8},  // 60 (addrlib 389)
    {X2, Y2, Y3^X6, X3^Y6},  // 61 (addrlib 390)
    {X6^X8^Y8, Y6, X7, Y7^X8},  // 62 (addrlib 672)
    {X6^X8^Y8, Y3, Y6, X7^Y7},  // 63 (addrlib 673)
    {X6^X8^Y8, X3, Y3, Y6^X7},  // 64 (addrlib 674)
    {X6^X8^Y8, Y2, X3, Y3^X7},  // 65 (addrlib 675)
    {X3^X8^Y8, X2, Y2, Y3^X6},  // 66 (addrlib 676)
    {X6, X7, Y7^X8, Z0^X6^Y6},  // 67 (addrlib 677)
    {Y3, X6, X7^Y7, Z0^X6^Y6},  // 68 (addrlib 678)
    {X3, Y3, X6^Y7, Z0^X6^Y6},  // 69 (addrlib 679)
    {Y2, X3, Y3^X7, Z0^X6^Y6},  // 70 (addrlib 399)
    {X2, X3, Y3^X6, Y2^X6^Y6},  // 71 (addrlib 400)
    {Z0^X6^Y6, X6, X7, Y7^X8},  // 72 (addrlib 680)
    {Z0^X6^Y6, Y3, X6, X7^Y7},  // 73 (addrlib 681)
    {Z0^X6^Y6, X3, Y3, X6^Y7},  // 74 (addrlib 682)
    {Z0^X6^Y6, Y2, X3, Y3^X7},  // 75 (addrlib 404)
    {Y2^X6^Y6, X2, X3, Y3^X6},  // 76 (addrlib 405)
    {Z0^X6^Y6, X6^X9^Y9, X7, Y7},  // 77 (addrlib 505)
    {Z0^X6^Y6, X6^X9^Y9, Y3, X7},  // 78 (addrlib 506)
    {Z0^X6^Y6, X6^X9^Y9, X3, Y3},  // 79 (addrlib 507)
    {Z0^X6^Y6, X3^X9^Y9, Y2, Y3},  // 80 (addrlib 683)
    {Y2^X6^Y6, X3^X9^Y9, X2, Y3},  // 81 (addrlib 684)
    {Z1^Y6^X7, X7, Y7, Z0^X6^Y7},  // 82 (addrlib 685)
    {Z1^Y6^X7, Y3, X7, Z0^X6^Y7},  // 83 (addrlib 686)
    {Z1^Y6^X7, X3, Y3, Z0^X6^Y7},  // 84 (addrlib 687)
    {Y2^Y6^X7, X3, Y3, Z0^X6^Y7},  // 85 (addrlib 411)
    {Y2^Y6^X7, X3, Y3, X2^X6^Y7},  // 86 (addrlib 412)
    {Z1^Y6^X7, Z0^X6^Y7, X7, Y7},  // 87 (addrlib 513)
    {Z1^Y6^X7, Z0^X6^Y7, Y3, X7},  // 88 (addrlib 514)
    {Z1^Y6^X7, Z0^X6^Y7, X3, Y3},  // 89 (addrlib 515)
    {Y2^Y6^X7, Z0^X6^Y7, X3, Y3},  // 90 (addrlib 413)
    {Y2^Y6^X7, X2^X6^Y7, X3, Y3},  // 91 (addrlib 414)
    {Y6, X7^Y8, Y7^X8, X5^Y6},  // 92 (addrlib 384)
    {X6, X7^Y7, Y6^X8, X5^Y6},  // 93 (addrlib 385)
    {Y3, X6^Y7, Y6^X7, X5^Y6},  // 94 (addrlib 386)
    {X6^Y6, Y6, X7, Y7^X8},  // 95 (addrlib 391)
    {X6^Y6, Y3, Y6, X7^Y7},  // 96 (addrlib 392)
    {X6^Y6, X3, Y3, Y6^X7},  // 97 (addrlib 393)
    {X6^Y6, Y2, X3, Y3^X7},  // 98 (addrlib 394)
    {X3^Y6, X2, Y2, Y3^X6},  // 99 (addrlib 395)
    {X6, X7, Y7^X8, X6^Y6},  // 100 (addrlib 396)
    {Y3, X6, X7^Y7, X6^Y6},  // 101 (addrlib 397)
    {X3, Y3, X6^Y7, X6^Y6},  // 102 (addrlib 398)
    {X6^Y6, X6, X7, Y7^X8},  // 103 (addrlib 401)
    {X6^Y6, Y3, X6, X7^Y7},  // 104 (addrlib 402)
    {X6^Y6, X3, Y3, X6^Y7},  // 105 (addrlib 403)
    {X6^Y6, X6^Y8, X7, Y7},  // 106 (addrlib 240)
    {X6^Y6, X6^Y8, Y3, X7},  // 107 (addrlib 241)
    {X6^Y6, X6^Y8, X3, Y3},  // 108 (addrlib 242)
    {Z0^X6^Y6, X3^Y8, Y2, Y3},  // 109 (addrlib 406)
    {Y2^X6^Y6, X3^Y8, X2, Y3},  // 110 (addrlib 407)
    {Y6^X7, X7, Y7, X6^Y7},  // 111 (addrlib 408)
    {Y6^X7, Y3, X7, X6^Y7},  // 112 (addrlib 409)
    {Y6^X7, X3, Y3, X6^Y7},  // 113 (addrlib 410)
    {Y6^X7, X6^Y7, X7, Y7},  // 114 (addrlib 250)
    {Y6^X7, X6^Y7, Y3, X7},  // 115 (addrlib 251)
    {Y6^X7, X6^Y7, X3, Y3},  // 116 (addrlib 252)
    {X4, Z4, Y4, X5},  // 117 (addrlib 148)
    {X3, Z4, Y4, X4},  // 118 (addrlib 149)
    {X3, Z3, Y4, X4},  // 119 (addrlib 150)
    {X3, Z3, Y3, X4},  // 120 (addrlib 151)
    {X2, Z3, Y3, X3},  // 121 (addrlib 152)
    {X4^Y4^Z4, Z4, Y4, X5},  // 122 (addrlib 153)
    {X3^Y4^Z4, Z4, Y4, X4},  // 123 (addrlib 154)
    {X3^Z3^Y4, Z3, Y4, X4},  // 124 (addrlib 155)
    {X3^Y3^Z3, Z3, Y3, X4},  // 125 (addrlib 156)
    {X2^Y3^Z3, Z3, Y3, X3},  // 126 (addrlib 157)
    {X4^Y5^Z5, Y4^Z4^X5, Y4, X5},  // 127 (addrlib 158)
    {X3^Y5^Z5, X4^Y4^Z4, Y4, X4},  // 128 (addrlib 159)
    {X3^Z4^Y5, Z3^X4^Y4, Y4, X4},  // 129 (addrlib 160)
    {X3^Y4^Z4, Y3^Z3^X4, Y3, X4},  // 130 (addrlib 161)
    {X2^Y4^Z4, X3^Y3^Z3, Y3, X3},  // 131 (addrlib 162)
    {X4, Y4^Z4^X5, Y4, X5},  // 132 (addrlib 163)
    {X3, X4^Y4^Z4, Y4, X4},  // 133 (addrlib 164)
    {X3, Z3^X4^Y4, Y4, X4},  // 134 (addrlib 165)
    {X3, Y3^Z3^X4, Y3, X4},  // 135 (addrlib 166)
    {X2, X3^Y3^Z3, Y3, X3},  // 136 (addrlib 167)
    {X3, Z4, Y4, X5},  // 137 (addrlib 170)
    {X2, Z4, Y4, X3},  // 138 (addrlib 801)
    {X2, Z3, Y4, X3},  // 139 (addrlib 802)
    {Y3, X3, Z4, X5},  // 140 (addrlib 803)
    {Y3, X2, Z4, X3},  // 141 (addrlib 804)
    {Y3, X2, Z3, X3},  // 142 (addrlib 805)
    {Y2, X2, Y3, X3},  // 143 (addrlib 806)
    {Z3, X3, Z4, X5^Y5},  // 144 (addrlib 807)
    {X2, Z4, X3, Y2^X5^Y5},  // 145 (addrlib 808)
    {X2, Z3, X3, Y2^X5^Y5},  // 146 (addrlib 809)
    {X2, Y3, X3, Y1^X5^Y5},  // 147 (addrlib 810)
    {X2, Y3, X3, X1^X5^Y5},  // 148 (addrlib 811)
    {Y3, Z3, X3, Z4},  // 149 (addrlib 812)
    {Y2, Y3, X3, Z4},  // 150 (addrlib 813)
    {Z3, X3, Z4, X5^Y6},  // 151 (addrlib 814)
    {X2, Z4, X3, Z3^X5^Y6},  // 152 (addrlib 815)
    {X2, Z3, X3, Z2^X5^Y6},  // 153 (addrlib 816)
    {X2, Y3, X3, Z2^X5^Y6},  // 154 (addrlib 817)
    {Z3^X7, Y3, X3, Z4},  // 155 (addrlib 818)
    {Z3^X7, X2, Z4, X3},  // 156 (addrlib 819)
    {Z2^X7, X2, Z3, X3},  // 157 (addrlib 820)
    {Z2^X7, X2, Y3, X3},  // 158 (addrlib 821)
    {Z3, X3, Z4, Y3^X6^Y6},  // 159 (addrlib 822)
    {X2, Z4, X3, Y3^X6^Y6},  // 160 (addrlib 823)
    {X2, Z3, X3, Y3^X6^Y6},  // 161 (addrlib 824)
    {X2, Y3, X3, Y2^X6^Y6},  // 162 (addrlib 825)
    {Y3^X6^Y6, Z3, X3, Z4},  // 163 (addrlib 826)
    {Y3^X6^Y6, X2, Z4, X3},  // 164 (addrlib 827)
    {Y3^X6^Y6, X2, Z3, X3},  // 165 (addrlib 828)
    {Y2^X6^Y6, X2, Y3, X3},  // 166 (addrlib 829)
    {Y3^X6^Y6, Z3^X8, X3, Z4},  // 167 (addrlib 830)
    {X2^X6^Y6, Z3^X8, Z4, X3},  // 168 (addrlib 831)
    {X2^X6^Y6, Z2^X8, Z3, X3},  // 169 (addrlib 832)
    {X2^X6^Y6, Z2^X8, Y3, X3},  // 170 (addrlib 833)
    {Y3^Y6^X7, X3, Z4, Z3^X6^Y7},  // 171 (addrlib 834)
    {Y3^Y6^X7, Z4, X3, X2^X6^Y7},  // 172 (addrlib 835)
    {Y3^Y6^X7, Z3, X3, X2^X6^Y7},  // 173 (addrlib 836)
    {Y2^Y6^X7, Y3, X3, X2^X6^Y7},  // 174 (addrlib 837)
    {Y3^Y6^X7, Z3^X6^Y7, X3, Z4},  // 175 (addrlib 838)
    {Y3^Y6^X7, X2^X6^Y7, Z4, X3},  // 176 (addrlib 839)
    {Y3^Y6^X7, X2^X6^Y7, Z3, X3},  // 177 (addrlib 840)
    {Y2^Y6^X7, X2^X6^Y7, Y3, X3},  // 178 (addrlib 841)
};

// addrlib GFX10_SW_PATTERN_NIBBLE4, the entries the tables below use
constexpr std::uint64_t kNibble4[1][4] = {
    {0, 0, 0, 0},  // 0 (addrlib 0)
};

// addrlib GFX10_SW_4K_S_X_RBPLUS_PATINFO
constexpr PatInfo k4KSX[75] = {
    {1, 0, 1, 0, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_4K_S_X
    {1, 1, 2, 0, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_4K_S_X
    {1, 2, 3, 0, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_4K_S_X
    {1, 3, 4, 0, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_4K_S_X
    {1, 4, 5, 0, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 6, 0, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 7, 0, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 8, 0, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 9, 0, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 10, 0, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 11, 0, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 12, 0, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 13, 0, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 14, 0, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 15, 0, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 16, 0, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 17, 0, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 18, 0, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 19, 0, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 20, 0, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 21, 0, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 22, 0, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 23, 0, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 24, 0, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 25, 0, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 26, 0, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 27, 0, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 28, 0, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 29, 0, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 30, 0, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 31, 0, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 32, 0, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 33, 0, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 34, 0, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 35, 0, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 36, 0, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 37, 0, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 38, 0, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 39, 0, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 40, 0, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 41, 0, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 42, 0, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 43, 0, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 44, 0, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 45, 0, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 46, 0, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 47, 0, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 48, 0, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 49, 0, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 50, 0, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 51, 0, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 52, 0, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 53, 0, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 54, 0, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 55, 0, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 56, 0, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 57, 0, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 58, 0, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 59, 0, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 60, 0, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 61, 0, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 62, 0, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 63, 0, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 64, 0, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 65, 0, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 51, 0, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 52, 0, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 53, 0, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 54, 0, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 55, 0, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_4K_S_X
    {3, 0, 56, 0, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_4K_S_X
    {3, 1, 57, 0, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_4K_S_X
    {3, 2, 58, 0, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_4K_S_X
    {3, 3, 59, 0, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_4K_S_X
    {3, 4, 60, 0, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_4K_S_X
};

// addrlib GFX10_SW_4K_D_X_RBPLUS_PATINFO
constexpr PatInfo k4KDX[75] = {
    {1, 5, 1, 0, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_4K_D_X
    {1, 1, 2, 0, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_4K_D_X
    {1, 6, 3, 0, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_4K_D_X
    {1, 7, 4, 0, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_4K_D_X
    {1, 8, 5, 0, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 6, 0, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 7, 0, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 8, 0, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 9, 0, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 10, 0, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 11, 0, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 12, 0, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 13, 0, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 14, 0, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 15, 0, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 16, 0, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 17, 0, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 18, 0, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 19, 0, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 20, 0, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 21, 0, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 22, 0, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 23, 0, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 24, 0, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 25, 0, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 26, 0, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 27, 0, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 28, 0, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 29, 0, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 30, 0, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 31, 0, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 32, 0, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 33, 0, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 34, 0, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 35, 0, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 36, 0, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 37, 0, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 38, 0, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 39, 0, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 40, 0, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 41, 0, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 42, 0, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 43, 0, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 44, 0, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 45, 0, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 46, 0, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 47, 0, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 48, 0, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 49, 0, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 50, 0, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 51, 0, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 52, 0, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 53, 0, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 54, 0, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 55, 0, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 56, 0, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 57, 0, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 58, 0, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 59, 0, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 60, 0, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 61, 0, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 62, 0, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 63, 0, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 64, 0, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 65, 0, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 51, 0, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 52, 0, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 53, 0, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 54, 0, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 55, 0, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_4K_D_X
    {3, 5, 56, 0, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_4K_D_X
    {3, 1, 57, 0, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_4K_D_X
    {3, 6, 58, 0, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_4K_D_X
    {3, 7, 59, 0, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_4K_D_X
    {3, 8, 60, 0, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_4K_D_X
};

// addrlib GFX10_SW_64K_S_T_RBPLUS_PATINFO
constexpr PatInfo k64KST[75] = {
    {1, 0, 1, 1, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_S_T
    {1, 1, 2, 2, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_S_T
    {1, 2, 3, 3, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_S_T
    {1, 3, 4, 4, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_S_T
    {1, 4, 5, 5, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 66, 1, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 67, 2, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 68, 3, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 69, 4, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 70, 5, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 71, 1, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 72, 2, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 73, 3, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 74, 4, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 75, 5, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 76, 1, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 77, 2, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 78, 3, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 79, 4, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 80, 5, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 71, 1, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 72, 2, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 73, 3, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 74, 4, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 75, 5, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 76, 1, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 77, 2, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 78, 3, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 79, 4, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 80, 5, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 81, 1, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 82, 2, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 83, 3, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 84, 4, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 85, 5, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 76, 1, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 77, 2, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 78, 3, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 79, 4, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 80, 5, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 81, 1, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 82, 2, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 83, 3, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 84, 4, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 85, 5, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 86, 6, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 87, 7, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 88, 8, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 89, 9, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 90, 10, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 81, 1, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 82, 2, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 83, 3, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 84, 4, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 85, 5, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 86, 6, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 87, 7, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 88, 8, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 89, 9, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 90, 10, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 1, 11, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 2, 12, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 3, 13, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 4, 14, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 5, 15, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 86, 6, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 87, 7, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 88, 8, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 89, 9, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 90, 10, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_S_T
    {2, 0, 1, 11, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_S_T
    {2, 1, 2, 12, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_S_T
    {2, 2, 3, 13, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_S_T
    {2, 3, 4, 14, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_S_T
    {2, 4, 5, 15, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_S_T
};

// addrlib GFX10_SW_64K_D_T_RBPLUS_PATINFO
constexpr PatInfo k64KDT[75] = {
    {1, 5, 1, 1, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_D_T
    {1, 1, 2, 2, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_D_T
    {1, 6, 3, 3, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_D_T
    {1, 7, 4, 4, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_D_T
    {1, 8, 5, 5, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 66, 1, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 67, 2, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 68, 3, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 69, 4, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 70, 5, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 71, 1, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 72, 2, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 73, 3, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 74, 4, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 75, 5, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 76, 1, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 77, 2, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 78, 3, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 79, 4, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 80, 5, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 71, 1, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 72, 2, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 73, 3, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 74, 4, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 75, 5, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 76, 1, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 77, 2, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 78, 3, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 79, 4, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 80, 5, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 81, 1, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 82, 2, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 83, 3, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 84, 4, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 85, 5, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 76, 1, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 77, 2, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 78, 3, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 79, 4, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 80, 5, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 81, 1, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 82, 2, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 83, 3, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 84, 4, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 85, 5, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 86, 6, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 87, 7, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 88, 8, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 89, 9, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 90, 10, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 81, 1, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 82, 2, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 83, 3, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 84, 4, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 85, 5, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 86, 6, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 87, 7, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 88, 8, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 89, 9, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 90, 10, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 1, 11, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 2, 12, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 3, 13, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 4, 14, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 5, 15, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 86, 6, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 87, 7, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 88, 8, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 89, 9, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 90, 10, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_D_T
    {2, 5, 1, 11, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_D_T
    {2, 1, 2, 12, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_D_T
    {2, 6, 3, 13, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_D_T
    {2, 7, 4, 14, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_D_T
    {2, 8, 5, 15, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_D_T
};

// addrlib GFX10_SW_64K_S_X_RBPLUS_PATINFO
constexpr PatInfo k64KSX[75] = {
    {1, 0, 1, 1, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_S_X
    {1, 1, 2, 2, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_S_X
    {1, 2, 3, 3, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_S_X
    {1, 3, 4, 4, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_S_X
    {1, 4, 5, 5, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 6, 1, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 7, 2, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 8, 3, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 9, 4, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 10, 5, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 11, 1, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 12, 2, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 13, 3, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 14, 4, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 15, 5, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 16, 1, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 17, 2, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 18, 3, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 19, 4, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 20, 5, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 21, 1, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 22, 2, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 23, 3, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 24, 4, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 25, 5, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 26, 1, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 27, 2, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 28, 3, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 29, 4, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 30, 5, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 31, 1, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 32, 2, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 33, 3, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 34, 4, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 35, 5, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 36, 1, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 37, 2, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 38, 3, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 39, 4, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 40, 5, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 41, 1, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 42, 2, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 43, 3, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 44, 4, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 45, 5, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 91, 16, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 92, 17, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 93, 18, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 94, 19, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 95, 20, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 51, 1, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 52, 2, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 53, 3, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 54, 4, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 55, 5, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 96, 16, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 97, 17, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 98, 18, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 99, 19, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 100, 20, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 101, 21, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 102, 22, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 103, 23, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 104, 24, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 105, 25, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 106, 16, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 107, 17, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 108, 18, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 109, 19, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 110, 20, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_S_X
    {3, 0, 111, 21, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_S_X
    {3, 1, 112, 22, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_S_X
    {3, 2, 113, 23, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_S_X
    {3, 3, 114, 24, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_S_X
    {3, 4, 115, 25, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_S_X
};

// addrlib GFX10_SW_64K_D_X_RBPLUS_PATINFO
constexpr PatInfo k64KDX[75] = {
    {1, 5, 1, 1, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_D_X
    {1, 1, 2, 2, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_D_X
    {1, 6, 3, 3, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_D_X
    {1, 7, 4, 4, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_D_X
    {1, 8, 5, 5, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 6, 1, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 7, 2, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 8, 3, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 9, 4, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 10, 5, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 11, 1, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 12, 2, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 13, 3, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 14, 4, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 15, 5, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 16, 1, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 17, 2, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 18, 3, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 19, 4, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 20, 5, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 21, 1, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 22, 2, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 23, 3, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 24, 4, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 25, 5, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 26, 1, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 27, 2, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 28, 3, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 29, 4, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 30, 5, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 31, 1, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 32, 2, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 33, 3, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 34, 4, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 35, 5, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 36, 1, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 37, 2, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 38, 3, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 39, 4, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 40, 5, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 41, 1, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 42, 2, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 43, 3, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 44, 4, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 45, 5, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 91, 16, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 92, 17, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 93, 18, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 94, 19, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 95, 20, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 51, 1, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 52, 2, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 53, 3, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 54, 4, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 55, 5, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 96, 16, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 97, 17, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 98, 18, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 99, 19, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 100, 20, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 101, 21, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 102, 22, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 103, 23, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 104, 24, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 105, 25, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 106, 16, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 107, 17, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 108, 18, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 109, 19, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 110, 20, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_D_X
    {3, 5, 111, 21, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_D_X
    {3, 1, 112, 22, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_D_X
    {3, 6, 113, 23, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_D_X
    {3, 7, 114, 24, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_D_X
    {3, 8, 115, 25, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_D_X
};

// addrlib GFX10_SW_64K_R_X_1xaa_RBPLUS_PATINFO
constexpr PatInfo k64KRX[75] = {
    {2, 0, 116, 26, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {2, 1, 117, 27, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {2, 6, 118, 28, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {2, 7, 119, 29, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {2, 8, 120, 30, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 121, 26, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 122, 31, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 123, 28, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 124, 32, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 125, 33, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 126, 26, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 127, 31, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 128, 28, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 129, 34, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 130, 35, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 131, 36, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 132, 37, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 133, 38, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 134, 39, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 135, 40, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 136, 41, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 137, 42, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 138, 43, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 139, 44, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 140, 45, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 141, 36, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 142, 46, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 143, 47, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 144, 48, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 145, 49, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 146, 50, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 146, 51, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 146, 52, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 146, 53, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 146, 54, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 147, 55, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 148, 56, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 149, 57, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 150, 58, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 151, 59, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 152, 50, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 152, 60, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 152, 52, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 152, 53, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 152, 61, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 152, 62, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 152, 63, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 152, 64, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 152, 65, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 152, 66, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 153, 67, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 153, 68, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 153, 69, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 153, 70, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 154, 71, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 153, 72, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 153, 73, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 153, 74, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 153, 75, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 154, 76, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 153, 77, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 153, 78, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 153, 79, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 153, 80, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 154, 81, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 155, 82, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 155, 83, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 155, 84, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 156, 85, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 157, 86, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_R_X 1xaa
    {3, 0, 155, 87, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_R_X 1xaa
    {3, 1, 155, 88, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_R_X 1xaa
    {3, 6, 155, 89, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_R_X 1xaa
    {3, 7, 156, 90, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_R_X 1xaa
    {3, 8, 157, 91, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_R_X 1xaa
};

// addrlib GFX10_SW_64K_Z_X_1xaa_RBPLUS_PATINFO
constexpr PatInfo k64KZX[75] = {
    {2, 9, 116, 26, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {2, 10, 117, 27, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {2, 11, 118, 28, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {2, 12, 119, 29, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {2, 8, 120, 30, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 121, 26, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 122, 31, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 123, 28, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 124, 32, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 125, 33, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 126, 26, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 127, 31, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 128, 28, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 129, 34, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 130, 35, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 158, 36, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 159, 37, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 160, 38, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 161, 39, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 162, 40, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 136, 41, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 137, 42, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 138, 43, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 139, 44, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 140, 45, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 141, 36, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 142, 46, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 143, 47, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 144, 48, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 145, 49, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 163, 50, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 163, 51, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 163, 52, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 163, 53, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 163, 54, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 164, 92, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 165, 93, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 166, 94, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 150, 58, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 151, 59, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 167, 50, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 167, 60, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 167, 52, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 152, 53, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 152, 61, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 167, 95, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 167, 96, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 167, 97, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 152, 98, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 152, 99, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 168, 100, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 168, 101, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 168, 102, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 153, 70, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 154, 71, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 168, 103, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 168, 104, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 168, 105, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 153, 75, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 154, 76, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 168, 106, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 168, 107, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 168, 108, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 153, 109, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 154, 110, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 169, 111, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 169, 112, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 169, 113, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 156, 85, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 157, 86, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
    {3, 9, 169, 114, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_Z_X 1xaa
    {3, 10, 169, 115, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_Z_X 1xaa
    {3, 11, 169, 116, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_Z_X 1xaa
    {3, 12, 156, 90, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_Z_X 1xaa
    {3, 8, 157, 91, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_Z_X 1xaa
};

// addrlib GFX10_SW_4K_S3_X_RBPLUS_PATINFO
constexpr PatInfo k4KS3X[75] = {
    {1, 13, 170, 0, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_4K_S3_X
    {1, 14, 171, 0, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_4K_S3_X
    {1, 15, 172, 0, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_4K_S3_X
    {1, 16, 173, 0, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_4K_S3_X
    {1, 17, 174, 0, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 175, 0, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 176, 0, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 177, 0, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 178, 0, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 179, 0, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 180, 0, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 181, 0, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 182, 0, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 183, 0, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 184, 0, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 185, 0, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 186, 0, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 187, 0, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 188, 0, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 189, 0, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 180, 0, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 181, 0, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 182, 0, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 183, 0, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 184, 0, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 185, 0, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 186, 0, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 187, 0, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 188, 0, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 189, 0, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 190, 0, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 191, 0, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 192, 0, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 193, 0, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 194, 0, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 185, 0, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 186, 0, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 187, 0, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 188, 0, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 189, 0, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 190, 0, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 191, 0, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 192, 0, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 193, 0, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 194, 0, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 190, 0, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 191, 0, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 192, 0, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 193, 0, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 194, 0, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 190, 0, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 191, 0, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 192, 0, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 193, 0, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 194, 0, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 190, 0, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 191, 0, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 192, 0, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 193, 0, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 194, 0, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 190, 0, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 191, 0, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 192, 0, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 193, 0, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 194, 0, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 190, 0, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 191, 0, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 192, 0, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 193, 0, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 194, 0, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_4K_S3_X
    {3, 13, 190, 0, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_4K_S3_X
    {3, 14, 191, 0, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_4K_S3_X
    {3, 15, 192, 0, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_4K_S3_X
    {3, 16, 193, 0, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_4K_S3_X
    {3, 17, 194, 0, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_4K_S3_X
};

// addrlib GFX10_SW_64K_S3_X_RBPLUS_PATINFO
constexpr PatInfo k64KS3X[75] = {
    {1, 13, 170, 117, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_S3_X
    {1, 14, 171, 118, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_S3_X
    {1, 15, 172, 119, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_S3_X
    {1, 16, 173, 120, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_S3_X
    {1, 17, 174, 121, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 175, 117, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 176, 118, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 177, 119, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 178, 120, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 179, 121, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 180, 117, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 181, 118, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 182, 119, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 183, 120, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 184, 121, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 185, 117, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 186, 118, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 187, 119, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 188, 120, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 189, 121, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 180, 117, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 181, 118, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 182, 119, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 183, 120, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 184, 121, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 185, 117, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 186, 118, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 187, 119, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 188, 120, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 189, 121, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 190, 117, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 191, 118, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 192, 119, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 193, 120, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 194, 121, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 185, 117, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 186, 118, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 187, 119, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 188, 120, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 189, 121, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 190, 117, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 191, 118, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 192, 119, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 193, 120, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 194, 121, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 195, 122, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 196, 123, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 197, 124, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 198, 125, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 199, 126, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 190, 117, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 191, 118, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 192, 119, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 193, 120, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 194, 121, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 195, 122, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 196, 123, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 197, 124, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 198, 125, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 199, 126, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 200, 127, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 201, 128, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 202, 129, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 203, 130, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 204, 131, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 195, 122, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 196, 123, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 197, 124, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 198, 125, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 199, 126, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_S3_X
    {3, 13, 200, 127, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_S3_X
    {3, 14, 201, 128, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_S3_X
    {3, 15, 202, 129, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_S3_X
    {3, 16, 203, 130, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_S3_X
    {3, 17, 204, 131, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_S3_X
};

// addrlib GFX10_SW_64K_S3_T_RBPLUS_PATINFO
constexpr PatInfo k64KS3T[75] = {
    {1, 13, 170, 117, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_S3_T
    {1, 14, 171, 118, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_S3_T
    {1, 15, 172, 119, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_S3_T
    {1, 16, 173, 120, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_S3_T
    {1, 17, 174, 121, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 175, 117, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 176, 118, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 177, 119, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 178, 120, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 179, 121, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 180, 117, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 181, 118, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 182, 119, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 183, 120, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 184, 121, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 205, 117, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 206, 118, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 207, 119, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 208, 120, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 209, 121, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 180, 117, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 181, 118, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 182, 119, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 183, 120, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 184, 121, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 205, 117, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 206, 118, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 207, 119, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 208, 120, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 209, 121, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 210, 117, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 211, 118, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 212, 119, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 213, 120, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 214, 121, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 205, 117, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 206, 118, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 207, 119, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 208, 120, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 209, 121, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 210, 117, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 211, 118, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 212, 119, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 213, 120, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 214, 121, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 215, 122, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 216, 123, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 217, 124, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 218, 125, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 219, 126, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 210, 117, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 211, 118, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 212, 119, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 213, 120, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 214, 121, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 215, 122, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 216, 123, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 217, 124, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 218, 125, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 219, 126, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 170, 132, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 171, 133, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 172, 134, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 173, 135, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 174, 136, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 215, 122, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 216, 123, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 217, 124, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 218, 125, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 219, 126, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_S3_T
    {3, 13, 170, 132, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_S3_T
    {3, 14, 171, 133, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_S3_T
    {3, 15, 172, 134, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_S3_T
    {3, 16, 173, 135, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_S3_T
    {3, 17, 174, 136, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_S3_T
};

// addrlib GFX10_SW_64K_D3_X_RBPLUS_PATINFO
constexpr PatInfo k64KD3X[75] = {
    {1, 18, 170, 117, 0},  // 1 pipes (1 PKRs) 1 bpe @ SW_64K_D3_X
    {1, 19, 171, 118, 0},  // 1 pipes (1 PKRs) 2 bpe @ SW_64K_D3_X
    {1, 20, 172, 119, 0},  // 1 pipes (1 PKRs) 4 bpe @ SW_64K_D3_X
    {1, 21, 173, 120, 0},  // 1 pipes (1 PKRs) 8 bpe @ SW_64K_D3_X
    {1, 22, 174, 121, 0},  // 1 pipes (1 PKRs) 16 bpe @ SW_64K_D3_X
    {2, 18, 220, 137, 0},  // 2 pipes (1-2 PKRs) 1 bpe @ SW_64K_D3_X
    {2, 19, 220, 138, 0},  // 2 pipes (1-2 PKRs) 2 bpe @ SW_64K_D3_X
    {2, 20, 221, 139, 0},  // 2 pipes (1-2 PKRs) 4 bpe @ SW_64K_D3_X
    {2, 21, 222, 121, 0},  // 2 pipes (1-2 PKRs) 8 bpe @ SW_64K_D3_X
    {3, 22, 223, 121, 0},  // 2 pipes (1-2 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 224, 140, 0},  // 4 pipes (1-2 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 224, 141, 0},  // 4 pipes (1-2 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 225, 142, 0},  // 4 pipes (1-2 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 226, 143, 0},  // 4 pipes (1-2 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 227, 143, 0},  // 4 pipes (1-2 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 228, 140, 0},  // 8 pipes (2 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 228, 141, 0},  // 8 pipes (2 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 229, 142, 0},  // 8 pipes (2 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 230, 143, 0},  // 8 pipes (2 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 231, 143, 0},  // 8 pipes (2 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 232, 144, 0},  // 4 pipes (4 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 233, 145, 0},  // 4 pipes (4 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 234, 146, 0},  // 4 pipes (4 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 235, 147, 0},  // 4 pipes (4 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 236, 148, 0},  // 4 pipes (4 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 237, 149, 0},  // 8 pipes (4 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 238, 141, 0},  // 8 pipes (4 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 239, 142, 0},  // 8 pipes (4 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 240, 143, 0},  // 8 pipes (4 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 241, 143, 0},  // 8 pipes (4 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 242, 150, 0},  // 16 pipes (4 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 243, 141, 0},  // 16 pipes (4 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 244, 142, 0},  // 16 pipes (4 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 245, 143, 0},  // 16 pipes (4 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 246, 143, 0},  // 16 pipes (4 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 247, 151, 0},  // 8 pipes (8 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 247, 152, 0},  // 8 pipes (8 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 247, 153, 0},  // 8 pipes (8 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 248, 154, 0},  // 8 pipes (8 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 249, 154, 0},  // 8 pipes (8 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 250, 149, 0},  // 16 pipes (8 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 251, 141, 0},  // 16 pipes (8 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 252, 142, 0},  // 16 pipes (8 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 253, 143, 0},  // 16 pipes (8 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 254, 143, 0},  // 16 pipes (8 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 250, 155, 0},  // 32 pipes (8 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 255, 156, 0},  // 32 pipes (8 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 255, 157, 0},  // 32 pipes (8 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 256, 158, 0},  // 32 pipes (8 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 257, 158, 0},  // 32 pipes (8 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 258, 159, 0},  // 16 pipes (16 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 259, 160, 0},  // 16 pipes (16 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 260, 161, 0},  // 16 pipes (16 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 261, 162, 0},  // 16 pipes (16 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 262, 162, 0},  // 16 pipes (16 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 258, 163, 0},  // 32 pipes (16 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 259, 164, 0},  // 32 pipes (16 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 260, 165, 0},  // 32 pipes (16 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 261, 166, 0},  // 32 pipes (16 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 262, 166, 0},  // 32 pipes (16 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 258, 167, 0},  // 64 pipes (16 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 263, 168, 0},  // 64 pipes (16 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 263, 169, 0},  // 64 pipes (16 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 264, 170, 0},  // 64 pipes (16 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 265, 170, 0},  // 64 pipes (16 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 266, 171, 0},  // 32 pipes (32 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 267, 172, 0},  // 32 pipes (32 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 268, 173, 0},  // 32 pipes (32 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 269, 174, 0},  // 32 pipes (32 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 270, 174, 0},  // 32 pipes (32 PKRs) 16 bpe @ SW_64K_D3_X
    {3, 18, 266, 175, 0},  // 64 pipes (32 PKRs) 1 bpe @ SW_64K_D3_X
    {3, 19, 267, 176, 0},  // 64 pipes (32 PKRs) 2 bpe @ SW_64K_D3_X
    {3, 20, 268, 177, 0},  // 64 pipes (32 PKRs) 4 bpe @ SW_64K_D3_X
    {4, 21, 269, 178, 0},  // 64 pipes (32 PKRs) 8 bpe @ SW_64K_D3_X
    {4, 22, 270, 178, 0},  // 64 pipes (32 PKRs) 16 bpe @ SW_64K_D3_X
};
// clang-format on

}  // namespace pz::graphics::console_texture::xor_patterns
