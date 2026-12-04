// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "buffer_hash_cs.hpp"
#include "offscreen_tri_ps.hpp"
#include "offscreen_tri_vs.hpp"
#include "pz/core/types.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "textured_quad_ps.hpp"
#include "textured_quad_vs.hpp"

namespace {

using Microsoft::WRL::ComPtr;
using pz::core::ByteSize;
using pz::graphics::CpuDescriptorHandle;
using pz::graphics::DescriptorHeapKind;
using pz::graphics::GpuBufferDesc;
using pz::graphics::GpuHeapDomain;
using pz::graphics::GpuQueueType;
using pz::graphics::GpuResourceState;
using pz::graphics::GpuTexture2DDesc;
using pz::graphics::GraphicsRuntime;
using pz::graphics::GraphicsRuntimeConfig;
using pz::memory::FenceDependency;

std::uint32_t cpu_hash_u32(std::uint32_t val, std::uint32_t seed, std::uint32_t idx) noexcept {
    std::uint32_t x = val ^ seed ^ idx;
    x = (x ^ 2166136261u) * 16777619u;
    x ^= (x >> 16);
    x *= 0x85ebca6bu;
    x ^= (x >> 13);
    x *= 0xc2b2ae35u;
    x ^= (x >> 16);
    return x;
}

// Workload C: Compute shader dispatch verified bit-for-bit against CPU reference (Direct + CommandIR)
TEST(GraphicsComputeTest, WorkloadC_BufferHashComputeDirectAndCommandIr) {
    for (bool use_ir : {false, true}) {
        GraphicsRuntimeConfig cfg;
        cfg.device.enable_debug_layer = true;
        cfg.device.enable_gpu_based_validation = true;
        cfg.enable_experimental_command_ir = use_ir;

        auto rt_res = GraphicsRuntime::create(cfg);
        ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
        auto& rt = *rt_res;
        ID3D12Device* dev = rt->device().native_device();

        // Root signature: [0]=2x32-bit constants (b0), [1]=SRV/UAV table (t0, u0)
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 1;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 2;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;

        D3D12_ROOT_SIGNATURE_DESC rs_desc{};
        rs_desc.NumParameters = 2;
        rs_desc.pParameters = params;

        ComPtr<ID3DBlob> sig_blob;
        ComPtr<ID3DBlob> err_blob;
        ASSERT_HRESULT_SUCCEEDED(D3D12SerializeRootSignature(
            &rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob));
        ComPtr<ID3D12RootSignature> root_sig;
        ASSERT_HRESULT_SUCCEEDED(dev->CreateRootSignature(
            0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), IID_PPV_ARGS(&root_sig)));

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = root_sig.Get();
        pso_desc.CS = {kBufferHashCsDxil, sizeof(kBufferHashCsDxil)};
        ComPtr<ID3D12PipelineState> pso;
        ASSERT_HRESULT_SUCCEEDED(dev->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

        constexpr std::uint32_t kCount = 256;
        constexpr std::uint32_t kSeed = 0x13572468U;
        constexpr std::uint64_t kBytes = kCount * sizeof(std::uint32_t);

        std::vector<std::uint32_t> input_vals(kCount);
        for (std::uint32_t i = 0; i < kCount; ++i) {
            input_vals[i] = i * 19U + 7U;
        }

        auto in_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{kBytes}, .domain = GpuHeapDomain::DefaultDeviceLocal, .allow_uav = false});
        auto out_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{kBytes}, .domain = GpuHeapDomain::DefaultDeviceLocal, .allow_uav = true});
        auto rb_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{kBytes}, .domain = GpuHeapDomain::Readback, .use_placed_suballocation = false});

        auto slice = *rt->gpu_memory().allocate_upload_slice(kBytes, 256);
        std::memcpy(slice.mapped_cpu_ptr, input_vals.data(), kBytes);

        auto cpu_srv = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        auto cpu_uav = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);

        D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv_desc.Buffer.NumElements = kCount;
        srv_desc.Buffer.StructureByteStride = sizeof(std::uint32_t);
        ASSERT_TRUE(rt->descriptors().create_buffer_srv(
            cpu_srv, rt->gpu_memory().native_resource(in_buf), srv_desc).has_value());

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
        uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav_desc.Buffer.NumElements = kCount;
        uav_desc.Buffer.StructureByteStride = sizeof(std::uint32_t);
        ASSERT_TRUE(rt->descriptors().create_buffer_uav(
            cpu_uav, rt->gpu_memory().native_resource(out_buf), uav_desc).has_value());

        const std::array<CpuDescriptorHandle, 2> cpu_tbl{cpu_srv, cpu_uav};
        const std::uint64_t next_epoch = rt->compute_queue().last_submitted_epoch() + 1ULL;
        const std::array<FenceDependency, 1> dep{{{rt->compute_queue().domain_id(), next_epoch}}};
        auto gpu_tbl = *rt->descriptors().publish_transient_table(
            DescriptorHeapKind::CbvSrvUav, cpu_tbl, dep);

        auto lease = *rt->command_pool().acquire_context(GpuQueueType::Compute);
        auto& rec = lease.recorder();
        EXPECT_EQ(rec.is_command_ir_mode(), use_ir);

        ID3D12Resource* in_res = rt->gpu_memory().native_resource(in_buf);
        ID3D12Resource* out_res = rt->gpu_memory().native_resource(out_buf);
        ID3D12Resource* rb_res = rt->gpu_memory().native_resource(rb_buf);

        rec.copy_buffer_region(in_res, 0, slice.upload_resource, slice.offset, kBytes);
        rec.transition_resource(in_res, GpuResourceState::CopyDest, GpuResourceState::NonPixelShaderResource);
        rec.transition_resource(out_res, GpuResourceState::Common, GpuResourceState::UnorderedAccess);
        rec.flush_barriers();

        ID3D12DescriptorHeap* heaps[1]{rt->descriptors().native_shader_visible_cbv_srv_uav_heap()};
        rec.set_descriptor_heaps(heaps);
        rec.set_compute_pipeline(root_sig.Get(), pso.Get());
        const std::uint32_t cvals[2]{kCount, kSeed};
        rec.set_compute_root_32bit_constants(0, 2, cvals);
        rec.set_compute_root_descriptor_table(
            1, D3D12_GPU_DESCRIPTOR_HANDLE{gpu_tbl.gpu_handle_ptr});
        rec.dispatch((kCount + 63U) / 64U, 1, 1);

        rec.uav_barrier(out_res);
        rec.transition_resource(out_res, GpuResourceState::UnorderedAccess, GpuResourceState::CopySource);
        rec.flush_barriers();
        rec.copy_buffer_region(rb_res, 0, out_res, 0, kBytes);

        auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->compute_queue());
        EXPECT_EQ(ticket.epoch, next_epoch);
        rt->gpu_memory().seal_upload_slice(slice.slice_token, dep);
        ASSERT_TRUE(rt->compute_queue().wait_for_epoch_cpu(ticket.epoch).has_value());

        auto rb_info = *rt->gpu_memory().query_resource(rb_buf);
        const auto* gpu_out = reinterpret_cast<const std::uint32_t*>(rb_info.mapped_cpu_ptr);
        for (std::uint32_t i = 0; i < kCount; ++i) {
            EXPECT_EQ(gpu_out[i], cpu_hash_u32(input_vals[i], kSeed, i)) << "i=" << i;
        }

        ASSERT_TRUE(rt->descriptors().free_cpu_descriptor(cpu_srv).has_value());
        ASSERT_TRUE(rt->descriptors().free_cpu_descriptor(cpu_uav).has_value());
        ASSERT_TRUE(rt->gpu_memory().retire_resource(in_buf, dep).has_value());
        ASSERT_TRUE(rt->gpu_memory().retire_resource(out_buf, dep).has_value());
        ASSERT_TRUE(rt->gpu_memory().retire_resource(rb_buf, dep).has_value());
        ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());
        const auto iq_errs = rt->device().drain_info_queue_messages();
    EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL)
        << (iq_errs.empty() ? std::string{} : iq_errs.front());
        pso.Reset();
        root_sig.Reset();
        ASSERT_TRUE(rt->shutdown().has_value());
        EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
    }
}

