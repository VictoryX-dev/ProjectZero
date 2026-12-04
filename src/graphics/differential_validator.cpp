// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/differential_validator.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <unknwn.h>
#include <oleauto.h>
#include <d3d12.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "pz/core/scope.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/format_compatibility.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/guest_command_stream.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;
using pz::core::ByteSize;
using pz::memory::FenceDependency;

struct alignas(16) DiffVertex {
    float pos[4];
    float col[4];
    float uv[4];
};
static_assert(sizeof(DiffVertex) == 48);

// Independent Native HLSL Reference Source (exact mirror of shaders/m8_native_ref_multipass.hlsl)
constexpr std::string_view kNativeRefHlsl = R"(
cbuffer RefDrawCb : register(b0) {
    float4 gColorAndParam;
    float4 gOffsetAndScale;
};
Texture2D<float4> gTex : register(t0);
SamplerState gSamp : register(s0);
StructuredBuffer<float4> gPostIn : register(t0);
RWStructuredBuffer<float4> gPostOut : register(u0);

struct VsIn {
    float4 pos : POSITION0;
    float4 col : COLOR0;
    float4 uv : TEXCOORD0;
};
struct VsOut {
    float4 svPos : SV_Position;
    float4 col : COLOR0;
    float4 uv : TEXCOORD0;
};
VsOut vs_basic(VsIn i) {
    VsOut o;
    o.svPos = i.pos;
    o.col = i.col;
    o.uv = i.uv;
    return o;
}
float4 ps_color(VsOut i) : SV_Target0 {
    return saturate(i.col * gColorAndParam);
}
struct MrtOut {
    float4 rt0 : SV_Target0;
    float4 rt1 : SV_Target1;
};
MrtOut ps_mrt(VsOut i) {
    MrtOut o;
    o.rt0 = saturate(i.col);
    o.rt1 = saturate(float4(i.uv.x, i.uv.y, 1.0f - i.uv.x, 1.0f));
    return o;
}
float4 ps_tex(VsOut i) : SV_Target0 {
    float4 s = gTex.SampleLevel(gSamp, i.uv.xy, 0.0f);
    return saturate(s * i.col);
}
[numthreads(8, 8, 1)]
void cs_tonemap(uint3 dtid : SV_DispatchThreadID) {
    const uint w = (uint)gOffsetAndScale.x;
    const uint h = (uint)gOffsetAndScale.y;
    if (dtid.x >= w || dtid.y >= h) {
        return;
    }
    const uint idx = dtid.y * w + dtid.x;
    const float4 hdr = gPostIn[idx] * gColorAndParam;
    const float4 mapped = saturate(hdr / (hdr + float4(1.0f, 1.0f, 1.0f, 1.0f)));
    gPostOut[idx] = float4(mapped.rgb, 1.0f);
}
)";

// =============================================================================
// PZSH Guest Shader IR Builders (Path A — 100% Clean-Room Translated!)
// =============================================================================

GuestShaderIrModule make_pzsh_vs_basic() {
    GuestShaderIrModule m{};
    m.stage = GuestShaderStage::Vertex;
    m.entry_name = "vs_main";
    m.num_temps = 4u;
    m.inputs = {
        {IrSemantic::Position, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::Color, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::TexCoord, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.outputs = {
        {IrSemantic::SvPosition, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::Color, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::TexCoord, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.instructions = {
        IrInstruction{IrOpcode::Mov, IrOperand::output(0), 0x0Fu, {IrOperand::input(0)}, 0},
        IrInstruction{IrOpcode::Mov, IrOperand::output(1), 0x0Fu, {IrOperand::input(1)}, 0},
        IrInstruction{IrOpcode::Mov, IrOperand::output(2), 0x0Fu, {IrOperand::input(2)}, 0},
        IrInstruction{IrOpcode::Return, {}, 0x0Fu, {}, 0},
    };
    return m;
}

GuestShaderIrModule make_pzsh_ps_color() {
    GuestShaderIrModule m{};
    m.stage = GuestShaderStage::Pixel;
    m.entry_name = "ps_main";
    m.num_temps = 4u;
    m.inputs = {
        {IrSemantic::SvPosition, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::Color, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::TexCoord, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.outputs = {
        {IrSemantic::SvTarget, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.resources = {
        {IrResourceKind::ConstantBuffer, 0, 0, 2},
    };
    m.instructions = {
        IrInstruction{IrOpcode::LoadCbvVec4, IrOperand::temp(0), 0x0Fu, {IrOperand::resource(0)}, 0},
        IrInstruction{IrOpcode::Mul, IrOperand::temp(1), 0x0Fu, {IrOperand::input(1), IrOperand::temp(0)}, 0},
        IrInstruction{IrOpcode::Saturate, IrOperand::output(0), 0x0Fu, {IrOperand::temp(1)}, 0},
        IrInstruction{IrOpcode::Return, {}, 0x0Fu, {}, 0},
    };
    return m;
}

GuestShaderIrModule make_pzsh_ps_mrt() {
    GuestShaderIrModule m{};
    m.stage = GuestShaderStage::Pixel;
    m.entry_name = "ps_mrt";
    m.num_temps = 4u;
    m.inputs = {
        {IrSemantic::SvPosition, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::Color, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::TexCoord, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.outputs = {
        {IrSemantic::SvTarget, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::SvTarget, 1, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.instructions = {
        IrInstruction{IrOpcode::Saturate, IrOperand::output(0), 0x0Fu, {IrOperand::input(1)}, 0},
        // r0 = (uv.x, uv.y, 1.0 - uv.x, 1.0)
        IrInstruction{IrOpcode::Mov, IrOperand::temp(0), 0x03u, {IrOperand::input(2)}, 0},
        IrInstruction{IrOpcode::Sub, IrOperand::temp(1), 0x0Fu, {IrOperand::imm_f4(1, 1, 1, 1), IrOperand::input(2, 0, 0, 0, 0)}, 0},
        IrInstruction{IrOpcode::Mov, IrOperand::temp(0), 0x04u, {IrOperand::temp(1)}, 0},
        IrInstruction{IrOpcode::Mov, IrOperand::temp(0), 0x08u, {IrOperand::imm_f4(1, 1, 1, 1)}, 0},
        IrInstruction{IrOpcode::Saturate, IrOperand::output(1), 0x0Fu, {IrOperand::temp(0)}, 0},
        IrInstruction{IrOpcode::Return, {}, 0x0Fu, {}, 0},
    };
    return m;
}

GuestShaderIrModule make_pzsh_ps_tex() {
    GuestShaderIrModule m{};
    m.stage = GuestShaderStage::Pixel;
    m.entry_name = "ps_tex";
    m.num_temps = 4u;
    m.inputs = {
        {IrSemantic::SvPosition, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::Color, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::TexCoord, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.outputs = {
        {IrSemantic::SvTarget, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.resources = {
        {IrResourceKind::Texture2D, 0, 0, 0},
        {IrResourceKind::Sampler, 0, 0, 0},
    };
    m.instructions = {
        IrInstruction{IrOpcode::SampleTex2DLevel, IrOperand::temp(0), 0x0Fu,
                      {IrOperand::resource(0), IrOperand::input(2), IrOperand::imm_f4(0, 0, 0, 0)}, 1u},
        IrInstruction{IrOpcode::Mul, IrOperand::temp(1), 0x0Fu, {IrOperand::temp(0), IrOperand::input(1)}, 0},
        IrInstruction{IrOpcode::Saturate, IrOperand::output(0), 0x0Fu, {IrOperand::temp(1)}, 0},
        IrInstruction{IrOpcode::Return, {}, 0x0Fu, {}, 0},
    };
    return m;
}

GuestShaderIrModule make_pzsh_cs_tonemap() {
    GuestShaderIrModule m{};
    m.stage = GuestShaderStage::Compute;
    m.entry_name = "cs_tonemap";
    m.num_temps = 8u;
    m.compute_threads_x = 8u;
    m.compute_threads_y = 8u;
    m.compute_threads_z = 1u;
    m.inputs = {
        {IrSemantic::SvDispatchThreadId, 0, IrValueType::Uint4, IrInterpolationMode::NoInterpolation},
    };
    m.resources = {
        {IrResourceKind::ConstantBuffer, 0, 0, 2},
        {IrResourceKind::StructuredBuffer, 0, 0, 16},
        {IrResourceKind::RWStructuredBuffer, 0, 0, 16},
    };
    // r0 = gColorAndParam, r1 = gOffsetAndScale (x=w, y=h)
    // r2 = dtid.y * w + dtid.x
    // r3 = gPostIn[r2] * r0
    // r4 = saturate(r3 / (r3 + 1.0))
    // r4.w = 1.0
    // gPostOut[r2] = r4
    m.instructions = {
        IrInstruction{IrOpcode::LoadCbvVec4, IrOperand::temp(0), 0x0Fu, {IrOperand::resource(0)}, 0u},
        IrInstruction{IrOpcode::LoadCbvVec4, IrOperand::temp(1), 0x0Fu, {IrOperand::resource(0)}, 1u},
        IrInstruction{IrOpcode::Mad, IrOperand::temp(2), 0x01u,
                      {IrOperand::input(0, 1, 1, 1, 1), IrOperand::temp(1, 0, 0, 0, 0), IrOperand::input(0, 0, 0, 0, 0)}, 0},
        IrInstruction{IrOpcode::LoadStructElem, IrOperand::temp(3), 0x0Fu,
                      {IrOperand::resource(1), IrOperand::temp(2)}, 0},
        IrInstruction{IrOpcode::Mul, IrOperand::temp(3), 0x0Fu, {IrOperand::temp(3), IrOperand::temp(0)}, 0},
        IrInstruction{IrOpcode::Add, IrOperand::temp(4), 0x0Fu, {IrOperand::temp(3), IrOperand::imm_f4(1, 1, 1, 1)}, 0},
        IrInstruction{IrOpcode::Div, IrOperand::temp(5), 0x0Fu, {IrOperand::temp(3), IrOperand::temp(4)}, 0},
        IrInstruction{IrOpcode::Saturate, IrOperand::temp(5), 0x0Fu, {IrOperand::temp(5)}, 0},
        IrInstruction{IrOpcode::Mov, IrOperand::temp(5), 0x08u, {IrOperand::imm_f4(1, 1, 1, 1)}, 0},
        IrInstruction{IrOpcode::StoreStructElem, {}, 0x0Fu,
                      {IrOperand::resource(2), IrOperand::temp(2), IrOperand::temp(5)}, 0},
        IrInstruction{IrOpcode::Return, {}, 0x0Fu, {}, 0},
    };
    return m;
}

void push_quad(
    std::vector<DiffVertex>& verts,
    float x0, float y0, float x1, float y1, float z,
    const float c0[4], const float c1[4]) {
    const DiffVertex v00{{x0, y0, z, 1.0f}, {c0[0], c0[1], c0[2], c0[3]}, {0.0f, 1.0f, 0.0f, 0.0f}};
    const DiffVertex v10{{x1, y0, z, 1.0f}, {c1[0], c1[1], c1[2], c1[3]}, {1.0f, 1.0f, 0.0f, 0.0f}};
    const DiffVertex v11{{x1, y1, z, 1.0f}, {c1[0], c1[1], c1[2], c1[3]}, {1.0f, 0.0f, 0.0f, 0.0f}};
    const DiffVertex v01{{x0, y1, z, 1.0f}, {c0[0], c0[1], c0[2], c0[3]}, {0.0f, 0.0f, 0.0f, 0.0f}};
    verts.push_back(v00);
    verts.push_back(v01);
    verts.push_back(v11);
    verts.push_back(v00);
    verts.push_back(v11);
    verts.push_back(v10);
}

// Encodes deterministic 4x4 BC1_UNORM blocks (8 bytes/block) for checkerboard pattern
std::vector<std::byte> build_bc1_checkerboard(std::uint32_t width, std::uint32_t height, std::uint32_t aligned_pitch) {
    const std::uint32_t bx = (width + 3u) / 4u;
    const std::uint32_t by = (height + 3u) / 4u;
    std::vector<std::byte> out(static_cast<std::size_t>(aligned_pitch) * by, std::byte{0});
    for (std::uint32_t y = 0; y < by; ++y) {
        for (std::uint32_t x = 0; x < bx; ++x) {
            const bool hi = (((x >> 2u) ^ (y >> 2u)) & 1u) != 0u;
            // RGB565: hi = bright orange-red (R=31, G=36, B=4), lo = deep teal-blue (R=4, G=24, B=28)
            const std::uint16_t c0 = hi ? static_cast<std::uint16_t>((31u << 11u) | (36u << 5u) | 4u)
                                        : static_cast<std::uint16_t>((4u << 11u) | (24u << 5u) | 28u);
            const std::uint16_t c1 = hi ? static_cast<std::uint16_t>((20u << 11u) | (52u << 5u) | 12u)
                                        : static_cast<std::uint16_t>((8u << 11u) | (40u << 5u) | 18u);
            const std::uint32_t indices = ((x ^ y) & 1u) != 0u ? 0xAAAAAAAAu : 0x55555555u;
            std::byte* dst = out.data() + static_cast<std::size_t>(y) * aligned_pitch + static_cast<std::size_t>(x) * 8u;
            std::memcpy(dst + 0, &c0, 2);
            std::memcpy(dst + 2, &c1, 2);
            std::memcpy(dst + 4, &indices, 4);
        }
    }
    return out;
}

// Readback a 2D RGBA8 texture synchronously via Direct queue
core::Result<std::vector<std::uint8_t>> readback_rgba8_texture(
    GraphicsRuntime& rt,
    ID3D12Resource* tex,
    std::uint32_t width,
    std::uint32_t height,
    D3D12_RESOURCE_STATES current_state) noexcept {
    const std::uint32_t row_bytes = width * 4u;
    const std::uint32_t pitch = (row_bytes + 255u) & ~255u;
    const std::uint64_t total = static_cast<std::uint64_t>(pitch) * height;

    auto rb_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{total},
        .domain = GpuHeapDomain::Readback,
        .allow_uav = false,
        .use_placed_suballocation = false,
    });
    if (!rb_r.has_value()) {
        return std::unexpected(rb_r.error());
    }
    auto lease_r = rt.command_pool().acquire_context(GpuQueueType::Direct);
    if (!lease_r.has_value()) {
        return std::unexpected(lease_r.error());
    }
    auto& rec = lease_r->recorder();
    if (current_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        rec.transition_resource(tex, current_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rt.gpu_memory().native_resource(*rb_r);
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = width;
    dst.PlacedFootprint.Footprint.Height = height;
    dst.PlacedFootprint.Footprint.Depth = 1u;
    dst.PlacedFootprint.Footprint.RowPitch = pitch;

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0u;
    rec.copy_texture_region(dst, 0, 0, 0, src, nullptr);
    if (current_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        rec.transition_resource(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, current_state);
    }
    auto tk_r = rt.command_pool().submit_and_recycle(std::move(*lease_r), rt.direct_queue());
    if (!tk_r.has_value()) {
        return std::unexpected(tk_r.error());
    }
    if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk_r->epoch); !w.has_value()) {
        return std::unexpected(w.error());
    }
    (void)rt.poll_and_reclaim();

    auto info = rt.gpu_memory().query_resource(*rb_r);
    if (!info.has_value() || info->mapped_cpu_ptr == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "readback buffer unmapped"));
    }
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4u);
    for (std::uint32_t y = 0; y < height; ++y) {
        std::memcpy(
            pixels.data() + static_cast<std::size_t>(y) * row_bytes,
            info->mapped_cpu_ptr + static_cast<std::size_t>(y) * pitch,
            row_bytes);
    }
    (void)rt.gpu_memory().retire_resource(*rb_r);
    (void)rt.poll_and_reclaim();
    return pixels;
}

DifferentialPassResult compare_rgba8_images(
    std::string pass_name,
    std::uint32_t width,
    std::uint32_t height,
    const std::vector<std::uint8_t>& guest_img,
    const std::vector<std::uint8_t>& native_img,
    std::uint64_t fallback_subs,
    bool used_ir) {
    DifferentialPassResult r{};
    r.pass_name = std::move(pass_name);
    r.width = width;
    r.height = height;
    r.total_pixels = static_cast<std::uint64_t>(width) * height;
    r.fallback_substitutions = fallback_subs;
    r.used_command_ir = used_ir;

    if (guest_img.size() != native_img.size() || guest_img.size() != r.total_pixels * 4u) {
        r.passed = false;
        r.error_message = "image buffer size mismatch";
        return r;
    }

    std::uint64_t sum_abs = 0;
    bool non_trivial = false;
    for (std::size_t p = 0; p < r.total_pixels; ++p) {
        std::uint32_t pix_max = 0;
        for (std::size_t c = 0; c < 4u; ++c) {
            const std::uint8_t g = guest_img[p * 4u + c];
            const std::uint8_t n = native_img[p * 4u + c];
            if (c < 3u && (g > 16u || n > 16u)) {
                non_trivial = true;
            }
            const std::uint32_t d = (g >= n) ? static_cast<std::uint32_t>(g - n)
                                             : static_cast<std::uint32_t>(n - g);
            sum_abs += d;
            if (d > pix_max) {
                pix_max = d;
            }
        }
        if (pix_max > r.max_channel_diff) {
            r.max_channel_diff = pix_max;
        }
        if (pix_max > 1u) {
            ++r.mismatched_pixels_over_1_ulp;
        }
    }
    r.mean_abs_diff = r.total_pixels > 0
                          ? static_cast<double>(sum_abs) / static_cast<double>(r.total_pixels * 4u)
                          : 0.0;
    r.passed = non_trivial && (r.fallback_substitutions == 0u) &&
               (r.mismatched_pixels_over_1_ulp == 0u) && (r.max_channel_diff <= 1u);
    if (!non_trivial) {
        r.error_message = "rendered output was all-black / trivial";
    }
    return r;
}

void blit_tile(
    std::vector<std::uint8_t>& dst_atlas,
    std::uint32_t atlas_w,
    std::uint32_t tile_x,
    std::uint32_t tile_y,
    std::uint32_t tile_w,
    std::uint32_t tile_h,
    const std::vector<std::uint8_t>& src_tile) {
    for (std::uint32_t y = 0; y < tile_h; ++y) {
        std::memcpy(
            dst_atlas.data() + (static_cast<std::size_t>(tile_y * tile_h + y) * atlas_w +
                                static_cast<std::size_t>(tile_x) * tile_w) * 4u,
            src_tile.data() + static_cast<std::size_t>(y) * tile_w * 4u,
            static_cast<std::size_t>(tile_w) * 4u);
    }
}

ComPtr<ID3D12RootSignature> create_native_root_sig(
    ID3D12Device* dev,
    bool has_cbv,
    bool has_srv_table,
    bool has_uav_table,
    bool has_sampler,
    bool allow_ia) {
    std::vector<D3D12_ROOT_PARAMETER> params;
    D3D12_DESCRIPTOR_RANGE srv_range{};
    D3D12_DESCRIPTOR_RANGE uav_range{};
    if (has_cbv) {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p.Descriptor.ShaderRegister = 0;
        p.Descriptor.RegisterSpace = 0;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    if (has_srv_table) {
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = 1;
        srv_range.BaseShaderRegister = 0;
        srv_range.RegisterSpace = 0;
        srv_range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable = {1, &srv_range};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    if (has_uav_table) {
        uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav_range.NumDescriptors = 1;
        uav_range.BaseShaderRegister = 0;
        uav_range.RegisterSpace = 0;
        uav_range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable = {1, &uav_range};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    }
    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = static_cast<UINT>(params.size());
    rsd.pParameters = params.empty() ? nullptr : params.data();
    rsd.NumStaticSamplers = has_sampler ? 1u : 0u;
    rsd.pStaticSamplers = has_sampler ? &samp : nullptr;
    rsd.Flags = allow_ia ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                         : D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ComPtr<ID3DBlob> blob, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        return {};
    }
    ComPtr<ID3D12RootSignature> rs;
    if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)))) {
        return {};
    }
    return rs;
}

ComPtr<ID3D12PipelineState> create_native_gfx_pso(
    ID3D12Device* dev,
    ID3D12RootSignature* rs,
    std::span<const std::byte> vs_dxil,
    std::span<const std::byte> ps_dxil,
    const GuestRenderStateDesc& st) {
    static constexpr D3D12_INPUT_ELEMENT_DESC kElems[3] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = rs;
    d.VS = {vs_dxil.data(), vs_dxil.size()};
    d.PS = {ps_dxil.data(), ps_dxil.size()};
    d.InputLayout = {kElems, 3u};
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = static_cast<D3D12_CULL_MODE>(st.cull_mode);
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = st.depth_enable ? TRUE : FALSE;
    d.DepthStencilState.DepthWriteMask = st.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(st.depth_func);
    d.DepthStencilState.StencilEnable = st.stencil_enable ? TRUE : FALSE;
    d.DepthStencilState.StencilReadMask = st.stencil_read_mask;
    d.DepthStencilState.StencilWriteMask = st.stencil_write_mask;
    auto conv_s = [](const StencilFaceDesc& f) {
        return D3D12_DEPTH_STENCILOP_DESC{
            static_cast<D3D12_STENCIL_OP>(f.fail_op),
            static_cast<D3D12_STENCIL_OP>(f.depth_fail_op),
            static_cast<D3D12_STENCIL_OP>(f.pass_op),
            static_cast<D3D12_COMPARISON_FUNC>(f.func),
        };
    };
    d.DepthStencilState.FrontFace = conv_s(st.front_stencil);
    d.DepthStencilState.BackFace = conv_s(st.back_stencil);
    d.BlendState.IndependentBlendEnable = st.independent_blend_enable ? TRUE : FALSE;
    for (UINT i = 0; i < 8; ++i) {
        const auto& src = st.independent_blend_enable ? st.rt_blends[i] : st.rt_blends[0];
        auto& rt = d.BlendState.RenderTarget[i];
        rt.BlendEnable = src.blend_enable ? TRUE : FALSE;
        rt.SrcBlend = static_cast<D3D12_BLEND>(src.src_blend);
        rt.DestBlend = static_cast<D3D12_BLEND>(src.dst_blend);
        rt.BlendOp = static_cast<D3D12_BLEND_OP>(src.blend_op);
        rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(src.src_blend_alpha);
        rt.DestBlendAlpha = static_cast<D3D12_BLEND>(src.dst_blend_alpha);
        rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(src.blend_op_alpha);
        rt.RenderTargetWriteMask = src.write_mask;
    }
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = st.num_render_targets;
    for (UINT i = 0; i < st.num_render_targets; ++i) {
        d.RTVFormats[i] = static_cast<DXGI_FORMAT>(st.rtv_formats[i]);
    }
    d.DSVFormat = static_cast<DXGI_FORMAT>(st.dsv_format);
    d.SampleDesc = {1, 0};

    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) {
        return {};
    }
    return pso;
}

}  // namespace

core::Result<DifferentialSuiteReport> DifferentialRenderValidator::run_full_suite(
    GraphicsRuntime& rt,
    ShaderTranslator& translator,
    std::uint32_t width,
    std::uint32_t height,
    bool test_command_ir) noexcept {
    if (width == 0u || height == 0u || (width % 8u) != 0u || (height % 8u) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "DifferentialRenderValidator dimensions must be non-zero multiples of 8"));
    }

    try {
        DifferentialSuiteReport report{};
        report.image_width = width * 3u;
        report.image_height = height * 2u;
        report.guest_rgba_image.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);
        report.native_rgba_image.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);
        report.diff_heatmap_rgba.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);

        // 1. Translate Path A PZSH shaders via full binary serialize -> deserialize -> ShaderTranslator
        auto translate_via_pzsh = [&](const GuestShaderIrModule& mod) -> core::Result<TranslatedShaderArtifact> {
            auto bin = GuestShaderIrModule::serialize(mod);
            if (!bin.has_value()) {
                return std::unexpected(bin.error());
            }
            return translator.translate_pzsh_binary(*bin);
        };
        auto gz_vs = translate_via_pzsh(make_pzsh_vs_basic());
        auto gz_ps_col = translate_via_pzsh(make_pzsh_ps_color());
        auto gz_ps_mrt = translate_via_pzsh(make_pzsh_ps_mrt());
        auto gz_ps_tex = translate_via_pzsh(make_pzsh_ps_tex());
        auto gz_cs_tm = translate_via_pzsh(make_pzsh_cs_tonemap());
        if (!gz_vs.has_value() || !gz_ps_col.has_value() || !gz_ps_mrt.has_value() ||
            !gz_ps_tex.has_value() || !gz_cs_tm.has_value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "failed to translate PZSH differential shaders"));
        }

        // 2. Compile Path B independent native HLSL shaders
        auto ref_vs = translator.compile_hlsl_in_process(kNativeRefHlsl, GuestShaderStage::Vertex, "vs_basic");
        auto ref_ps_col = translator.compile_hlsl_in_process(kNativeRefHlsl, GuestShaderStage::Pixel, "ps_color");
        auto ref_ps_mrt = translator.compile_hlsl_in_process(kNativeRefHlsl, GuestShaderStage::Pixel, "ps_mrt");
        auto ref_ps_tex = translator.compile_hlsl_in_process(kNativeRefHlsl, GuestShaderStage::Pixel, "ps_tex");
        auto ref_cs_tm = translator.compile_hlsl_in_process(kNativeRefHlsl, GuestShaderStage::Compute, "cs_tonemap");
        if (!ref_vs.has_value() || !ref_ps_col.has_value() || !ref_ps_mrt.has_value() ||
            !ref_ps_tex.has_value() || !ref_cs_tm.has_value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "failed to compile native reference shaders"));
        }

        // 3. Create PipelineCache under StrictExactOnly policy (0 fallback substitutions allowed!)
        auto pso_cache_r = PipelineCache::create(rt.device(), rt.retirement(), 0);
        if (!pso_cache_r.has_value()) {
            return std::unexpected(pso_cache_r.error());
        }
        auto& pso_cache = **pso_cache_r;
        pso_cache.set_fallback_policy(PipelineFallbackPolicy::StrictExactOnly);

        std::vector<GpuResourceId> owned_resources;
        std::vector<CpuDescriptorHandle> owned_cpu_descs;
        std::vector<GpuDescriptorTableHandle> owned_gpu_descs;
        auto cleanup_all = core::make_scope_exit([&]() noexcept {
            (void)rt.wait_for_gpu_idle();
            for (const auto id : owned_resources) {
                (void)rt.gpu_memory().retire_resource(id);
            }
            for (const auto h : owned_cpu_descs) {
                (void)rt.descriptors().free_cpu_descriptor(h);
            }
            for (const auto& g : owned_gpu_descs) {
                (void)rt.descriptors().retire_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, g, {});
            }
            (void)rt.poll_and_reclaim();
            pso_cache.shutdown();
        });

        auto track_buf = [&](const GpuBufferDesc& d) -> core::Result<GpuResourceId> {
            auto r = rt.gpu_memory().create_buffer(d);
            if (!r.has_value()) return std::unexpected(r.error());
            owned_resources.push_back(*r);
            return *r;
        };
        auto track_tex = [&](const GpuTexture2DDesc& d) -> core::Result<GpuResourceId> {
            auto r = rt.gpu_memory().create_texture_2d(d);
            if (!r.has_value()) return std::unexpected(r.error());
            owned_resources.push_back(*r);
            return *r;
        };
        auto track_cpu_desc = [&](DescriptorHeapKind k) -> core::Result<CpuDescriptorHandle> {
            auto r = rt.descriptors().allocate_cpu_descriptor(k);
            if (!r.has_value()) return std::unexpected(r.error());
            owned_cpu_descs.push_back(*r);
            return *r;
        };
        auto track_gpu_desc = [&](std::uint32_t cnt) -> core::Result<GpuDescriptorTableHandle> {
            auto r = rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, cnt);
            if (!r.has_value()) return std::unexpected(r.error());
            owned_gpu_descs.push_back(*r);
            return *r;
        };

