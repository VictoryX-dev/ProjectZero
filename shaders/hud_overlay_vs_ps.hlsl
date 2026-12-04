// SPDX-License-Identifier: GPL-3.0-or-later
cbuffer HudConstants : register(b0) {
    uint gScreenWidth;
    uint gScreenHeight;
    uint gLineCount;
    uint gCharsPerLine;
    uint gGraphSampleCount;
    float gGraphMaxMs;
    float gPanelAlpha;
    uint gCharScale; // 1 = 8x8 px, 2 = 16x16 px
};

StructuredBuffer<uint> gTextChars : register(t0);       // 4 ASCII bytes packed per uint (little-endian)
StructuredBuffer<float> gFrametimeGraph : register(t1); // recent frametimes in ms

struct PsInput {
    float4 svPosition : SV_POSITION;
    float2 uv : TEXCOORD0;
};

PsInput vs_main(uint vertexId : SV_VertexID) {
    PsInput output;
    const float2 pos = float2((vertexId << 1) & 2, vertexId & 2);
    output.svPosition = float4(pos.x * 2.0f - 1.0f, 1.0f - pos.y * 2.0f, 0.0f, 1.0f);
    output.uv = pos;
    return output;
}

// Embedded 8x8 monochrome ASCII bitmap font for printable characters 0x20..0x7F.
// Each uint2 stores 8 rows (x = rows 0..3, y = rows 4..7), 8 bits per row (MSB = left pixel).
static const uint2 kFont8x8[96] = {
    uint2(0x00000000u, 0x00000000u), // ' ' (32)
    uint2(0x18181818u, 0x18001800u), // '!' (33)
    uint2(0x6C6C6C00u, 0x00000000u), // '"' (34)
    uint2(0x367F3636u, 0x7F360000u), // '#' (35)
    uint2(0x183E603Cu, 0x067C1800u), // '$' (36)
    uint2(0x62640810u, 0x26460000u), // '%' (37)
    uint2(0x384C386Eu, 0x643A0000u), // '&' (38)
    uint2(0x18183000u, 0x00000000u), // ''' (39)
    uint2(0x0C183030u, 0x30180C00u), // '(' (40)
    uint2(0x30180C0Cu, 0x0C183000u), // ')' (41)
    uint2(0x00663CFFu, 0x3C660000u), // '*' (42)
    uint2(0x0018187Eu, 0x18180000u), // '+' (43)
    uint2(0x00000000u, 0x00181830u), // ',' (44)
    uint2(0x0000007Eu, 0x00000000u), // '-' (45)
    uint2(0x00000000u, 0x00181800u), // '.' (46)
    uint2(0x02060C18u, 0x30604000u), // '/' (47)
    uint2(0x3C666E76u, 0x66663C00u), // '0' (48)
    uint2(0x18381818u, 0x18187E00u), // '1' (49)
    uint2(0x3C66061Cu, 0x30607E00u), // '2' (50)
    uint2(0x3C66061Cu, 0x06663C00u), // '3' (51)
    uint2(0x0C1C3C6Cu, 0x7E0C0C00u), // '4' (52)
    uint2(0x7E607C06u, 0x06663C00u), // '5' (53)
    uint2(0x3C607C66u, 0x66663C00u), // '6' (54)
    uint2(0x7E060C18u, 0x30303000u), // '7' (55)
    uint2(0x3C66663Cu, 0x66663C00u), // '8' (56)
    uint2(0x3C66663Eu, 0x060C3800u), // '9' (57)
    uint2(0x00181800u, 0x00181800u), // ':' (58)
    uint2(0x00181800u, 0x00181830u), // ';' (59)
    uint2(0x0C183060u, 0x30180C00u), // '<' (60)
    uint2(0x00007E00u, 0x7E000000u), // '=' (61)
    uint2(0x6030180Cu, 0x18306000u), // '>' (62)
    uint2(0x3C660C18u, 0x18001800u), // '?' (63)
    uint2(0x3C666E6Eu, 0x60623C00u), // '@' (64)
    uint2(0x183C6666u, 0x7E666600u), // 'A' (65)
    uint2(0x7C66667Cu, 0x66667C00u), // 'B' (66)
    uint2(0x3C666060u, 0x60663C00u), // 'C' (67)
    uint2(0x786C6666u, 0x666C7800u), // 'D' (68)
    uint2(0x7E60607Cu, 0x60607E00u), // 'E' (69)
    uint2(0x7E60607Cu, 0x60606000u), // 'F' (70)
    uint2(0x3C66606Eu, 0x66663E00u), // 'G' (71)
    uint2(0x6666667Eu, 0x66666600u), // 'H' (72)
    uint2(0x3C181818u, 0x18183C00u), // 'I' (73)
    uint2(0x1E0C0C0Cu, 0x6C6C3800u), // 'J' (74)
    uint2(0x666C7870u, 0x786C6600u), // 'K' (75)
    uint2(0x60606060u, 0x60607E00u), // 'L' (76)
    uint2(0x63777F6Bu, 0x63636300u), // 'M' (77)
    uint2(0x66767E7Eu, 0x6E666600u), // 'N' (78)
    uint2(0x3C666666u, 0x66663C00u), // 'O' (79)
    uint2(0x7C66667Cu, 0x60606000u), // 'P' (80)
    uint2(0x3C666666u, 0x6A6C3600u), // 'Q' (81)
    uint2(0x7C66667Cu, 0x6C666600u), // 'R' (82)
    uint2(0x3C66603Cu, 0x06663C00u), // 'S' (83)
    uint2(0x7E181818u, 0x18181800u), // 'T' (84)
    uint2(0x66666666u, 0x66663C00u), // 'U' (85)
    uint2(0x66666666u, 0x663C1800u), // 'V' (86)
    uint2(0x6363636Bu, 0x7F776300u), // 'W' (87)
    uint2(0x66663C18u, 0x3C666600u), // 'X' (88)
    uint2(0x6666663Cu, 0x18181800u), // 'Y' (89)
    uint2(0x7E060C18u, 0x30607E00u), // 'Z' (90)
    uint2(0x3C303030u, 0x30303C00u), // '[' (91)
    uint2(0x40603018u, 0x0C060200u), // '\' (92)
    uint2(0x3C0C0C0Cu, 0x0C0C3C00u), // ']' (93)
    uint2(0x183C6600u, 0x00000000u), // '^' (94)
    uint2(0x00000000u, 0x0000FF00u), // '_' (95)
    uint2(0x30180C00u, 0x00000000u), // '`' (96)
    uint2(0x00003C06u, 0x3E663E00u), // 'a' (97)
    uint2(0x60607C66u, 0x66667C00u), // 'b' (98)
    uint2(0x00003C60u, 0x60603C00u), // 'c' (99)
    uint2(0x06063E66u, 0x66663E00u), // 'd' (100)
    uint2(0x00003C66u, 0x7E603C00u), // 'e' (101)
    uint2(0x1C307C30u, 0x30303000u), // 'f' (102)
    uint2(0x00003E66u, 0x663E063Cu), // 'g' (103)
    uint2(0x60607C66u, 0x66666600u), // 'h' (104)
    uint2(0x18003818u, 0x18183C00u), // 'i' (105)
    uint2(0x0C001C0Cu, 0x0C6C3800u), // 'j' (106)
    uint2(0x6060666Cu, 0x786C6600u), // 'k' (107)
    uint2(0x38181818u, 0x18183C00u), // 'l' (108)
    uint2(0x0000667Fu, 0x6B636300u), // 'm' (109)
    uint2(0x00007C66u, 0x66666600u), // 'n' (110)
    uint2(0x00003C66u, 0x66663C00u), // 'o' (111)
    uint2(0x00007C66u, 0x667C6060u), // 'p' (112)
    uint2(0x00003E66u, 0x663E0606u), // 'q' (113)
    uint2(0x00006C76u, 0x60606000u), // 'r' (114)
    uint2(0x00003E60u, 0x3C067C00u), // 's' (115)
    uint2(0x30307C30u, 0x30301C00u), // 't' (116)
    uint2(0x00006666u, 0x66663E00u), // 'u' (117)
    uint2(0x00006666u, 0x663C1800u), // 'v' (118)
    uint2(0x00006363u, 0x6B7F3600u), // 'w' (119)
    uint2(0x0000663Cu, 0x183C6600u), // 'x' (120)
    uint2(0x00006666u, 0x663E063Cu), // 'y' (121)
    uint2(0x00007E0Cu, 0x18307E00u), // 'z' (122)
    uint2(0x0E181870u, 0x18180E00u), // '{' (123)
    uint2(0x18181800u, 0x18181800u), // '|' (124)
    uint2(0x7018180Eu, 0x18187000u), // '}' (125)
    uint2(0x324C0000u, 0x00000000u), // '~' (126)
    uint2(0x00000000u, 0x00000000u)  // DEL (127)
};

