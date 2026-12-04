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
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

}  // namespace pz::graphics