// Workload D: Off-screen 64x64 R8G8B8A8_UNORM triangle + D32_FLOAT depth occlusion + 256B pitch readback
TEST(GraphicsRenderTest, WorkloadD_OffscreenTriangleAndDepthOcclusion) {
    GraphicsRuntimeConfig cfg;
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    auto rt_res = GraphicsRuntime::create(cfg);
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto& rt = *rt_res;
    ID3D12Device* dev = rt->device().native_device();

    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    param.Constants.ShaderRegister = 0;
    param.Constants.Num32BitValues = 8;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &param;
    ComPtr<ID3DBlob> sig_blob;
    ComPtr<ID3DBlob> err_blob;
    ASSERT_HRESULT_SUCCEEDED(D3D12SerializeRootSignature(
        &rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob));
    ComPtr<ID3D12RootSignature> root_sig;
    ASSERT_HRESULT_SUCCEEDED(dev->CreateRootSignature(
        0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), IID_PPV_ARGS(&root_sig)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root_sig.Get();
    pso_desc.VS = {kOffscreenTriVsDxil, sizeof(kOffscreenTriVsDxil)};
    pso_desc.PS = {kOffscreenTriPsDxil, sizeof(kOffscreenTriPsDxil)};
    pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.DepthStencilState.DepthEnable = TRUE;
    pso_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso_desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso_desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    ASSERT_HRESULT_SUCCEEDED(dev->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

    constexpr std::uint32_t kWidth = 64;
    constexpr std::uint32_t kHeight = 64;
    constexpr std::uint32_t kRowPitch = 256;  // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT

    auto rt_tex = *rt->gpu_memory().create_texture_2d(GpuTexture2DDesc{
        .width = kWidth, .height = kHeight, .dxgi_format = DXGI_FORMAT_R8G8B8A8_UNORM, .allow_render_target = true});
    auto ds_tex = *rt->gpu_memory().create_texture_2d(GpuTexture2DDesc{
        .width = kWidth, .height = kHeight, .dxgi_format = DXGI_FORMAT_D32_FLOAT, .allow_depth_stencil = true});
    auto rb_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{kRowPitch * kHeight}, .domain = GpuHeapDomain::Readback, .use_placed_suballocation = false});

    auto rtv_h = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
    auto dsv_h = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Dsv);
    ASSERT_TRUE(rt->descriptors().create_rtv(rtv_h, rt->gpu_memory().native_resource(rt_tex)).has_value());
    ASSERT_TRUE(rt->descriptors().create_dsv(dsv_h, rt->gpu_memory().native_resource(ds_tex)).has_value());
    const auto d3d_rtv = *rt->descriptors().resolve_cpu_handle(rtv_h);
    const auto d3d_dsv = *rt->descriptors().resolve_cpu_handle(dsv_h);

    auto lease = *rt->command_pool().acquire_context(GpuQueueType::Direct);
    auto& rec = lease.recorder();
    ID3D12Resource* rtv_d3d = rt->gpu_memory().native_resource(rt_tex);
    ID3D12Resource* rb_d3d = rt->gpu_memory().native_resource(rb_buf);

    // rt_tex starts in RenderTarget and ds_tex starts in DepthWrite per create_texture_2d initial_state
    const float clear_rgba[4]{0.0f, 0.0f, 0.0f, 1.0f};
    rec.clear_render_target(d3d_rtv, clear_rgba);
    rec.clear_depth_stencil(d3d_dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtvs[1]{d3d_rtv};
    rec.set_render_targets(rtvs, &d3d_dsv);
    const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 1.0f};
    const D3D12_RECT sc{0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight)};
    rec.set_viewport_and_scissor(vp, sc);
    rec.set_graphics_pipeline(root_sig.Get(), pso.Get());

    // Draw near green triangle (depth=0.2, scale=0.5)
    struct TriCB { float rgba[4]; float depth; float scale; float pad[2]; };
    const TriCB near_green{{0.0f, 1.0f, 0.0f, 1.0f}, 0.2f, 0.5f, {0.0f, 0.0f}};
    rec.set_graphics_root_32bit_constants(0, 8, &near_green);
    rec.draw_instanced(3, 1);

    // Draw far red triangle (depth=0.8, scale=1.0) -> center must stay GREEN (depth occluded!), outer stays RED!
    const TriCB far_red{{1.0f, 0.0f, 0.0f, 1.0f}, 0.8f, 1.0f, {0.0f, 0.0f}};
    rec.set_graphics_root_32bit_constants(0, 8, &far_red);
    rec.draw_instanced(3, 1);

    rec.transition_resource(rtv_d3d, GpuResourceState::RenderTarget, GpuResourceState::CopySource);
    rec.flush_barriers();

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = rb_d3d;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kWidth, kHeight, 1, kRowPitch};
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = rtv_d3d;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    rec.copy_texture_region(dst_loc, 0, 0, 0, src_loc);

    auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->direct_queue());
    ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(ticket.epoch).has_value());

    const auto* pixels = rt->gpu_memory().query_resource(rb_buf)->mapped_cpu_ptr;
    auto px = [pixels](std::uint32_t x, std::uint32_t y) -> std::uint32_t {
        std::uint32_t v = 0;
        std::memcpy(&v, pixels + y * 256U + x * 4U, sizeof(v));
        return v;
    };
    // Center (32, 32): green (0xFF00FF00 in RGBA8 little-endian)
    EXPECT_EQ(px(32, 32), 0xFF00FF00U);
    // Exterior corner (1, 1): black clear (0xFF000000)
    EXPECT_EQ(px(1, 1), 0xFF000000U);
    // Mid-lower interior outside green (32, 50): red (0xFF0000FF)
    EXPECT_EQ(px(32, 50), 0xFF0000FFU);

    const std::array<FenceDependency, 1> dep{{{rt->direct_queue().domain_id(), ticket.epoch}}};
    ASSERT_TRUE(rt->descriptors().free_cpu_descriptor(rtv_h).has_value());
    ASSERT_TRUE(rt->descriptors().free_cpu_descriptor(dsv_h).has_value());
    ASSERT_TRUE(rt->gpu_memory().retire_resource(rt_tex, dep).has_value());
    ASSERT_TRUE(rt->gpu_memory().retire_resource(ds_tex, dep).has_value());
    ASSERT_TRUE(rt->gpu_memory().retire_resource(rb_buf, dep).has_value());
    ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());
    const auto iq_errs = rt->device().drain_info_queue_messages();
    EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL)
        << (iq_errs.empty() ? std::string{} : iq_errs.front());
    pso.Reset();
    root_sig.Reset();
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
}

