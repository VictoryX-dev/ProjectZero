// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace pz::core {

struct CpuFeatures {
    char vendor[13]{};
    char brand[49]{};
    std::uint32_t cache_line_bytes{64};
    bool sse4_1{false};
    bool sse4_2{false};
    bool popcnt{false};
    bool aes{false};
    bool pclmulqdq{false};
    bool avx{false};
    bool f16c{false};
    bool fma3{false};
    bool avx2{false};
    bool bmi1{false};
    bool bmi2{false};
    bool lzcnt{false};
    bool movbe{false};
    bool avx512f{false};
    bool avx512bw{false};
    bool avx512dq{false};
    bool avx512vl{false};
    bool sha{false};
    bool waitpkg{false};
    bool cx16{false};
    bool invariant_tsc{false};
    bool os_xsave_avx{false};
    bool os_xsave_avx512{false};

    [[nodiscard]] constexpr bool can_use_avx2() const noexcept { return avx2 && os_xsave_avx; }

    [[nodiscard]] constexpr bool can_use_avx512() const noexcept {
        return avx512f && avx512bw && avx512dq && avx512vl && os_xsave_avx512;
    }
};

[[nodiscard]] CpuFeatures query_cpu_features() noexcept;
[[nodiscard]] const CpuFeatures& cpu_features() noexcept;

}  // namespace pz::core