#define PZ_TRY_ASSIGN(var, expr) \
    auto var##_res_ = (expr); \
    if (!var##_res_.has_value()) { return std::unexpected(var##_res_.error()); } \
    auto var = std::move(*var##_res_)

        auto build_guest_gfx_pso = [&](const TranslatedShaderArtifact& ps_art, const GuestRenderStateDesc& st)
            -> core::Result<PipelineHandle> {
            auto rec = PipelineReconstructor::reconstruct_graphics(*gz_vs, ps_art, st);
            if (!rec.has_value()) {
                return std::unexpected(rec.error());
            }
            auto rs = pso_cache.create_root_signature(rec->root_signature_desc);
            if (!rs.has_value()) {
                return std::unexpected(rs.error());
            }
            rec->pipeline_desc.root_signature = *rs;
            return pso_cache.get_or_create_graphics(rec->pipeline_desc);
        };

        ID3D12Device* dev = rt.device().native_device();
        auto nat_rs_col = create_native_root_sig(dev, true, false, false, false, true);
        auto nat_rs_mrt = create_native_root_sig(dev, false, false, false, false, true);
        auto nat_rs_tex = create_native_root_sig(dev, false, true, false, true, true);
        auto nat_rs_cs = create_native_root_sig(dev, true, true, true, false, false);
        if (!nat_rs_col || !nat_rs_mrt || !nat_rs_tex || !nat_rs_cs) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "failed creating native reference root signatures"));
        }

        // Shared offscreen targets (RT0, RT1, D32_FLOAT for Reversed-Z, D24_UNORM_S8_UINT for Stencil)
        PZ_TRY_ASSIGN(rt0_id, track_tex(GpuTexture2DDesc{.width = width, .height = height, .dxgi_format = 28u, .allow_render_target = true}));
        PZ_TRY_ASSIGN(rt1_id, track_tex(GpuTexture2DDesc{.width = width, .height = height, .dxgi_format = 28u, .allow_render_target = true}));
        PZ_TRY_ASSIGN(d32_id, track_tex(GpuTexture2DDesc{.width = width, .height = height, .dxgi_format = 40u, .allow_depth_stencil = true}));
        PZ_TRY_ASSIGN(d24s8_id, track_tex(GpuTexture2DDesc{.width = width, .height = height, .dxgi_format = 45u, .allow_depth_stencil = true}));

        PZ_TRY_ASSIGN(rt0_cpu, track_cpu_desc(DescriptorHeapKind::Rtv));
        PZ_TRY_ASSIGN(rt1_cpu, track_cpu_desc(DescriptorHeapKind::Rtv));
        PZ_TRY_ASSIGN(d32_cpu, track_cpu_desc(DescriptorHeapKind::Dsv));
        PZ_TRY_ASSIGN(d24s8_cpu, track_cpu_desc(DescriptorHeapKind::Dsv));
        if (auto st = rt.descriptors().create_rtv(rt0_cpu, rt.gpu_memory().native_resource(rt0_id)); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_rtv(rt1_cpu, rt.gpu_memory().native_resource(rt1_id)); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_dsv(d32_cpu, rt.gpu_memory().native_resource(d32_id)); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_dsv(d24s8_cpu, rt.gpu_memory().native_resource(d24s8_id)); !st.has_value()) return std::unexpected(st.error());
        PZ_TRY_ASSIGN(rt0_d3d, rt.descriptors().resolve_cpu_handle(rt0_cpu));
        PZ_TRY_ASSIGN(rt1_d3d, rt.descriptors().resolve_cpu_handle(rt1_cpu));
        PZ_TRY_ASSIGN(d32_d3d, rt.descriptors().resolve_cpu_handle(d32_cpu));
        PZ_TRY_ASSIGN(d24s8_d3d, rt.descriptors().resolve_cpu_handle(d24s8_cpu));

        // Transition RT0 & RT1 to RenderTarget
        {
            PZ_TRY_ASSIGN(init_l, rt.command_pool().acquire_context(GpuQueueType::Direct));
            init_l.recorder().transition_resource(
                rt.gpu_memory().native_resource(rt0_id), GpuResourceState::Common, GpuResourceState::RenderTarget);
            init_l.recorder().transition_resource(
                rt.gpu_memory().native_resource(rt1_id), GpuResourceState::Common, GpuResourceState::RenderTarget);
            PZ_TRY_ASSIGN(tk, rt.command_pool().submit_and_recycle(std::move(init_l), rt.direct_queue()));
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
        }

        // Upload shared geometry + CB + BC1 texture
        std::vector<DiffVertex> verts;
        const float c_green[4] = {0.15f, 0.90f, 0.25f, 1.0f};
        const float c_green2[4] = {0.20f, 0.70f, 0.45f, 1.0f};
        const float c_red[4] = {0.95f, 0.18f, 0.18f, 1.0f};
        const float c_red2[4] = {0.80f, 0.30f, 0.12f, 1.0f};
        push_quad(verts, -0.75f, -0.60f, 0.35f, 0.60f, 0.85f, c_green, c_green2);
        push_quad(verts, -0.35f, -0.75f, 0.75f, 0.75f, 0.25f, c_red, c_red2);
        const float c_portal[4] = {0.20f, 0.25f, 0.35f, 1.0f};
        const float c_cyan[4] = {0.15f, 0.85f, 0.95f, 1.0f};
        const float c_gold[4] = {0.98f, 0.78f, 0.20f, 1.0f};
        push_quad(verts, -0.45f, -0.45f, 0.45f, 0.45f, 0.50f, c_portal, c_portal);
        push_quad(verts, -0.95f, -0.95f, 0.95f, 0.95f, 0.50f, c_cyan, c_gold);
        const float c_blue[4] = {0.12f, 0.25f, 0.75f, 1.0f};
        const float c_alpha[4] = {0.92f, 0.22f, 0.72f, 0.55f};
        const float c_add[4] = {0.80f, 0.80f, 0.80f, 1.0f};
        push_quad(verts, -0.85f, -0.85f, 0.85f, 0.85f, 0.50f, c_blue, c_blue);
        push_quad(verts, -0.60f, -0.60f, 0.40f, 0.60f, 0.50f, c_alpha, c_alpha);
        push_quad(verts, -0.20f, -0.50f, 0.75f, 0.75f, 0.50f, c_add, c_add);
        const float c_white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        const float c_warm[4] = {0.95f, 0.85f, 0.75f, 1.0f};
        push_quad(verts, -0.90f, -0.90f, 0.90f, 0.90f, 0.50f, c_white, c_warm);

        const std::uint64_t vb_bytes = verts.size() * sizeof(DiffVertex);
        PZ_TRY_ASSIGN(vb_id, track_buf(GpuBufferDesc{.size = ByteSize{vb_bytes}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false}));
        PZ_TRY_ASSIGN(vb_info, rt.gpu_memory().query_resource(vb_id));
        std::memcpy(vb_info.mapped_cpu_ptr, verts.data(), static_cast<std::size_t>(vb_bytes));

        struct RefCbData {
            float color[4];
            float offset_scale[4];
        };
        PZ_TRY_ASSIGN(cb_id, track_buf(GpuBufferDesc{.size = ByteSize{256ULL}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false}));
        PZ_TRY_ASSIGN(cb_info, rt.gpu_memory().query_resource(cb_id));
        const RefCbData cb_val{{1.0f, 1.0f, 1.0f, 1.0f}, {static_cast<float>(width), static_cast<float>(height), 1.0f, 1.0f}};
        std::memcpy(cb_info.mapped_cpu_ptr, &cb_val, sizeof(cb_val));

        // BC1 64x64 texture uploaded via M8 CopyTextureRegion + swizzled BGR1 SRV!
        constexpr std::uint32_t kBcDim = 64u;
        PZ_TRY_ASSIGN(fp_val, compute_texture_footprint(GuestTextureFormat::BC1_UNORM, kBcDim, kBcDim));
        const auto bc1_bytes = build_bc1_checkerboard(kBcDim, kBcDim, fp_val.aligned_row_pitch);
        PZ_TRY_ASSIGN(bc1_upload, track_buf(GpuBufferDesc{.size = ByteSize{bc1_bytes.size()}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false}));
        PZ_TRY_ASSIGN(bc1_up_info, rt.gpu_memory().query_resource(bc1_upload));
        std::memcpy(bc1_up_info.mapped_cpu_ptr, bc1_bytes.data(), bc1_bytes.size());
        PZ_TRY_ASSIGN(bc1_tex, track_tex(GpuTexture2DDesc{.width = kBcDim, .height = kBcDim, .dxgi_format = static_cast<std::uint32_t>(GuestTextureFormat::BC1_UNORM)}));
        PZ_TRY_ASSIGN(bc1_srv_cpu, track_cpu_desc(DescriptorHeapKind::CbvSrvUav));
        if (auto st = rt.descriptors().create_texture2d_srv_ex(
                bc1_srv_cpu, rt.gpu_memory().native_resource(bc1_tex),
                GuestTextureFormat::BC1_UNORM, ShaderChannelSwizzle::bgr1(), 0u, 1u);
            !st.has_value()) {
            return std::unexpected(st.error());
        }
        PZ_TRY_ASSIGN(bc1_srv_gpu, track_gpu_desc(1u));
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, bc1_srv_gpu, 0, bc1_srv_cpu); !st.has_value()) {
            return std::unexpected(st.error());
        }

        // Upload BC1 texture via GuestCommandStream CopyTextureRegion opcode!
        {
            GuestCommandStreamBuilder cb;
            cb.append_resource_transition(bc1_tex, GpuResourceState::Common, GpuResourceState::CopyDest);
            GuestCmdCopyTextureRegion cpy{};
            cpy.dst_resource_id = bc1_tex.value();
            cpy.dst_subresource = 0u;
            cpy.src_resource_id = bc1_upload.value();
            cpy.src_is_placed_footprint = 1u;
            cpy.src_footprint_format = static_cast<std::uint32_t>(GuestTextureFormat::BC1_UNORM);
            cpy.src_footprint_width = kBcDim;
            cpy.src_footprint_height = kBcDim;
            cpy.src_footprint_depth = 1u;
            cpy.src_footprint_row_pitch = fp_val.aligned_row_pitch;
            cb.append_copy_texture_region(cpy);
            cb.append_resource_transition(bc1_tex, GpuResourceState::CopyDest, GpuResourceState::PixelShaderResource);
            GuestCommandValidator val;
            PZ_TRY_ASSIGN(vs, val.validate_stream(cb.data(), GpuQueueType::Direct, pso_cache, rt.gpu_memory(), nullptr, &rt.descriptors()));
            PZ_TRY_ASSIGN(lease, rt.command_pool().acquire_context(GpuQueueType::Direct));
            if (auto st = val.execute_validated_stream(vs, lease.recorder()); !st.has_value()) {
                return std::unexpected(st.error());
            }
            PZ_TRY_ASSIGN(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
        }

        // Helper to execute a GuestCommandStream in Direct or Command IR mode
        GuestCommandValidator validator;
        auto exec_guest_stream = [&](const GuestCommandStreamBuilder& b, bool use_ir) -> core::Status {
            auto vs = validator.validate_stream(
                b.data(), GpuQueueType::Direct, pso_cache, rt.gpu_memory(), nullptr, &rt.descriptors());
            if (!vs.has_value()) {
                return std::unexpected(vs.error());
            }
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct, use_ir, false);
            if (!lease.has_value()) {
                return std::unexpected(lease.error());
            }
            ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            lease->recorder().set_descriptor_heaps(heaps);
            if (auto st = validator.execute_validated_stream(*vs, lease->recorder()); !st.has_value()) {
                return st;
            }
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk.has_value()) {
                return std::unexpected(tk.error());
            }
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk->epoch); !w.has_value()) {
                return w;
            }
            (void)rt.poll_and_reclaim();
            return {};
        };

        // Helper to execute an independent native raw ID3D12GraphicsCommandList
        auto exec_native_raw = [&](auto&& record_fn) -> core::Status {
            ComPtr<ID3D12CommandAllocator> alloc;
            ComPtr<ID3D12GraphicsCommandList> cmd;
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
                FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd)))) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native cmd list create failed"));
            }
            ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            cmd->SetDescriptorHeaps(1, heaps);
            record_fn(cmd.Get());
            if (FAILED(cmd->Close())) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native cmd list Close failed"));
            }
            ID3D12CommandList* raw[1] = {cmd.Get()};
            auto tk = rt.direct_queue().submit_ticket(raw);
            if (!tk.has_value()) {
                return std::unexpected(tk.error());
            }
            return rt.direct_queue().wait_for_epoch_cpu(tk->epoch);
        };

        const auto vb_va = vb_info.gpu_va;
        const auto cb_va = cb_info.gpu_va;
        const D3D12_VERTEX_BUFFER_VIEW vbv{vb_va, static_cast<UINT>(vb_bytes), sizeof(DiffVertex)};
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        const GuestCmdSetViewportScissor gvp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f, 0, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
        const float bg[4] = {0.05f, 0.06f, 0.09f, 1.0f};

        const std::vector<bool> ir_modes = test_command_ir ? std::vector<bool>{false, true} : std::vector<bool>{false};

        auto record_pass = [&](const std::string& name, std::uint32_t tx, std::uint32_t ty,
                               const std::vector<std::uint8_t>& g_img, const std::vector<std::uint8_t>& n_img,
                               bool use_ir) {
            const auto pm = pso_cache.metrics();
            auto res = compare_rgba8_images(
                use_ir ? (name + " [CmdIR]") : (name + " [Direct]"),
                width, height, g_img, n_img, pm.fallback_substitutions, use_ir);
            report.passes.push_back(res);
            if (!use_ir) {
                blit_tile(report.guest_rgba_image, report.image_width, tx, ty, width, height, g_img);
                blit_tile(report.native_rgba_image, report.image_width, tx, ty, width, height, n_img);
                std::vector<std::uint8_t> heat(g_img.size(), 0u);
                for (std::size_t p = 0; p < static_cast<std::size_t>(width) * height; ++p) {
                    std::uint32_t mx = 0;
                    for (std::size_t c = 0; c < 4u; ++c) {
                        const std::uint32_t d = g_img[p * 4 + c] >= n_img[p * 4 + c]
                                                    ? (g_img[p * 4 + c] - n_img[p * 4 + c])
                                                    : (n_img[p * 4 + c] - g_img[p * 4 + c]);
                        mx = (std::max)(mx, d);
                    }
                    heat[p * 4 + 0] = static_cast<std::uint8_t>((std::min)(255u, mx * 32u));
                    heat[p * 4 + 1] = static_cast<std::uint8_t>(mx <= 1u ? 32u : 0u);
                    heat[p * 4 + 2] = 16u;
                    heat[p * 4 + 3] = 255u;
                }
                blit_tile(report.diff_heatmap_rgba, report.image_width, tx, ty, width, height, heat);
            }
        };

        // ---------------------------------------------------------------------
        // Pass 1: Reversed-Z Depth Occlusion (CompareFunc::GreaterEqual, clear=0.0f)
        // ---------------------------------------------------------------------
        {
            GuestRenderStateDesc st{};
            st.dsv_format = 40u;
            st.depth_enable = true;
            st.depth_write = true;
            st.depth_func = CompareFunc::GreaterEqual;
            st.cull_mode = 1u;
            st.debug_name = "Diff_ReversedZ";
            PZ_TRY_ASSIGN(g_pso, build_guest_gfx_pso(*gz_ps_col, st));
            auto n_pso = create_native_gfx_pso(dev, nat_rs_col.Get(), *ref_vs, *ref_ps_col, st);
            if (!n_pso) return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native RevZ PSO failed"));

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                cmd->ClearRenderTargetView(rt0_d3d, bg, 0, nullptr);
                cmd->ClearDepthStencilView(d32_d3d, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
                cmd->OMSetRenderTargets(1, &rt0_d3d, FALSE, &d32_d3d);
                cmd->RSSetViewports(1, &vp);
                cmd->RSSetScissorRects(1, &sc);
                cmd->SetGraphicsRootSignature(nat_rs_col.Get());
                cmd->SetPipelineState(n_pso.Get());
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->SetGraphicsRootConstantBufferView(0, cb_va);
                cmd->IASetVertexBuffers(0, 1, &vbv);
                cmd->DrawInstanced(12, 1, 0, 0);
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_TRY_ASSIGN(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));

            for (bool ir : ir_modes) {
                GuestCommandStreamBuilder b;
                b.append_clear_render_target(rt0_cpu, bg);
                b.append_clear_depth_stencil(d32_cpu, true, false, 0.0f, 0);
                const CpuDescriptorHandle rts[1] = {rt0_cpu};
                b.append_set_render_targets(rts, d32_cpu);
                b.append_set_viewport_scissor(gvp);
                b.append_set_graphics_pipeline(g_pso);
                b.append_set_root_cbv(false, 0, cb_id, 0);
                b.append_set_vertex_buffer(0, vb_id, 0, static_cast<std::uint32_t>(vb_bytes), sizeof(DiffVertex));
                b.append_draw_instanced(12, 1, 0, 0);
                if (auto st_e = exec_guest_stream(b, ir); !st_e.has_value()) return std::unexpected(st_e.error());
                PZ_TRY_ASSIGN(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
                record_pass("1_ReversedZ_Depth", 0, 0, g_img, n_img, ir);
            }
        }

        // ---------------------------------------------------------------------
        // Pass 2: Stencil Portal Masking (D24_UNORM_S8_UINT, Replace ref=1 -> Equal ref=1)
        // ---------------------------------------------------------------------
        {
            GuestRenderStateDesc st_write{};
            st_write.dsv_format = 45u;
            st_write.depth_enable = false;
            st_write.depth_write = false;
            st_write.stencil_enable = true;
            st_write.front_stencil = {StencilOp::Keep, StencilOp::Keep, StencilOp::Replace, CompareFunc::Always};
            st_write.back_stencil = st_write.front_stencil;
            st_write.cull_mode = 1u;
            st_write.debug_name = "Diff_StencilWrite";

            GuestRenderStateDesc st_test = st_write;
            st_test.front_stencil = {StencilOp::Keep, StencilOp::Keep, StencilOp::Keep, CompareFunc::Equal};
            st_test.back_stencil = st_test.front_stencil;
            st_test.debug_name = "Diff_StencilTest";

            PZ_TRY_ASSIGN(g_pso_w, build_guest_gfx_pso(*gz_ps_col, st_write));
            PZ_TRY_ASSIGN(g_pso_t, build_guest_gfx_pso(*gz_ps_col, st_test));
            auto n_pso_w = create_native_gfx_pso(dev, nat_rs_col.Get(), *ref_vs, *ref_ps_col, st_write);
            auto n_pso_t = create_native_gfx_pso(dev, nat_rs_col.Get(), *ref_vs, *ref_ps_col, st_test);
            if (!n_pso_w || !n_pso_t) return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native Stencil PSO failed"));

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                cmd->ClearRenderTargetView(rt0_d3d, bg, 0, nullptr);
                cmd->ClearDepthStencilView(d24s8_d3d, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
                cmd->OMSetRenderTargets(1, &rt0_d3d, FALSE, &d24s8_d3d);
                cmd->RSSetViewports(1, &vp);
                cmd->RSSetScissorRects(1, &sc);
                cmd->SetGraphicsRootSignature(nat_rs_col.Get());
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->SetGraphicsRootConstantBufferView(0, cb_va);
                cmd->IASetVertexBuffers(0, 1, &vbv);
                cmd->OMSetStencilRef(1u);
                cmd->SetPipelineState(n_pso_w.Get());
                cmd->DrawInstanced(6, 1, 12, 0);
                cmd->SetPipelineState(n_pso_t.Get());
                cmd->DrawInstanced(6, 1, 18, 0);
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_TRY_ASSIGN(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));

            for (bool ir : ir_modes) {
                GuestCommandStreamBuilder b;
                b.append_clear_render_target(rt0_cpu, bg);
                b.append_clear_depth_stencil(d24s8_cpu, true, true, 1.0f, 0);
                const CpuDescriptorHandle rts[1] = {rt0_cpu};
                b.append_set_render_targets(rts, d24s8_cpu);
                b.append_set_viewport_scissor(gvp);
                b.append_set_stencil_ref(1u);
                b.append_set_graphics_pipeline(g_pso_w);
                b.append_set_root_cbv(false, 0, cb_id, 0);
                b.append_set_vertex_buffer(0, vb_id, 0, static_cast<std::uint32_t>(vb_bytes), sizeof(DiffVertex));
                b.append_draw_instanced(6, 1, 12, 0);
                b.append_set_graphics_pipeline(g_pso_t);
                b.append_set_root_cbv(false, 0, cb_id, 0);
                b.append_draw_instanced(6, 1, 18, 0);
                if (auto st_e = exec_guest_stream(b, ir); !st_e.has_value()) return std::unexpected(st_e.error());
                PZ_TRY_ASSIGN(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
                record_pass("2_Stencil_Portal", 1, 0, g_img, n_img, ir);
            }
        }

        // ---------------------------------------------------------------------
        // Pass 3: 2-RT MRT G-Buffer (RT0 Albedo + RT1 UV-Normal verified simultaneously)
        // ---------------------------------------------------------------------
        {
            GuestRenderStateDesc st{};
            st.num_render_targets = 2u;
            st.rtv_formats[0] = 28u;
            st.rtv_formats[1] = 28u;
            st.cull_mode = 1u;
            st.debug_name = "Diff_MRT2";
            PZ_TRY_ASSIGN(g_pso, build_guest_gfx_pso(*gz_ps_mrt, st));
            auto n_pso = create_native_gfx_pso(dev, nat_rs_mrt.Get(), *ref_vs, *ref_ps_mrt, st);
            if (!n_pso) return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native MRT PSO failed"));

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                cmd->ClearRenderTargetView(rt0_d3d, bg, 0, nullptr);
                cmd->ClearRenderTargetView(rt1_d3d, bg, 0, nullptr);
                const D3D12_CPU_DESCRIPTOR_HANDLE rts[2] = {rt0_d3d, rt1_d3d};
                cmd->OMSetRenderTargets(2, rts, FALSE, nullptr);
                cmd->RSSetViewports(1, &vp);
                cmd->RSSetScissorRects(1, &sc);
                cmd->SetGraphicsRootSignature(nat_rs_mrt.Get());
                cmd->SetPipelineState(n_pso.Get());
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->IASetVertexBuffers(0, 1, &vbv);
                cmd->DrawInstanced(6, 1, 42, 0);
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_TRY_ASSIGN(n_rt0, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
            PZ_TRY_ASSIGN(n_rt1, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt1_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));

            for (bool ir : ir_modes) {
                GuestCommandStreamBuilder b;
                b.append_clear_render_target(rt0_cpu, bg);
                b.append_clear_render_target(rt1_cpu, bg);
                const CpuDescriptorHandle rts[2] = {rt0_cpu, rt1_cpu};
                b.append_set_render_targets(rts, std::nullopt);
                b.append_set_viewport_scissor(gvp);
                b.append_set_graphics_pipeline(g_pso);
                b.append_set_vertex_buffer(0, vb_id, 0, static_cast<std::uint32_t>(vb_bytes), sizeof(DiffVertex));
                b.append_draw_instanced(6, 1, 42, 0);
                if (auto st_e = exec_guest_stream(b, ir); !st_e.has_value()) return std::unexpected(st_e.error());
                PZ_TRY_ASSIGN(g_rt0, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
                PZ_TRY_ASSIGN(g_rt1, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt1_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
                const auto pm = pso_cache.metrics();
                report.passes.push_back(compare_rgba8_images(
                    ir ? "3a_MRT_RT0 [CmdIR]" : "3a_MRT_RT0 [Direct]", width, height, g_rt0, n_rt0, pm.fallback_substitutions, ir));
                record_pass("3b_MRT_RT1", 2, 0, g_rt1, n_rt1, ir);
            }
        }

        // ---------------------------------------------------------------------
        // Pass 4: Alpha + BlendFactor Additive Blending
        // ---------------------------------------------------------------------
        {
            GuestRenderStateDesc st_op{};
            st_op.cull_mode = 1u;
            st_op.debug_name = "Diff_Opaque";

            GuestRenderStateDesc st_alpha{};
            st_alpha.cull_mode = 1u;
            st_alpha.independent_blend_enable = true;
            st_alpha.rt_blends[0] = RenderTargetBlendDesc::alpha_blend();
            st_alpha.debug_name = "Diff_Alpha";

            GuestRenderStateDesc st_add{};
            st_add.cull_mode = 1u;
            st_add.independent_blend_enable = true;
            st_add.rt_blends[0] = RenderTargetBlendDesc{
                .blend_enable = true,
                .src_blend = BlendFactor::BlendFactor,
                .dst_blend = BlendFactor::One,
                .blend_op = BlendOp::Add,
                .src_blend_alpha = BlendFactor::One,
                .dst_blend_alpha = BlendFactor::One,
                .blend_op_alpha = BlendOp::Add,
                .write_mask = 0x0Fu,
            };
            st_add.debug_name = "Diff_AdditiveBlendFactor";

            PZ_TRY_ASSIGN(g_op, build_guest_gfx_pso(*gz_ps_col, st_op));
            PZ_TRY_ASSIGN(g_al, build_guest_gfx_pso(*gz_ps_col, st_alpha));
            PZ_TRY_ASSIGN(g_ad, build_guest_gfx_pso(*gz_ps_col, st_add));
            auto n_op = create_native_gfx_pso(dev, nat_rs_col.Get(), *ref_vs, *ref_ps_col, st_op);
            auto n_al = create_native_gfx_pso(dev, nat_rs_col.Get(), *ref_vs, *ref_ps_col, st_alpha);
            auto n_ad = create_native_gfx_pso(dev, nat_rs_col.Get(), *ref_vs, *ref_ps_col, st_add);
            if (!n_op || !n_al || !n_ad) return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native Blend PSO failed"));
            const float bf[4] = {0.45f, 0.70f, 0.25f, 1.0f};

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                cmd->ClearRenderTargetView(rt0_d3d, bg, 0, nullptr);
                cmd->OMSetRenderTargets(1, &rt0_d3d, FALSE, nullptr);
                cmd->RSSetViewports(1, &vp);
                cmd->RSSetScissorRects(1, &sc);
                cmd->SetGraphicsRootSignature(nat_rs_col.Get());
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->SetGraphicsRootConstantBufferView(0, cb_va);
                cmd->IASetVertexBuffers(0, 1, &vbv);
                cmd->SetPipelineState(n_op.Get());
                cmd->DrawInstanced(6, 1, 24, 0);
                cmd->SetPipelineState(n_al.Get());
                cmd->DrawInstanced(6, 1, 30, 0);
                cmd->OMSetBlendFactor(bf);
                cmd->SetPipelineState(n_ad.Get());
                cmd->DrawInstanced(6, 1, 36, 0);
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_TRY_ASSIGN(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));

            for (bool ir : ir_modes) {
                GuestCommandStreamBuilder b;
                b.append_clear_render_target(rt0_cpu, bg);
                const CpuDescriptorHandle rts[1] = {rt0_cpu};
                b.append_set_render_targets(rts, std::nullopt);
                b.append_set_viewport_scissor(gvp);
                b.append_set_vertex_buffer(0, vb_id, 0, static_cast<std::uint32_t>(vb_bytes), sizeof(DiffVertex));
                b.append_set_graphics_pipeline(g_op);
                b.append_set_root_cbv(false, 0, cb_id, 0);
                b.append_draw_instanced(6, 1, 24, 0);
                b.append_set_graphics_pipeline(g_al);
                b.append_set_root_cbv(false, 0, cb_id, 0);
                b.append_draw_instanced(6, 1, 30, 0);
                b.append_set_blend_factor(bf);
                b.append_set_graphics_pipeline(g_ad);
                b.append_set_root_cbv(false, 0, cb_id, 0);
                b.append_draw_instanced(6, 1, 36, 0);
                if (auto st_e = exec_guest_stream(b, ir); !st_e.has_value()) return std::unexpected(st_e.error());
                PZ_TRY_ASSIGN(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
                record_pass("4_AlphaAndAdditiveBlend", 0, 1, g_img, n_img, ir);
            }
        }

        // ---------------------------------------------------------------------
        // Pass 5: BC1 Block-Compressed Texture + BGR1 4-Channel Swizzle Sampling
        // ---------------------------------------------------------------------
        {
            GuestRenderStateDesc st{};
            st.cull_mode = 1u;
            st.debug_name = "Diff_BC1_BGR1";
            PZ_TRY_ASSIGN(g_pso, build_guest_gfx_pso(*gz_ps_tex, st));
            auto n_pso = create_native_gfx_pso(dev, nat_rs_tex.Get(), *ref_vs, *ref_ps_tex, st);
            if (!n_pso) return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native BC1 PSO failed"));

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                cmd->ClearRenderTargetView(rt0_d3d, bg, 0, nullptr);
                cmd->OMSetRenderTargets(1, &rt0_d3d, FALSE, nullptr);
                cmd->RSSetViewports(1, &vp);
                cmd->RSSetScissorRects(1, &sc);
                cmd->SetGraphicsRootSignature(nat_rs_tex.Get());
                cmd->SetPipelineState(n_pso.Get());
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->SetGraphicsRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{bc1_srv_gpu.gpu_handle_ptr});
                cmd->IASetVertexBuffers(0, 1, &vbv);
                cmd->DrawInstanced(6, 1, 42, 0);
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_TRY_ASSIGN(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));

            for (bool ir : ir_modes) {
                GuestCommandStreamBuilder b;
                b.append_clear_render_target(rt0_cpu, bg);
                const CpuDescriptorHandle rts[1] = {rt0_cpu};
                b.append_set_render_targets(rts, std::nullopt);
                b.append_set_viewport_scissor(gvp);
                b.append_set_graphics_pipeline(g_pso);
                b.append_set_root_table(false, 0, bc1_srv_gpu.gpu_handle_ptr);
                b.append_set_vertex_buffer(0, vb_id, 0, static_cast<std::uint32_t>(vb_bytes), sizeof(DiffVertex));
                b.append_draw_instanced(6, 1, 42, 0);
                if (auto st_e = exec_guest_stream(b, ir); !st_e.has_value()) return std::unexpected(st_e.error());
                PZ_TRY_ASSIGN(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
                record_pass("5_BC1_SwizzleBGR1", 1, 1, g_img, n_img, ir);
            }
        }

        // ---------------------------------------------------------------------
        // Pass 6: Compute Post-Process Tone-Mapping (PZSH CS vs Native HLSL CS)
        // ---------------------------------------------------------------------
        {
            const std::uint32_t pixel_count = width * height;
            const std::uint64_t f4_bytes = static_cast<std::uint64_t>(pixel_count) * 16ULL;
            PZ_TRY_ASSIGN(hdr_in_id, track_buf(GpuBufferDesc{.size = ByteSize{f4_bytes}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false}));
            PZ_TRY_ASSIGN(hdr_in_info, rt.gpu_memory().query_resource(hdr_in_id));
            auto* hdr_ptr = reinterpret_cast<float*>(hdr_in_info.mapped_cpu_ptr);
            for (std::uint32_t y = 0; y < height; ++y) {
                for (std::uint32_t x = 0; x < width; ++x) {
                    const std::size_t idx = (static_cast<std::size_t>(y) * width + x) * 4u;
                    const float fx = static_cast<float>(x) / static_cast<float>(width);
                    const float fy = static_cast<float>(y) / static_cast<float>(height);
                    hdr_ptr[idx + 0] = 3.5f * fx;
                    hdr_ptr[idx + 1] = 2.5f * fy;
                    hdr_ptr[idx + 2] = 4.0f * (1.0f - fx * fy);
                    hdr_ptr[idx + 3] = 1.0f;
                }
            }
            PZ_TRY_ASSIGN(ldr_out_id, track_buf(GpuBufferDesc{.size = ByteSize{f4_bytes}, .domain = GpuHeapDomain::DefaultDeviceLocal, .allow_uav = true, .use_placed_suballocation = false}));
            PZ_TRY_ASSIGN(ldr_rb_id, track_buf(GpuBufferDesc{.size = ByteSize{f4_bytes}, .domain = GpuHeapDomain::Readback, .use_placed_suballocation = false}));
            PZ_TRY_ASSIGN(ldr_rb_info, rt.gpu_memory().query_resource(ldr_rb_id));

            PZ_TRY_ASSIGN(hdr_srv_cpu, track_cpu_desc(DescriptorHeapKind::CbvSrvUav));
            PZ_TRY_ASSIGN(ldr_uav_cpu, track_cpu_desc(DescriptorHeapKind::CbvSrvUav));
            if (auto st = rt.descriptors().create_structured_buffer_srv(hdr_srv_cpu, rt.gpu_memory().native_resource(hdr_in_id), pixel_count, 16u); !st.has_value()) return std::unexpected(st.error());
            if (auto st = rt.descriptors().create_structured_buffer_uav(ldr_uav_cpu, rt.gpu_memory().native_resource(ldr_out_id), pixel_count, 16u); !st.has_value()) return std::unexpected(st.error());
            PZ_TRY_ASSIGN(hdr_srv_gpu, track_gpu_desc(1u));
            PZ_TRY_ASSIGN(ldr_uav_gpu, track_gpu_desc(1u));
            if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, hdr_srv_gpu, 0, hdr_srv_cpu); !st.has_value()) return std::unexpected(st.error());
            if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ldr_uav_gpu, 0, ldr_uav_cpu); !st.has_value()) return std::unexpected(st.error());

            PZ_TRY_ASSIGN(rec_cs, PipelineReconstructor::reconstruct_compute(*gz_cs_tm, "Diff_ToneMapCS"));
            PZ_TRY_ASSIGN(g_cs_rs, pso_cache.create_root_signature(rec_cs.root_signature_desc));
            rec_cs.pipeline_desc.root_signature = g_cs_rs;
            PZ_TRY_ASSIGN(g_cs_pso, pso_cache.get_or_create_compute(rec_cs.pipeline_desc));

            D3D12_COMPUTE_PIPELINE_STATE_DESC n_cs_d{};
            n_cs_d.pRootSignature = nat_rs_cs.Get();
            n_cs_d.CS = {ref_cs_tm->data(), ref_cs_tm->size()};
            ComPtr<ID3D12PipelineState> n_cs_pso;
            if (FAILED(dev->CreateComputePipelineState(&n_cs_d, IID_PPV_ARGS(&n_cs_pso)))) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native CS PSO failed"));
            }

            auto readback_f4_as_rgba8 = [&]() -> std::vector<std::uint8_t> {
                const auto* fp = reinterpret_cast<const float*>(ldr_rb_info.mapped_cpu_ptr);
                std::vector<std::uint8_t> img(static_cast<std::size_t>(pixel_count) * 4u);
                for (std::size_t i = 0; i < img.size(); ++i) {
                    const float clamped = (std::max)(0.0f, (std::min)(1.0f, fp[i]));
                    img[i] = static_cast<std::uint8_t>(std::lround(clamped * 255.0f));
                }
                return img;
            };

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                cmd->SetComputeRootSignature(nat_rs_cs.Get());
                cmd->SetPipelineState(n_cs_pso.Get());
                cmd->SetComputeRootConstantBufferView(0, cb_va);
                cmd->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{hdr_srv_gpu.gpu_handle_ptr});
                cmd->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{ldr_uav_gpu.gpu_handle_ptr});
                cmd->Dispatch(width / 8u, height / 8u, 1u);
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = rt.gpu_memory().native_resource(ldr_out_id);
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                cmd->ResourceBarrier(1, &b);
                cmd->CopyBufferRegion(rt.gpu_memory().native_resource(ldr_rb_id), 0, rt.gpu_memory().native_resource(ldr_out_id), 0, f4_bytes);
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                cmd->ResourceBarrier(1, &b);
            }); !ns.has_value()) return std::unexpected(ns.error());
            const auto n_img = readback_f4_as_rgba8();

            for (bool ir : ir_modes) {
                GuestCommandStreamBuilder b;
                b.append_set_compute_pipeline(g_cs_pso);
                b.append_set_root_cbv(true, 0, cb_id, 0);
                b.append_set_root_table(true, 1, hdr_srv_gpu.gpu_handle_ptr);
                b.append_set_root_table(true, 2, ldr_uav_gpu.gpu_handle_ptr);
                b.append_dispatch(width / 8u, height / 8u, 1u);
                b.append_uav_barrier(ldr_out_id);
                b.append_resource_transition(ldr_out_id, GpuResourceState::UnorderedAccess, GpuResourceState::CopySource);
                b.append_copy_buffer_region(ldr_rb_id, 0, ldr_out_id, 0, f4_bytes);
                b.append_resource_transition(ldr_out_id, GpuResourceState::CopySource, GpuResourceState::UnorderedAccess);
                if (auto st_e = exec_guest_stream(b, ir); !st_e.has_value()) return std::unexpected(st_e.error());
                const auto g_img = readback_f4_as_rgba8();
                record_pass("6_Compute_ToneMap", 2, 1, g_img, n_img, ir);
            }
        }