// Workload E: Procedural 32x32 Texture2D SRV + Point Sampler + CBV tint -> 64x64 RTV readback
TEST(GraphicsRenderTest, WorkloadE_TexturedQuadPointSamplerAndCbvTint) {
    GraphicsRuntimeConfig cfg;
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    auto rt_res = GraphicsRuntime::create(cfg);
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto& rt = *rt_res;
    ID3D12Device* dev = rt->device().native_device();

    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 1;
    D3D12_DESCRIPTOR_RANGE smp_range{};
    smp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    smp_range.NumDescriptors = 1;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 4;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &srv_range};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &smp_range};

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 3;
    rs_desc.pParameters = params;
    ComPtr<ID3DBlob> sig_blob;
    ComPtr<ID3DBlob> err_blob;
    ASSERT_HRESULT_SUCCEEDED(D3D12SerializeRootSignature(
        &rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &err_blob));
    ComPtr<ID3D12RootSignature> root_sig;
    ASSERT_HRESULT_SUCCEEDED(dev->CreateRootSignature(
        0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), IID_PPV_ARGS(&root_sig)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root_sig.Get();
    pso_desc.VS = {kTexturedQuadVsDxil, sizeof(kTexturedQuadVsDxil)};
    pso_desc.PS = {kTexturedQuadPsDxil, sizeof(kTexturedQuadPsDxil)};
    pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso_desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    ASSERT_HRESULT_SUCCEEDED(dev->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso)));

    constexpr std::uint32_t kTexSize = 32;
    constexpr std::uint32_t kOutSize = 64;
    constexpr std::uint32_t kPitch = 256;

    auto src_tex = *rt->gpu_memory().create_texture_2d(GpuTexture2DDesc{
        .width = kTexSize, .height = kTexSize, .dxgi_format = DXGI_FORMAT_R8G8B8A8_UNORM});
    auto rtv_tex = *rt->gpu_memory().create_texture_2d(GpuTexture2DDesc{
        .width = kOutSize, .height = kOutSize, .dxgi_format = DXGI_FORMAT_R8G8B8A8_UNORM, .allow_render_target = true});
    auto rb_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{kPitch * kOutSize}, .domain = GpuHeapDomain::Readback, .use_placed_suballocation = false});

    // Solid white (255,255,255,255) 32x32 texture -> tinted by (1.0, 0.0, 1.0, 1.0) => magenta 0xFFFF00FF!
    auto slice = *rt->gpu_memory().allocate_upload_slice(kPitch * kTexSize, 512);
    std::memset(slice.mapped_cpu_ptr, 0xFF, kPitch * kTexSize);

    auto cpu_srv = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    auto cpu_smp = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Sampler);
    auto cpu_rtv = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_d{};
    srv_d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv_d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv_d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_d.Texture2D.MipLevels = 1;
    ASSERT_TRUE(rt->descriptors().create_texture2d_srv(
        cpu_srv, rt->gpu_memory().native_resource(src_tex), srv_d).has_value());

    D3D12_SAMPLER_DESC smp_d{};
    smp_d.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    smp_d.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp_d.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp_d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ASSERT_TRUE(rt->descriptors().create_sampler(cpu_smp, smp_d).has_value());
    ASSERT_TRUE(rt->descriptors().create_rtv(cpu_rtv, rt->gpu_memory().native_resource(rtv_tex)).has_value());

    const std::uint64_t next_epoch = rt->direct_queue().last_submitted_epoch() + 1ULL;
    const std::array<FenceDependency, 1> dep{{{rt->direct_queue().domain_id(), next_epoch}}};
    const std::array<CpuDescriptorHandle, 1> srv_arr{cpu_srv};
    const std::array<CpuDescriptorHandle, 1> smp_arr{cpu_smp};
    auto gpu_srv = *rt->descriptors().publish_transient_table(DescriptorHeapKind::CbvSrvUav, srv_arr, dep);
    auto gpu_smp = *rt->descriptors().publish_transient_table(DescriptorHeapKind::Sampler, smp_arr, dep);

    auto lease = *rt->command_pool().acquire_context(GpuQueueType::Direct);
    auto& rec = lease.recorder();
    ID3D12Resource* src_res = rt->gpu_memory().native_resource(src_tex);
    ID3D12Resource* rtv_res = rt->gpu_memory().native_resource(rtv_tex);
    ID3D12Resource* rb_res = rt->gpu_memory().native_resource(rb_buf);

    // rtv_res starts in RenderTarget; src_res starts in Common
    rec.transition_resource(src_res, GpuResourceState::Common, GpuResourceState::CopyDest);
    rec.flush_barriers();

    D3D12_TEXTURE_COPY_LOCATION copy_dst{src_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION copy_src{slice.upload_resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    copy_src.PlacedFootprint.Offset = slice.offset;
    copy_src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kTexSize, kTexSize, 1, kPitch};
    rec.copy_texture_region(copy_dst, 0, 0, 0, copy_src);

    rec.transition_resource(src_res, GpuResourceState::CopyDest, GpuResourceState::PixelShaderResource);
    rec.flush_barriers();

    const auto d3d_rtv = *rt->descriptors().resolve_cpu_handle(cpu_rtv);
    rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>(&d3d_rtv, 1), nullptr);
    rec.set_viewport_and_scissor(
        D3D12_VIEWPORT{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f},
        D3D12_RECT{0, 0, 64, 64});
    ID3D12DescriptorHeap* heaps[2]{
        rt->descriptors().native_shader_visible_cbv_srv_uav_heap(),
        rt->descriptors().native_shader_visible_sampler_heap()};
    rec.set_descriptor_heaps(heaps);
    rec.set_graphics_pipeline(root_sig.Get(), pso.Get());
    const float tint[4]{1.0f, 0.0f, 1.0f, 1.0f};
    rec.set_graphics_root_32bit_constants(0, 4, tint);
    rec.set_graphics_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{gpu_srv.gpu_handle_ptr});
    rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu_smp.gpu_handle_ptr});
    rec.draw_instanced(6, 1);

    rec.transition_resource(rtv_res, GpuResourceState::RenderTarget, GpuResourceState::CopySource);
    rec.flush_barriers();
    D3D12_TEXTURE_COPY_LOCATION rb_dst{rb_res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rb_dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kOutSize, kOutSize, 1, kPitch};
    D3D12_TEXTURE_COPY_LOCATION rb_src{rtv_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    rec.copy_texture_region(rb_dst, 0, 0, 0, rb_src);

    auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->direct_queue());
    rt->gpu_memory().seal_upload_slice(slice.slice_token, dep);
    ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(ticket.epoch).has_value());

    const auto* pixels = rt->gpu_memory().query_resource(rb_buf)->mapped_cpu_ptr;
    std::uint32_t center = 0;
    std::memcpy(&center, pixels + 32U * kPitch + 32U * 4U, sizeof(center));
    EXPECT_EQ(center, 0xFFFF00FFU);

    ASSERT_TRUE(rt->descriptors().free_cpu_descriptor(cpu_srv).has_value());
    ASSERT_TRUE(rt->descriptors().free_cpu_descriptor(cpu_smp).has_value());
    ASSERT_TRUE(rt->descriptors().free_cpu_descriptor(cpu_rtv).has_value());
    ASSERT_TRUE(rt->gpu_memory().retire_resource(src_tex, dep).has_value());
    ASSERT_TRUE(rt->gpu_memory().retire_resource(rtv_tex, dep).has_value());
    ASSERT_TRUE(rt->gpu_memory().retire_resource(rb_buf, dep).has_value());
    ASSERT_TRUE(rt->wait_for_gpu_idle().has_value());
    const auto iq_errs = rt->device().drain_info_queue_messages();
    EXPECT_EQ(rt->device().info_queue_error_count(), 0ULL)
        << (iq_errs.empty() ? std::string{} : iq_errs.front());
    pso.Reset();
    root_sig.Reset();
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0ULL);
}

}  // namespace
