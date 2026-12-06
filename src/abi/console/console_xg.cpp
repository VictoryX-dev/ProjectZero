// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: xg_xs.dll - the console's texture layout library. A title asks it which swizzle mode a
// texture should use (XGSuggestSwizzleMode), and through a texture computer (XGCreateTextureComputer) how
// large the texture is, where each mip, slice and element lies, and to copy linear rows into its tiled memory
// and back.
//
// Adapted from ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/xg.rs): the two
// exports and their arguments, the computer's fourteen slots and which of them titles call, the layout
// structure the title reads (LayoutOut / PlaneOut / MipOut and the fields it reads), the mode a tail mip is
// reported in, the 64 KiB tiling answer, and the rule the library picks a mode by (also the console device's
// for layout 0, console_layout.cpp). Layouts, element addresses and the copies are this runtime's port of
// crates/victory-formats/src/texture.rs (pz/graphics/console_texture_layout.hpp).
//
// What is not served answers its failure and is recorded once ("xg_xs.dll ..."; listed with the graphics
// gaps): the computer slots titles are not known to call (element coordinate 0x38, view descriptor 0x58,
// swizzle pattern 0x68) answer E_NOTIMPL; copies into or out of a layout without addressing here (pipe / bank
// XOR modes unless the DIAGNOSTIC parameters of ConsoleRuntimeConfig::diagnostic_swizzle address them - never a
// console's configuration -, multisampling) answer E_NOTIMPL; the 64 KiB tiling of a thick 3D layout answers E_NOTIMPL; a
// description with no console layout (64 KiB standard swizzle, formats without one) answers E_INVALIDARG,
// the library's answer for a description it cannot lay out.

#include "console_internal.hpp"
#include "console_diagnostic_swizzle.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <expected>
#include <optional>
#include <new>
#include <span>
#include <string>

#include "pz/graphics/console_texture_layout.hpp"