#undef PZ_TRY_ASSIGN

        report.total_fallback_substitutions = pso_cache.metrics().fallback_substitutions;
        report.all_passed = !report.passes.empty() && (report.total_fallback_substitutions == 0u);
        for (const auto& p : report.passes) {
            if (!p.passed) {
                report.all_passed = false;
            }
        }
        return report;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "exception in DifferentialRenderValidator::run_full_suite"));
    }
}

namespace {

// Embedded mirror of shaders/m9_external_bindless_sm66.hlsl (fallback if external_shader_dir is empty)
constexpr std::string_view kM9ExternalBindlessSm66Hlsl = R"(
cbuffer BindlessParams : register(b0) {
    uint g_tex_base_index;
    uint g_sampler_index;
    uint g_uav_index;
    uint g_mode;
    uint g_width;
    uint g_height;
    uint g_extra_srv_index;
    uint g_flags;
};
struct VsOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VsOut vs_main(uint vid : SV_VertexID) {
    VsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.5f, 1.0f);
    o.uv = uv;
    return o;
}
float4 ps_main(VsOut i) : SV_Target0 {
    float2 uv = saturate(i.uv);
    if (g_mode == 0u) {
        Texture2D<float4> tex = ResourceDescriptorHeap[g_tex_base_index];
        SamplerState smp = SamplerDescriptorHeap[g_sampler_index];
        float4 sampled = tex.SampleLevel(smp, uv, 0.0f);
        float3 tinted = saturate(sampled.rgb * float3(0.95f, 0.98f, 1.00f) + float3(0.02f, 0.01f, 0.03f));
        return float4(tinted, 1.0f);
    }
    if (g_mode == 1u) {
        uint qx = (uv.x >= 0.5f) ? 1u : 0u;
        uint qy = (uv.y >= 0.5f) ? 1u : 0u;
        uint quadrant = qx + (qy * 2u);
        uint tex_idx = g_tex_base_index + quadrant;
        uint smp_idx = g_sampler_index + (quadrant & 1u);
        Texture2D<float4> mat_tex = ResourceDescriptorHeap[NonUniformResourceIndex(tex_idx)];
        SamplerState mat_smp = SamplerDescriptorHeap[NonUniformResourceIndex(smp_idx)];
        float2 local_uv = frac(uv * 2.0f);
        float4 col = mat_tex.SampleLevel(mat_smp, local_uv, 0.0f);
        float edge_x = abs(uv.x - 0.5f);
        float edge_y = abs(uv.y - 0.5f);
        if (edge_x < 0.006f || edge_y < 0.006f) {
            return float4(0.92f, 0.94f, 0.96f, 1.0f);
        }
        return float4(saturate(col.rgb), 1.0f);
    }
    uint side = (uv.x >= 0.5f) ? 1u : 0u;
    Texture2D<float4> tex = ResourceDescriptorHeap[NonUniformResourceIndex(g_tex_base_index + side)];
    SamplerState smp = SamplerDescriptorHeap[g_sampler_index];
    float2 local_uv = float2(frac(uv.x * 2.0f), uv.y);
    float4 sampled = tex.SampleLevel(smp, local_uv, 0.0f);
    if (abs(uv.x - 0.5f) < 0.006f) {
        return float4(1.0f, 0.85f, 0.25f, 1.0f);
    }
    return float4(saturate(sampled.rgb), 1.0f);
}
[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_width || tid.y >= g_height) {
        return;
    }
    Texture2D<float4> src_tex = ResourceDescriptorHeap[g_extra_srv_index];
    ByteAddressBuffer aliased_buf = ResourceDescriptorHeap[g_tex_base_index];
    RWTexture2D<float4> dst_tex = ResourceDescriptorHeap[g_uav_index];
    float4 src = src_tex.Load(int3(tid.xy, 0));
    uint word_idx = ((tid.y * g_width + tid.x) & 255u) * 4u;
    uint packed = aliased_buf.Load(word_idx);
    float r_mod = float(packed & 0xFFu) / 255.0f;
    float g_mod = float((packed >> 8u) & 0xFFu) / 255.0f;
    float b_mod = float((packed >> 16u) & 0xFFu) / 255.0f;
    float3 out_rgb = saturate(src.rgb * 0.75f + float3(r_mod, g_mod, b_mod) * 0.25f);
    dst_tex[tid.xy] = float4(out_rgb, 1.0f);
}
)";