float sample_glyph(uint ch, uint gx, uint gy) {
    if (ch < 32u || ch > 127u) {
        return 0.0f;
    }
    const uint2 bits = kFont8x8[ch - 32u];
    const uint word = (gy < 4u) ? bits.x : bits.y;
    const uint rowShift = (3u - (gy & 3u)) * 8u;
    const uint rowByte = (word >> rowShift) & 0xFFu;
    const uint bitMask = 1u << (7u - gx);
    return ((rowByte & bitMask) != 0u) ? 1.0f : 0.0f;
}

float4 ps_main(PsInput input) : SV_Target0 {
    const uint px = (uint)input.svPosition.x;
    const uint py = (uint)input.svPosition.y;

    const uint scale = max(gCharScale, 1u);
    const uint cellW = 8u * scale;
    const uint cellH = 10u * scale; // 8px glyph + 2px leading

    const uint marginX = 20u;
    const uint marginY = 20u;
    const uint padX = 14u;
    const uint padY = 12u;

    const uint textBoxW = gCharsPerLine * cellW + padX * 2u;
    const uint textBoxH = gLineCount * cellH + padY * 2u;

    // Text panel in top-left
    if (px >= marginX && px < (marginX + textBoxW) &&
        py >= marginY && py < (marginY + textBoxH)) {
        const uint lx = px - marginX;
        const uint ly = py - marginY;

        // Subtle cyan border
        if (lx < 2u || ly < 2u || lx >= (textBoxW - 2u) || ly >= (textBoxH - 2u)) {
            return float4(0.18f, 0.72f, 0.92f, 0.85f);
        }

        float4 outCol = float4(0.04f, 0.06f, 0.10f, gPanelAlpha);
        if (lx >= padX && ly >= padY) {
            const uint tx = lx - padX;
            const uint ty = ly - padY;
            const uint colIdx = tx / cellW;
            const uint lineIdx = ty / cellH;
            if (colIdx < gCharsPerLine && lineIdx < gLineCount) {
                const uint gx = (tx % cellW) / scale;
                const uint gy = (ty % cellH) / scale;
                if (gx < 8u && gy < 8u) {
                    const uint flatCharIdx = lineIdx * gCharsPerLine + colIdx;
                    const uint packed = gTextChars[flatCharIdx >> 2u];
                    const uint ch = (packed >> ((flatCharIdx & 3u) * 8u)) & 0xFFu;
                    const float ink = sample_glyph(ch, gx, gy);
                    if (ink > 0.5f) {
                        const float3 fg = (lineIdx == 0u)
                            ? float3(0.35f, 0.92f, 1.0f)
                            : float3(0.94f, 0.96f, 0.98f);
                        outCol = float4(fg, 0.98f);
                    }
                }
            }
        }
        return outCol;
    }

    // Live frametime bar graph in top-right
    const uint barW = 3u * scale;
    const uint graphW = gGraphSampleCount * barW + padX * 2u;
    const uint graphH = 72u * scale;
    const uint graphX = (gScreenWidth > (graphW + marginX)) ? (gScreenWidth - graphW - marginX) : marginX;
    const uint graphY = marginY;

    if (gGraphSampleCount > 0u &&
        px >= graphX && px < (graphX + graphW) &&
        py >= graphY && py < (graphY + graphH)) {
        const uint lx = px - graphX;
        const uint ly = py - graphY;

        if (lx < 2u || ly < 2u || lx >= (graphW - 2u) || ly >= (graphH - 2u)) {
            return float4(0.18f, 0.72f, 0.92f, 0.85f);
        }

        float4 outCol = float4(0.04f, 0.06f, 0.10f, gPanelAlpha);
        if (lx >= padX && lx < (graphW - padX) && ly >= padY && ly < (graphH - padY)) {
            const uint sampleIdx = (lx - padX) / barW;
            if (sampleIdx < gGraphSampleCount) {
                const float ms = max(gFrametimeGraph[sampleIdx], 0.0f);
                const float norm = saturate(ms / max(gGraphMaxMs, 1.0f));
                const uint innerH = graphH - padY * 2u;
                const uint barPx = (uint)(norm * (float)innerH);
                const uint yFromBottom = (graphH - padY) - py + graphY;
                if (yFromBottom <= barPx) {
                    const float3 barCol = (ms > 16.67f)
                        ? float3(0.95f, 0.42f, 0.20f)
                        : float3(0.24f, 0.88f, 0.56f);
                    outCol = float4(barCol, 0.92f);
                }
            }
        }
        return outCol;
    }

    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}