namespace pz::abi::console_gpu {

namespace detail {

namespace {

namespace ct = pz::graphics::console_texture;

constexpr HRESULT kFail = static_cast<HRESULT>(0x80004005L);

// D3D12_RESOURCE_DESC as the library reads it; the layout field carries 0x100 | mode on the console.
constexpr std::uint32_t kRowMajor = 1u;
constexpr std::uint32_t kUndefined64K = 2u;  // how a title marks a reserved (tiled) resource
constexpr std::uint32_t kTexture1d = 2u;
constexpr std::uint32_t kTexture2d = 3u;
constexpr std::uint32_t kTexture3d = 4u;
constexpr std::uint32_t kAllowRenderTarget = 1u;
constexpr std::uint32_t kAllowDepthStencil = 2u;
constexpr std::size_t kMaxMips = 15u;  // the layout structure has room for 15 mips
constexpr std::uint64_t kTile = 64u << 10u;

struct MipOut {
    std::uint64_t size;
    std::uint64_t offset;
    std::uint64_t slice_size;
    std::uint32_t pitch_texels;
    std::uint32_t pitch_bytes;
    std::uint32_t alignment;
    std::uint32_t padded[3];  // width, height in elements, depth or array size
    std::uint32_t elements[2];
    std::uint32_t texels[2];
    std::uint32_t depth_or_array;
    std::uint32_t samples;
    std::uint32_t swizzle;
    std::uint64_t bank_rotation[2];
    std::uint32_t slice_depth;
    std::uint32_t in_tail;
    std::uint32_t tail_position;  // where a tail mip starts in elements: x bits 0-10, y 11-21
};
struct PlaneOut {
    std::uint32_t usage;  // 1 data, 7 depth, 8 stencil
    std::uint64_t size;
    std::uint64_t slice_size;
    std::uint64_t offset;
    std::uint64_t alignment;
    std::uint32_t element_bytes;
    std::uint32_t standard_mips;
    std::uint32_t tail_mips;
    MipOut mips[kMaxMips];
};
struct LayoutOut {
    std::uint64_t size;
    std::uint64_t alignment;
    std::uint32_t mips;
    std::uint32_t planes;
    PlaneOut plane[4];
    std::uint32_t dimension;
};
static_assert(sizeof(MipOut) == 0x70);
static_assert(sizeof(PlaneOut) == 0x6c8);
static_assert(sizeof(LayoutOut) == 0x1b40);

struct PackedMips {
    std::uint8_t standard;
    std::uint8_t packed;
    std::uint32_t tiles;
    std::uint32_t start;
};
struct SubresourceTiling {
    std::uint32_t width;
    std::uint16_t height;
    std::uint16_t depth;
    std::uint32_t start;
};
static_assert(sizeof(PackedMips) == 12 && sizeof(SubresourceTiling) == 12);

struct Computer {
    const void* const* functions;
    std::atomic<std::uint32_t> refs;
    D3D12_RESOURCE_DESC desc;
    std::uint32_t mips;
    ct::Texture texture;
};

Computer* computer(void* self) noexcept {
    return static_cast<Computer*>(self);
}

void xg_note(const std::string& line) noexcept {
    try {
        note("xg_xs.dll " + line);
    } catch (...) {
    }
}

void count(std::uint64_t GraphicsStats::*field) noexcept {
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        ++(im->stats.*field);
    }
}

// The mode the library picks (xg.rs `suggested`): linear for 1D, 64 KiB display for a reserved resource,
// the XOR depth / render modes for targets, else 4 KiB standard.
std::uint32_t suggested(const D3D12_RESOURCE_DESC& d) noexcept {
    const auto dimension = static_cast<std::uint32_t>(d.Dimension);
    const auto flags = static_cast<std::uint32_t>(d.Flags);
    if (dimension == kTexture1d) {
        return ct::kLinear;
    }
    if (static_cast<std::uint32_t>(d.Layout) == kUndefined64K) {
        return ct::kSw64KBD;
    }
    if ((flags & kAllowDepthStencil) != 0u) {
        return ct::kSw64KBZX;
    }
    if ((flags & kAllowRenderTarget) != 0u) {
        return ct::kSw64KBRX;
    }
    return ct::kSw4KBS;
}

// xg.rs `texture`: the description's texture, or the failure (recorded when it is a console layout this
// runtime has not got).
std::expected<ct::Texture, HRESULT> texture_of(const D3D12_RESOURCE_DESC& d) {
    const auto dimension_value = static_cast<std::uint32_t>(d.Dimension);
    ct::Dimension dimension{};
    if (dimension_value == kTexture1d) {
        dimension = ct::Dimension::Tex1d;
    } else if (dimension_value == kTexture2d) {
        dimension = ct::Dimension::Tex2d;
    } else if (dimension_value == kTexture3d) {
        dimension = ct::Dimension::Tex3d;
    } else {
        return std::unexpected(E_INVALIDARG);
    }
    const auto layout = static_cast<std::uint32_t>(d.Layout);
    std::uint32_t swizzle = 0;
    if (layout == 0u) {
        swizzle = suggested(d);
    } else if (layout == kRowMajor) {
        swizzle = ct::kLinear;
    } else if (layout == kUndefined64K) {
        swizzle = ct::kSw64KBD;
    } else if (const auto mode = ct::layout_mode(layout); mode.has_value()) {
        swizzle = *mode;
    } else {
        xg_note("XGCreateTextureComputer: a texture of layout " + hex32(layout) +
                " (64 KiB standard swizzle or no console layout value) is not implemented (E_INVALIDARG)");
        return std::unexpected(E_INVALIDARG);
    }
    if (d.Width > UINT32_MAX) {
        return std::unexpected(E_INVALIDARG);
    }
    ct::TextureDesc desc{.dimension = dimension,
                         .width = static_cast<std::uint32_t>(d.Width),
                         .height = d.Height,
                         .depth_or_array = d.DepthOrArraySize,
                         .mips = d.MipLevels,
                         .format = static_cast<std::uint32_t>(d.Format),
                         .samples = std::max(d.SampleDesc.Count, 1u),
                         .swizzle = swizzle};
    // DIAGNOSTIC parameters only (console_diagnostic_swizzle.hpp): without them a XOR layout is sizes only.
    const bool diagnostic =
        ct::format(desc.format).has_value() && apply_diagnostic_swizzle(desc, "xg_xs.dll XGCreateTextureComputer");
    auto t = ct::make_texture(desc);
    if (t.has_value() && diagnostic) {
        diagnostic_swizzle_made(*t, "xg_xs.dll XGCreateTextureComputer");
    }
    if (!t.has_value()) {
        if (!ct::format(static_cast<std::uint32_t>(d.Format)).has_value()) {
            xg_note("XGCreateTextureComputer: a texture of format " + hex32(static_cast<std::uint32_t>(d.Format)) +
                    " (no console layout) is not implemented (E_INVALIDARG)");
        } else if (t.error() == ct::LayoutError::Unsupported) {
            xg_note("XGCreateTextureComputer: a texture of swizzle mode " + hex32(swizzle) +
                    " (no console layout) is not implemented (E_INVALIDARG)");
        }
        return std::unexpected(E_INVALIDARG);
    }
    if (t->planes.empty() || t->planes[0].layout.mips.size() > kMaxMips) {
        return std::unexpected(E_INVALIDARG);
    }
    return std::move(*t);
}

// xg.rs `tail_swizzle`: the 256-byte mode of the tail's kind (3 for the render kind), the depth mode itself.
std::uint32_t tail_swizzle(std::uint32_t mode) noexcept {
    switch (mode) {
    case 2u: case 6u: case 10u: case 18u: case 22u: case 26u: return ct::kSw256BD;
    case 23u: case 27u: return 3u;
    case 24u: return mode;
    default: return ct::kSw256BS;
    }
}

// xg.rs `mip_out`.
MipOut mip_out(const D3D12_RESOURCE_DESC& d, const ct::Layout& l, std::size_t i) noexcept {
    const ct::Mip& m = l.mips[i];
    const std::uint64_t bpe = l.desc.element_bytes;
    const bool three_d = static_cast<std::uint32_t>(d.Dimension) == kTexture3d;
    const std::uint32_t array = std::max<std::uint32_t>(d.DepthOrArraySize, 1u);
    MipOut out{};
    out.pitch_texels = m.pitch * l.desc.block;
    out.pitch_bytes = m.pitch * l.desc.element_bytes;
    out.padded[0] = m.pitch;
    out.padded[1] = m.rows;
    out.padded[2] = three_d ? m.depth_pitch : array;
    out.elements[0] = m.width;
    out.elements[1] = m.height;
    out.texels[0] = std::max<std::uint32_t>(static_cast<std::uint32_t>(d.Width >> i), 1u);
    out.texels[1] = std::max<std::uint32_t>(d.Height >> i, 1u);
    out.depth_or_array = three_d ? m.depth : array;
    out.samples = l.desc.samples;
    out.slice_depth = l.block[2];
    const std::uint64_t slice = std::uint64_t{m.pitch} * m.rows * bpe;
    const std::uint64_t depth = three_d ? m.depth_pitch : 1u;
    if (!m.tail.has_value()) {
        out.offset = m.offset;
        out.slice_size = slice * l.desc.samples;
        out.size = out.slice_size * depth;
        out.alignment = static_cast<std::uint32_t>(l.alignment);
        out.swizzle = l.desc.swizzle;
    } else {
        out.in_tail = 1u;
        out.alignment = 256u;
        out.swizzle = tail_swizzle(l.desc.swizzle);
        if (l.thick) {
            out.slice_size = l.alignment / l.block[2];  // a 3D tail mip is placed by position, not by offset
            out.tail_position = m.tail->x | m.tail->y << 11u;
        } else {
            out.offset = m.tail->offset;
            out.slice_size = slice;
        }
        out.size = out.slice_size * depth;
    }
    return out;
}

// ---- the computer's slots ---------------------------------------------------------------------------------

ULONG WINAPI xg_add_ref(void* self) noexcept {
    return computer(self)->refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG WINAPI xg_release(void* self) noexcept {
    const std::uint32_t left = computer(self)->refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (left == 0u) {
        delete computer(self);
    }
    return left;
}

// 0x10 (layout out): xg.rs `layout`.
HRESULT WINAPI xg_layout(void* self, LayoutOut* out) noexcept {
    if (out == nullptr) {
        return E_INVALIDARG;
    }
    const Computer* const c = computer(self);
    std::memset(out, 0, sizeof(*out));
    out->size = c->texture.size;
    out->alignment = c->texture.alignment;
    out->mips = c->mips;
    out->planes = static_cast<std::uint32_t>(c->texture.planes.size());
    out->dimension = static_cast<std::uint32_t>(c->desc.Dimension);
    // The library calls a depth plane "depth" only beside stencil or without mips.
    const bool depth = (static_cast<std::uint32_t>(c->desc.Flags) & kAllowDepthStencil) != 0u &&
                       (c->texture.planes.size() > 1u || c->mips == 1u);
    for (std::size_t p = 0; p < c->texture.planes.size() && p < 4u; ++p) {
        const ct::Plane& plane = c->texture.planes[p];
        const ct::Layout& l = plane.layout;
        PlaneOut& o = out->plane[p];
        o.usage = plane.stencil ? 8u : depth ? 7u : 1u;
        o.size = l.size;
        o.slice_size = l.slice_size;
        o.offset = plane.offset;
        o.alignment = l.alignment;
        o.element_bytes = l.desc.element_bytes;
        o.standard_mips = l.first_tail_mip;
        o.tail_mips = c->mips - l.first_tail_mip;
        for (std::size_t i = 0; i < l.mips.size() && i < kMaxMips; ++i) {
            o.mips[i] = mip_out(c->desc, l, i);
        }
    }
    return S_OK;
}

// 0x18 / 0x20: the size and the base alignment.
UINT64 WINAPI xg_size(void* self) noexcept {
    return computer(self)->texture.size;
}

UINT64 WINAPI xg_alignment(void* self) noexcept {
    return computer(self)->texture.alignment;
}

// 0x28 (plane, mip): where a mip of the first slice starts from the texture's start; 0 for none.
UINT64 WINAPI xg_mip_offset(void* self, UINT plane, UINT mip) noexcept {
    const Computer* const c = computer(self);
    if (plane >= c->texture.planes.size()) {
        return 0u;
    }
    const ct::Plane& p = c->texture.planes[plane];
    if (mip >= p.layout.mips.size()) {
        return 0u;
    }
    return p.offset + mip_out(c->desc, p.layout, mip).offset;
}

// 0x30 (plane, mip, x, y, z or slice, sample, bit position out): an element's byte offset from the texture's
// start; 0 outside (as the library answers). Outside the addressable layouts: recorded, 0.
UINT64 WINAPI xg_element_offset(void* self, UINT plane, UINT mip, UINT64 x, UINT y, UINT z, UINT /*sample*/,
                                UINT* bit) noexcept {
    if (bit != nullptr) {
        *bit = 0u;
    }
    const Computer* const c = computer(self);
    if (plane >= c->texture.planes.size()) {
        return 0u;
    }
    const ct::Plane& p = c->texture.planes[plane];
    const auto at = p.layout.offset(mip, x > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(x), y, z);
    if (!at.has_value()) {
        if (at.error() == ct::LayoutError::Unsupported) {
            xg_note("texture computer element offset (0x30): an element of swizzle mode " + hex32(p.layout.desc.swizzle) +
                    " or a multisampled layout is not implemented (0)");
        }
        return 0u;
    }
    return p.offset + *at;
}

// The plane, its mip and slice for a subresource index, the tiled bytes (from the texture's start to the
// plane's end) and the linear bytes the copy touches (xg.rs `copy_args`).
struct CopyArgs {
    const ct::Plane* plane;
    std::uint32_t mip;
    std::uint32_t slice;
    std::size_t tiled;
    std::size_t linear;
};

std::optional<CopyArgs> copy_args(const Computer* c, UINT plane, UINT subresource, UINT row, UINT depth) noexcept {
    if (plane >= c->texture.planes.size() || c->mips == 0u) {
        return std::nullopt;
    }
    const ct::Plane& p = c->texture.planes[plane];
    const ct::Layout& l = p.layout;
    const std::uint32_t mip = subresource % c->mips;
    const std::uint32_t slice = subresource / c->mips;
    if (mip >= l.mips.size()) {
        return std::nullopt;
    }
    const ct::Mip& m = l.mips[mip];
    const std::size_t bytes = std::size_t{m.width} * l.desc.element_bytes;
    const std::size_t depths = l.subresource_depth(mip);
    const std::size_t linear = (depths - 1u) * depth + (std::size_t{m.height} - 1u) * row + bytes;
    return CopyArgs{&p, mip, slice, static_cast<std::size_t>(p.offset + l.size), linear};
}

HRESULT copy_result(const std::expected<void, ct::LayoutError>& r, const Computer* c, const char* what) noexcept {
    if (r.has_value()) {
        count(&GraphicsStats::texture_copies);
        return S_OK;
    }
    if (r.error() == ct::LayoutError::Unsupported) {
        xg_note(std::string{"texture computer "} + what + ": a copy of swizzle mode " +
                hex32(c->texture.planes[0].layout.desc.swizzle) + " or a multisampled layout is not implemented "
                "(E_NOTIMPL)");
        return E_NOTIMPL;
    }
    return E_INVALIDARG;
}

// 0x40 (tiled base, plane, subresource, linear, row pitch, depth pitch): linear rows into the texture.
HRESULT WINAPI xg_copy_into(void* self, std::uint8_t* tiled, UINT plane, UINT subresource, const std::uint8_t* linear,
                            UINT row, UINT depth) noexcept {
    const Computer* const c = computer(self);
    const auto a = copy_args(c, plane, subresource, row, depth);
    if (!a.has_value() || tiled == nullptr || linear == nullptr) {
        return E_INVALIDARG;
    }
    const std::size_t offset = static_cast<std::size_t>(a->plane->offset);
    try {
        return copy_result(a->plane->layout.tile(std::span<std::uint8_t>{tiled + offset, a->tiled - offset}, a->mip,
                                                 a->slice, std::span<const std::uint8_t>{linear, a->linear}, row, depth),
                           c, "copy into a subresource (0x40)");
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x48 (linear, plane, subresource, sample, tiled base, row pitch, depth pitch): the texture into linear rows.
HRESULT WINAPI xg_copy_from(void* self, std::uint8_t* linear, UINT plane, UINT subresource, UINT /*sample*/,
                            const std::uint8_t* tiled, UINT row, UINT depth) noexcept {
    const Computer* const c = computer(self);
    const auto a = copy_args(c, plane, subresource, row, depth);
    if (!a.has_value() || tiled == nullptr || linear == nullptr) {
        return E_INVALIDARG;
    }
    const std::size_t offset = static_cast<std::size_t>(a->plane->offset);
    try {
        return copy_result(a->plane->layout.detile(std::span<const std::uint8_t>{tiled + offset, a->tiled - offset},
                                                   a->mip, a->slice, std::span<std::uint8_t>{linear, a->linear}, row,
                                                   depth),
                           c, "copy out of a subresource (0x48)");
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x50 (total tiles, packed mips, tile shape in texels, in: room / out: count, first, subresource tilings):
// xg.rs `tiling`, in 64 KiB tiles of plane 0, for 2D 64 KiB modes only (others E_FAIL, as on the console).
HRESULT WINAPI xg_tiling(void* self, UINT* tiles, PackedMips* packed, UINT* shape, UINT* count_io, UINT first,
                         SubresourceTiling* out) noexcept {
    const Computer* const c = computer(self);
    const ct::Layout& l = c->texture.planes[0].layout;
    if (l.alignment != kTile) {
        return kFail;
    }
    if (l.thick) {
        xg_note("texture computer tiling (0x50): the 64 KiB tiling of a thick 3D layout is not implemented (E_NOTIMPL)");
        return E_NOTIMPL;
    }
    const std::uint32_t standard = l.first_tail_mip;
    const bool tail = standard < c->mips;
    const std::uint64_t tail_tiles = standard == 0u        ? l.slice_size / kTile
                                     : standard < c->mips ? l.mips[standard - 1u].offset / kTile
                                                          : 0u;
    if (tiles != nullptr) {
        *tiles = static_cast<UINT>(l.size / kTile);
    }
    if (packed != nullptr) {
        *packed = PackedMips{static_cast<std::uint8_t>(standard), static_cast<std::uint8_t>(c->mips - standard),
                             static_cast<std::uint32_t>(tail_tiles), 0u};
    }
    if (shape != nullptr) {
        shape[0] = l.block[0] * l.desc.block;
        shape[1] = l.block[1] * l.desc.block;
        shape[2] = l.block[2];
    }
    if (count_io != nullptr) {
        // With a tail the console's library lists two slices at most and zeroes all but the first.
        const std::uint32_t slices = tail ? std::min(l.slices, 2u) : l.slices;
        const std::uint32_t all = standard * slices;
        const std::uint32_t wanted = std::min(all > first ? all - first : 0u, *count_io);
        if (wanted != 0u && out == nullptr) {
            return E_INVALIDARG;
        }
        for (std::uint32_t i = 0; i < wanted; ++i) {
            const std::uint32_t slice = (first + i) / standard;
            const std::uint32_t mip = (first + i) % standard;
            const ct::Mip& m = l.mips[mip];
            out[i] = tail && slice > 0u
                         ? SubresourceTiling{0u, 0u, 0u, 0u}
                         : SubresourceTiling{m.pitch / l.block[0], static_cast<std::uint16_t>(m.rows / l.block[1]), 1u,
                                             static_cast<std::uint32_t>((std::uint64_t{slice} * l.slice_size + m.offset) /
                                                                        kTile)};
        }
        *count_io = wanted;
    }
    return S_OK;
}

// 0x60: whether the texture is a reserved (tiled) one, which a title says with the 64 KiB undefined layout.
BOOL WINAPI xg_is_tiled(void* self) noexcept {
    return static_cast<std::uint32_t>(computer(self)->desc.Layout) == kUndefined64K ? TRUE : FALSE;
}

template <unsigned Offset>
HRESULT WINAPI xg_unused(void* /*self*/) noexcept {
    const char* what = Offset == 0x38u ? "element coordinate" : Offset == 0x58u ? "view descriptor" : "swizzle pattern";
    char buf[96]{};
    (void)std::snprintf(buf, sizeof(buf), "texture computer method 0x%02x (%s) is not implemented (E_NOTIMPL)", Offset, what);
    xg_note(buf);
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        ++im->stats.method_gap_calls;
    }
    return E_NOTIMPL;
}

template <typename F>
const void* fn(F f) noexcept {
    return reinterpret_cast<const void*>(f);
}

// Fourteen slots, as xg.rs has them (the last, 0x68, the swizzle pattern), so that none jumps past the table.
const void* const kComputerTable[14] = {
    fn(&xg_add_ref),        fn(&xg_release),        fn(&xg_layout),     fn(&xg_size),         fn(&xg_alignment),
    fn(&xg_mip_offset),     fn(&xg_element_offset), fn(&xg_unused<0x38u>), fn(&xg_copy_into), fn(&xg_copy_from),
    fn(&xg_tiling),         fn(&xg_unused<0x58u>),  fn(&xg_is_tiled),   fn(&xg_unused<0x68u>),
};

// ---- the exports ------------------------------------------------------------------------------------------

// XGSuggestSwizzleMode(desc, flags, out layout): 0x100 | the mode the library picks.
HRESULT WINAPI x_XGSuggestSwizzleMode(const D3D12_RESOURCE_DESC* desc, UINT /*flags*/, UINT* out) noexcept {
    if (desc == nullptr || out == nullptr) {
        return E_INVALIDARG;
    }
    *out = 0x100u | suggested(*desc);
    return S_OK;
}

// XGCreateTextureComputer(desc, out computer).
HRESULT WINAPI x_XGCreateTextureComputer(const D3D12_RESOURCE_DESC* desc, void** out) noexcept {
    if (desc == nullptr || out == nullptr) {
        return E_INVALIDARG;
    }
    *out = nullptr;
    try {
        auto t = texture_of(*desc);
        if (!t.has_value()) {
            return t.error();
        }
        auto* c = new (std::nothrow) Computer{};
        if (c == nullptr) {
            return E_OUTOFMEMORY;
        }
        c->functions = kComputerTable;
        c->refs.store(1u, std::memory_order_relaxed);
        c->desc = *desc;
        c->mips = static_cast<std::uint32_t>(t->planes[0].layout.mips.size());
        c->texture = std::move(*t);
        *out = c;
        count(&GraphicsStats::texture_computers_created);
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

}  // namespace

}  // namespace detail

std::span<const TextureExport> texture_exports() noexcept {
    static const TextureExport kExports[] = {
        {"XGCreateTextureComputer", reinterpret_cast<std::uintptr_t>(&detail::x_XGCreateTextureComputer)},
        {"XGSuggestSwizzleMode", reinterpret_cast<std::uintptr_t>(&detail::x_XGSuggestSwizzleMode)},
    };
    return kExports;
}

}  // namespace pz::abi::console_gpu
