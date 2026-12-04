// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/core/cpu_features.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#define PZ_ARCH_X86 1
#else
#define PZ_ARCH_X86 0
#endif

#if PZ_ARCH_X86
#if defined(__clang__) && !defined(_MSC_VER)
#include <cpuid.h>
#include <immintrin.h>
#elif defined(_MSC_VER)
#include <immintrin.h>
#include <intrin.h>
#endif
#endif

namespace pz::core {

namespace {

#if PZ_ARCH_X86

void cpuid_ex(std::uint32_t (&regs)[4], std::uint32_t leaf, std::uint32_t subleaf = 0) noexcept {
#if defined(__clang__) && !defined(_MSC_VER)
    __cpuid_count(leaf, subleaf, regs[0], regs[1], regs[2], regs[3]);
#elif defined(_MSC_VER)
    int raw[4]{};
    __cpuidex(raw, static_cast<int>(leaf), static_cast<int>(subleaf));
    for (std::size_t i = 0; i < 4; ++i) {
        regs[i] = static_cast<std::uint32_t>(raw[i]);
    }
#else
    (void)leaf;
    (void)subleaf;
    regs[0] = 0;
    regs[1] = 0;
    regs[2] = 0;
    regs[3] = 0;
#endif
}

#if defined(__clang__)
__attribute__((target("xsave")))
std::uint64_t read_xcr0() noexcept {
    return static_cast<std::uint64_t>(_xgetbv(0));
}
#elif defined(_MSC_VER)
std::uint64_t read_xcr0() noexcept {
    return static_cast<std::uint64_t>(_xgetbv(0));
}
#else
std::uint64_t read_xcr0() noexcept {
    return 0;
}
#endif

constexpr bool has_bit(std::uint32_t reg, unsigned bit) noexcept {
    return (reg & (1u << bit)) != 0u;
}

#endif  // PZ_ARCH_X86

}  // namespace

CpuFeatures query_cpu_features() noexcept {
    CpuFeatures features{};

#if PZ_ARCH_X86
    std::uint32_t regs[4]{};

    // Leaf 0: maximum basic leaf and vendor ID string (EBX, EDX, ECX).
    cpuid_ex(regs, 0u, 0u);
    const std::uint32_t max_basic_leaf = regs[0];
    std::memcpy(&features.vendor[0], &regs[1], sizeof(std::uint32_t));
    std::memcpy(&features.vendor[4], &regs[3], sizeof(std::uint32_t));
    std::memcpy(&features.vendor[8], &regs[2], sizeof(std::uint32_t));
    features.vendor[12] = '\0';

    // Leaf 1: processor feature flags and CLFLUSH line size.
    if (max_basic_leaf >= 1u) {
        cpuid_ex(regs, 1u, 0u);
        const std::uint32_t ebx = regs[1];
        const std::uint32_t ecx = regs[2];

        const std::uint32_t clflush_size = ((ebx >> 8u) & 0xFFu) * 8u;
        if (clflush_size != 0u) {
            features.cache_line_bytes = clflush_size;
        }

        features.pclmulqdq = has_bit(ecx, 1u);
        features.fma3 = has_bit(ecx, 12u);
        features.cx16 = has_bit(ecx, 13u);
        features.sse4_1 = has_bit(ecx, 19u);
        features.sse4_2 = has_bit(ecx, 20u);
        features.movbe = has_bit(ecx, 22u);
        features.popcnt = has_bit(ecx, 23u);
        features.aes = has_bit(ecx, 25u);
        const bool osxsave = has_bit(ecx, 27u);
        features.avx = has_bit(ecx, 28u);
        features.f16c = has_bit(ecx, 29u);

        if (osxsave) {
            const std::uint64_t xcr0 = read_xcr0();
            // XCR0 bits 1 (XMM) and 2 (YMM) must both be enabled by the OS for AVX/AVX2.
            constexpr std::uint64_t kAvxStateMask = 0x6ULL;
            // XCR0 bits 1 (XMM), 2 (YMM), 5 (opmask), 6 (ZMM_Hi256), 7 (Hi16_ZMM) for AVX-512.
            constexpr std::uint64_t kAvx512StateMask = 0xE6ULL;

            features.os_xsave_avx = (xcr0 & kAvxStateMask) == kAvxStateMask;
            features.os_xsave_avx512 = (xcr0 & kAvx512StateMask) == kAvx512StateMask;
        }
    }

    // Leaf 7, Subleaf 0: structured extended feature flags.
    if (max_basic_leaf >= 7u) {
        cpuid_ex(regs, 7u, 0u);
        const std::uint32_t ebx = regs[1];
        const std::uint32_t ecx = regs[2];

        features.bmi1 = has_bit(ebx, 3u);
        features.avx2 = has_bit(ebx, 5u);
        features.bmi2 = has_bit(ebx, 8u);
        features.avx512f = has_bit(ebx, 16u);
        features.avx512dq = has_bit(ebx, 17u);
        features.sha = has_bit(ebx, 29u);
        features.avx512bw = has_bit(ebx, 30u);
        features.avx512vl = has_bit(ebx, 31u);

        features.waitpkg = has_bit(ecx, 5u);
    }

    // Extended leaves.
    cpuid_ex(regs, 0x80000000u, 0u);
    const std::uint32_t max_ext_leaf = regs[0];

    if (max_ext_leaf >= 0x80000001u) {
        cpuid_ex(regs, 0x80000001u, 0u);
        features.lzcnt = has_bit(regs[2], 5u);
    }

    if (max_ext_leaf >= 0x80000004u) {
        char raw_brand[49]{};
        for (std::uint32_t i = 0; i < 3u; ++i) {
            cpuid_ex(regs, 0x80000002u + i, 0u);
            std::memcpy(&raw_brand[i * 16u], regs, 16u);
        }
        raw_brand[48] = '\0';

        // Trim leading and trailing spaces that x86 vendors pad into the 48-byte brand string.
        std::size_t start = 0;
        while (start < 48u && raw_brand[start] == ' ') {
            ++start;
        }
        std::size_t end = std::strlen(&raw_brand[start]) + start;
        while (end > start && raw_brand[end - 1u] == ' ') {
            --end;
        }
        const std::size_t len = end - start;
        std::memcpy(features.brand, &raw_brand[start], len);
        features.brand[len] = '\0';
    }

    if (max_ext_leaf >= 0x80000007u) {
        cpuid_ex(regs, 0x80000007u, 0u);
        features.invariant_tsc = has_bit(regs[3], 8u);
    }
#endif  // PZ_ARCH_X86

    return features;
}

const CpuFeatures& cpu_features() noexcept {
    static const CpuFeatures cached = query_cpu_features();
    return cached;
}

}  // namespace pz::core
