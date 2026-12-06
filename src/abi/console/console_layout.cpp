// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: the console device's resource layout answers - GetResourceAllocationInfo (device
// slot 0xc8), GetCustomHeapProperties (0xd0) and GetResourceAllocationInfo2 (0x360, the first method
// ID3D12Device8 adds). Which slots these are and what the console answers follow ReVIctory
// (GPL-3.0-or-later, commit 22c60db, crates/victory-gpu/src/resource.rs `allocation_info`,
// `allocation_info2`, `place`, `footprint`, `texture_layout`, `custom_heap_properties`; slot counts in
// crates/victory-gpu/src/device.rs `FUNCTIONS`). The argument order is the documented one of these
// struct-returning methods (d3d12.h C declarations: the object, then the result pointer), as for the
// GetDesc methods in console_resources.cpp; ReVIctory's allocation_info / custom_heap_properties take the
// result pointer first, which does not match that.
//
// Sizes are the console's: a buffer takes its width rounded up to 64 KiB, a texture its GFX10.3 layout
// (pz/graphics/console_texture_layout.hpp) rounded up to its alignment. A texture's layout value picks
// the swizzle mode: 0x100 | mode as given; row major linear; 64 KiB undefined (a reserved resource) the
// 64 KiB display mode; 0 (the device's choice) linear for 1D, the 64 KiB depth / render XOR mode for
// depth / render targets, else the 4 KiB standard mode - the rule this runtime's device applies
// everywhere it chooses (as ReVIctory's does). 64 KiB standard swizzle (layout 3; the options query
// answers it unsupported), formats and descriptions without a console layout answer the documented
// failure (size UINT64_MAX) and are recorded - no size is estimated.
//
// The host resources behind placed textures keep host layouts: CreatePlacedResource still refuses a
// texture whose host size does not fit the place the title chose (console_resources.cpp).
//
// The pipe / bank XOR modes (among them the default render target and depth layouts) are addressed only with the
// DIAGNOSTIC parameters of ConsoleRuntimeConfig::diagnostic_swizzle (console_diagnostic_swizzle.hpp, defined at
// the end of this file); their sizes never depend on them.

#include "console_internal.hpp"
#include "console_diagnostic_swizzle.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <string>
#include <type_traits>

#include "pz/graphics/console_texture_layout.hpp"