// Independent Native SM 6.0 reference shader (mirror of shaders/m9_native_ref_bindless_tiled.hlsl)
constexpr std::string_view kM9NativeRefBindlessTiledHlsl = R"(
cbuffer RefParams : register(b0) {
    uint g_tex_base_index;
    uint g_sampler_index;
    uint g_uav_index;
    uint g_mode;
    uint g_width;
    uint g_height;
    uint g_extra_srv_index;
    uint g_flags;
};
Texture2D<float4> g_tex0 : register(t0);
Texture2D<float4> g_tex1 : register(t1);
Texture2D<float4> g_tex2 : register(t2);
Texture2D<float4> g_tex3 : register(t3);
ByteAddressBuffer g_aliased_buf : register(t4);
SamplerState g_smp0 : register(s0);
SamplerState g_smp1 : register(s1);
RWTexture2D<float4> g_dst_tex : register(u0);
struct VsOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VsOut vs_main(uint vid : SV_VertexID) {
    VsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.5f, 1.0f);
    o.uv = uv;
    return o;
}
float4 sample_explicit_tex(uint idx, uint smp_sel, float2 uv) {
    if (idx == 0u) return (smp_sel == 0u) ? g_tex0.SampleLevel(g_smp0, uv, 0.0f) : g_tex0.SampleLevel(g_smp1, uv, 0.0f);
    if (idx == 1u) return (smp_sel == 0u) ? g_tex1.SampleLevel(g_smp0, uv, 0.0f) : g_tex1.SampleLevel(g_smp1, uv, 0.0f);
    if (idx == 2u) return (smp_sel == 0u) ? g_tex2.SampleLevel(g_smp0, uv, 0.0f) : g_tex2.SampleLevel(g_smp1, uv, 0.0f);
    return (smp_sel == 0u) ? g_tex3.SampleLevel(g_smp0, uv, 0.0f) : g_tex3.SampleLevel(g_smp1, uv, 0.0f);
}
float4 ps_main(VsOut i) : SV_Target0 {
    float2 uv = saturate(i.uv);
    if (g_mode == 0u) {
        float4 sampled = g_tex0.SampleLevel(g_smp0, uv, 0.0f);
        float3 tinted = saturate(sampled.rgb * float3(0.95f, 0.98f, 1.00f) + float3(0.02f, 0.01f, 0.03f));
        return float4(tinted, 1.0f);
    }
    if (g_mode == 1u) {
        uint qx = (uv.x >= 0.5f) ? 1u : 0u;
        uint qy = (uv.y >= 0.5f) ? 1u : 0u;
        uint quadrant = qx + (qy * 2u);
        float2 local_uv = frac(uv * 2.0f);
        float4 col = sample_explicit_tex(quadrant, quadrant & 1u, local_uv);
        float edge_x = abs(uv.x - 0.5f);
        float edge_y = abs(uv.y - 0.5f);
        if (edge_x < 0.006f || edge_y < 0.006f) {
            return float4(0.92f, 0.94f, 0.96f, 1.0f);
        }
        return float4(saturate(col.rgb), 1.0f);
    }
    uint side = (uv.x >= 0.5f) ? 1u : 0u;
    float2 local_uv = float2(frac(uv.x * 2.0f), uv.y);
    float4 sampled = sample_explicit_tex(side, 0u, local_uv);
    if (abs(uv.x - 0.5f) < 0.006f) {
        return float4(1.0f, 0.85f, 0.25f, 1.0f);
    }
    return float4(saturate(sampled.rgb), 1.0f);
}
[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_width || tid.y >= g_height) {
        return;
    }
    float4 src = g_tex0.Load(int3(tid.xy, 0));
    uint word_idx = ((tid.y * g_width + tid.x) & 255u) * 4u;
    uint packed = g_aliased_buf.Load(word_idx);
    float r_mod = float(packed & 0xFFu) / 255.0f;
    float g_mod = float((packed >> 8u) & 0xFFu) / 255.0f;
    float b_mod = float((packed >> 16u) & 0xFFu) / 255.0f;
    float3 out_rgb = saturate(src.rgb * 0.75f + float3(r_mod, g_mod, b_mod) * 0.25f);
    g_dst_tex[tid.xy] = float4(out_rgb, 1.0f);
}
)";

// Valid BC7 Mode 6 solid-color 16-byte block encoder (mode bit 6 = 1, 7-bit RGBA endpoints + p-bits).
void encode_bc7_mode6_solid_block(
    std::uint8_t r,
    std::uint8_t g,
    std::uint8_t b,
    std::uint8_t a,
    std::byte dst[16]) noexcept {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
    auto put_bits = [&](std::uint32_t bit_pos, std::uint32_t width, std::uint32_t val) noexcept {
        for (std::uint32_t i = 0; i < width; ++i) {
            if (((val >> i) & 1u) != 0u) {
                const std::uint32_t p = bit_pos + i;
                if (p < 64u) {
                    lo |= (1ULL << p);
                } else {
                    hi |= (1ULL << (p - 64u));
                }
            }
        }
    };
    put_bits(0u, 7u, 0x40u);  // Mode 6: bits 0..5 = 0, bit 6 = 1
    const std::uint32_t r7 = r >> 1u;
    const std::uint32_t g7 = g >> 1u;
    const std::uint32_t b7 = b >> 1u;
    const std::uint32_t a7 = a >> 1u;
    const std::uint32_t pbit = r & 1u;
    put_bits(7u, 7u, r7);
    put_bits(14u, 7u, r7);
    put_bits(21u, 7u, g7);
    put_bits(28u, 7u, g7);
    put_bits(35u, 7u, b7);
    put_bits(42u, 7u, b7);
    put_bits(49u, 7u, a7);
    put_bits(56u, 7u, a7);
    put_bits(63u, 1u, pbit);
    put_bits(64u, 1u, pbit);
    std::memcpy(dst, &lo, 8);
    std::memcpy(dst + 8, &hi, 8);
}

[[nodiscard]] ComPtr<ID3D12RootSignature> create_m9_native_ref_rs(ID3D12Device* dev) noexcept {
    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 5;  // t0..t4
    srv_range.BaseShaderRegister = 0;
    srv_range.RegisterSpace = 0;
    srv_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_DESCRIPTOR_RANGE smp_range{};
    smp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    smp_range.NumDescriptors = 2;  // s0..s1
    smp_range.BaseShaderRegister = 0;
    smp_range.RegisterSpace = 0;
    smp_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_DESCRIPTOR_RANGE uav_range{};
    uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.NumDescriptors = 1;  // u0
    uav_range.BaseShaderRegister = 0;
    uav_range.RegisterSpace = 0;
    uav_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[4]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 8};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &srv_range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &smp_range};
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable = {1, &uav_range};
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC d{};
    d.NumParameters = 4;
    d.pParameters = params;
    d.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> err;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        return {};
    }
    ComPtr<ID3D12RootSignature> rs;
    if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)))) {
        return {};
    }
    return rs;
}

}  // namespace

