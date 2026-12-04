// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstdint>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/error.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/differential_validator.hpp"
#include "pz/graphics/format_compatibility.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/shader_translation.hpp"

namespace pz::m8::tests {
namespace {

TEST(M8FormatsAndDifferentialTest, FormatSupportSwizzlesBlockFootprintAndRejections) {
    auto& diag = core::CompatibilityDiagnostics::instance();
    diag.clear();

    // Supported BC1-BC7 + HDR + Typeless Depth
    for (const auto fmt : {
             graphics::GuestTextureFormat::RGBA8_UNORM,
             graphics::GuestTextureFormat::RGBA16_FLOAT,
             graphics::GuestTextureFormat::R10G10B10A2_UNORM,
             graphics::GuestTextureFormat::R11G11B10_FLOAT,
             graphics::GuestTextureFormat::BC1_UNORM,
             graphics::GuestTextureFormat::BC3_UNORM,
             graphics::GuestTextureFormat::BC4_UNORM,
             graphics::GuestTextureFormat::BC5_UNORM,
             graphics::GuestTextureFormat::BC6H_UF16,
             graphics::GuestTextureFormat::BC7_UNORM,
             graphics::GuestTextureFormat::R32_TYPELESS,
             graphics::GuestTextureFormat::R24G8_TYPELESS,
         }) {
        EXPECT_TRUE(graphics::validate_texture_format_and_layout(
            fmt, graphics::GuestTextureLayout::LinearOrStandardTile, 64u, 64u).has_value());
    }

    // BC1 64x64 4x4 block footprint & 256-byte row-pitch alignment
    const auto bc1_fp = graphics::compute_texture_footprint(
        graphics::GuestTextureFormat::BC1_UNORM, 64u, 64u);
    ASSERT_TRUE(bc1_fp.has_value()) << bc1_fp.error().message;
    EXPECT_EQ(bc1_fp->blocks_x, 16u);
    EXPECT_EQ(bc1_fp->blocks_y, 16u);
    EXPECT_EQ(bc1_fp->aligned_row_pitch % 256u, 0u);

    // Deterministic rejections for planar video & undocumented console tiling
    EXPECT_FALSE(graphics::validate_texture_format_and_layout(
        graphics::GuestTextureFormat::NV12_UNSUPPORTED,
        graphics::GuestTextureLayout::LinearOrStandardTile, 64u, 64u).has_value());
    EXPECT_FALSE(graphics::validate_texture_format_and_layout(
        graphics::GuestTextureFormat::RGBA8_UNORM,
        graphics::GuestTextureLayout::ConsoleTiledUnsupported, 64u, 64u).has_value());
    EXPECT_GE(diag.category_count(core::DiagnosticCategory::UnsupportedResourceFormatOrLayout), 2u);

    // 4-channel swizzle encoding + DescriptorSystem extended views
    EXPECT_EQ(graphics::ShaderChannelSwizzle::identity().encode_d3d12_mapping(), 0x1688u);
    EXPECT_NE(graphics::ShaderChannelSwizzle::bgr1().encode_d3d12_mapping(), 0x1688u);

    auto rt = *graphics::GraphicsRuntime::create({});
    auto tex = *rt->gpu_memory().create_texture_2d(graphics::GpuTexture2DDesc{
        .width = 16, .height = 16, .dxgi_format = 28u, .mip_levels = 1, .array_size = 2,
    });
    auto buf = *rt->gpu_memory().create_buffer(graphics::GpuBufferDesc{
        .size = core::ByteSize{256}, .allow_uav = true,
    });

    auto srv_swz = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
    auto srv_arr = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
    auto uav_raw = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
    ASSERT_TRUE(rt->descriptors().create_texture2d_srv_ex(
        srv_swz, rt->gpu_memory().native_resource(tex),
        graphics::GuestTextureFormat::RGBA8_UNORM, graphics::ShaderChannelSwizzle::bgr1()).has_value());
    ASSERT_TRUE(rt->descriptors().create_texture2d_array_srv(
        srv_arr, rt->gpu_memory().native_resource(tex),
        graphics::GuestTextureFormat::RGBA8_UNORM, 0u, 2u).has_value());
    ASSERT_TRUE(rt->descriptors().create_byte_address_buffer_uav(
        uav_raw, rt->gpu_memory().native_resource(buf), 0u, 64u).has_value());

    EXPECT_TRUE(rt->descriptors().free_cpu_descriptor(srv_swz).has_value());
    EXPECT_TRUE(rt->descriptors().free_cpu_descriptor(srv_arr).has_value());
    EXPECT_TRUE(rt->descriptors().free_cpu_descriptor(uav_raw).has_value());
    EXPECT_TRUE(rt->gpu_memory().retire_resource(tex, {}).has_value());
    EXPECT_TRUE(rt->gpu_memory().retire_resource(buf, {}).has_value());
    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

TEST(M8FormatsAndDifferentialTest, DifferentialGuestPzshVsNativeD3d12AllSixPassesZeroFallbacks) {
    auto rt_res = graphics::GraphicsRuntime::create({});
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    auto translator_res = graphics::ShaderTranslator::create();
    ASSERT_TRUE(translator_res.has_value()) << translator_res.error().message;
    auto translator = std::move(*translator_res);

    const auto report_res = graphics::DifferentialRenderValidator::run_full_suite(
        *rt, *translator, 128u, 128u, true);
    ASSERT_TRUE(report_res.has_value()) << report_res.error().message;
    const auto& report = *report_res;

    EXPECT_TRUE(report.all_passed);
    EXPECT_EQ(report.total_fallback_substitutions, 0u);
    EXPECT_GE(report.passes.size(), 6u);
    for (const auto& pass : report.passes) {
        EXPECT_TRUE(pass.passed) << pass.pass_name << ": " << pass.error_message;
        EXPECT_EQ(pass.mismatched_pixels_over_1_ulp, 0u) << pass.pass_name;
        EXPECT_LE(pass.max_channel_diff, 1u) << pass.pass_name;
        EXPECT_EQ(pass.fallback_substitutions, 0u) << pass.pass_name;
    }

    EXPECT_FALSE(report.guest_rgba_image.empty());
    EXPECT_EQ(report.guest_rgba_image.size(), report.native_rgba_image.size());
    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

}  // namespace
}  // namespace pz::m8::tests