namespace pz::abi::console_gpu::detail {

namespace {

namespace ct = pz::graphics::console_texture;

constexpr std::uint64_t kKib64 = 64u * 1024u;
constexpr std::uint64_t kMib4 = 4u * 1024u * 1024u;

// D3D12_RESOURCE_DESC1: the plain description, then a sampler feedback mip region.
struct ResourceDesc1 {
    D3D12_RESOURCE_DESC desc;
    std::uint32_t mip_region[3];
};
static_assert(sizeof(D3D12_RESOURCE_DESC) == 0x38);
static_assert(sizeof(ResourceDesc1) == 72);
static_assert(sizeof(D3D12_RESOURCE_ALLOCATION_INFO1) == 24);

std::string device_text_of(const char* method, const std::string& what) {
    return std::string{"d3d12_xs device "} + method + ": " + what;
}

std::uint64_t round_up(std::uint64_t v, std::uint64_t to) noexcept {
    return (v + to - 1u) / to * to;
}

// The prefix of what console_texture() records about the diagnostic parameters (every caller: layout answers and
// textures in the title's memory).
constexpr const char* kDeviceLayouts = "d3d12_xs device texture layouts";

}  // namespace

// The console layout of texture description `d` (the device's rule for its layout value, above), or nullopt
// with `why` set when it is a layout or format this runtime has not got (empty: an invalid description).
std::optional<ct::Texture> console_texture(const D3D12_RESOURCE_DESC& d, std::string& why) {
    ct::Dimension dimension{};
    switch (d.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D: dimension = ct::Dimension::Tex1d; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D: dimension = ct::Dimension::Tex2d; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D: dimension = ct::Dimension::Tex3d; break;
    default: return std::nullopt;
    }
    const auto layout = static_cast<std::uint32_t>(d.Layout);
    std::uint32_t swizzle = 0;
    if (layout == 0u) {
        swizzle = dimension == ct::Dimension::Tex1d                              ? ct::kLinear
                  : (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0   ? ct::kSw64KBZX
                  : (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0   ? ct::kSw64KBRX
                                                                               : ct::kSw4KBS;
    } else if (layout == 1u) {
        swizzle = ct::kLinear;
    } else if (layout == 2u) {
        swizzle = ct::kSw64KBD;
    } else if (const auto mode = ct::layout_mode(layout); mode.has_value()) {
        swizzle = *mode;
    } else {
        why = "a texture of layout " + hex32(layout) + " (64 KiB standard swizzle or no console layout value)";
        return std::nullopt;
    }
    if (d.Width > UINT32_MAX) {
        return std::nullopt;
    }
    ct::TextureDesc desc{.dimension = dimension,
                         .width = static_cast<std::uint32_t>(d.Width),
                         .height = d.Height,
                         .depth_or_array = d.DepthOrArraySize,
                         .mips = d.MipLevels,
                         .format = static_cast<std::uint32_t>(d.Format),
                         .samples = std::max(d.SampleDesc.Count, 1u),
                         .swizzle = swizzle};
    const bool diagnostic = ct::format(desc.format).has_value() && apply_diagnostic_swizzle(desc, kDeviceLayouts);
    auto t = ct::make_texture(desc);
    if (t.has_value() && diagnostic) {
        diagnostic_swizzle_made(*t, kDeviceLayouts);
    }
    if (!t.has_value()) {
        if (!ct::format(static_cast<std::uint32_t>(d.Format)).has_value()) {
            why = "a texture of format " + hex32(static_cast<std::uint32_t>(d.Format)) + " (no console layout)";
        } else if (t.error() == ct::LayoutError::Unsupported) {
            why = "a texture of swizzle mode " + hex32(swizzle) + " (no console layout)";
        }
        return std::nullopt;  // otherwise an invalid description: the documented failure
    }
    return std::move(*t);
}

namespace {

// The console's size and alignment of `d`, or nullopt with `why` set.
std::optional<D3D12_RESOURCE_ALLOCATION_INFO> footprint(const D3D12_RESOURCE_DESC& d, std::string& why) {
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        const std::uint64_t alignment = std::max<std::uint64_t>(d.Alignment, kKib64);
        if (d.Width == 0u || d.Width > UINT64_MAX - kKib64 || !std::has_single_bit(alignment)) {
            return std::nullopt;  // invalid: the documented failure, nothing to record
        }
        return D3D12_RESOURCE_ALLOCATION_INFO{round_up(d.Width, kKib64), alignment};
    }
    const auto t = console_texture(d, why);
    if (!t.has_value()) {
        return std::nullopt;
    }
    const std::uint64_t minimum = d.SampleDesc.Count > 1u ? std::max(t->alignment, kMib4) : t->alignment;
    const std::uint64_t alignment = std::max<std::uint64_t>(d.Alignment, minimum);
    if (!std::has_single_bit(alignment) || t->size > UINT64_MAX - alignment) {
        return std::nullopt;
    }
    return D3D12_RESOURCE_ALLOCATION_INFO{round_up(t->size, alignment), alignment};
}

// resource.rs `place`: resources placed one after another; `each(i, info)` is told where each goes and at
// which alignment of its own. The whole is aligned to 64 KiB at least (as ReVIctory answers it).
template <typename Desc, typename Each>
D3D12_RESOURCE_ALLOCATION_INFO place(const char* method, UINT count, const Desc* descs, Each each) {
    D3D12_RESOURCE_ALLOCATION_INFO total{0u, kKib64};
    for (UINT i = 0; i < count; ++i) {
        std::string why;
        const D3D12_RESOURCE_DESC& d = [&]() -> const D3D12_RESOURCE_DESC& {
            if constexpr (std::is_same_v<Desc, ResourceDesc1>) {
                return descs[i].desc;
            } else {
                return descs[i];
            }
        }();
        const auto one = footprint(d, why);
        if (!one.has_value()) {
            if (!why.empty()) {
                note(device_text_of(method, why + " is not implemented (size UINT64_MAX)"));
            }
            for (UINT k = i; k < count; ++k) {
                each(k, D3D12_RESOURCE_ALLOCATION_INFO1{UINT64_MAX, 0u, UINT64_MAX});
            }
            return D3D12_RESOURCE_ALLOCATION_INFO{UINT64_MAX, 0u};
        }
        const std::uint64_t offset = round_up(total.SizeInBytes, one->Alignment);
        each(i, D3D12_RESOURCE_ALLOCATION_INFO1{offset, one->Alignment, one->SizeInBytes});
        total.SizeInBytes = offset + one->SizeInBytes;
        total.Alignment = std::max(total.Alignment, one->Alignment);
    }
    return total;
}

}  // namespace

D3D12_RESOURCE_ALLOCATION_INFO* WINAPI device_allocation_info(void* /*self*/, D3D12_RESOURCE_ALLOCATION_INFO* out,
                                                              UINT /*visible*/, UINT count,
                                                              const D3D12_RESOURCE_DESC* descs) noexcept {
    D3D12_RESOURCE_ALLOCATION_INFO r{UINT64_MAX, 0u};
    try {
        if (descs != nullptr || count == 0u) {
            r = place("GetResourceAllocationInfo", count, descs, [](UINT, const D3D12_RESOURCE_ALLOCATION_INFO1&) {});
        }
    } catch (...) {
    }
    if (out != nullptr) {
        *out = r;
    }
    return out;
}

D3D12_RESOURCE_ALLOCATION_INFO* WINAPI device_allocation_info2(void* /*self*/, D3D12_RESOURCE_ALLOCATION_INFO* out,
                                                               UINT /*visible*/, UINT count, const void* descs_in,
                                                               D3D12_RESOURCE_ALLOCATION_INFO1* each) noexcept {
    D3D12_RESOURCE_ALLOCATION_INFO r{UINT64_MAX, 0u};
    const auto* const descs = static_cast<const ResourceDesc1*>(descs_in);
    try {
        if (descs != nullptr || count == 0u) {
            r = place("GetResourceAllocationInfo2", count, descs, [each](UINT i, const D3D12_RESOURCE_ALLOCATION_INFO1& one) {
                if (each != nullptr) {
                    each[i] = one;
                }
            });
        }
    } catch (...) {
    }
    if (out != nullptr) {
        *out = r;
    }
    return out;
}

// What a standard heap type is as a custom heap on the console: memory is unified and cache-coherent
// (the architecture query answers so), so every type is in pool L0, default heaps are not CPU-visible
// and upload / readback heaps are write-back. Other types: unknown page property and pool.
D3D12_HEAP_PROPERTIES* WINAPI device_custom_heap_properties(void* /*self*/, D3D12_HEAP_PROPERTIES* out, UINT nodes,
                                                            D3D12_HEAP_TYPE type) noexcept {
    D3D12_HEAP_PROPERTIES p{};
    p.Type = D3D12_HEAP_TYPE_CUSTOM;
    switch (type) {
    case D3D12_HEAP_TYPE_DEFAULT: p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE; break;
    case D3D12_HEAP_TYPE_UPLOAD:
    case D3D12_HEAP_TYPE_READBACK: p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK; break;
    default: p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN; break;
    }
    p.MemoryPoolPreference =
        p.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_UNKNOWN ? D3D12_MEMORY_POOL_UNKNOWN : D3D12_MEMORY_POOL_L0;
    p.CreationNodeMask = std::max(nodes, 1u);
    p.VisibleNodeMask = std::max(nodes, 1u);
    if (out != nullptr) {
        *out = p;
    }
    return out;
}

// ---- DIAGNOSTIC pipe / bank XOR parameters (console_diagnostic_swizzle.hpp) ------------------------------------

namespace {

std::string diagnostic_text(const abi::ConsoleDiagnosticSwizzle& d) {
    return "pipes log2 " + std::to_string(d.pipes_log2) + ", packers log2 " + std::to_string(d.packers_log2) +
           ", base pipe / bank XOR " + hex32(d.pipe_bank_xor);
}

}  // namespace

bool apply_diagnostic_swizzle(ct::TextureDesc& desc, const std::string& who) {
    if (!ct::is_xor(desc.swizzle)) {
        return false;
    }
    Impl* const im = active();
    if (im == nullptr || !im->config.diagnostic_swizzle.has_value()) {
        return false;  // off: the XOR layouts keep their sizes and stay unaddressable
    }
    const abi::ConsoleDiagnosticSwizzle& d = *im->config.diagnostic_swizzle;
    const ct::PipeConfig pipes{.pipes_log2 = d.pipes_log2, .packers_log2 = d.packers_log2};
    if (!ct::valid_rb_plus(pipes)) {
        note("graphics DIAGNOSTIC: the diagnostic texture swizzle parameters (" + diagnostic_text(d) +
             ") are not a pipe / packer configuration addrlib has RB+ patterns for: not applied, the pipe / bank XOR "
             "layouts stay unaddressable");
        return false;
    }
    // Applying the parameters records nothing: that they were supplied is the run's diagnostic classification (the
    // gate report's diagnostic marker, which fails no gate), not a gap. Only what stays unsupported is recorded.
    if (desc.samples > 1u) {
        note(who + ": a multisampled texture of swizzle mode " + hex32(desc.swizzle) +
             " is not addressable under the diagnostic parameters (multisampled addresses are not implemented)");
        return false;
    }
    const std::uint32_t mask = ct::pipe_bank_xor_mask(desc.swizzle, pipes);
    if ((d.pipe_bank_xor & ~mask) != 0u) {
        note(who + ": a texture of swizzle mode " + hex32(desc.swizzle) + " is not addressable under the diagnostic "
             "parameters: the base pipe / bank XOR " + hex32(d.pipe_bank_xor) + " has bits outside the mode's mask " +
             hex32(mask) + " (not implemented; never clamped)");
        return false;
    }
    desc.pipes = pipes;
    desc.pipe_bank_xor[0] = d.pipe_bank_xor;
    return true;
}

void diagnostic_swizzle_made(const ct::Texture& t, const std::string& who) {
    if (t.planes.empty()) {
        return;
    }
    const ct::Layout& l = t.planes[0].layout;
    if (!l.addressable()) {
        note(who + ": a texture of swizzle mode " + hex32(l.desc.swizzle) + " with " +
             std::to_string(l.desc.element_bytes) + "-byte elements (" +
             (l.desc.dimension == ct::Dimension::Tex3d ? "3D" : "1D / 2D") +
             ") has no address equation here under the diagnostic parameters (4 KiB R_X, or 3D 64 KiB D_X with 8- or "
             "16-byte elements under 4 pipes or more; not implemented)");
        return;
    }
    if (t.planes.size() > 1u) {
        note(who + ": the stencil plane of a depth / stencil texture of swizzle mode " + hex32(l.desc.swizzle) +
             " takes no diagnostic pipe / bank XOR (there is no stencil-plane parameter): it is not addressable (not "
             "implemented)");
    }
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        ++im->stats.diagnostic_swizzle_layouts;
    }
}

}  // namespace pz::abi::console_gpu::detail