core::Result<DifferentialSuiteReport> DifferentialRenderValidator::run_m9_bindless_and_tiled_suite(
    GraphicsRuntime& rt,
    ExternalDxilIngestor& ingestor,
    TiledTextureManager& tiled_mgr,
    std::string_view external_shader_dir,
    std::uint32_t width,
    std::uint32_t height,
    bool test_command_ir) noexcept {
    if (width < 64u || height < 64u || (width % 8u) != 0u || (height % 8u) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "run_m9_bindless_and_tiled_suite requires width/height >= 64 and multiples of 8"));
    }

    ID3D12Device* dev = rt.device().native_device();
    if (dev == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GraphicsRuntime D3D12 device is unavailable"));
    }

    try {
        auto translator_r = ShaderTranslator::create();
        if (!translator_r.has_value()) {
            return std::unexpected(translator_r.error());
        }
        ShaderTranslator& translator = **translator_r;

        auto pso_cache_r = PipelineCache::create(rt.device(), rt.retirement(), 1);
        if (!pso_cache_r.has_value()) {
            return std::unexpected(pso_cache_r.error());
        }
        PipelineCache& pso_cache = **pso_cache_r;
        pso_cache.set_fallback_policy(PipelineFallbackPolicy::StrictExactOnly);

        std::vector<GpuResourceId> gpu_resources;
        std::vector<ReservedTiledTextureId> reserved_textures;
        std::vector<GpuHeapId> tile_pool_heaps;
        std::vector<CpuDescriptorHandle> cpu_descs;
        std::vector<std::pair<DescriptorHeapKind, GpuDescriptorTableHandle>> gpu_descs;

        auto cleanup = core::make_scope_exit([&]() noexcept {
            (void)rt.wait_for_gpu_idle();
            for (const auto& [kind, h] : gpu_descs) {
                (void)rt.descriptors().retire_persistent_gpu_range(kind, h, {});
            }
            for (const auto h : cpu_descs) {
                (void)rt.descriptors().free_cpu_descriptor(h);
            }
            for (const auto rid : reserved_textures) {
                (void)tiled_mgr.retire_texture(rid, {});
            }
            for (const auto id : gpu_resources) {
                (void)rt.gpu_memory().retire_resource(id, {});
            }
            (void)rt.poll_and_reclaim();
            for (const auto hid : tile_pool_heaps) {
                (void)rt.gpu_memory().retire_tile_pool_heap(hid, {});
            }
            (void)rt.poll_and_reclaim();
            pso_cache.shutdown();
        });

#define PZ_M9_TRY(name, expr)                        \
    auto name##_res = (expr);                        \
    if (!name##_res.has_value()) {                   \
        return std::unexpected(name##_res.error());  \
    }                                                \
    auto name = std::move(*name##_res)

        auto track_buf = [&](const GpuBufferDesc& d) -> core::Result<GpuResourceId> {
            auto r = rt.gpu_memory().create_buffer(d);
            if (r.has_value()) gpu_resources.push_back(*r);
            return r;
        };
        auto track_tex = [&](const GpuTexture2DDesc& d) -> core::Result<GpuResourceId> {
            auto r = rt.gpu_memory().create_texture_2d(d);
            if (r.has_value()) gpu_resources.push_back(*r);
            return r;
        };
        auto track_cpu = [&](DescriptorHeapKind k) -> core::Result<CpuDescriptorHandle> {
            auto r = rt.descriptors().allocate_cpu_descriptor(k);
            if (r.has_value()) cpu_descs.push_back(*r);
            return r;
        };
        auto track_gpu = [&](DescriptorHeapKind k, std::uint32_t cnt) -> core::Result<GpuDescriptorTableHandle> {
            auto r = rt.descriptors().allocate_persistent_gpu_range(k, cnt);
            if (r.has_value()) gpu_descs.emplace_back(k, *r);
            return r;
        };

        // 1. Ingest External Precompiled SM 6.6 Bindless DXIL (VS, PS, CS)
        IngestedDxilArtifact ext_vs{};
        IngestedDxilArtifact ext_ps{};
        IngestedDxilArtifact ext_cs{};
        bool loaded_from_disk = false;
        if (!external_shader_dir.empty()) {
            const std::filesystem::path dir(external_shader_dir);
            const auto vs_p = dir / "m9_external_bindless_sm66_vs.dxil";
            const auto ps_p = dir / "m9_external_bindless_sm66_ps.dxil";
            const auto cs_p = dir / "m9_external_bindless_sm66_cs.dxil";
            if (std::filesystem::exists(vs_p) && std::filesystem::exists(ps_p) &&
                std::filesystem::exists(cs_p)) {
                PZ_M9_TRY(iv, ingestor.ingest_dxil_file(vs_p.string()));
                PZ_M9_TRY(ip, ingestor.ingest_dxil_file(ps_p.string()));
                PZ_M9_TRY(ic, ingestor.ingest_dxil_file(cs_p.string()));
                ext_vs = std::move(iv);
                ext_ps = std::move(ip);
                ext_cs = std::move(ic);
                loaded_from_disk = true;

                // Also verify -Qstrip_reflect ingestion (SFI0 + PSV0 bound_resources + CS numthreads)
                const auto ps_strip = dir / "m9_external_bindless_sm66_ps_stripped.dxil";
                if (std::filesystem::exists(ps_strip)) {
                    PZ_M9_TRY(ip_strip, ingestor.ingest_dxil_file(ps_strip.string()));
                    if (!ip_strip.metadata.uses_resource_descriptor_heap ||
                        !ip_strip.metadata.uses_sampler_descriptor_heap ||
                        !ip_strip.metadata.reflection_stripped ||
                        ip_strip.metadata.bound_resources.empty()) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidState,
                            "stripped external SM 6.6 PS DXIL failed SFI0/PSV0 metadata extraction"));
                    }
                }
                const auto cs_strip = dir / "m9_external_bindless_sm66_cs_stripped.dxil";
                if (std::filesystem::exists(cs_strip)) {
                    PZ_M9_TRY(ic_strip, ingestor.ingest_dxil_file(cs_strip.string()));
                    if (!ic_strip.metadata.uses_resource_descriptor_heap ||
                        !ic_strip.metadata.reflection_stripped ||
                        ic_strip.metadata.bound_resources.empty() ||
                        ic_strip.metadata.compute_threads[0] != 8u ||
                        ic_strip.metadata.compute_threads[1] != 8u ||
                        ic_strip.metadata.compute_threads[2] != 1u) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidState,
                            "stripped external SM 6.6 CS DXIL failed PSV0 numthreads/resource extraction"));
                    }
                }
            }
        }
        if (!loaded_from_disk) {
            PZ_M9_TRY(vs_raw, translator.compile_hlsl_in_process(kM9ExternalBindlessSm66Hlsl, GuestShaderStage::Vertex, "vs_main", 6u));
            PZ_M9_TRY(ps_raw, translator.compile_hlsl_in_process(kM9ExternalBindlessSm66Hlsl, GuestShaderStage::Pixel, "ps_main", 6u));
            PZ_M9_TRY(cs_raw, translator.compile_hlsl_in_process(kM9ExternalBindlessSm66Hlsl, GuestShaderStage::Compute, "cs_main", 6u));
            PZ_M9_TRY(iv, ingestor.ingest_dxil_bytes(vs_raw, "m9_sm66_vs"));
            PZ_M9_TRY(ip, ingestor.ingest_dxil_bytes(ps_raw, "m9_sm66_ps"));
            PZ_M9_TRY(ic, ingestor.ingest_dxil_bytes(cs_raw, "m9_sm66_cs"));
            ext_vs = std::move(iv);
            ext_ps = std::move(ip);
            ext_cs = std::move(ic);
        }

        if (!ext_ps.metadata.uses_resource_descriptor_heap ||
            !ext_ps.metadata.uses_sampler_descriptor_heap ||
            !ext_cs.metadata.uses_resource_descriptor_heap) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "SM 6.6 bindless DXIL metadata missing direct heap indexing flags"));
        }

        // Compile Independent Native SM 6.0 Reference Shaders (Path B)
        PZ_M9_TRY(ref_vs, translator.compile_hlsl_in_process(kM9NativeRefBindlessTiledHlsl, GuestShaderStage::Vertex, "vs_main", 0u));
        PZ_M9_TRY(ref_ps, translator.compile_hlsl_in_process(kM9NativeRefBindlessTiledHlsl, GuestShaderStage::Pixel, "ps_main", 0u));
        PZ_M9_TRY(ref_cs, translator.compile_hlsl_in_process(kM9NativeRefBindlessTiledHlsl, GuestShaderStage::Compute, "cs_main", 0u));

        // Reconstruct Guest Bindless Graphics & Compute Pipelines from Ingested DXIL
        GuestRenderStateDesc gfx_state{};
        gfx_state.num_render_targets = 1u;
        gfx_state.rtv_formats[0] = 28u;
        gfx_state.cull_mode = 1u;
        gfx_state.debug_name = "M9_SM66_Bindless_Gfx";
        PZ_M9_TRY(rec_gfx, reconstruct_graphics_from_dxil(ext_vs, ext_ps, gfx_state, 8u));
        PZ_M9_TRY(g_gfx_rs, pso_cache.create_root_signature(rec_gfx.root_signature_desc));
        rec_gfx.pipeline_desc.root_signature = g_gfx_rs;
        PZ_M9_TRY(g_gfx_pso, pso_cache.get_or_create_graphics(rec_gfx.pipeline_desc));

        PZ_M9_TRY(rec_cs, reconstruct_compute_from_dxil(ext_cs, 8u, "M9_SM66_Bindless_CS"));
        PZ_M9_TRY(g_cs_rs, pso_cache.create_root_signature(rec_cs.root_signature_desc));
        rec_cs.pipeline_desc.root_signature = g_cs_rs;
        PZ_M9_TRY(g_cs_pso, pso_cache.get_or_create_compute(rec_cs.pipeline_desc));

        // Create Independent Native Reference RS & PSOs
        auto nat_rs = create_m9_native_ref_rs(dev);
        if (!nat_rs) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "failed to create M9 native reference root signature"));
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC n_gfx_d{};
        n_gfx_d.pRootSignature = nat_rs.Get();
        n_gfx_d.VS = {ref_vs.data(), ref_vs.size()};
        n_gfx_d.PS = {ref_ps.data(), ref_ps.size()};
        n_gfx_d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        n_gfx_d.SampleMask = UINT_MAX;
        n_gfx_d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        n_gfx_d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        n_gfx_d.RasterizerState.DepthClipEnable = TRUE;
        n_gfx_d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        n_gfx_d.NumRenderTargets = 1;
        n_gfx_d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        n_gfx_d.SampleDesc = {1, 0};
        ComPtr<ID3D12PipelineState> n_gfx_pso;
        if (FAILED(dev->CreateGraphicsPipelineState(&n_gfx_d, IID_PPV_ARGS(&n_gfx_pso)))) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "failed to create M9 native reference graphics PSO"));
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC n_cs_d{};
        n_cs_d.pRootSignature = nat_rs.Get();
        n_cs_d.CS = {ref_cs.data(), ref_cs.size()};
        ComPtr<ID3D12PipelineState> n_cs_pso;
        if (FAILED(dev->CreateComputePipelineState(&n_cs_d, IID_PPV_ARGS(&n_cs_pso)))) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "failed to create M9 native reference compute PSO"));
        }

        // 2. Build 4 Distinct Test Textures + 1 Native D3D12 Reserved Tiled Texture
        constexpr std::uint32_t kTexDim = 128u;
        constexpr std::uint32_t kReservedDim = 256u;

        // Tex0: Morton 64 KiB encoded -> detiled RGBA8_UNORM vibrant geometric gradient
        std::vector<std::byte> linear_rgba0(kTexDim * kTexDim * 4u);
        for (std::uint32_t y = 0; y < kTexDim; ++y) {
            for (std::uint32_t x = 0; x < kTexDim; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * kTexDim + x) * 4u;
                const bool chk = (((x / 16u) + (y / 16u)) & 1u) != 0u;
                linear_rgba0[off + 0] = static_cast<std::byte>(chk ? (x * 2u) : (255u - x * 2u));
                linear_rgba0[off + 1] = static_cast<std::byte>(y * 2u);
                linear_rgba0[off + 2] = static_cast<std::byte>(chk ? 210u : 65u);
                linear_rgba0[off + 3] = static_cast<std::byte>(255u);
            }
        }
        PZ_M9_TRY(morton_rgba0, encode_linear_to_morton_64kb(GuestTextureFormat::RGBA8_UNORM, kTexDim, kTexDim, linear_rgba0, kTexDim * 4u));
        std::uint32_t detiled_pitch0 = 0;
        PZ_M9_TRY(detiled_rgba0, detile_morton_64kb_to_d3d12_linear(GuestTextureFormat::RGBA8_UNORM, kTexDim, kTexDim, morton_rgba0, detiled_pitch0));

        // Tex1: Packed B5G6R5_UNORM -> RGBA8_UNORM deterministic software conversion
        std::vector<std::byte> packed_565(kTexDim * kTexDim * 2u);
        for (std::uint32_t y = 0; y < kTexDim; ++y) {
            for (std::uint32_t x = 0; x < kTexDim; ++x) {
                const std::uint16_t r5 = static_cast<std::uint16_t>((x * 31u) / (kTexDim - 1u));
                const std::uint16_t g6 = static_cast<std::uint16_t>((y * 63u) / (kTexDim - 1u));
                const std::uint16_t b5 = static_cast<std::uint16_t>(31u - ((x + y) * 31u) / (2u * kTexDim - 2u));
                const std::uint16_t p = static_cast<std::uint16_t>((r5 << 11u) | (g6 << 5u) | b5);
                const std::size_t off = (static_cast<std::size_t>(y) * kTexDim + x) * 2u;
                packed_565[off + 0] = static_cast<std::byte>(p & 0xFFu);
                packed_565[off + 1] = static_cast<std::byte>((p >> 8u) & 0xFFu);
            }
        }
        PZ_M9_TRY(conv_rgba1, convert_packed_format_to_rgba8(GuestTextureFormat::B5G6R5_UNORM, kTexDim, kTexDim, packed_565));

        // Tex2: Packed B4G4R4A4_UNORM -> RGBA8_UNORM deterministic software conversion
        std::vector<std::byte> packed_4444(kTexDim * kTexDim * 2u);
        for (std::uint32_t y = 0; y < kTexDim; ++y) {
            for (std::uint32_t x = 0; x < kTexDim; ++x) {
                const std::uint16_t r4 = static_cast<std::uint16_t>(((x / 8u) ^ (y / 8u)) & 0xFu);
                const std::uint16_t g4 = static_cast<std::uint16_t>((15u - (x * 15u) / (kTexDim - 1u)) & 0xFu);
                const std::uint16_t b4 = static_cast<std::uint16_t>(((y * 15u) / (kTexDim - 1u)) & 0xFu);
                const std::uint16_t p = static_cast<std::uint16_t>((0xFu << 12u) | (r4 << 8u) | (g4 << 4u) | b4);
                const std::size_t off = (static_cast<std::size_t>(y) * kTexDim + x) * 2u;
                packed_4444[off + 0] = static_cast<std::byte>(p & 0xFFu);
                packed_4444[off + 1] = static_cast<std::byte>((p >> 8u) & 0xFFu);
            }
        }
        PZ_M9_TRY(conv_rgba2, convert_packed_format_to_rgba8(GuestTextureFormat::B4G4R4A4_UNORM, kTexDim, kTexDim, packed_4444));

        // Tex3: Morton 64 KiB encoded -> detiled BC7_UNORM (4x4 blocks)
        const std::uint32_t bc7_bx = kTexDim / 4u;
        const std::uint32_t bc7_by = kTexDim / 4u;
        std::vector<std::byte> linear_bc7(static_cast<std::size_t>(bc7_bx) * bc7_by * 16u);
        for (std::uint32_t by = 0; by < bc7_by; ++by) {
            for (std::uint32_t bx = 0; bx < bc7_bx; ++bx) {
                const bool alt = ((bx + by) & 1u) != 0u;
                const auto r = static_cast<std::uint8_t>(alt ? (60u + bx * 6u) : (240u - by * 6u));
                const auto g = static_cast<std::uint8_t>(alt ? (220u - by * 5u) : (80u + bx * 5u));
                const auto b = static_cast<std::uint8_t>(alt ? 190u : 120u);
                encode_bc7_mode6_solid_block(
                    r, g, b, 255u,
                    linear_bc7.data() + (static_cast<std::size_t>(by) * bc7_bx + bx) * 16u);
            }
        }
        PZ_M9_TRY(morton_bc7, encode_linear_to_morton_64kb(GuestTextureFormat::BC7_UNORM, kTexDim, kTexDim, linear_bc7, bc7_bx * 16u));
        std::uint32_t detiled_bc7_pitch = 0;
        PZ_M9_TRY(detiled_bc7, detile_morton_64kb_to_d3d12_linear(GuestTextureFormat::BC7_UNORM, kTexDim, kTexDim, morton_bc7, detiled_bc7_pitch));

        // Create GPU Textures + Upload Staging Buffers
        PZ_M9_TRY(tex0_id, track_tex(GpuTexture2DDesc{.width = kTexDim, .height = kTexDim, .dxgi_format = 28u, .debug_name = "M9_MortonRGBA8"}));
        PZ_M9_TRY(tex1_id, track_tex(GpuTexture2DDesc{.width = kTexDim, .height = kTexDim, .dxgi_format = 28u, .debug_name = "M9_Packed565"}));
        PZ_M9_TRY(tex2_id, track_tex(GpuTexture2DDesc{.width = kTexDim, .height = kTexDim, .dxgi_format = 28u, .debug_name = "M9_Packed4444"}));
        PZ_M9_TRY(tex3_id, track_tex(GpuTexture2DDesc{.width = kTexDim, .height = kTexDim, .dxgi_format = 98u, .debug_name = "M9_MortonBC7"}));

        auto upload_tex_2d = [&](GpuResourceId dst_tex, std::uint32_t w, std::uint32_t h,
                                 std::uint32_t dxgi_fmt, std::span<const std::byte> data,
                                 std::uint32_t row_pitch, std::uint32_t num_rows) -> core::Status {
            const std::uint64_t up_bytes = static_cast<std::uint64_t>(row_pitch) * num_rows;
            auto up_r = track_buf(GpuBufferDesc{.size = ByteSize{up_bytes}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
            if (!up_r.has_value()) return std::unexpected(up_r.error());
            auto up_info = rt.gpu_memory().query_resource(*up_r);
            if (!up_info.has_value()) return std::unexpected(up_info.error());
            std::memcpy(up_info->mapped_cpu_ptr, data.data(), (std::min<std::size_t>)(data.size(), static_cast<std::size_t>(up_bytes)));

            GuestCommandStreamBuilder cb;
            cb.append_resource_transition(dst_tex, GpuResourceState::Common, GpuResourceState::CopyDest);
            GuestCmdCopyTextureRegion cpy{};
            cpy.dst_resource_id = dst_tex.value();
            cpy.src_resource_id = up_r->value();
            cpy.src_is_placed_footprint = 1u;
            cpy.src_footprint_format = dxgi_fmt;
            cpy.src_footprint_width = w;
            cpy.src_footprint_height = h;
            cpy.src_footprint_depth = 1u;
            cpy.src_footprint_row_pitch = row_pitch;
            cb.append_copy_texture_region(cpy);
            cb.append_resource_transition(dst_tex, GpuResourceState::CopyDest, GpuResourceState::AllShaderResource);
            GuestCommandValidator v;
            auto vs = v.validate_stream(cb.data(), GpuQueueType::Direct, pso_cache, rt.gpu_memory(), nullptr, &rt.descriptors());
            if (!vs.has_value()) return std::unexpected(vs.error());
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct);
            if (!lease.has_value()) return std::unexpected(lease.error());
            if (auto st = v.execute_validated_stream(*vs, lease->recorder()); !st.has_value()) return st;
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk.has_value()) return std::unexpected(tk.error());
            return rt.direct_queue().wait_for_epoch_cpu(tk->epoch);
        };

        auto pack_rows_256 = [](std::span<const std::byte> tight, std::uint32_t w, std::uint32_t h,
                                std::uint32_t bpp, std::uint32_t& out_pitch) {
            const std::uint32_t row_b = w * bpp;
            out_pitch = (row_b + 255u) & ~255u;
            std::vector<std::byte> buf(static_cast<std::size_t>(out_pitch) * h, std::byte{0});
            for (std::uint32_t y = 0; y < h; ++y) {
                std::memcpy(buf.data() + static_cast<std::size_t>(y) * out_pitch,
                            tight.data() + static_cast<std::size_t>(y) * row_b, row_b);
            }
            return buf;
        };

        std::uint32_t p1 = 0, p2 = 0;
        const auto aligned_rgba1 = pack_rows_256(conv_rgba1, kTexDim, kTexDim, 4u, p1);
        const auto aligned_rgba2 = pack_rows_256(conv_rgba2, kTexDim, kTexDim, 4u, p2);
        if (auto st = upload_tex_2d(tex0_id, kTexDim, kTexDim, 28u, detiled_rgba0, detiled_pitch0, kTexDim); !st.has_value()) return std::unexpected(st.error());
        if (auto st = upload_tex_2d(tex1_id, kTexDim, kTexDim, 28u, aligned_rgba1, p1, kTexDim); !st.has_value()) return std::unexpected(st.error());
        if (auto st = upload_tex_2d(tex2_id, kTexDim, kTexDim, 28u, aligned_rgba2, p2, kTexDim); !st.has_value()) return std::unexpected(st.error());
        if (auto st = upload_tex_2d(tex3_id, kTexDim, kTexDim, 98u, detiled_bc7, detiled_bc7_pitch, bc7_by); !st.has_value()) return std::unexpected(st.error());

        // Native D3D12 Reserved (Virtual Tiled) 256x256 RGBA8 Texture mapped via UpdateTileMappings!
        PZ_M9_TRY(res_tex_id, tiled_mgr.create_reserved_tiled_texture_2d(ReservedTiledTextureDesc{
            .width = kReservedDim,
            .height = kReservedDim,
            .dxgi_format = 28u,
            .mip_levels = 1u,
            .allow_uav = false,
            .debug_name = "M9_ReservedTiled256",
        }));
        reserved_textures.push_back(res_tex_id);
        PZ_M9_TRY(res_tex_info, tiled_mgr.query_texture(res_tex_id));
        const std::uint64_t tile_pool_bytes =
            static_cast<std::uint64_t>((std::max<std::uint32_t>)(res_tex_info.num_tiles_total, 4u)) *
            static_cast<std::uint64_t>(kStandardTileBytes);
        PZ_M9_TRY(tile_pool_heap, rt.gpu_memory().create_tile_pool_heap(tile_pool_bytes, true));
        tile_pool_heaps.push_back(tile_pool_heap);
        const TileMappingOp map_op{
            .subresource = 0u,
            .tile_x = 0u,
            .tile_y = 0u,
            .tile_count_x = res_tex_info.tiles_x,
            .tile_count_y = res_tex_info.tiles_y,
            .heap_id = tile_pool_heap,
            .heap_tile_offset = 0u,
        };
        if (auto st = tiled_mgr.map_tiles_to_heap(res_tex_id, rt.direct_queue(), std::span(&map_op, 1)); !st.has_value()) {
            return std::unexpected(st.error());
        }
        // Populate Reserved Tiled Texture via CopyTextureRegion after tile mapping
        {
            std::vector<std::byte> res_pixels(kReservedDim * kReservedDim * 4u);
            for (std::uint32_t y = 0; y < kReservedDim; ++y) {
                for (std::uint32_t x = 0; x < kReservedDim; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * kReservedDim + x) * 4u;
                    const bool tile_border = ((x % 128u) < 4u) || ((y % 128u) < 4u);
                    const bool tile_id_odd = (((x / 128u) + (y / 128u)) & 1u) != 0u;
                    res_pixels[off + 0] = static_cast<std::byte>(tile_border ? 250u : (tile_id_odd ? 40u : 200u));
                    res_pixels[off + 1] = static_cast<std::byte>(tile_border ? 230u : (tile_id_odd ? 210u : 90u));
                    res_pixels[off + 2] = static_cast<std::byte>(tile_border ? 80u : (tile_id_odd ? 240u : 180u));
                    res_pixels[off + 3] = static_cast<std::byte>(255u);
                }
            }
            std::uint32_t res_pitch = 0;
            const auto aligned_res = pack_rows_256(res_pixels, kReservedDim, kReservedDim, 4u, res_pitch);
            PZ_M9_TRY(up_id, track_buf(GpuBufferDesc{
                .size = ByteSize{aligned_res.size()},
                .domain = GpuHeapDomain::Upload,
                .use_placed_suballocation = false,
            }));
            PZ_M9_TRY(up_info, rt.gpu_memory().query_resource(up_id));
            std::memcpy(up_info.mapped_cpu_ptr, aligned_res.data(), aligned_res.size());

            PZ_M9_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct));
            lease.recorder().transition_resource(res_tex_info.resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = res_tex_info.resource;
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = rt.gpu_memory().native_resource(up_id);
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint.Offset = 0;
            src_loc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            src_loc.PlacedFootprint.Footprint.Width = kReservedDim;
            src_loc.PlacedFootprint.Footprint.Height = kReservedDim;
            src_loc.PlacedFootprint.Footprint.Depth = 1;
            src_loc.PlacedFootprint.Footprint.RowPitch = res_pitch;
            lease.recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc, nullptr);
            lease.recorder().transition_resource(res_tex_info.resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            PZ_M9_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
        }

        // 3. Create Render Target, Compute Output UAV Texture & Placed Aliased Buffers
        PZ_M9_TRY(rt0_id, track_tex(GpuTexture2DDesc{
            .width = width, .height = height, .dxgi_format = 28u,
            .allow_render_target = true, .debug_name = "M9_Diff_RT0",
        }));
        PZ_M9_TRY(cs_out_id, track_tex(GpuTexture2DDesc{
            .width = width, .height = height, .dxgi_format = 28u,
            .allow_uav = true, .debug_name = "M9_Diff_CSOut",
        }));

        // Placed Buffer + Aliased Placed Buffer sharing the exact physical heap offset!
        constexpr std::uint64_t kAliasBytes = 65536ULL;
        PZ_M9_TRY(alias_src_up, track_buf(GpuBufferDesc{
            .size = ByteSize{kAliasBytes}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false,
        }));
        PZ_M9_TRY(alias_src_info, rt.gpu_memory().query_resource(alias_src_up));
        auto* alias_words = reinterpret_cast<std::uint32_t*>(alias_src_info.mapped_cpu_ptr);
        for (std::uint32_t i = 0; i < 256u; ++i) {
            const std::uint32_t r = (i * 5u + 30u) & 0xFFu;
            const std::uint32_t g = (255u - i * 3u) & 0xFFu;
            const std::uint32_t b = ((i * 11u) ^ 0x5Au) & 0xFFu;
            alias_words[i] = r | (g << 8u) | (b << 16u) | (0xFFu << 24u);
        }
        PZ_M9_TRY(alias_a, track_buf(GpuBufferDesc{
            .size = ByteSize{kAliasBytes}, .domain = GpuHeapDomain::DefaultDeviceLocal,
            .allow_uav = true, .use_placed_suballocation = true, .debug_name = "M9_PlacedAliasA",
        }));
        PZ_M9_TRY(alias_b, rt.gpu_memory().create_aliased_buffer_in_heap(
            alias_a, ByteSize{kAliasBytes}, false, "M9_PlacedAliasB"));
        gpu_resources.push_back(alias_b);

        // 4. Populate CPU & Shader-Visible Persistent Descriptors (CBV/SRV/UAV + Sampler)
        PZ_M9_TRY(rt0_cpu, track_cpu(DescriptorHeapKind::Rtv));
        if (auto st = rt.descriptors().create_rtv(rt0_cpu, rt.gpu_memory().native_resource(rt0_id), nullptr); !st.has_value()) {
            return std::unexpected(st.error());
        }
        PZ_M9_TRY(rt0_d3d, rt.descriptors().resolve_cpu_handle(rt0_cpu));

        // Contiguous 8-slot shader-visible CBV/SRV/UAV bindless block:
        // [0]=tex0 (Morton RGBA8), [1]=tex1 (565), [2]=tex2 (4444), [3]=tex3 (Morton BC7),
        // [4]=alias_b (ByteAddressBuffer), [5]=res_tex (Reserved Tiled), [6]=rt0 SRV, [7]=cs_out UAV
        PZ_M9_TRY(srv_uav_gpu, track_gpu(DescriptorHeapKind::CbvSrvUav, 8u));
        auto bind_slot = [&](std::uint32_t slot, CpuDescriptorHandle h) -> core::Status {
            return rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, srv_uav_gpu, slot, h);
        };

        PZ_M9_TRY(c_t0, track_cpu(DescriptorHeapKind::CbvSrvUav));
        PZ_M9_TRY(c_t1, track_cpu(DescriptorHeapKind::CbvSrvUav));
        PZ_M9_TRY(c_t2, track_cpu(DescriptorHeapKind::CbvSrvUav));
        PZ_M9_TRY(c_t3, track_cpu(DescriptorHeapKind::CbvSrvUav));
        PZ_M9_TRY(c_ab, track_cpu(DescriptorHeapKind::CbvSrvUav));
        PZ_M9_TRY(c_rt, track_cpu(DescriptorHeapKind::CbvSrvUav));
        PZ_M9_TRY(c_r0, track_cpu(DescriptorHeapKind::CbvSrvUav));
        PZ_M9_TRY(c_u0, track_cpu(DescriptorHeapKind::CbvSrvUav));

        if (auto st = rt.descriptors().create_texture2d_srv_ex(c_t0, rt.gpu_memory().native_resource(tex0_id), GuestTextureFormat::RGBA8_UNORM); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_texture2d_srv_ex(c_t1, rt.gpu_memory().native_resource(tex1_id), GuestTextureFormat::RGBA8_UNORM); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_texture2d_srv_ex(c_t2, rt.gpu_memory().native_resource(tex2_id), GuestTextureFormat::RGBA8_UNORM); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_texture2d_srv_ex(c_t3, rt.gpu_memory().native_resource(tex3_id), GuestTextureFormat::BC7_UNORM); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_byte_address_buffer_srv(c_ab, rt.gpu_memory().native_resource(alias_b), 0u, static_cast<std::uint32_t>(kAliasBytes / 4u)); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_texture2d_srv_ex(c_rt, res_tex_info.resource, GuestTextureFormat::RGBA8_UNORM); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().create_texture2d_srv_ex(c_r0, rt.gpu_memory().native_resource(rt0_id), GuestTextureFormat::RGBA8_UNORM); !st.has_value()) return std::unexpected(st.error());
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            uav.Texture2D.MipSlice = 0;
            if (auto st = rt.descriptors().create_buffer_uav(c_u0, rt.gpu_memory().native_resource(cs_out_id), uav); !st.has_value()) {
                return std::unexpected(st.error());
            }
        }

        if (auto st = bind_slot(0u, c_t0); !st.has_value()) return std::unexpected(st.error());
        if (auto st = bind_slot(1u, c_t1); !st.has_value()) return std::unexpected(st.error());
        if (auto st = bind_slot(2u, c_t2); !st.has_value()) return std::unexpected(st.error());
        if (auto st = bind_slot(3u, c_t3); !st.has_value()) return std::unexpected(st.error());
        if (auto st = bind_slot(4u, c_ab); !st.has_value()) return std::unexpected(st.error());
        if (auto st = bind_slot(5u, c_rt); !st.has_value()) return std::unexpected(st.error());
        if (auto st = bind_slot(6u, c_r0); !st.has_value()) return std::unexpected(st.error());
        if (auto st = bind_slot(7u, c_u0); !st.has_value()) return std::unexpected(st.error());

        // Also create two contiguous helper tables for Pass 3 ([BC7, Reserved]) & Pass 4 ([rt0, ..., alias_b])
        // so Native SM 6.0 reference can bind t0..t4 cleanly while SM 6.6 uses exact ResourceDescriptorHeap[idx]!
        PZ_M9_TRY(ref_p3_gpu, track_gpu(DescriptorHeapKind::CbvSrvUav, 5u));
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p3_gpu, 0u, c_t3); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p3_gpu, 1u, c_rt); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p3_gpu, 2u, c_t0); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p3_gpu, 3u, c_t1); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p3_gpu, 4u, c_ab); !st.has_value()) return std::unexpected(st.error());

        PZ_M9_TRY(ref_p4_gpu, track_gpu(DescriptorHeapKind::CbvSrvUav, 5u));
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p4_gpu, 0u, c_r0); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p4_gpu, 1u, c_t1); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p4_gpu, 2u, c_t2); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p4_gpu, 3u, c_t3); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_p4_gpu, 4u, c_ab); !st.has_value()) return std::unexpected(st.error());

        PZ_M9_TRY(ref_uav_gpu, track_gpu(DescriptorHeapKind::CbvSrvUav, 1u));
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, ref_uav_gpu, 0u, c_u0); !st.has_value()) return std::unexpected(st.error());

        // Sampler shader-visible heap: [0] = Linear Wrap, [1] = Point Clamp
        PZ_M9_TRY(smp_gpu, track_gpu(DescriptorHeapKind::Sampler, 2u));
        PZ_M9_TRY(c_s0, track_cpu(DescriptorHeapKind::Sampler));
        PZ_M9_TRY(c_s1, track_cpu(DescriptorHeapKind::Sampler));
        {
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            if (auto st = rt.descriptors().create_sampler(c_s0, sd); !st.has_value()) return std::unexpected(st.error());
            sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            if (auto st = rt.descriptors().create_sampler(c_s1, sd); !st.has_value()) return std::unexpected(st.error());
        }
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::Sampler, smp_gpu, 0u, c_s0); !st.has_value()) return std::unexpected(st.error());
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::Sampler, smp_gpu, 1u, c_s1); !st.has_value()) return std::unexpected(st.error());

        // Resolve validated SM 6.6 shader-visible heap indices via DescriptorSystem::resolve_gpu_heap_index!
        PZ_M9_TRY(idx_tex0, rt.descriptors().resolve_gpu_heap_index(DescriptorHeapKind::CbvSrvUav, srv_uav_gpu, 0u));
        PZ_M9_TRY(idx_alias_b, rt.descriptors().resolve_gpu_heap_index(DescriptorHeapKind::CbvSrvUav, srv_uav_gpu, 4u));
        PZ_M9_TRY(idx_rt0_srv, rt.descriptors().resolve_gpu_heap_index(DescriptorHeapKind::CbvSrvUav, srv_uav_gpu, 6u));
        PZ_M9_TRY(idx_cs_uav, rt.descriptors().resolve_gpu_heap_index(DescriptorHeapKind::CbvSrvUav, srv_uav_gpu, 7u));
        PZ_M9_TRY(idx_p3_base, rt.descriptors().resolve_gpu_heap_index(DescriptorHeapKind::CbvSrvUav, ref_p3_gpu, 0u));
        PZ_M9_TRY(idx_smp0, rt.descriptors().resolve_gpu_heap_index(DescriptorHeapKind::Sampler, smp_gpu, 0u));

        // Execution Helpers (binding BOTH CbvSrvUav AND Sampler shader-visible heaps!)
        GuestCommandValidator validator;
        auto exec_guest_stream = [&](const GuestCommandStreamBuilder& b, bool use_ir) -> core::Status {
            auto vs = validator.validate_stream(
                b.data(), GpuQueueType::Direct, pso_cache, rt.gpu_memory(), nullptr, &rt.descriptors());
            if (!vs.has_value()) return std::unexpected(vs.error());
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct, use_ir, false);
            if (!lease.has_value()) return std::unexpected(lease.error());
            ID3D12DescriptorHeap* heaps[2] = {
                rt.descriptors().native_shader_visible_cbv_srv_uav_heap(),
                rt.descriptors().native_shader_visible_sampler_heap(),
            };
            lease->recorder().set_descriptor_heaps(heaps);
            if (auto st = validator.execute_validated_stream(*vs, lease->recorder()); !st.has_value()) {
                return st;
            }
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk.has_value()) return std::unexpected(tk.error());
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk->epoch); !w.has_value()) return w;
            (void)rt.poll_and_reclaim();
            return {};
        };

        auto exec_native_raw = [&](auto&& record_fn) -> core::Status {
            ComPtr<ID3D12CommandAllocator> alloc;
            ComPtr<ID3D12GraphicsCommandList> cmd;
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
                FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd)))) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native cmd list create failed"));
            }
            ID3D12DescriptorHeap* heaps[2] = {
                rt.descriptors().native_shader_visible_cbv_srv_uav_heap(),
                rt.descriptors().native_shader_visible_sampler_heap(),
            };
            cmd->SetDescriptorHeaps(2, heaps);
            record_fn(cmd.Get());
            if (FAILED(cmd->Close())) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native cmd list Close failed"));
            }
            ID3D12CommandList* raw[1] = {cmd.Get()};
            auto tk = rt.direct_queue().submit_ticket(raw);
            if (!tk.has_value()) return std::unexpected(tk.error());
            return rt.direct_queue().wait_for_epoch_cpu(tk->epoch);
        };

        // Transition RT0 & CSOut to initial working states
        {
            PZ_M9_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct));
            lease.recorder().transition_resource(rt.gpu_memory().native_resource(rt0_id), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
            lease.recorder().transition_resource(rt.gpu_memory().native_resource(cs_out_id), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            PZ_M9_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
        }

        DifferentialSuiteReport report{};
        report.image_width = width * 2u;
        report.image_height = height * 2u;
        report.guest_rgba_image.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);
        report.native_rgba_image.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);
        report.diff_heatmap_rgba.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);

        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        const GuestCmdSetViewportScissor gvp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f, 0, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
        const float bg[4] = {0.04f, 0.05f, 0.08f, 1.0f};
        const std::vector<bool> ir_modes = test_command_ir ? std::vector<bool>{false, true} : std::vector<bool>{false};

        auto record_pass = [&](const std::string& name, std::uint32_t tx, std::uint32_t ty,
                               const std::vector<std::uint8_t>& g_img, const std::vector<std::uint8_t>& n_img,
                               bool use_ir) {
            const auto pm = pso_cache.metrics();
            auto res = compare_rgba8_images(
                use_ir ? (name + " [CmdIR]") : (name + " [Direct]"),
                width, height, g_img, n_img, pm.fallback_substitutions, use_ir);
            report.passes.push_back(res);
            if (!use_ir) {
                blit_tile(report.guest_rgba_image, report.image_width, tx, ty, width, height, g_img);
                blit_tile(report.native_rgba_image, report.image_width, tx, ty, width, height, n_img);
                std::vector<std::uint8_t> heat(g_img.size(), 0u);
                for (std::size_t p = 0; p < static_cast<std::size_t>(width) * height; ++p) {
                    std::uint32_t mx = 0;
                    for (std::size_t c = 0; c < 4u; ++c) {
                        const std::uint32_t d = g_img[p * 4 + c] >= n_img[p * 4 + c]
                                                    ? (g_img[p * 4 + c] - n_img[p * 4 + c])
                                                    : (n_img[p * 4 + c] - g_img[p * 4 + c]);
                        mx = (std::max)(mx, d);
                    }
                    heat[p * 4 + 0] = static_cast<std::uint8_t>((std::min)(255u, mx * 32u));
                    heat[p * 4 + 1] = static_cast<std::uint8_t>(mx <= 1u ? 32u : 0u);
                    heat[p * 4 + 2] = 16u;
                    heat[p * 4 + 3] = 255u;
                }
                blit_tile(report.diff_heatmap_rgba, report.image_width, tx, ty, width, height, heat);
            }
        };

        // Helper for graphics passes (Modes 0, 1, 2)
        auto run_gfx_mode = [&](const std::string& pass_name, std::uint32_t mode,
                                std::uint32_t bindless_base_idx, const GpuDescriptorTableHandle& ref_srv_tbl,
                                std::uint32_t tile_x, std::uint32_t tile_y) -> core::Status {
            const std::array<std::uint32_t, 8> consts = {
                bindless_base_idx, idx_smp0, idx_cs_uav, mode, width, height, idx_rt0_srv, 0u};

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                cmd->ClearRenderTargetView(rt0_d3d, bg, 0, nullptr);
                cmd->OMSetRenderTargets(1, &rt0_d3d, FALSE, nullptr);
                cmd->RSSetViewports(1, &vp);
                cmd->RSSetScissorRects(1, &sc);
                cmd->SetGraphicsRootSignature(nat_rs.Get());
                cmd->SetPipelineState(n_gfx_pso.Get());
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->SetGraphicsRoot32BitConstants(0, 8, consts.data(), 0);
                cmd->SetGraphicsRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{ref_srv_tbl.gpu_handle_ptr});
                cmd->SetGraphicsRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{smp_gpu.gpu_handle_ptr});
                cmd->DrawInstanced(3, 1, 0, 0);
            }); !ns.has_value()) return ns;
            PZ_M9_TRY(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));

            for (bool ir : ir_modes) {
                GuestCommandStreamBuilder b;
                b.append_clear_render_target(rt0_cpu, bg);
                const CpuDescriptorHandle rts[1] = {rt0_cpu};
                b.append_set_render_targets(rts, std::nullopt);
                b.append_set_viewport_scissor(gvp);
                b.append_set_graphics_pipeline(g_gfx_pso);
                b.append_set_root_constants(false, 0, consts);
                b.append_draw_instanced(3, 1, 0, 0);
                if (auto st_e = exec_guest_stream(b, ir); !st_e.has_value()) return st_e;
                PZ_M9_TRY(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt0_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
                record_pass(pass_name, tile_x, tile_y, g_img, n_img, ir);
            }
            return {};
        };

        // Pass 1: External SM 6.6 ResourceDescriptorHeap + SamplerDescriptorHeap (Morton RGBA8)
        if (auto st = run_gfx_mode("1_SM66_Bindless_HeapIndex", 0u, idx_tex0, srv_uav_gpu, 0u, 0u); !st.has_value()) {
            return std::unexpected(st.error());
        }
        // Pass 2: SM 6.6 NonUniformResourceIndex Dynamic 4-Material + 2-Sampler Indexing
        if (auto st = run_gfx_mode("2_SM66_NonUniformResourceIndex", 1u, idx_tex0, srv_uav_gpu, 1u, 0u); !st.has_value()) {
            return std::unexpected(st.error());
        }
        // Pass 3: Morton-Detiled BC7 + Native D3D12 Reserved Tiled Resource (UpdateTileMappings)
        if (auto st = run_gfx_mode("3_MortonBC7_And_ReservedTiled", 2u, idx_p3_base, ref_p3_gpu, 0u, 1u); !st.has_value()) {
            return std::unexpected(st.error());
        }

        // Pass 4: Placed Resource Aliasing (AliasingBarrier) + Graphics -> SM 6.6 Compute Transition
        {
            const std::array<std::uint32_t, 8> cs_consts = {
                idx_alias_b, idx_smp0, idx_cs_uav, 3u, width, height, idx_rt0_srv, 0u};

            // Native reference: copy into alias_a -> AliasingBarrier(alias_a, alias_b) -> transition rt0 -> CS
            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                ID3D12Resource* res_a = rt.gpu_memory().native_resource(alias_a);
                ID3D12Resource* res_b = rt.gpu_memory().native_resource(alias_b);
                ID3D12Resource* res_up = rt.gpu_memory().native_resource(alias_src_up);
                ID3D12Resource* res_rt0 = rt.gpu_memory().native_resource(rt0_id);

                D3D12_RESOURCE_BARRIER b0{};
                b0.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b0.Transition = {res_a, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
                cmd->ResourceBarrier(1, &b0);
                cmd->CopyBufferRegion(res_a, 0, res_up, 0, kAliasBytes);
                D3D12_RESOURCE_BARRIER b_a_done{};
                b_a_done.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b_a_done.Transition = {res_a, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
                cmd->ResourceBarrier(1, &b_a_done);

                D3D12_RESOURCE_BARRIER b_alias{};
                b_alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                b_alias.Aliasing = {res_a, res_b};
                D3D12_RESOURCE_BARRIER b_b_srv{};
                b_b_srv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b_b_srv.Transition = {res_b, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                D3D12_RESOURCE_BARRIER b_rt_srv{};
                b_rt_srv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b_rt_srv.Transition = {res_rt0, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                D3D12_RESOURCE_BARRIER pre[3] = {b_alias, b_b_srv, b_rt_srv};
                cmd->ResourceBarrier(3, pre);

                cmd->SetComputeRootSignature(nat_rs.Get());
                cmd->SetPipelineState(n_cs_pso.Get());
                cmd->SetComputeRoot32BitConstants(0, 8, cs_consts.data(), 0);
                cmd->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{ref_p4_gpu.gpu_handle_ptr});
                cmd->SetComputeRootDescriptorTable(3, D3D12_GPU_DESCRIPTOR_HANDLE{ref_uav_gpu.gpu_handle_ptr});
                cmd->Dispatch(width / 8u, height / 8u, 1u);

                // Restore states back to RT / Common for subsequent guest runs
                D3D12_RESOURCE_BARRIER post[3]{};
                post[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                post[0].Transition = {res_rt0, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
                post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                post[1].Transition = {res_b, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON};
                post[2].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                post[2].Aliasing = {res_b, res_a};
                cmd->ResourceBarrier(3, post);
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_M9_TRY(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(cs_out_id), width, height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));

            for (bool ir : ir_modes) {
                GuestCommandStreamBuilder b;
                b.append_resource_transition(alias_a, GpuResourceState::Common, GpuResourceState::CopyDest);
                b.append_copy_buffer_region(alias_a, 0, alias_src_up, 0, kAliasBytes);
                b.append_resource_transition(alias_a, GpuResourceState::CopyDest, GpuResourceState::Common);
                b.append_aliasing_barrier(alias_a, alias_b);
                b.append_resource_transition(alias_b, GpuResourceState::Common, GpuResourceState::NonPixelShaderResource);
                b.append_resource_transition(rt0_id, GpuResourceState::RenderTarget, GpuResourceState::NonPixelShaderResource);
                b.append_set_compute_pipeline(g_cs_pso);
                b.append_set_root_constants(true, 0, cs_consts);
                b.append_dispatch(width / 8u, height / 8u, 1u);
                b.append_uav_barrier(cs_out_id);
                b.append_resource_transition(rt0_id, GpuResourceState::NonPixelShaderResource, GpuResourceState::RenderTarget);
                b.append_resource_transition(alias_b, GpuResourceState::NonPixelShaderResource, GpuResourceState::Common);
                b.append_aliasing_barrier(alias_b, alias_a);
                if (auto st_e = exec_guest_stream(b, ir); !st_e.has_value()) return std::unexpected(st_e.error());
                PZ_M9_TRY(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(cs_out_id), width, height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                record_pass("4_PlacedAlias_GfxToCompute_SM66", 1u, 1u, g_img, n_img, ir);
            }
        }

#undef PZ_M9_TRY

        report.total_fallback_substitutions = pso_cache.metrics().fallback_substitutions;
        report.all_passed = !report.passes.empty() && (report.total_fallback_substitutions == 0u);
        for (const auto& p : report.passes) {
            if (!p.passed) {
                report.all_passed = false;
            }
        }
        return report;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "exception in DifferentialRenderValidator::run_m9_bindless_and_tiled_suite"));
    }
}

namespace {

// Helper to compile SM 6.x HLSL (including lib_6_5, cs_6_5, as_6_5, ms_6_5, ps_6_5) via Windows SDK dxcompiler.dll
// when offline .dxil files are not present in external_shader_dir.
[[nodiscard]] core::Result<std::vector<std::byte>> compile_m10_hlsl_profile(
    std::string_view hlsl_source,
    std::wstring_view profile,
    std::wstring_view entry_point) noexcept {
    static constexpr const wchar_t* kDirs[] = {
        nullptr,
        L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.22621.0\\x64\\",
        L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64\\",
    };
    HMODULE hm_dxil = nullptr;
    HMODULE hm_comp = nullptr;
    DxcCreateInstanceProc fn_comp = nullptr;
    for (const wchar_t* dir : kDirs) {
        const DWORD flags = dir ? (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) : 0u;
        std::wstring p_dxil = dir ? (std::wstring(dir) + L"dxil.dll") : L"dxil.dll";
        std::wstring p_comp = dir ? (std::wstring(dir) + L"dxcompiler.dll") : L"dxcompiler.dll";
        hm_dxil = LoadLibraryExW(p_dxil.c_str(), nullptr, flags);
        if (!hm_dxil) continue;
        hm_comp = LoadLibraryExW(p_comp.c_str(), nullptr, flags);
        if (!hm_comp) continue;
        fn_comp = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(hm_comp, "DxcCreateInstance"));
        if (fn_comp != nullptr) break;
    }
    if (fn_comp == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "dxcompiler.dll unavailable for M10 shader fallback compile"));
    }

    try {
        ComPtr<IDxcCompiler3> compiler;
        if (FAILED(fn_comp(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))) || !compiler) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "DxcCreateInstance(CLSID_DxcCompiler) failed"));
        }
        std::wstring prof_s(profile);
        std::wstring entry_s(entry_point);
        std::vector<LPCWSTR> args = {L"-T", prof_s.c_str(), L"-WX", L"-Ges", L"-O3"};
        if (!entry_s.empty()) {
            args.push_back(L"-E");
            args.push_back(entry_s.c_str());
        }
        DxcBuffer src{hlsl_source.data(), hlsl_source.size(), DXC_CP_UTF8};
        ComPtr<IDxcResult> res;
        if (FAILED(compiler->Compile(&src, args.data(), static_cast<UINT32>(args.size()), nullptr, IID_PPV_ARGS(&res))) || !res) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "IDxcCompiler3::Compile failed for M10 shader"));
        }
        HRESULT st = E_FAIL;
        (void)res->GetStatus(&st);
        if (FAILED(st)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "M10 HLSL compilation returned error status",
                static_cast<std::uint32_t>(st)));
        }
        ComPtr<IDxcBlob> obj;
        if (FAILED(res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr)) || !obj || obj->GetBufferSize() == 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "M10 DXC compile produced empty object"));
        }
        std::vector<std::byte> bytes(obj->GetBufferSize());
        std::memcpy(bytes.data(), obj->GetBufferPointer(), bytes.size());
        return bytes;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "exception compiling M10 HLSL"));
    }
}

[[nodiscard]] core::Result<std::string> read_text_file_if_exists(const std::filesystem::path& p) noexcept {
    try {
        std::ifstream ifs(p, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "shader file not found"));
        }
        const auto sz = ifs.tellg();
        if (sz <= 0) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "shader file empty"));
        }
        std::string s(static_cast<std::size_t>(sz), '\0');
        ifs.seekg(0);
        ifs.read(s.data(), sz);
        return s;
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "failed to read shader file"));
    }
}

constexpr std::string_view kM10VrsEnhancedHlsl = R"(
cbuffer VrsParams : register(b0) {
    uint g_width;
    uint g_height;
    float g_phase;
    uint g_mode;
};
Texture2D<float4> g_src_tex : register(t0);
RWTexture2D<float4> g_dst_tex : register(u0);
struct VsOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VsOut vs_vrs(uint vid : SV_VertexID) {
    VsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.5f, 1.0f);
    o.uv = uv;
    return o;
}
float4 ps_vrs(VsOut i) : SV_Target0 {
    float2 p = i.uv * 2.0f - 1.0f;
    float r = length(p);
    float ring = sin(r * 38.0f + g_phase) * 0.5f + 0.5f;
    float grid = sin(i.uv.x * 64.0f) * sin(i.uv.y * 64.0f) * 0.5f + 0.5f;
    float3 col = float3(
        saturate(0.18f + 0.72f * ring),
        saturate(0.22f + 0.65f * grid),
        saturate(0.88f - 0.55f * r));
    return float4(col, 1.0f);
}
[numthreads(8, 8, 1)]
void cs_enhanced_post(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_width || tid.y >= g_height) return;
    float4 s = g_src_tex.Load(int3(tid.xy, 0));
    float3 out_rgb = saturate(s.rgb * float3(0.96f, 1.02f, 0.98f) + float3(0.02f, 0.01f, 0.02f));
    g_dst_tex[tid.xy] = float4(out_rgb, 1.0f);
}
)";

// Enhanced-barrier-only readback helper (NEVER mixes legacy ResourceBarrier transitions on EB textures!)
[[nodiscard]] core::Result<std::vector<std::uint8_t>> readback_rgba8_enhanced_barrier(
    GraphicsRuntime& rt,
    ID3D12Resource* tex,
    std::uint32_t width,
    std::uint32_t height,
    D3D12_BARRIER_LAYOUT current_layout,
    D3D12_BARRIER_SYNC current_sync,
    D3D12_BARRIER_ACCESS current_access) noexcept {
    const std::uint32_t row_pitch = (width * 4u + 255u) & ~255u;
    const std::uint64_t rb_bytes = static_cast<std::uint64_t>(row_pitch) * height;
    auto rb_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{rb_bytes},
        .domain = GpuHeapDomain::Readback,
        .use_placed_suballocation = false,
    });
    if (!rb_r.has_value()) return std::unexpected(rb_r.error());
    auto rb_guard = core::make_scope_exit([&]() noexcept {
        (void)rt.gpu_memory().retire_resource(*rb_r, {});
        (void)rt.poll_and_reclaim();
    });
    auto rb_info = rt.gpu_memory().query_resource(*rb_r);
    if (!rb_info.has_value()) return std::unexpected(rb_info.error());

    auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct, false, false);
    if (!lease.has_value()) return std::unexpected(lease.error());

    D3D12_TEXTURE_BARRIER to_copy{};
    to_copy.SyncBefore = current_sync;
    to_copy.SyncAfter = D3D12_BARRIER_SYNC_COPY;
    to_copy.AccessBefore = current_access;
    to_copy.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
    to_copy.LayoutBefore = current_layout;
    to_copy.LayoutAfter = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
    to_copy.pResource = tex;
    to_copy.Subresources = {0xFFFFFFFFu, 0, 0, 0, 0, 0};
    to_copy.Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE;
    lease->recorder().enhanced_texture_barrier(to_copy);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb_info->resource;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = width;
    dst.PlacedFootprint.Footprint.Height = height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = row_pitch;

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    lease->recorder().copy_texture_region(dst, 0, 0, 0, src, nullptr);

    D3D12_TEXTURE_BARRIER back{};
    back.SyncBefore = D3D12_BARRIER_SYNC_COPY;
    back.SyncAfter = current_sync;
    back.AccessBefore = D3D12_BARRIER_ACCESS_COPY_SOURCE;
    back.AccessAfter = current_access;
    back.LayoutBefore = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
    back.LayoutAfter = current_layout;
    back.pResource = tex;
    back.Subresources = {0xFFFFFFFFu, 0, 0, 0, 0, 0};
    back.Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE;
    lease->recorder().enhanced_texture_barrier(back);

    auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
    if (!tk.has_value()) return std::unexpected(tk.error());
    if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk->epoch); !w.has_value()) {
        return std::unexpected(w.error());
    }

    std::vector<std::uint8_t> out(static_cast<std::size_t>(width) * height * 4u);
    const auto* mapped = reinterpret_cast<const std::uint8_t*>(rb_info->mapped_cpu_ptr);
    for (std::uint32_t y = 0; y < height; ++y) {
        std::memcpy(
            out.data() + static_cast<std::size_t>(y) * width * 4u,
            mapped + static_cast<std::size_t>(y) * row_pitch,
            static_cast<std::size_t>(width) * 4u);
    }
    return out;
}

}  // namespace

core::Result<DifferentialSuiteReport> DifferentialRenderValidator::run_m10_dxr_and_advanced_suite(
    GraphicsRuntime& rt,
    RaytracingManager& rt_mgr,
    AdvancedGraphicsManager& adv_mgr,
    ExternalDxilIngestor& ingestor,
    std::string_view external_shader_dir,
    std::uint32_t width,
    std::uint32_t height,
    bool test_command_ir) noexcept {
    if (width < 64u || height < 64u || (width % 16u) != 0u || (height % 16u) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "run_m10_dxr_and_advanced_suite requires width/height >= 64 and multiples of 16"));
    }
    ID3D12Device* dev = rt.device().native_device();
    ID3D12Device5* dev5 = rt.device().native_device5();
    if (dev == nullptr || dev5 == nullptr || !rt_mgr.is_raytracing_supported() ||
        !rt_mgr.is_inline_rayquery_supported()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "DXR 1.1 hardware support required for run_m10_dxr_and_advanced_suite"));
    }

    try {
        auto pso_cache_r = PipelineCache::create(rt.device(), rt.retirement(), 1);
        if (!pso_cache_r.has_value()) return std::unexpected(pso_cache_r.error());
        PipelineCache& pso_cache = **pso_cache_r;
        pso_cache.set_fallback_policy(PipelineFallbackPolicy::StrictExactOnly);

        std::vector<GpuResourceId> gpu_resources;
        std::vector<BlasHandle> blas_handles;
        std::vector<TlasHandle> tlas_handles;
        std::vector<RtPipelineHandle> rtpso_handles;
        std::vector<SbtHandle> sbt_handles;
        std::vector<MeshPipelineHandle> mesh_handles;
        std::vector<RootSignatureHandle> adv_rs_handles;
        std::vector<CpuDescriptorHandle> cpu_descs;
        std::vector<std::pair<DescriptorHeapKind, GpuDescriptorTableHandle>> gpu_descs;

        auto cleanup = core::make_scope_exit([&]() noexcept {
            (void)rt.wait_for_gpu_idle();
            for (const auto h : sbt_handles) (void)rt_mgr.retire_sbt(h, {});
            for (const auto h : rtpso_handles) (void)rt_mgr.retire_state_object(h, {});
            for (const auto h : tlas_handles) (void)rt_mgr.retire_tlas(h, {});
            for (const auto h : blas_handles) (void)rt_mgr.retire_blas(h, {});
            for (const auto h : mesh_handles) (void)adv_mgr.retire_mesh_pipeline(h, {});
            for (const auto h : adv_rs_handles) (void)adv_mgr.pipeline_cache().retire_root_signature(h, {});
            for (const auto& [k, h] : gpu_descs) (void)rt.descriptors().retire_persistent_gpu_range(k, h, {});
            for (const auto h : cpu_descs) (void)rt.descriptors().free_cpu_descriptor(h);
            for (const auto id : gpu_resources) (void)rt.gpu_memory().retire_resource(id, {});
            (void)rt.poll_and_reclaim();
            pso_cache.shutdown();
        });

#define PZ_M10_TRY(name, expr)                       \
    auto name##_res = (expr);                        \
    if (!name##_res.has_value()) {                   \
        return std::unexpected(name##_res.error());  \
    }                                                \
    auto name = std::move(*name##_res)

        auto track_buf = [&](const GpuBufferDesc& d) -> core::Result<GpuResourceId> {
            auto r = rt.gpu_memory().create_buffer(d);
            if (r.has_value()) gpu_resources.push_back(*r);
            return r;
        };
        auto track_tex = [&](const GpuTexture2DDesc& d) -> core::Result<GpuResourceId> {
            auto r = rt.gpu_memory().create_texture_2d(d);
            if (r.has_value()) gpu_resources.push_back(*r);
            return r;
        };
        auto track_cpu = [&](DescriptorHeapKind k) -> core::Result<CpuDescriptorHandle> {
            auto r = rt.descriptors().allocate_cpu_descriptor(k);
            if (r.has_value()) cpu_descs.push_back(*r);
            return r;
        };
        auto track_gpu = [&](DescriptorHeapKind k, std::uint32_t cnt) -> core::Result<GpuDescriptorTableHandle> {
            auto r = rt.descriptors().allocate_persistent_gpu_range(k, cnt);
            if (r.has_value()) gpu_descs.emplace_back(k, *r);
            return r;
        };

        // 1. Load & Validate M10 Shaders (from external_shader_dir if compiled offline, else in-process DXC)
        auto load_or_compile_dxil = [&](const char* dxil_file, const char* hlsl_rel_path,
                                        std::wstring_view profile, std::wstring_view entry,
                                        std::string_view fallback_src = {}) -> core::Result<IngestedDxilArtifact> {
            if (!external_shader_dir.empty()) {
                const auto p = std::filesystem::path(external_shader_dir) / dxil_file;
                if (std::filesystem::exists(p)) {
                    return ingestor.ingest_dxil_file(p.string());
                }
            }
            std::string src_owned;
            std::string_view src = fallback_src;
            if (hlsl_rel_path != nullptr && std::filesystem::exists(hlsl_rel_path)) {
                if (auto rf = read_text_file_if_exists(hlsl_rel_path); rf.has_value()) {
                    src_owned = std::move(*rf);
                    src = src_owned;
                }
            }
            if (src.empty()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "M10 DXIL asset missing and shader source unavailable"));
            }
            auto compiled = compile_m10_hlsl_profile(src, profile, entry);
            if (!compiled.has_value()) return std::unexpected(compiled.error());
            return ingestor.ingest_dxil_bytes(*compiled, dxil_file);
        };

        PZ_M10_TRY(dxr_lib, load_or_compile_dxil(
            "m10_dxr_reflections_lib.dxil", "shaders/m10_dxr_reflections_lib.hlsl", L"lib_6_5", L""));
        PZ_M10_TRY(rq_cs, load_or_compile_dxil(
            "m10_rayquery_shadows_cs.dxil", "shaders/m10_rayquery_shadows_cs.hlsl", L"cs_6_5", L"cs_main"));
        PZ_M10_TRY(mesh_as, load_or_compile_dxil(
            "m10_meshlet_cull_as.dxil", "shaders/m10_meshlet_cull_as_ms_ps.hlsl", L"as_6_5", L"as_main"));
        PZ_M10_TRY(mesh_ms, load_or_compile_dxil(
            "m10_meshlet_cull_ms.dxil", "shaders/m10_meshlet_cull_as_ms_ps.hlsl", L"ms_6_5", L"ms_main"));
        PZ_M10_TRY(mesh_ps, load_or_compile_dxil(
            "m10_meshlet_cull_ps.dxil", "shaders/m10_meshlet_cull_as_ms_ps.hlsl", L"ps_6_5", L"ps_main"));
        PZ_M10_TRY(vrs_vs, load_or_compile_dxil(
            "m10_vrs_vs.dxil", "shaders/m10_native_ref_dxr_mesh.hlsl", L"vs_6_0", L"vs_vrs", kM10VrsEnhancedHlsl));
        PZ_M10_TRY(vrs_ps, load_or_compile_dxil(
            "m10_vrs_ps.dxil", "shaders/m10_native_ref_dxr_mesh.hlsl", L"ps_6_0", L"ps_vrs", kM10VrsEnhancedHlsl));
        PZ_M10_TRY(eb_cs, load_or_compile_dxil(
            "m10_eb_cs.dxil", "shaders/m10_native_ref_dxr_mesh.hlsl", L"cs_6_0", L"cs_enhanced_post", kM10VrsEnhancedHlsl));

        // 2. Build 3D Geometry Buffers (Ground Quad + Hero Pyramid) & Compacted BLAS + Dynamic TLAS
        const float ground_verts[] = {
            -4.0f, -0.65f, -4.0f,
            -4.0f, -0.65f,  6.0f,
             4.0f, -0.65f,  6.0f,
            -4.0f, -0.65f, -4.0f,
             4.0f, -0.65f,  6.0f,
             4.0f, -0.65f, -4.0f,
        };
        const float prism_verts[] = {
             0.0f,  0.85f,  0.0f,
            -0.65f, -0.60f, -0.55f,
             0.65f, -0.60f, -0.55f,
             0.0f, -0.60f,  0.75f,
        };
        const std::uint32_t prism_indices[] = {
            0, 1, 2,
            0, 2, 3,
            0, 3, 1,
            1, 3, 2,
        };

        PZ_M10_TRY(ground_vb, track_buf(GpuBufferDesc{.size = ByteSize{sizeof(ground_verts)}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false}));
        PZ_M10_TRY(prism_vb, track_buf(GpuBufferDesc{.size = ByteSize{sizeof(prism_verts)}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false}));
        PZ_M10_TRY(prism_ib, track_buf(GpuBufferDesc{.size = ByteSize{sizeof(prism_indices)}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false}));
        PZ_M10_TRY(gvb_info, rt.gpu_memory().query_resource(ground_vb));
        PZ_M10_TRY(pvb_info, rt.gpu_memory().query_resource(prism_vb));
        PZ_M10_TRY(pib_info, rt.gpu_memory().query_resource(prism_ib));
        std::memcpy(gvb_info.mapped_cpu_ptr, ground_verts, sizeof(ground_verts));
        std::memcpy(pvb_info.mapped_cpu_ptr, prism_verts, sizeof(prism_verts));
        std::memcpy(pib_info.mapped_cpu_ptr, prism_indices, sizeof(prism_indices));

        BlasHandle ground_blas{};
        BlasHandle prism_blas{};
        CompactionQueryHandle comp_q{};
        {
            PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, false, false));

            BlasBuildDesc g_desc{};
            g_desc.geometries.push_back(BlasTriangleGeometryDesc{
                .vertex_buffer_gpu_va = gvb_info.gpu_va,
                .vertex_count = 6u,
                .vertex_stride_bytes = 12u,
                .vertex_dxgi_format = 6u,
                .opaque = true,
            });
            g_desc.allow_compaction = true;
            g_desc.prefer_fast_trace = true;
            g_desc.debug_name = "M10_Diff_GroundBLAS";
            PZ_M10_TRY(gb_res, rt_mgr.build_blas(lease.native_command_list(), g_desc));
            ground_blas = gb_res.handle;

            BlasBuildDesc p_desc{};
            p_desc.geometries.push_back(BlasTriangleGeometryDesc{
                .vertex_buffer_gpu_va = pvb_info.gpu_va,
                .vertex_count = 4u,
                .vertex_stride_bytes = 12u,
                .vertex_dxgi_format = 6u,
                .index_buffer_gpu_va = pib_info.gpu_va,
                .index_count = 12u,
                .index_dxgi_format = 42u,
                .opaque = true,
            });
            p_desc.allow_update = true;
            p_desc.allow_compaction = true;
            p_desc.prefer_fast_trace = true;
            p_desc.debug_name = "M10_Diff_PrismBLAS";
            PZ_M10_TRY(pb_res, rt_mgr.build_blas(lease.native_command_list(), p_desc));
            prism_blas = pb_res.handle;
            blas_handles.push_back(prism_blas);

            PZ_M10_TRY(cq, rt_mgr.record_blas_compaction_query(lease.native_command_list(), ground_blas));
            comp_q = cq;

            PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
            const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
            if (auto s = rt_mgr.seal_compaction_query(comp_q, dep); !s.has_value()) return std::unexpected(s.error());
            if (auto s = rt_mgr.seal_pending_submissions(std::span(&dep, 1)); !s.has_value()) return std::unexpected(s.error());
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
            (void)rt.poll_and_reclaim();
        }

        // Complete Phase B Fence-Gated Compaction on ground_blas!
        {
            PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, false, false));
            PZ_M10_TRY(cres, rt_mgr.compact_blas_after_fence(lease.native_command_list(), comp_q));
            ground_blas = cres.compacted_blas;
            blas_handles.push_back(ground_blas);
            PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
            const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
            if (auto s = rt_mgr.seal_pending_submissions(std::span(&dep, 1)); !s.has_value()) return std::unexpected(s.error());
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
            (void)rt.poll_and_reclaim();
        }

        auto make_inst = [](BlasHandle blas, std::uint32_t id, float tx, float ty, float tz, float sc = 1.0f) {
            TlasInstanceDesc inst{};
            inst.transform[0][0] = sc; inst.transform[0][3] = tx;
            inst.transform[1][1] = sc; inst.transform[1][3] = ty;
            inst.transform[2][2] = sc; inst.transform[2][3] = tz;
            inst.instance_id = id;
            inst.instance_mask = 0xFFu;
            inst.blas = blas;
            return inst;
        };

        TlasHandle tlas{};
        {
            PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, false, false));
            TlasBuildDesc tdesc{};
            tdesc.instances = {
                make_inst(ground_blas, 0u, 0.0f, 0.0f, 0.0f, 1.0f),
                make_inst(prism_blas,  1u, -0.95f, 0.0f, 0.55f, 0.90f),
                make_inst(prism_blas,  2u,  0.00f, 0.05f, 0.85f, 1.05f),
                make_inst(prism_blas,  3u,  0.98f, 0.0f, 0.45f, 0.85f),
            };
            tdesc.max_instance_capacity = 8u;
            tdesc.allow_update = true;
            tdesc.prefer_fast_trace = true;
            tdesc.debug_name = "M10_Diff_SceneTLAS";
            PZ_M10_TRY(tres, rt_mgr.build_tlas(lease.native_command_list(), tdesc));
            tlas = tres.handle;
            tlas_handles.push_back(tlas);

            PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
            const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
            if (auto s = rt_mgr.seal_pending_submissions(std::span(&dep, 1)); !s.has_value()) return std::unexpected(s.error());
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
            (void)rt.poll_and_reclaim();
        }

        // Common Output Textures & Descriptors
        PZ_M10_TRY(uav_tex_id, track_tex(GpuTexture2DDesc{
            .width = width, .height = height, .dxgi_format = 28u,
            .allow_uav = true, .debug_name = "M10_Diff_UavTex",
        }));
        PZ_M10_TRY(rt_tex_id, track_tex(GpuTexture2DDesc{
            .width = width, .height = height, .dxgi_format = 28u,
            .allow_render_target = true, .debug_name = "M10_Diff_RtTex",
        }));
        {
            PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, false, false));
            // Note: rt_tex_id (allow_render_target=true) is already created in RENDER_TARGET state!
            lease.recorder().transition_resource(rt.gpu_memory().native_resource(uav_tex_id), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
        }

        PZ_M10_TRY(rt_cpu, track_cpu(DescriptorHeapKind::Rtv));
        if (auto st = rt.descriptors().create_rtv(rt_cpu, rt.gpu_memory().native_resource(rt_tex_id), nullptr); !st.has_value()) return std::unexpected(st.error());
        PZ_M10_TRY(rt_d3d, rt.descriptors().resolve_cpu_handle(rt_cpu));

        PZ_M10_TRY(uav_cpu, track_cpu(DescriptorHeapKind::CbvSrvUav));
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            if (auto st = rt.descriptors().create_buffer_uav(uav_cpu, rt.gpu_memory().native_resource(uav_tex_id), uav); !st.has_value()) {
                return std::unexpected(st.error());
            }
        }
        PZ_M10_TRY(uav_gpu, track_gpu(DescriptorHeapKind::CbvSrvUav, 1u));
        if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, uav_gpu, 0u, uav_cpu); !st.has_value()) {
            return std::unexpected(st.error());
        }

        auto exec_native_raw = [&](auto&& record_fn) -> core::Status {
            ComPtr<ID3D12CommandAllocator> alloc;
            ComPtr<ID3D12GraphicsCommandList> cmd;
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
                FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd)))) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "M10 native cmd list create failed"));
            }
            ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            cmd->SetDescriptorHeaps(1, heaps);
            record_fn(cmd.Get());
            if (FAILED(cmd->Close())) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "M10 native cmd list Close failed"));
            }
            ID3D12CommandList* raw[1] = {cmd.Get()};
            auto tk = rt.direct_queue().submit_ticket(raw);
            if (!tk.has_value()) return std::unexpected(tk.error());
            return rt.direct_queue().wait_for_epoch_cpu(tk->epoch);
        };

        DifferentialSuiteReport report{};
        report.image_width = width * 2u;
        report.image_height = height * 2u;
        report.guest_rgba_image.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);
        report.native_rgba_image.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);
        report.diff_heatmap_rgba.assign(static_cast<std::size_t>(report.image_width) * report.image_height * 4u, 0u);

        const std::vector<bool> ir_modes = test_command_ir ? std::vector<bool>{false, true} : std::vector<bool>{false};

        auto record_pass = [&](const std::string& name, std::uint32_t tx, std::uint32_t ty,
                               const std::vector<std::uint8_t>& g_img, const std::vector<std::uint8_t>& n_img,
                               bool use_ir) {
            const auto pm = pso_cache.metrics();
            auto res = compare_rgba8_images(
                use_ir ? (name + " [CmdIR]") : (name + " [Direct]"),
                width, height, g_img, n_img, pm.fallback_substitutions, use_ir);
            report.passes.push_back(res);
            if (!use_ir) {
                blit_tile(report.guest_rgba_image, report.image_width, tx, ty, width, height, g_img);
                blit_tile(report.native_rgba_image, report.image_width, tx, ty, width, height, n_img);
                std::vector<std::uint8_t> heat(g_img.size(), 0u);
                for (std::size_t p = 0; p < static_cast<std::size_t>(width) * height; ++p) {
                    std::uint32_t mx = 0;
                    for (std::size_t c = 0; c < 4u; ++c) {
                        const std::uint32_t d = g_img[p * 4 + c] >= n_img[p * 4 + c]
                                                    ? (g_img[p * 4 + c] - n_img[p * 4 + c])
                                                    : (n_img[p * 4 + c] - g_img[p * 4 + c]);
                        mx = (std::max)(mx, d);
                    }
                    heat[p * 4 + 0] = static_cast<std::uint8_t>((std::min)(255u, mx * 32u));
                    heat[p * 4 + 1] = static_cast<std::uint8_t>(mx <= 1u ? 32u : 0u);
                    heat[p * 4 + 2] = 16u;
                    heat[p * 4 + 3] = 255u;
                }
                blit_tile(report.diff_heatmap_rgba, report.image_width, tx, ty, width, height, heat);
            }
        };

        // ---------------------------------------------------------------------
        // Pass 1: DXR 1.0 DispatchRays Reflections (Compacted BLAS + TLAS + SBT)
        // ---------------------------------------------------------------------
        {
            RootSignatureDesc dxr_rs_d{};
            dxr_rs_d.allow_input_assembler = false;
            dxr_rs_d.params = {
                RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 4u, ShaderVisibility::All},
                RootParamDesc{RootParamKind::Srv, 0u, 0u, 1u, ShaderVisibility::All},
                RootParamDesc{RootParamKind::DescriptorTableUav, 0u, 0u, 1u, ShaderVisibility::All},
            };
            PZ_M10_TRY(dxr_rs_h, pso_cache.create_root_signature(dxr_rs_d));
            ID3D12RootSignature* dxr_rs = pso_cache.native_root_signature(dxr_rs_h);

            RtStateObjectDesc rtd{};
            rtd.dxil_library_bytes = dxr_lib.dxil_bytes;
            rtd.export_names = {L"RayGen", L"ClosestHit", L"Miss"};
            rtd.hit_groups = {RtHitGroupDesc{.name = L"HitGroup0", .closest_hit_export = L"ClosestHit"}};
            rtd.global_root_signature = dxr_rs;
            rtd.max_payload_bytes = 16u;
            rtd.max_attribute_bytes = 8u;
            rtd.max_recursion_depth = 2u;
            rtd.debug_name = "M10_Diff_RTPSO";
            PZ_M10_TRY(rtpso, rt_mgr.create_state_object(rtd));
            rtpso_handles.push_back(rtpso);

            SbtBuildDesc sbtd{};
            sbtd.pipeline = rtpso;
            sbtd.raygen_record = {L"RayGen", {}};
            sbtd.miss_records = {{L"Miss", {}}};
            sbtd.hit_group_records = {{L"HitGroup0", {}}};
            sbtd.debug_name = "M10_Diff_SBT";
            PZ_M10_TRY(sbt, rt_mgr.build_shader_binding_table(sbtd));
            sbt_handles.push_back(sbt.handle);

            // Standalone raw ID3D12Device5 RTPSO & SBT for Path B
            D3D12_DXIL_LIBRARY_DESC lib_d{};
            lib_d.DXILLibrary = {dxr_lib.dxil_bytes.data(), dxr_lib.dxil_bytes.size()};
            D3D12_HIT_GROUP_DESC hg_d{};
            hg_d.HitGroupExport = L"HitGroup0";
            hg_d.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
            hg_d.ClosestHitShaderImport = L"ClosestHit";
            D3D12_RAYTRACING_SHADER_CONFIG scfg{16u, 8u};
            D3D12_GLOBAL_ROOT_SIGNATURE grs{dxr_rs};
            D3D12_RAYTRACING_PIPELINE_CONFIG pcfg{2u};
            D3D12_STATE_SUBOBJECT subs[5] = {
                {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib_d},
                {D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg_d},
                {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &scfg},
                {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &grs},
                {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pcfg},
            };
            D3D12_STATE_OBJECT_DESC sod{D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5u, subs};
            ComPtr<ID3D12StateObject> raw_rtpso;
            ComPtr<ID3D12StateObjectProperties> raw_props;
            if (FAILED(dev5->CreateStateObject(&sod, IID_PPV_ARGS(&raw_rtpso))) ||
                FAILED(raw_rtpso.As(&raw_props))) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "raw RTPSO creation failed"));
            }
            PZ_M10_TRY(raw_sbt_buf, track_buf(GpuBufferDesc{.size = ByteSize{256u}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false}));
            PZ_M10_TRY(raw_sbt_info, rt.gpu_memory().query_resource(raw_sbt_buf));
            std::memset(raw_sbt_info.mapped_cpu_ptr, 0, 256u);
            std::memcpy(raw_sbt_info.mapped_cpu_ptr + 0, raw_props->GetShaderIdentifier(L"RayGen"), 32u);
            std::memcpy(raw_sbt_info.mapped_cpu_ptr + 64, raw_props->GetShaderIdentifier(L"Miss"), 32u);
            std::memcpy(raw_sbt_info.mapped_cpu_ptr + 128, raw_props->GetShaderIdentifier(L"HitGroup0"), 32u);

            const float zero_f = 0.0f;
            std::uint32_t zero_u = 0;
            std::memcpy(&zero_u, &zero_f, 4);
            const std::array<std::uint32_t, 4> c0 = {width, height, zero_u, 0u};
            const std::uint64_t tlas_va = rt_mgr.get_tlas_gpu_va(tlas);

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                ComPtr<ID3D12GraphicsCommandList4> cmd4;
                if (SUCCEEDED(cmd->QueryInterface(IID_PPV_ARGS(&cmd4)))) {
                    cmd4->SetComputeRootSignature(dxr_rs);
                    cmd4->SetComputeRoot32BitConstants(0, 4, c0.data(), 0);
                    cmd4->SetComputeRootShaderResourceView(1, tlas_va);
                    cmd4->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{uav_gpu.gpu_handle_ptr});
                    cmd4->SetPipelineState1(raw_rtpso.Get());
                    D3D12_DISPATCH_RAYS_DESC dr{};
                    dr.RayGenerationShaderRecord = {raw_sbt_info.gpu_va + 0, 32};
                    dr.MissShaderTable = {raw_sbt_info.gpu_va + 64, 32, 32};
                    dr.HitGroupTable = {raw_sbt_info.gpu_va + 128, 32, 32};
                    dr.Width = width;
                    dr.Height = height;
                    dr.Depth = 1;
                    cmd4->DispatchRays(&dr);
                }
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_M10_TRY(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(uav_tex_id), width, height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));

            // Path A via RaytracingManager::record_dispatch_rays
            PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, false, false));
            ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            lease.recorder().set_descriptor_heaps(heaps);
            lease.recorder().set_compute_pipeline(dxr_rs, nullptr);
            lease.recorder().set_compute_root_32bit_constants(0, 4, c0.data(), 0);
            lease.recorder().set_compute_root_srv(1, tlas_va);
            lease.recorder().set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{uav_gpu.gpu_handle_ptr});
            lease.recorder().flush_barriers();
            if (auto ds = rt_mgr.record_dispatch_rays(lease.native_command_list(), rtpso, sbt.handle, width, height, 1u); !ds.has_value()) {
                return std::unexpected(ds.error());
            }
            PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
            PZ_M10_TRY(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(uav_tex_id), width, height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            record_pass("1_DXR_1_0_DispatchRays_Reflections", 0u, 0u, g_img, n_img, false);
        }

        // ---------------------------------------------------------------------
        // Pass 2: DXR 1.1 Inline RayQuery Hard Shadows + Dynamic update_tlas
        // ---------------------------------------------------------------------
        {
            // Perform a live dynamic PERFORM_UPDATE TLAS transform move before tracing!
            {
                PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, false, false));
                const std::array<TlasInstanceDesc, 4> moved = {
                    make_inst(ground_blas, 0u, 0.0f, 0.0f, 0.0f, 1.0f),
                    make_inst(prism_blas,  1u, -0.75f, 0.10f, 0.50f, 0.90f),
                    make_inst(prism_blas,  2u,  0.15f, 0.15f, 0.80f, 1.05f),
                    make_inst(prism_blas,  3u,  1.05f, 0.05f, 0.40f, 0.85f),
                };
                PZ_M10_TRY(utok, rt_mgr.update_tlas(lease.native_command_list(), tlas, moved));
                (void)utok;
                PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
                const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
                if (auto s = rt_mgr.seal_pending_submissions(std::span(&dep, 1)); !s.has_value()) return std::unexpected(s.error());
                if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
                (void)rt.poll_and_reclaim();
            }

            RootSignatureDesc rq_rs_d{};
            rq_rs_d.allow_input_assembler = false;
            rq_rs_d.params = {
                RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 8u, ShaderVisibility::All},
                RootParamDesc{RootParamKind::Srv, 0u, 0u, 1u, ShaderVisibility::All},
                RootParamDesc{RootParamKind::DescriptorTableUav, 0u, 0u, 1u, ShaderVisibility::All},
            };
            PZ_M10_TRY(rq_rs_h, pso_cache.create_root_signature(rq_rs_d));
            ID3D12RootSignature* rq_rs = pso_cache.native_root_signature(rq_rs_h);
            ComputePipelineDesc rq_pso_d{PipelineKind::Compute, rq_rs_h, rq_cs.dxil_bytes, "M10_Diff_RayQueryCS"};
            PZ_M10_TRY(rq_pso_h, pso_cache.get_or_create_compute(rq_pso_d));

            D3D12_COMPUTE_PIPELINE_STATE_DESC n_rq_d{rq_rs, {rq_cs.dxil_bytes.data(), rq_cs.dxil_bytes.size()}, 0, {}, D3D12_PIPELINE_STATE_FLAG_NONE};
            ComPtr<ID3D12PipelineState> n_rq_pso;
            if (FAILED(dev->CreateComputePipelineState(&n_rq_d, IID_PPV_ARGS(&n_rq_pso)))) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "native RayQuery PSO failed"));
            }

            auto f_bits = [](float v) { std::uint32_t u = 0; std::memcpy(&u, &v, 4); return u; };
            const std::array<std::uint32_t, 8> rq_c = {
                width, height, f_bits(0.55f), f_bits(0.75f), f_bits(-0.35f), f_bits(0.25f), 0u, 0u};
            const std::uint64_t tlas_va = rt_mgr.get_tlas_gpu_va(tlas);

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                cmd->SetComputeRootSignature(rq_rs);
                cmd->SetPipelineState(n_rq_pso.Get());
                cmd->SetComputeRoot32BitConstants(0, 8, rq_c.data(), 0);
                cmd->SetComputeRootShaderResourceView(1, tlas_va);
                cmd->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{uav_gpu.gpu_handle_ptr});
                cmd->Dispatch(width / 8u, height / 8u, 1u);
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_M10_TRY(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(uav_tex_id), width, height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));

            for (bool ir : ir_modes) {
                PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, ir, false));
                ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
                lease.recorder().set_descriptor_heaps(heaps);
                lease.recorder().set_compute_pipeline(rq_rs, pso_cache.native_pipeline(rq_pso_h));
                lease.recorder().set_compute_root_32bit_constants(0, 8, rq_c.data(), 0);
                lease.recorder().set_compute_root_srv(1, tlas_va);
                lease.recorder().set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{uav_gpu.gpu_handle_ptr});
                lease.recorder().dispatch(width / 8u, height / 8u, 1u);
                PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
                if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
                PZ_M10_TRY(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(uav_tex_id), width, height, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                record_pass("2_DXR_1_1_Inline_RayQuery_DynamicTlas", 1u, 0u, g_img, n_img, ir);
            }
        }

        // ---------------------------------------------------------------------
        // Pass 3: Amplification + Mesh Shader Meshlet Culling (DispatchMesh)
        // ---------------------------------------------------------------------
        {
            RootSignatureDesc mesh_rs_d{};
            mesh_rs_d.allow_input_assembler = false;
            mesh_rs_d.params = {
                RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 4u, ShaderVisibility::All},
            };
            PZ_M10_TRY(mesh_rs_h, adv_mgr.pipeline_cache().create_root_signature(mesh_rs_d));
            adv_rs_handles.push_back(mesh_rs_h);
            ID3D12RootSignature* mesh_rs = adv_mgr.pipeline_cache().native_root_signature(mesh_rs_h);

            MeshPipelineDesc mp{};
            mp.root_signature = mesh_rs_h;
            mp.as_dxil = mesh_as.dxil_bytes;
            mp.ms_dxil = mesh_ms.dxil_bytes;
            mp.ps_dxil = mesh_ps.dxil_bytes;
            mp.num_render_targets = 1u;
            mp.rtv_formats[0] = 28u;
            mp.cull_mode = 1u;
            mp.debug_name = "M10_Diff_MeshPSO";
            PZ_M10_TRY(mesh_pso_h, adv_mgr.create_mesh_pipeline(mp));
            mesh_handles.push_back(mesh_pso_h);

            // Standalone raw ID3D12Device2 mesh PSO for Path B
            struct alignas(void*) RawSubRs { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE}; ID3D12RootSignature* v{}; };
            struct alignas(void*) RawSubAs { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS}; D3D12_SHADER_BYTECODE v{}; };
            struct alignas(void*) RawSubMs { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS}; D3D12_SHADER_BYTECODE v{}; };
            struct alignas(void*) RawSubPs { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS}; D3D12_SHADER_BYTECODE v{}; };
            struct alignas(void*) RawSubRtv { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS}; D3D12_RT_FORMAT_ARRAY v{}; };
            struct alignas(void*) RawSubRast { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER}; D3D12_RASTERIZER_DESC v{}; };
            struct alignas(void*) RawMeshStream {
                RawSubRs rs; RawSubAs as; RawSubMs ms; RawSubPs ps; RawSubRtv rtv; RawSubRast rast;
            } raw_s{};
            raw_s.rs.v = mesh_rs;
            raw_s.as.v = {mesh_as.dxil_bytes.data(), mesh_as.dxil_bytes.size()};
            raw_s.ms.v = {mesh_ms.dxil_bytes.data(), mesh_ms.dxil_bytes.size()};
            raw_s.ps.v = {mesh_ps.dxil_bytes.data(), mesh_ps.dxil_bytes.size()};
            raw_s.rtv.v.NumRenderTargets = 1;
            raw_s.rtv.v.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            raw_s.rast.v.FillMode = D3D12_FILL_MODE_SOLID;
            raw_s.rast.v.CullMode = D3D12_CULL_MODE_NONE;
            raw_s.rast.v.DepthClipEnable = TRUE;

            ComPtr<ID3D12Device2> dev2;
            ComPtr<ID3D12PipelineState> raw_mesh_pso;
            D3D12_PIPELINE_STATE_STREAM_DESC sdesc{sizeof(raw_s), &raw_s};
            if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev2))) ||
                FAILED(dev2->CreatePipelineState(&sdesc, IID_PPV_ARGS(&raw_mesh_pso)))) {
                return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "raw Mesh PSO failed"));
            }

            auto f_bits = [](float v) { std::uint32_t u = 0; std::memcpy(&u, &v, 4); return u; };
            const std::array<std::uint32_t, 4> mc = {8u, 8u, f_bits(0.92f), f_bits(0.35f)};
            const float bg[4] = {0.05f, 0.06f, 0.11f, 1.0f};
            const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
            const D3D12_RECT sc{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};

            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                ComPtr<ID3D12GraphicsCommandList6> cmd6;
                if (SUCCEEDED(cmd->QueryInterface(IID_PPV_ARGS(&cmd6)))) {
                    cmd6->ClearRenderTargetView(rt_d3d, bg, 0, nullptr);
                    cmd6->OMSetRenderTargets(1, &rt_d3d, FALSE, nullptr);
                    cmd6->RSSetViewports(1, &vp);
                    cmd6->RSSetScissorRects(1, &sc);
                    cmd6->SetGraphicsRootSignature(mesh_rs);
                    cmd6->SetPipelineState(raw_mesh_pso.Get());
                    cmd6->SetGraphicsRoot32BitConstants(0, 4, mc.data(), 0);
                    cmd6->DispatchMesh(2u, 1u, 1u);
                }
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_M10_TRY(n_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt_tex_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));

            for (bool ir : ir_modes) {
                PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, ir, false));
                lease.recorder().clear_render_target(rt_d3d, bg);
                const D3D12_CPU_DESCRIPTOR_HANDLE rts[1] = {rt_d3d};
                lease.recorder().set_render_targets(rts, nullptr);
                lease.recorder().set_viewport_and_scissor(vp, sc);
                lease.recorder().set_graphics_pipeline(mesh_rs, adv_mgr.native_mesh_pipeline(mesh_pso_h));
                lease.recorder().set_graphics_root_32bit_constants(0, 4, mc.data(), 0);
                lease.recorder().dispatch_mesh(2u, 1u, 1u);
                PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
                if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
                PZ_M10_TRY(g_img, readback_rgba8_texture(rt, rt.gpu_memory().native_resource(rt_tex_id), width, height, D3D12_RESOURCE_STATE_RENDER_TARGET));
                record_pass("3_Mesh_And_Amplification_Meshlets", 0u, 1u, g_img, n_img, ir);
            }
        }

        // ---------------------------------------------------------------------
        // Pass 4: Tier-2 VRS ShadingRateImage + Native Enhanced Barriers (CL7)
        // ---------------------------------------------------------------------
        {
            // Dedicated Enhanced-Barrier-only textures (NEVER touched by legacy ResourceBarrier!)
            PZ_M10_TRY(eb_rt_id, track_tex(GpuTexture2DDesc{
                .width = width, .height = height, .dxgi_format = 28u,
                .allow_render_target = true, .debug_name = "M10_EB_VrsRT",
            }));
            PZ_M10_TRY(eb_out_id, track_tex(GpuTexture2DDesc{
                .width = width, .height = height, .dxgi_format = 28u,
                .allow_uav = true, .debug_name = "M10_EB_PostOut",
            }));
            ID3D12Resource* eb_rt_res = rt.gpu_memory().native_resource(eb_rt_id);
            ID3D12Resource* eb_out_res = rt.gpu_memory().native_resource(eb_out_id);

            std::uint32_t vrs_tx = 0, vrs_ty = 0;
            PZ_M10_TRY(vrs_img_id, adv_mgr.create_vrs_shading_rate_image(width, height, vrs_tx, vrs_ty, "M10_VrsImage"));
            gpu_resources.push_back(vrs_img_id);
            ID3D12Resource* vrs_res = rt.gpu_memory().native_resource(vrs_img_id);

            // Upload foveated Tier-2 VRS map: 1x1 (0x0) center, 2x2 (0x5) periphery!
            const std::uint32_t vrs_pitch = (vrs_tx + 255u) & ~255u;
            PZ_M10_TRY(vrs_up_id, track_buf(GpuBufferDesc{
                .size = ByteSize{static_cast<std::uint64_t>(vrs_pitch) * vrs_ty},
                .domain = GpuHeapDomain::Upload,
                .use_placed_suballocation = false,
            }));
            PZ_M10_TRY(vrs_up_info, rt.gpu_memory().query_resource(vrs_up_id));
            std::memset(vrs_up_info.mapped_cpu_ptr, 0, static_cast<std::size_t>(vrs_pitch) * vrs_ty);
            auto* vrs_bytes = reinterpret_cast<std::uint8_t*>(vrs_up_info.mapped_cpu_ptr);
            for (std::uint32_t ty = 0; ty < vrs_ty; ++ty) {
                for (std::uint32_t tx = 0; tx < vrs_tx; ++tx) {
                    const float nx = (static_cast<float>(tx) + 0.5f) / static_cast<float>(vrs_tx) * 2.0f - 1.0f;
                    const float ny = (static_cast<float>(ty) + 0.5f) / static_cast<float>(vrs_ty) * 2.0f - 1.0f;
                    const bool center = (nx * nx + ny * ny) < 0.35f;
                    vrs_bytes[ty * vrs_pitch + tx] = center ? static_cast<std::uint8_t>(VrsRate::Rate1x1)
                                                            : static_cast<std::uint8_t>(VrsRate::Rate2x2);
                }
            }
            {
                PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, false, false));
                lease.recorder().transition_resource(vrs_res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION dst{vrs_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                D3D12_TEXTURE_COPY_LOCATION src{vrs_up_info.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8_UINT, vrs_tx, vrs_ty, 1, vrs_pitch};
                lease.recorder().copy_texture_region(dst, 0, 0, 0, src, nullptr);
                lease.recorder().transition_resource(vrs_res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);
                PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
                if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
            }

            PZ_M10_TRY(eb_rt_cpu, track_cpu(DescriptorHeapKind::Rtv));
            if (auto st = rt.descriptors().create_rtv(eb_rt_cpu, eb_rt_res, nullptr); !st.has_value()) return std::unexpected(st.error());
            PZ_M10_TRY(eb_rt_d3d, rt.descriptors().resolve_cpu_handle(eb_rt_cpu));

            PZ_M10_TRY(eb_srv_cpu, track_cpu(DescriptorHeapKind::CbvSrvUav));
            PZ_M10_TRY(eb_uav_cpu, track_cpu(DescriptorHeapKind::CbvSrvUav));
            if (auto st = rt.descriptors().create_texture2d_srv_ex(eb_srv_cpu, eb_rt_res, GuestTextureFormat::RGBA8_UNORM); !st.has_value()) return std::unexpected(st.error());
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                if (auto st = rt.descriptors().create_buffer_uav(eb_uav_cpu, eb_out_res, uav); !st.has_value()) return std::unexpected(st.error());
            }
            PZ_M10_TRY(eb_srv_gpu, track_gpu(DescriptorHeapKind::CbvSrvUav, 1u));
            PZ_M10_TRY(eb_uav_gpu, track_gpu(DescriptorHeapKind::CbvSrvUav, 1u));
            if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, eb_srv_gpu, 0u, eb_srv_cpu); !st.has_value()) return std::unexpected(st.error());
            if (auto st = rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, eb_uav_gpu, 0u, eb_uav_cpu); !st.has_value()) return std::unexpected(st.error());

            RootSignatureDesc vrs_rs_d{};
            vrs_rs_d.allow_input_assembler = false;
            vrs_rs_d.params = {
                RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 4u, ShaderVisibility::All},
                RootParamDesc{RootParamKind::DescriptorTableSrv, 0u, 0u, 1u, ShaderVisibility::All},
                RootParamDesc{RootParamKind::DescriptorTableUav, 0u, 0u, 1u, ShaderVisibility::All},
            };
            PZ_M10_TRY(vrs_rs_h, pso_cache.create_root_signature(vrs_rs_d));
            ID3D12RootSignature* vrs_rs = pso_cache.native_root_signature(vrs_rs_h);

            GraphicsPipelineDesc vrs_gpd{};
            vrs_gpd.root_signature = vrs_rs_h;
            vrs_gpd.vs_dxil = vrs_vs.dxil_bytes;
            vrs_gpd.ps_dxil = vrs_ps.dxil_bytes;
            vrs_gpd.num_render_targets = 1u;
            vrs_gpd.rtv_formats[0] = 28u;
            vrs_gpd.cull_mode = 1u;
            vrs_gpd.debug_name = "M10_Diff_VrsGfx";
            PZ_M10_TRY(vrs_pso_h, pso_cache.get_or_create_graphics(vrs_gpd));

            ComputePipelineDesc eb_cpd{PipelineKind::Compute, vrs_rs_h, eb_cs.dxil_bytes, "M10_Diff_EbPostCS"};
            PZ_M10_TRY(eb_cs_pso_h, pso_cache.get_or_create_compute(eb_cpd));

            auto f_bits = [](float v) { std::uint32_t u = 0; std::memcpy(&u, &v, 4); return u; };
            const std::array<std::uint32_t, 4> vc = {width, height, f_bits(0.5f), 0u};
            const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
            const D3D12_RECT sc{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
            const float bg[4] = {0.03f, 0.04f, 0.07f, 1.0f};
            const D3D12_SHADING_RATE_COMBINER combs[2] = {
                D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
                D3D12_SHADING_RATE_COMBINER_OVERRIDE,
            };

            auto make_tex_bar = [](ID3D12Resource* r, D3D12_BARRIER_SYNC sb, D3D12_BARRIER_SYNC sa,
                                   D3D12_BARRIER_ACCESS ab, D3D12_BARRIER_ACCESS aa,
                                   D3D12_BARRIER_LAYOUT lb, D3D12_BARRIER_LAYOUT la) {
                D3D12_TEXTURE_BARRIER b{};
                b.SyncBefore = sb; b.SyncAfter = sa;
                b.AccessBefore = ab; b.AccessAfter = aa;
                b.LayoutBefore = lb; b.LayoutAfter = la;
                b.pResource = r;
                b.Subresources = {0xFFFFFFFFu, 0, 0, 0, 0, 0};
                b.Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE;
                return b;
            };

            // Legacy -> Enhanced Barriers interop requires textures created with legacy InitialState
            // (GpuMemoryManager::create_texture_2d creates allow_render_target textures in RENDER_TARGET)
            // to be transitioned to COMMON before ID3D12GraphicsCommandList7::Barrier is invoked.
            if (auto prep = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                D3D12_RESOURCE_BARRIER tr{};
                tr.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tr.Transition.pResource = eb_rt_res;
                tr.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                tr.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                tr.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                cmd->ResourceBarrier(1, &tr);
            }); !prep.has_value()) return std::unexpected(prep.error());

            // Path B: Independent Raw CL5 (VRS) + CL7 (Enhanced Barriers)
            // Both eb_rt_res and eb_out_res now start and rest in D3D12_BARRIER_LAYOUT_COMMON.
            if (auto ns = exec_native_raw([&](ID3D12GraphicsCommandList* cmd) {
                ComPtr<ID3D12GraphicsCommandList5> c5;
                ComPtr<ID3D12GraphicsCommandList7> c7;
                if (SUCCEEDED(cmd->QueryInterface(IID_PPV_ARGS(&c5))) &&
                    SUCCEEDED(cmd->QueryInterface(IID_PPV_ARGS(&c7)))) {
                    auto b0 = make_tex_bar(eb_rt_res, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_RENDER_TARGET,
                                           D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_RENDER_TARGET,
                                           D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_RENDER_TARGET);
                    auto b1 = make_tex_bar(eb_out_res, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                                           D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
                                           D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS);
                    D3D12_TEXTURE_BARRIER pre[2] = {b0, b1};
                    D3D12_BARRIER_GROUP grp0{D3D12_BARRIER_TYPE_TEXTURE, 2, {}};
                    grp0.pTextureBarriers = pre;
                    c7->Barrier(1, &grp0);

                    c5->ClearRenderTargetView(eb_rt_d3d, bg, 0, nullptr);
                    c5->OMSetRenderTargets(1, &eb_rt_d3d, FALSE, nullptr);
                    c5->RSSetViewports(1, &vp);
                    c5->RSSetScissorRects(1, &sc);
                    c5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, combs);
                    c5->RSSetShadingRateImage(vrs_res);
                    c5->SetGraphicsRootSignature(vrs_rs);
                    c5->SetPipelineState(pso_cache.native_pipeline(vrs_pso_h));
                    c5->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    c5->SetGraphicsRoot32BitConstants(0, 4, vc.data(), 0);
                    c5->DrawInstanced(3, 1, 0, 0);
                    c5->RSSetShadingRateImage(nullptr);
                    c5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);

                    auto b2 = make_tex_bar(eb_rt_res, D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                                           D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
                                           D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE);
                    D3D12_BARRIER_GROUP grp1{D3D12_BARRIER_TYPE_TEXTURE, 1, {}};
                    grp1.pTextureBarriers = &b2;
                    c7->Barrier(1, &grp1);

                    c5->SetComputeRootSignature(vrs_rs);
                    c5->SetPipelineState(pso_cache.native_pipeline(eb_cs_pso_h));
                    c5->SetComputeRoot32BitConstants(0, 4, vc.data(), 0);
                    c5->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{eb_srv_gpu.gpu_handle_ptr});
                    c5->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{eb_uav_gpu.gpu_handle_ptr});
                    c5->Dispatch(width / 8u, height / 8u, 1u);

                    auto b3 = make_tex_bar(eb_rt_res, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_NONE,
                                           D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_NO_ACCESS,
                                           D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COMMON);
                    auto b4 = make_tex_bar(eb_out_res, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_NONE,
                                           D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_NO_ACCESS,
                                           D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_COMMON);
                    D3D12_TEXTURE_BARRIER post[2] = {b3, b4};
                    D3D12_BARRIER_GROUP grp2{D3D12_BARRIER_TYPE_TEXTURE, 2, {}};
                    grp2.pTextureBarriers = post;
                    c7->Barrier(1, &grp2);
                }
            }); !ns.has_value()) return std::unexpected(ns.error());
            PZ_M10_TRY(n_img, readback_rgba8_enhanced_barrier(
                rt, eb_out_res, width, height,
                D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON));

            for (bool ir : ir_modes) {
                PZ_M10_TRY(lease, rt.command_pool().acquire_context(GpuQueueType::Direct, ir, false));
                ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
                lease.recorder().set_descriptor_heaps(heaps);
                lease.recorder().enhanced_texture_barrier(make_tex_bar(
                    eb_rt_res, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_RENDER_TARGET,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_RENDER_TARGET,
                    D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_RENDER_TARGET));
                lease.recorder().enhanced_texture_barrier(make_tex_bar(
                    eb_out_res, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
                    D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS));

                lease.recorder().clear_render_target(eb_rt_d3d, bg);
                const D3D12_CPU_DESCRIPTOR_HANDLE rts[1] = {eb_rt_d3d};
                lease.recorder().set_render_targets(rts, nullptr);
                lease.recorder().set_viewport_and_scissor(vp, sc);
                lease.recorder().set_shading_rate(D3D12_SHADING_RATE_1X1, combs);
                lease.recorder().set_shading_rate_image(vrs_res);
                lease.recorder().set_graphics_pipeline(vrs_rs, pso_cache.native_pipeline(vrs_pso_h));
                lease.recorder().set_graphics_root_32bit_constants(0, 4, vc.data(), 0);
                lease.recorder().draw_instanced(3, 1, 0, 0);
                lease.recorder().set_shading_rate_image(nullptr);
                lease.recorder().set_shading_rate(D3D12_SHADING_RATE_1X1, nullptr);

                lease.recorder().enhanced_texture_barrier(make_tex_bar(
                    eb_rt_res, D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
                    D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE));
                lease.recorder().set_compute_pipeline(vrs_rs, pso_cache.native_pipeline(eb_cs_pso_h));
                lease.recorder().set_compute_root_32bit_constants(0, 4, vc.data(), 0);
                lease.recorder().set_compute_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{eb_srv_gpu.gpu_handle_ptr});
                lease.recorder().set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{eb_uav_gpu.gpu_handle_ptr});
                lease.recorder().dispatch(width / 8u, height / 8u, 1u);
                lease.recorder().enhanced_texture_barrier(make_tex_bar(
                    eb_rt_res, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_NONE,
                    D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_NO_ACCESS,
                    D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COMMON));
                lease.recorder().enhanced_texture_barrier(make_tex_bar(
                    eb_out_res, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_NONE,
                    D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_NO_ACCESS,
                    D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_COMMON));

                PZ_M10_TRY(tk, rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue()));
                if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk.epoch); !w.has_value()) return std::unexpected(w.error());
                PZ_M10_TRY(g_img, readback_rgba8_enhanced_barrier(
                    rt, eb_out_res, width, height,
                    D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON));
                record_pass("4_VRS_Tier2_And_EnhancedBarriers", 1u, 1u, g_img, n_img, ir);
            }
        }

#undef PZ_M10_TRY

        report.total_fallback_substitutions = pso_cache.metrics().fallback_substitutions;
        report.all_passed = !report.passes.empty() && (report.total_fallback_substitutions == 0u);
        for (const auto& p : report.passes) {
            if (!p.passed) {
                report.all_passed = false;
            }
        }
        return report;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "exception in DifferentialRenderValidator::run_m10_dxr_and_advanced_suite"));
    }
}

}  // namespace pz::graphics
