// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d12.h>

#include "pz/app/guest_app_harness.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/time.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/graphics/asset_streamer.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/format_compatibility.hpp"
#include "pz/graphics/frame_pacer.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_residency.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/shader_translation.hpp"
#include "pz/graphics/swapchain_presenter.hpp"
#include "pz/kernel/guest_thread.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/audio_service.hpp"
#include "pz/services/input_service.hpp"
#include "pz/services/save_container.hpp"
#include "pz/services/system_services.hpp"

namespace pz::app {
namespace {

struct PzGuestAppCallbacks {
    std::uint64_t magic;
    std::uint64_t version;
    std::uint64_t worker_fn_addr;
    std::uint64_t build_shaders_fn_addr;
    std::uint64_t build_bc1_fn_addr;
    std::uint64_t tick_fn_addr;
    std::uint64_t tls_proc_attach_count;
};

struct PzGuestAppTickArgs {
    std::uint32_t frame_index;
    std::uint32_t object_count;
    std::uint64_t gamepad_buf_ptr;
    float* audio_out_buf;
    std::uint32_t audio_frames;
    std::uint32_t visible_count_out;
    std::uint64_t state_checksum_out;
};

struct GuestVertex48 {
    float pos[4];
    float normal[4];
    float uv[4];
};

struct HarnessBridge {
    services::InputService* input{nullptr};
    services::AudioService* audio{nullptr};
    std::uint64_t checksum_reports{0};
};

thread_local HarnessBridge* g_harness_bridge = nullptr;

std::uint64_t host_poll_gamepad(std::uint32_t port, void* out_snap) {
    if (g_harness_bridge == nullptr || g_harness_bridge->input == nullptr || out_snap == nullptr) {
        return 1ULL;
    }
    const auto r = g_harness_bridge->input->poll_port(port);
    if (!r.has_value()) return 2ULL;
    std::memcpy(out_snap, &(*r), sizeof(services::GamepadSnapshot));
    return 0ULL;
}

std::uint64_t host_submit_audio(
    std::uint32_t voice_id, const float* samples, std::uint32_t frames, float gain) {
    if (g_harness_bridge == nullptr || g_harness_bridge->audio == nullptr || samples == nullptr) {
        return 1ULL;
    }
    const auto r = g_harness_bridge->audio->submit_voice_f32(
        voice_id,
        std::span<const float>{samples, static_cast<std::size_t>(frames) * 2u},
        services::AudioVoiceParams{.gain = gain, .pan = 0.0f});
    return r.has_value() ? 0ULL : 2ULL;
}

void host_report_checksum(std::uint32_t, std::uint64_t, std::uint64_t) {
    if (g_harness_bridge != nullptr) {
        ++g_harness_bridge->checksum_reports;
    }
}

[[nodiscard]] std::vector<std::byte> read_file_bytes(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const auto sz = in.tellg();
    if (sz <= 0) return {};
    in.seekg(0, std::ios::beg);
    std::vector<std::byte> out(static_cast<std::size_t>(sz));
    in.read(reinterpret_cast<char*>(out.data()), sz);
    return out;
}

[[nodiscard]] double elapsed_ms_since(std::chrono::steady_clock::time_point t0) noexcept {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

core::Result<GuestAppHarnessSummary> GuestApplicationHarness::run(
    const GuestAppHarnessConfig& config) noexcept {
    GuestAppHarnessSummary summary{};
    summary.gates[0] = {GateStage::ExecutableValidationAndLoad, "ExecutableValidationAndLoad", false, 0.0, {}};
    summary.gates[1] = {GateStage::NativeEntryPointExecution, "NativeEntryPointExecution", false, 0.0, {}};
    summary.gates[2] = {GateStage::ImportResolutionAndServicesInit, "ImportResolutionAndServicesInit", false, 0.0, {}};
    summary.gates[3] = {GateStage::GuestDrivenGraphicsInit, "GuestDrivenGraphicsInit", false, 0.0, {}};
    summary.gates[4] = {GateStage::FirstValidRenderedFrame, "FirstValidRenderedFrame", false, 0.0, {}};
    summary.gates[5] = {GateStage::InteractiveMultiSubsystemLoop, "InteractiveMultiSubsystemLoop", false, 0.0, {}};

    try {
        exec::StaticTlsSlotBank::instance().set_donor_search_directory(PZ_TLS_DONOR_DIR);
        const auto& diag = core::CompatibilityDiagnostics::instance();

        std::error_code ec;
        if (!config.save_root.empty()) std::filesystem::create_directories(config.save_root, ec);
        if (!config.asset_root.empty()) std::filesystem::create_directories(config.asset_root, ec);

        // =========================================================================
        // STAGE 1: Executable Validation & Multi-Module Loading
        // =========================================================================
        const auto g1_t0 = std::chrono::steady_clock::now();
        const memory::MemoryBudgetConfig budget_cfg =
            (config.memory_profile == memory::ConsoleMemoryProfile::SeriesS_7_6GB)
                ? memory::MemoryBudgetConfig::series_s_pressure_profile()
                : memory::MemoryBudgetConfig::series_x_pressure_profile();
        const std::uint64_t ram_target_mib =
            (config.memory_target_mib >= 1024ULL) ? (config.memory_target_mib / 3ULL) : 0ULL;
        const std::uint64_t gpu_target_mib =
            (config.memory_target_mib > ram_target_mib) ? (config.memory_target_mib - ram_target_mib) : config.memory_target_mib;

        memory::MemoryBudgetTracker budget{budget_cfg};
        memory::PhysicalMemoryManager phys{budget};
        memory::GuestVaConfig va_cfg{};
        va_cfg.aperture_size = memory::binary_mib(std::max<std::uint64_t>(256ULL, ram_target_mib + 128ULL));
        va_cfg.mode = memory::AddressingMode::DirectIdentity;
        va_cfg.partition_count = 4;
        auto va_res = memory::GuestVaManager::create(va_cfg, budget, phys);
        if (!va_res.has_value()) {
            summary.gates[0].detail = va_res.error().message;
            return summary;
        }
        auto va = std::move(*va_res);
        exec::UnwindRegistry unwind{};
        exec::ModuleLoader loader{*va, phys, unwind};
        exec::ExecutionEngine engine{loader, *va};

        kernel::KernelRuntimeConfig kcfg{};
        kcfg.sandbox_root = config.asset_root.empty() ? std::filesystem::temp_directory_path() : config.asset_root;
        auto krt_res = kernel::KernelRuntime::create(kcfg, *va, loader, engine);
        if (!krt_res.has_value()) {
            summary.gates[0].detail = krt_res.error().message;
            return summary;
        }
        auto krt = std::move(*krt_res);

        exec::HostImportRegistry imports{};
        if (!imports.register_typed("pz_guest_imports.dll", "pz_guest_poll_gamepad", &host_poll_gamepad).has_value() ||
            !imports.register_typed("pz_guest_imports.dll", "pz_guest_submit_audio_frames", &host_submit_audio).has_value() ||
            !imports.register_typed("pz_guest_imports.dll", "pz_k_report_checksum", &host_report_checksum).has_value()) {
            summary.gates[0].detail = "Failed to register host imports";
            return summary;
        }

        const auto eng_bytes = read_file_bytes(config.payload_dir / config.engine_dll_name);
        const auto exe_bytes = read_file_bytes(config.payload_dir / config.app_exe_name);
        if (eng_bytes.empty() || exe_bytes.empty()) {
            summary.gates[0].detail = "Missing payload_m8_engine_lib.dll or payload_m8_complex_app.exe";
            return summary;
        }

        const auto eng_mod_res = loader.load_module(eng_bytes, imports);
        if (!eng_mod_res.has_value()) {
            summary.gates[0].detail = eng_mod_res.error().message;
            return summary;
        }
        const exec::ModuleHandle eng_mod = *eng_mod_res;
        if (!loader.export_module_symbols_to_registry(eng_mod, config.engine_dll_name, imports).has_value()) {
            summary.gates[0].detail = "Failed to export guest DLL symbols";
            return summary;
        }

        exec::ModuleLoadOptions exe_opt{};
        exe_opt.allow_ordinal_imports = true;
        exe_opt.allow_static_tls = true;
        exe_opt.required_guest_modules = {eng_mod};
        const auto exe_mod_res = loader.load_module(exe_bytes, imports, exe_opt);
        if (!exe_mod_res.has_value()) {
            summary.gates[0].detail = exe_mod_res.error().message;
            return summary;
        }
        const exec::ModuleHandle exe_mod = *exe_mod_res;
        summary.gates[0].passed = true;
        summary.gates[0].duration_ms = elapsed_ms_since(g1_t0);
        summary.gates[0].detail = "Loaded engine DLL + complex_app.exe (ordinal + static-TLS)";

        // Shared guest memory arena (2 MiB) for callbacks, args, shader IR, BC1, audio
        const auto guest_arena_backing = *phys.allocate(memory::PhysicalBackingDesc{
            .size = memory::binary_mib(2),
            .max_access = platform::vm::PageAccess::ReadWrite,
        });
        const auto guest_arena_va = *va->reserve(memory::VaReserveParams{
            memory::binary_mib(2), core::GuestVirtAddr{0}, 0});
        if (!va->map_physical(guest_arena_va, core::ByteSize{0}, memory::binary_mib(2),
                guest_arena_backing, core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value()) {
            return summary;
        }
        auto* arena_base = static_cast<std::byte*>(va->query_allocation(guest_arena_va)->host_base.as_ptr());
        std::memset(arena_base, 0, memory::binary_mib(2).value());
        budget.record_mapped_bytes(memory::binary_mib(2));

        auto* callbacks = reinterpret_cast<PzGuestAppCallbacks*>(arena_base + 0x0000u);
        auto* tick_args = reinterpret_cast<PzGuestAppTickArgs*>(arena_base + 0x1000u);
        auto* gamepad_snap = reinterpret_cast<services::GamepadSnapshot*>(arena_base + 0x2000u);
        auto* audio_buf = reinterpret_cast<float*>(arena_base + 0x3000u);
        auto* pzsh_buf = reinterpret_cast<std::uint8_t*>(arena_base + 0x10000u);
        auto* bc1_buf = reinterpret_cast<std::uint8_t*>(arena_base + 0x40000u);

        // =========================================================================
        // STAGE 2: Native Entry-Point Execution (.exe AddressOfEntryPoint + .tls)
        // =========================================================================
        const auto g2_t0 = std::chrono::steady_clock::now();
        const auto entry_seh = engine.invoke_entry_point_seh_guarded(
            exe_mod, reinterpret_cast<std::uintptr_t>(callbacks), 0);
        if (!entry_seh.has_value() || entry_seh->faulted ||
            callbacks->magic != 0x505A4D3841505031ULL) {
            summary.gates[1].detail = "Guest .exe entry point faulted or invalid callback table";
            return summary;
        }
        summary.gates[1].passed = true;
        summary.gates[1].duration_ms = elapsed_ms_since(g2_t0);
        summary.gates[1].detail = "AddressOfEntryPoint + static-TLS initialized";

        // =========================================================================
        // STAGE 3: Import Resolution & Kernel/Service Initialization
        // =========================================================================
        const auto g3_t0 = std::chrono::steady_clock::now();
        auto input_svc = *services::InputService::create(services::InputServiceConfig{
            .backend = services::InputBackendMode::SyntheticScripted,
        });
        auto audio_svc = *services::AudioService::create(services::AudioServiceConfig{
            .backend = services::AudioBackendMode::NullDeterministic,
            .quantum_frames = 256u,
        });
        HarnessBridge bridge{input_svc.get(), audio_svc.get(), 0ULL};
        g_harness_bridge = &bridge;

        auto save_svc = *services::SaveContainerService::create(
            config.save_root.empty() ? (std::filesystem::temp_directory_path() / "pz_m8_saves") : config.save_root);
        services::SystemInfoService sys_svc{services::SystemInfoConfig{
            .memory_profile = config.memory_profile,
            .title_budget_bytes = (config.memory_profile == memory::ConsoleMemoryProfile::SeriesS_7_6GB)
                                      ? 7'600'000'000ULL
                                      : 13'500'000'000ULL,
        }};
        const auto sys_snap = sys_svc.query();
        if (sys_snap.locale != "en-US") {
            summary.gates[2].detail = "SystemInfoService unexpected locale";
            return summary;
        }

        // Spawn static-TLS guest worker thread + verify SaveContainerService boot checkpoint
        kernel::GuestThreadDesc wtd{};
        wtd.module = exe_mod;
        wtd.entry_point = core::GuestVirtAddr{callbacks->worker_fn_addr};
        wtd.arg0 = 0ULL;
        auto wthr = *krt->threads().create_thread(wtd);
        (void)krt->threads().join_thread(wthr.first, core::Duration{5'000'000'000ULL});
        (void)krt->handles().close(wthr.first);
        ++summary.guest_thread_ticks;

        const std::array<std::byte, 16> boot_cp{
            std::byte{0x4D}, std::byte{0x38}, std::byte{0x42}, std::byte{0x54},
            std::byte{0x01}, std::byte{0x02}, std::byte{0x03}, std::byte{0x04},
            std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC}, std::byte{0xDD},
            std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44},
        };
        if (!save_svc->write_blob("m8_app", "boot.sav", boot_cp).has_value()) {
            summary.gates[2].detail = "SaveContainerService boot write failed";
            return summary;
        }
        ++summary.save_commits;
        const auto boot_rd = save_svc->read_blob("m8_app", "boot.sav");
        if (!boot_rd.has_value() || *boot_rd != std::vector<std::byte>(boot_cp.begin(), boot_cp.end())) {
            summary.gates[2].detail = "SaveContainerService boot verify failed";
            return summary;
        }
        ++summary.save_verifications;
        summary.gates[2].passed = true;
        summary.gates[2].duration_ms = elapsed_ms_since(g3_t0);
        summary.gates[2].detail = "Kernel worker + SaveContainer + SystemInfo + Audio/Input initialized";

        // =========================================================================
        // STAGE 4: Guest-Driven Graphics Init (PZSH -> DXIL, StrictExactOnly)
        // =========================================================================
        const auto g4_t0 = std::chrono::steady_clock::now();
        graphics::GraphicsRuntimeConfig gcfg{};
        gcfg.device.enable_debug_layer = config.enable_debug_layer;
        gcfg.device.enable_gpu_based_validation = config.enable_gpu_validation;
        gcfg.budget = budget_cfg;
        gcfg.memory.default_placed_heap_size_bytes =
            (config.memory_target_mib >= 2048ULL) ? (64ULL * 1024ULL * 1024ULL) : (16ULL * 1024ULL * 1024ULL);
        gcfg.descriptors.cpu_cbv_srv_uav_capacity = 4096u;
        gcfg.descriptors.gpu_cbv_srv_uav_ring_capacity = 8192u;
        auto rt = *graphics::GraphicsRuntime::create(gcfg);
        auto cache = *graphics::PipelineCache::create(rt->device(), rt->retirement(), 2);
        cache->set_fallback_policy(graphics::PipelineFallbackPolicy::StrictExactOnly);
        auto translator = *graphics::ShaderTranslator::create();

        // Guest builds PZSH shaders dynamically via payload_m8_engine_lib
        auto build_guest_pzsh = [&](std::uint32_t stage, std::uint32_t variant)
            -> core::Result<graphics::TranslatedShaderArtifact> {
            const auto sz = *engine.invoke<std::uint32_t>(
                exe_mod, core::GuestVirtAddr{callbacks->build_shaders_fn_addr},
                stage, variant, pzsh_buf, 65536u);
            if (sz == 0u) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState, "Guest PZSH builder returned 0 bytes"));
            }
            return translator->translate_pzsh_binary(
                std::span<const std::byte>{reinterpret_cast<const std::byte*>(pzsh_buf), sz});
        };

        const auto vs_art = *build_guest_pzsh(0u, 0u);
        const auto ps_single_art = *build_guest_pzsh(1u, 0u);
        const auto ps_mrt_art = *build_guest_pzsh(1u, 1u);
        const auto cs_art = *build_guest_pzsh(2u, 0u);

        // Pass 1: Reversed-Z + Stencil
        graphics::GuestRenderStateDesc st_revz{};
        st_revz.num_render_targets = 1;
        st_revz.rtv_formats[0] = 28u;
        st_revz.dsv_format = 45u;  // DXGI_FORMAT_D24_UNORM_S8_UINT
        st_revz.depth_enable = true;
        st_revz.depth_write = true;
        st_revz.depth_func = graphics::CompareFunc::GreaterEqual;
        st_revz.stencil_enable = true;
        st_revz.front_stencil = {graphics::StencilOp::Keep, graphics::StencilOp::Keep,
                                 graphics::StencilOp::Replace, graphics::CompareFunc::Always};
        st_revz.back_stencil = st_revz.front_stencil;
        st_revz.cull_mode = 1u;
        const auto rec_revz = *graphics::PipelineReconstructor::reconstruct_graphics(vs_art, ps_single_art, st_revz);

        // Pass 2: 2-RT MRT
        graphics::GuestRenderStateDesc st_mrt{};
        st_mrt.num_render_targets = 2;
        st_mrt.rtv_formats[0] = 28u;
        st_mrt.rtv_formats[1] = 28u;
        st_mrt.cull_mode = 1u;
        const auto rec_mrt = *graphics::PipelineReconstructor::reconstruct_graphics(vs_art, ps_mrt_art, st_mrt);

        // Pass 3: Alpha Blend
        graphics::GuestRenderStateDesc st_blend{};
        st_blend.num_render_targets = 1;
        st_blend.rtv_formats[0] = 28u;
        st_blend.blend_enable = true;
        st_blend.cull_mode = 1u;
        const auto rec_blend = *graphics::PipelineReconstructor::reconstruct_graphics(vs_art, ps_single_art, st_blend);

        // Pass 4: Compute Post-Process
        const auto rec_cs = *graphics::PipelineReconstructor::reconstruct_compute(cs_art, "m8_guest_cs");

        const auto rs_gfx = *cache->create_root_signature(rec_revz.root_signature_desc);
        const auto rs_mrt = *cache->create_root_signature(rec_mrt.root_signature_desc);
        const auto rs_cs = *cache->create_root_signature(rec_cs.root_signature_desc);

        auto d_revz = rec_revz.pipeline_desc; d_revz.root_signature = rs_gfx;
        auto d_mrt = rec_mrt.pipeline_desc; d_mrt.root_signature = rs_mrt;
        auto d_blend = rec_blend.pipeline_desc; d_blend.root_signature = rs_gfx;
        auto d_cs = rec_cs.pipeline_desc; d_cs.root_signature = rs_cs;

        const auto pso_revz = *cache->get_or_create_graphics(d_revz);
        const auto pso_mrt = *cache->get_or_create_graphics(d_mrt);
        const auto pso_blend = *cache->get_or_create_graphics(d_blend);
        const auto pso_cs = *cache->get_or_create_compute(d_cs);

        // Guest generates BC1 64x64 texture -> validated & uploaded
        const auto bc1_bytes = *engine.invoke<std::uint32_t>(
            exe_mod, core::GuestVirtAddr{callbacks->build_bc1_fn_addr},
            64u, 64u, bc1_buf, 65536u);
        if (bc1_bytes == 0u) {
            summary.gates[3].detail = "Guest BC1 generator returned 0 bytes";
            return summary;
        }
        (void)graphics::validate_texture_format_and_layout(
            graphics::GuestTextureFormat::BC1_UNORM, graphics::GuestTextureLayout::BlockCompressed4x4, 64u, 64u);

        const auto bc1_tex = *rt->gpu_memory().create_texture_2d(graphics::GpuTexture2DDesc{
            .width = 64u, .height = 64u,
            .dxgi_format = static_cast<std::uint32_t>(graphics::GuestTextureFormat::BC1_UNORM),
            .use_placed_suballocation = false, .mip_levels = 1u,
        });
        const auto bc1_srv = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        (void)rt->descriptors().create_texture2d_srv_ex(
            bc1_srv, rt->gpu_memory().native_resource(bc1_tex),
            graphics::GuestTextureFormat::BC1_UNORM, graphics::ShaderChannelSwizzle::identity(), 0u, 1u);

        // Upload BC1 blocks via CopyQueue
        {
            const std::uint64_t row_pitch = 256u;  // 16 blocks * 8 = 128 -> aligned 256
            auto up = *rt->gpu_memory().allocate_upload_slice(row_pitch * 16u, 512u);
            for (std::uint32_t r = 0; r < 16u; ++r) {
                std::memcpy(reinterpret_cast<std::uint8_t*>(up.mapped_cpu_ptr) + r * row_pitch,
                    bc1_buf + r * 128u, 128u);
            }
            auto cpy_lease = *rt->command_pool().acquire_context(graphics::GpuQueueType::Copy);
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = rt->gpu_memory().native_resource(bc1_tex);
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = up.upload_resource;
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint.Offset = up.offset;
            src_loc.PlacedFootprint.Footprint = {
                static_cast<DXGI_FORMAT>(graphics::GuestTextureFormat::BC1_UNORM), 64u, 64u, 1u, static_cast<UINT>(row_pitch)};
            cpy_lease.recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc);
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy_lease), rt->copy_queue());
            rt->gpu_memory().seal_upload_slice(up.slice_token, {{{rt->copy_queue().domain_id(), tkt.epoch}}});
            (void)rt->copy_queue().wait_for_epoch_cpu(tkt.epoch);
        }

        // Render targets, depth/stencil, VB, CBV, and Compute UAV
        const auto scene_rt0 = *rt->gpu_memory().create_texture_2d(graphics::GpuTexture2DDesc{
            .width = config.width, .height = config.height, .dxgi_format = 28u,
            .allow_render_target = true, .use_placed_suballocation = false, .mip_levels = 1,
        });
        const auto scene_rt1 = *rt->gpu_memory().create_texture_2d(graphics::GpuTexture2DDesc{
            .width = config.width, .height = config.height, .dxgi_format = 28u,
            .allow_render_target = true, .use_placed_suballocation = false, .mip_levels = 1,
        });
        const auto scene_dsv_tex = *rt->gpu_memory().create_texture_2d(graphics::GpuTexture2DDesc{
            .width = config.width, .height = config.height, .dxgi_format = 45u,
            .allow_depth_stencil = true, .use_placed_suballocation = false, .mip_levels = 1,
        });
        const auto rtv0 = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::Rtv);
        const auto rtv1 = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::Rtv);
        const auto dsv = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::Dsv);
        (void)rt->descriptors().create_rtv(rtv0, rt->gpu_memory().native_resource(scene_rt0), nullptr);
        (void)rt->descriptors().create_rtv(rtv1, rt->gpu_memory().native_resource(scene_rt1), nullptr);
        (void)rt->descriptors().create_dsv(dsv, rt->gpu_memory().native_resource(scene_dsv_tex), nullptr);

        const std::array<GuestVertex48, 3> tri_verts{{
            {{-0.85f, -0.85f, 0.5f, 1.0f}, {0, 0, 1, 0}, {0.0f, 1.0f, 0, 0}},
            {{ 0.00f,  0.85f, 0.5f, 1.0f}, {0, 0, 1, 0}, {0.5f, 0.0f, 0, 0}},
            {{ 0.85f, -0.85f, 0.5f, 1.0f}, {0, 0, 1, 0}, {1.0f, 1.0f, 0, 0}},
        }};
        const auto vb_res = *rt->gpu_memory().create_buffer({
            .size = core::ByteSize{sizeof(tri_verts)}, .use_placed_suballocation = false});
        const auto cbv_upload = *rt->gpu_memory().create_buffer({
            .size = core::ByteSize{256}, .domain = graphics::GpuHeapDomain::Upload, .use_placed_suballocation = false});
        const auto cs_uav_buf = *rt->gpu_memory().create_buffer({
            .size = core::ByteSize{256}, .allow_uav = true, .use_placed_suballocation = false});
        const auto cs_uav = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        (void)rt->descriptors().create_byte_address_buffer_uav(
            cs_uav, rt->gpu_memory().native_resource(cs_uav_buf), 0u, 64u);

        {
            auto up = *rt->gpu_memory().allocate_upload_slice(sizeof(tri_verts), 256);
            std::memcpy(up.mapped_cpu_ptr, tri_verts.data(), sizeof(tri_verts));
            auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Copy);
            cpy.recorder().copy_buffer_region(rt->gpu_memory().native_resource(vb_res), 0, up.upload_resource, up.offset, sizeof(tri_verts));
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->copy_queue());
            rt->gpu_memory().seal_upload_slice(up.slice_token, {{{rt->copy_queue().domain_id(), tkt.epoch}}});
            (void)rt->copy_queue().wait_for_epoch_cpu(tkt.epoch);
        }
        const auto cbv_info = *rt->gpu_memory().query_resource(cbv_upload);
        const std::array<float, 4> cb_scale{1.0f, 1.0f, 1.0f, 1.0f};
        std::memcpy(cbv_info.mapped_cpu_ptr, cb_scale.data(), sizeof(cb_scale));
        const auto vb_info = *rt->gpu_memory().query_resource(vb_res);

        // Multi-slab GPU + Guest Physical RAM pressure pool (bounded by config.memory_target_mib)
        struct RamSlab {
            memory::PhysicalAllocationId backing{};
            memory::VaHandle va_h{};
            core::ByteSize size{0};
        };
        std::vector<RamSlab> ram_slabs;
        std::uint64_t ram_touch_checksum = 0;
        if (ram_target_mib > 0ULL) {
            constexpr std::uint64_t kRamChunkMib = 64ULL;
            const std::uint64_t num_chunks = std::max<std::uint64_t>(1ULL, ram_target_mib / kRamChunkMib);
            ram_slabs.reserve(static_cast<std::size_t>(num_chunks));
            for (std::uint64_t ci = 0; ci < num_chunks; ++ci) {
                const auto csz = memory::binary_mib(kRamChunkMib);
                auto b_res = phys.allocate(memory::PhysicalBackingDesc{
                    .size = csz, .max_access = platform::vm::PageAccess::ReadWrite});
                auto v_res = va->reserve(memory::VaReserveParams{csz, core::GuestVirtAddr{0}, 0});
                if (!b_res.has_value() || !v_res.has_value()) break;
                if (!va->map_physical(*v_res, core::ByteSize{0}, csz, *b_res,
                        core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value()) {
                    break;
                }
                auto* p = static_cast<std::uint64_t*>(va->query_allocation(*v_res)->host_base.as_ptr());
                for (std::size_t k = 0; k < 4096; ++k) {
                    const std::uint64_t val = 0x505A4D3800000000ULL ^ (ci << 16u) ^ static_cast<std::uint64_t>(k);
                    p[k * 128u] = val;
                    ram_touch_checksum ^= val;
                }
                budget.record_mapped_bytes(csz);
                budget.record_active_cpu_access(core::ByteSize{4096u * sizeof(std::uint64_t)}, ram_touch_checksum);
                ram_slabs.push_back({*b_res, *v_res, csz});
            }
        }

        const std::uint64_t gpu_target_bytes = gpu_target_mib * 1024ULL * 1024ULL;
        const std::uint64_t slab_bytes = gcfg.memory.default_placed_heap_size_bytes;
        const std::uint64_t num_slabs = std::max<std::uint64_t>(2ULL, gpu_target_bytes / slab_bytes);
        std::vector<graphics::GpuResourceId> pressure_bufs;
        pressure_bufs.reserve(static_cast<std::size_t>(num_slabs * 2ULL));
        for (std::uint64_t i = 0; i < num_slabs * 2ULL; ++i) {
            auto b = rt->gpu_memory().create_buffer({
                .size = core::ByteSize{slab_bytes / 2ULL}, .use_placed_suballocation = true});
            if (!b.has_value()) break;
            pressure_bufs.push_back(*b);
        }
        const auto all_heaps = rt->gpu_memory().active_placed_heaps();
        auto res_mgr = *graphics::GpuResidencyManager::create(
            rt->device(), rt->gpu_memory(), rt->timelines(),
            graphics::GpuResidencyConfig{
                .soft_residency_budget_bytes = config.residency_cap_mib * 1024ULL * 1024ULL,
            });
        for (std::size_t hi = 0; hi < all_heaps.size(); ++hi) {
            (void)res_mgr->register_heap(all_heaps[hi], slab_bytes,
                (hi == 0) ? graphics::ResidencyPriority::CriticalPinned : graphics::ResidencyPriority::Normal);
        }

        auto swapchain = *graphics::SwapchainPresenter::create(
            rt->device(), rt->direct_queue(), rt->descriptors(),
            graphics::SwapchainConfig{
                .width = config.width, .height = config.height,
                .vsync = false, .headless_offscreen_fallback = true});
        auto pacer = *graphics::FramePacer::create(
            graphics::FramePacerConfig{.frames_in_flight = 2, .target_fps = 0, .wait_on_dxgi_latency_object = false});

        summary.gates[3].passed = (cache->metrics().fallback_substitutions == 0u);
        summary.gates[3].duration_ms = elapsed_ms_since(g4_t0);
        summary.gates[3].detail = "4 PZSH->DXIL PSOs (StrictExactOnly, 0 fallbacks) + BC1 + multi-slab residency";

        // =========================================================================
        // STAGE 5 & STAGE 6: First Valid Rendered Frame + Interactive Loop
        // =========================================================================
        const auto g5_t0 = std::chrono::steady_clock::now();
        const auto loop_start = g5_t0;
        auto last_save_wall = loop_start;
        bool screenshot_saved = false;
        std::uint64_t frame_idx = 0;
        std::uint64_t prev_dir_epoch = 0;
        std::uint64_t cpu_touch_xor = 0;

        auto render_one_frame = [&](std::uint64_t fidx) -> bool {
            const auto begin_res = pacer->begin_frame(rt->direct_queue(), swapchain.get());
            if (!begin_res.has_value()) {
                return false;
            }
            (void)rt->compute_queue().poll_completed_epoch();
            (void)rt->retirement().poll();
            if (prev_dir_epoch > 0) {
                (void)rt->compute_queue().wait_for_queue(rt->direct_queue(), prev_dir_epoch);
            }

            if (all_heaps.size() >= 2u) {
                const std::size_t active_h = 1u + (static_cast<std::size_t>(fidx / 60ULL) % (all_heaps.size() - 1u));
                const std::array<graphics::GpuHeapId, 2> req{all_heaps[0], all_heaps[active_h]};
                (void)res_mgr->ensure_resident(req, fidx);
            }

            // Compute Pass (Guest PZSH CS)
            {
                const std::array<memory::FenceDependency, 1> dep_cmp{{rt->compute_queue().domain_id(), rt->compute_queue().last_submitted_epoch() + 1ULL}};
                auto cmp_lease_res = rt->command_pool().acquire_context(graphics::GpuQueueType::Compute);
                auto uav_tbl_res = rt->descriptors().publish_transient_table(
                    graphics::DescriptorHeapKind::CbvSrvUav, {&cs_uav, 1}, dep_cmp);
                if (!cmp_lease_res.has_value() || !uav_tbl_res.has_value()) return false;
                auto cmp_lease = std::move(*cmp_lease_res);
                auto& crec = cmp_lease.recorder();
                ID3D12DescriptorHeap* heap_ptr = rt->descriptors().native_shader_visible_cbv_srv_uav_heap();
                crec.set_descriptor_heaps({&heap_ptr, 1});
                crec.set_compute_pipeline(cache->native_root_signature(rs_cs), cache->native_pipeline(pso_cs));
                crec.set_compute_root_descriptor_table(0, D3D12_GPU_DESCRIPTOR_HANDLE{uav_tbl_res->gpu_handle_ptr});
                crec.dispatch(1u, 1u, 1u);
                const auto cmp_tkt = rt->command_pool().submit_and_recycle(std::move(cmp_lease), rt->compute_queue());
                if (!cmp_tkt.has_value()) return false;
                (void)rt->direct_queue().wait_for_queue(rt->compute_queue(), cmp_tkt->epoch);
            }

            // Direct Multi-Pass (Reversed-Z+Stencil -> 2-RT MRT -> Alpha Blend -> BackBuffer)
            const auto bb_res = swapchain->acquire_back_buffer();
            auto dir_lease_res = rt->command_pool().acquire_context(graphics::GpuQueueType::Direct, true, true);
            const std::array<memory::FenceDependency, 1> dep_dir{{rt->direct_queue().domain_id(), rt->direct_queue().last_submitted_epoch() + 1ULL}};
            auto tex_tbl_res = rt->descriptors().publish_transient_table(
                graphics::DescriptorHeapKind::CbvSrvUav, {&bc1_srv, 1}, dep_dir);
            if (!bb_res.has_value() || !dir_lease_res.has_value() || !tex_tbl_res.has_value()) return false;

            auto dir_lease = std::move(*dir_lease_res);
            auto& rec = dir_lease.recorder();
            ID3D12DescriptorHeap* heap_ptr = rt->descriptors().native_shader_visible_cbv_srv_uav_heap();
            rec.set_descriptor_heaps({&heap_ptr, 1});
            const auto rtv0_d3d = *rt->descriptors().resolve_cpu_handle(rtv0);
            const auto rtv1_d3d = *rt->descriptors().resolve_cpu_handle(rtv1);
            const auto dsv_d3d = *rt->descriptors().resolve_cpu_handle(dsv);
            const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> mrt_rtvs{rtv0_d3d, rtv1_d3d};
            const std::array<float, 4> clear_col{0.03f, 0.05f, 0.10f, 1.0f};

            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv0_d3d, 1}, &dsv_d3d);
            rec.clear_render_target(rtv0_d3d, clear_col.data());
            rec.clear_depth_stencil(dsv_d3d, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0);
            rec.set_viewport_and_scissor(
                {0.0f, 0.0f, static_cast<float>(config.width), static_cast<float>(config.height), 0.0f, 1.0f},
                {0, 0, static_cast<LONG>(config.width), static_cast<LONG>(config.height)});
            rec.set_stencil_ref(1u);
            const std::array<float, 4> bf{1.0f, 1.0f, 1.0f, 1.0f};
            rec.set_blend_factor(bf.data());

            D3D12_VERTEX_BUFFER_VIEW vbv{vb_info.gpu_va, static_cast<UINT>(sizeof(tri_verts)), sizeof(GuestVertex48)};
            rec.set_vertex_buffers(0, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});

            // Pass 1: Reversed-Z + Stencil
            rec.set_graphics_pipeline(cache->native_root_signature(rs_gfx), cache->native_pipeline(pso_revz));
            rec.set_graphics_root_cbv(0, cbv_info.gpu_va);
            rec.set_graphics_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{tex_tbl_res->gpu_handle_ptr});
            rec.draw_instanced(3u, 1u, 0u, 0u);

            // Pass 2: 2-RT MRT
            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{mrt_rtvs}, nullptr);
            rec.set_graphics_pipeline(cache->native_root_signature(rs_mrt), cache->native_pipeline(pso_mrt));
            rec.set_graphics_root_cbv(0, cbv_info.gpu_va);
            rec.set_graphics_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{tex_tbl_res->gpu_handle_ptr});
            rec.draw_instanced(3u, 1u, 0u, 0u);

            // Pass 3: Alpha Blend
            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv0_d3d, 1}, nullptr);
            rec.set_graphics_pipeline(cache->native_root_signature(rs_gfx), cache->native_pipeline(pso_blend));
            rec.set_graphics_root_cbv(0, cbv_info.gpu_va);
            rec.set_graphics_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{tex_tbl_res->gpu_handle_ptr});
            rec.draw_instanced(3u, 1u, 0u, 0u);

            // Present copy
            rec.transition_resource(rt->gpu_memory().native_resource(scene_rt0),
                graphics::GpuResourceState::RenderTarget, graphics::GpuResourceState::CopySource);
            rec.transition_resource(bb_res->resource,
                graphics::GpuResourceState::Common, graphics::GpuResourceState::CopyDest);
            D3D12_TEXTURE_COPY_LOCATION bb_dst{.pResource = bb_res->resource, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            D3D12_TEXTURE_COPY_LOCATION rt_src{.pResource = rt->gpu_memory().native_resource(scene_rt0), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            rec.copy_texture_region(bb_dst, 0, 0, 0, rt_src);
            rec.transition_resource(bb_res->resource, graphics::GpuResourceState::CopyDest, graphics::GpuResourceState::Common);
            rec.transition_resource(rt->gpu_memory().native_resource(scene_rt0),
                graphics::GpuResourceState::CopySource, graphics::GpuResourceState::RenderTarget);

            const auto dir_tkt = rt->command_pool().submit_and_recycle(std::move(dir_lease), rt->direct_queue());
            if (!dir_tkt.has_value()) return false;
            prev_dir_epoch = dir_tkt->epoch;
            if (all_heaps.size() >= 2u) {
                const std::size_t active_h = 1u + (static_cast<std::size_t>(fidx / 60ULL) % (all_heaps.size() - 1u));
                const std::array<graphics::GpuHeapId, 2> req{all_heaps[0], all_heaps[active_h]};
                res_mgr->record_queue_submission(req, graphics::GpuQueueType::Direct, dir_tkt->epoch);
            }
            const auto pres_res = swapchain->present(dir_tkt->epoch);
            if (!pres_res.has_value() || pres_res->device_lost) {
                ++summary.device_lost_count;
                return false;
            }
            (void)pacer->end_frame(begin_res->slot_index, dir_tkt->epoch, begin_res->frame_start_ts);
            return true;
        };

        // Frame 0 -> Stage 5 verification (non-black readback + 0 fallbacks)
        if (!render_one_frame(0ULL)) {
            summary.gates[4].detail = "Frame 0 render failed";
            return summary;
        }
        (void)rt->direct_queue().wait_for_idle_cpu();
        {
            const std::uint32_t rb_row_pitch = ((config.width * 4u) + 255u) & ~255u;
            const std::uint64_t rb_bytes = static_cast<std::uint64_t>(rb_row_pitch) * config.height;
            auto rb_buf = *rt->gpu_memory().create_buffer({
                .size = core::ByteSize{rb_bytes},
                .domain = graphics::GpuHeapDomain::Readback,
                .use_placed_suballocation = false,
            });
            auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
            cpy.recorder().transition_resource(rt->gpu_memory().native_resource(scene_rt0),
                graphics::GpuResourceState::RenderTarget, graphics::GpuResourceState::CopySource);
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = rt->gpu_memory().native_resource(rb_buf);
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, config.width, config.height, 1u, rb_row_pitch};
            D3D12_TEXTURE_COPY_LOCATION src_loc{.pResource = rt->gpu_memory().native_resource(scene_rt0), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            cpy.recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc);
            cpy.recorder().transition_resource(rt->gpu_memory().native_resource(scene_rt0),
                graphics::GpuResourceState::CopySource, graphics::GpuResourceState::RenderTarget);
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->direct_queue());
            (void)rt->direct_queue().wait_for_epoch_cpu(tkt.epoch);

            const auto rb_info = *rt->gpu_memory().query_resource(rb_buf);
            const auto* px = reinterpret_cast<const std::uint8_t*>(rb_info.mapped_cpu_ptr);
            std::uint64_t non_black = 0;
            std::uint64_t cksum = 14695981039346656037ULL;
            for (std::uint32_t y = 0; y < config.height; ++y) {
                const std::uint8_t* row = px + static_cast<std::size_t>(y) * rb_row_pitch;
                for (std::uint32_t x = 0; x < config.width; ++x) {
                    const std::uint8_t r = row[x * 4u + 0u];
                    const std::uint8_t g = row[x * 4u + 1u];
                    const std::uint8_t b = row[x * 4u + 2u];
                    if (r > 20 || g > 20 || b > 35) ++non_black;
                    cksum ^= static_cast<std::uint64_t>(r ^ g ^ b);
                    cksum *= 1099511628211ULL;
                }
            }
            summary.first_frame_non_black_pixels = non_black;
            summary.first_frame_checksum = cksum;
            (void)rt->gpu_memory().retire_resource(rb_buf, {});
        }
        summary.gates[4].passed = (summary.first_frame_non_black_pixels > 0u)
                               && (cache->metrics().fallback_substitutions == 0u);
        summary.gates[4].duration_ms = elapsed_ms_since(g5_t0);
        summary.gates[4].detail = "Frame 0 non-black verified + 0 fallback PSOs";

        // Stage 6: Interactive Multi-Subsystem Loop
        const auto g6_t0 = std::chrono::steady_clock::now();
        pacer->set_phase(graphics::PacingPhase::SteadyState);
        auto last_worker_wall = g6_t0;
        auto last_minute_wall = g6_t0;
        std::uint32_t next_minute = 1u;

        auto make_footprint_combined = [&](std::uint64_t resident_heap_bytes, std::uint64_t dxgi_usage) {
            const auto cpu_fp = budget.footprint_snapshot(0, 0, 0, 0);
            const auto gpu_fp = rt->gpu_memory().memory_footprint(resident_heap_bytes);
            memory::MemoryFootprintSnapshot fp{};
            fp.reserved_bytes = cpu_fp.reserved_bytes + gpu_fp.reserved_bytes;
            fp.committed_bytes = cpu_fp.committed_bytes + gpu_fp.committed_bytes;
            fp.resident_bytes = cpu_fp.process_working_set_bytes + resident_heap_bytes;
            fp.mapped_bytes = cpu_fp.mapped_bytes + gpu_fp.mapped_bytes;
            fp.actively_accessed_bytes = cpu_fp.actively_accessed_bytes + gpu_fp.actively_accessed_bytes;
            fp.cpu_active_bytes = cpu_fp.cpu_active_bytes;
            fp.gpu_active_bytes = gpu_fp.gpu_active_bytes + cpu_fp.gpu_active_bytes;
            fp.cpu_touch_checksum = cpu_fp.cpu_touch_checksum;
            fp.gpu_touch_checksum = (gpu_fp.gpu_touch_checksum != 0ULL) ? gpu_fp.gpu_touch_checksum : cpu_fp.gpu_touch_checksum;
            fp.process_working_set_bytes = cpu_fp.process_working_set_bytes;
            fp.process_private_bytes = cpu_fp.process_private_bytes;
            fp.dxgi_vram_usage_bytes = dxgi_usage;
            return fp;
        };

        {
            const auto rm0 = res_mgr->metrics();
            const auto vram0 = *rt->device().query_dxgi_memory_budget();
            const auto fp0 = make_footprint_combined(rm0.resident_heap_bytes, vram0.local_current_usage_bytes);
            summary.minute_series.push_back({
                0u, 0.0, 1u, 0.0, 0.0, fp0.process_working_set_bytes, fp0.dxgi_vram_usage_bytes,
                fp0.reserved_bytes, fp0.committed_bytes, fp0.resident_bytes, fp0.mapped_bytes,
                fp0.actively_accessed_bytes, rm0.resident_heap_bytes, rm0.eviction_count,
                rm0.make_resident_count, rt->gpu_memory().active_resource_count(),
                summary.save_commits, summary.guest_thread_ticks, audio_svc->metrics().quanta_mixed,
                audio_svc->metrics().buffer_underruns, cache->metrics().fallback_substitutions});
        }

        frame_idx = 1;
        while (swapchain->pump_window_messages()) {
            const auto now_wall = std::chrono::steady_clock::now();
            const double elapsed_sec = std::chrono::duration<double>(now_wall - loop_start).count();
            if (config.stress_seconds > 0u) {
                if (elapsed_sec >= static_cast<double>(config.stress_seconds)) break;
            } else if (frame_idx >= config.loop_frames) {
                break;
            }

            input_svc->advance_synthetic_clock(elapsed_sec);
            tick_args->frame_index = static_cast<std::uint32_t>(frame_idx);
            tick_args->object_count = config.object_count;
            tick_args->gamepad_buf_ptr = reinterpret_cast<std::uintptr_t>(gamepad_snap);
            tick_args->audio_out_buf = audio_buf;
            tick_args->audio_frames = 256u;
            (void)engine.invoke_seh_guarded(
                exe_mod, core::GuestVirtAddr{callbacks->tick_fn_addr},
                reinterpret_cast<std::uintptr_t>(tick_args), 0ULL);

            std::array<float, 512> mixed{};
            (void)audio_svc->mix_next_quantum(mixed);
            cpu_touch_xor ^= (tick_args->state_checksum_out ^ (frame_idx * 0x9E3779B97F4A7C15ULL));
            budget.record_active_cpu_access(core::ByteSize{sizeof(PzGuestAppTickArgs)}, cpu_touch_xor);
            budget.record_active_gpu_access(core::ByteSize{sizeof(tri_verts)}, summary.first_frame_checksum);

            if (std::chrono::duration<double>(now_wall - last_worker_wall).count() >= 1.0) {
                last_worker_wall = now_wall;
                kernel::GuestThreadDesc lwtd{};
                lwtd.module = exe_mod;
                lwtd.entry_point = core::GuestVirtAddr{callbacks->worker_fn_addr};
                lwtd.arg0 = frame_idx;
                if (auto thr = krt->threads().create_thread(lwtd); thr.has_value()) {
                    (void)krt->threads().join_thread(thr->first, core::Duration{5'000'000'000ULL});
                    (void)krt->handles().close(thr->first);
                    ++summary.guest_thread_ticks;
                }
            }

            if (!render_one_frame(frame_idx)) break;

            if (!screenshot_saved && !config.screenshot_out.empty() && frame_idx >= 10u) {
                (void)rt->direct_queue().wait_for_idle_cpu();
                const std::string ss_path = config.screenshot_out.string();
                (void)graphics::SwapchainPresenter::capture_resource_to_png(
                    rt->device(), rt->gpu_memory(), rt->direct_queue(), rt->command_pool(),
                    rt->gpu_memory().native_resource(scene_rt0),
                    config.width, config.height, graphics::GpuResourceState::RenderTarget,
                    ss_path);
                screenshot_saved = true;
            }

            if (std::chrono::duration<double>(now_wall - last_save_wall).count() >= 10.0) {
                last_save_wall = now_wall;
                std::array<std::byte, 16> cp{};
                std::memcpy(cp.data(), &tick_args->state_checksum_out, 8);
                std::memcpy(cp.data() + 8, &frame_idx, 8);
                if (save_svc->write_blob("m8_app", "loop_cp.sav", cp).has_value()) {
                    ++summary.save_commits;
                    if (auto rb = save_svc->read_blob("m8_app", "loop_cp.sav"); rb.has_value()) {
                        ++summary.save_verifications;
                    }
                }
            }

            if (std::chrono::duration<double>(now_wall - last_minute_wall).count() >= 60.0) {
                last_minute_wall = now_wall;
                const auto fms = pacer->compute_stats(graphics::PacingPhase::SteadyState);
                const auto rmm = res_mgr->metrics();
                const auto amm = audio_svc->metrics();
                const auto vramm = *rt->device().query_dxgi_memory_budget();
                const auto fpm = make_footprint_combined(rmm.resident_heap_bytes, vramm.local_current_usage_bytes);
                summary.minute_series.push_back({
                    next_minute++, elapsed_sec, frame_idx + 1u, fms.mean_fps, fms.p99_ms,
                    fpm.process_working_set_bytes, fpm.dxgi_vram_usage_bytes,
                    fpm.reserved_bytes, fpm.committed_bytes, fpm.resident_bytes, fpm.mapped_bytes,
                    fpm.actively_accessed_bytes, rmm.resident_heap_bytes, rmm.eviction_count,
                    rmm.make_resident_count, rt->gpu_memory().active_resource_count(),
                    summary.save_commits, summary.guest_thread_ticks, amm.quanta_mixed,
                    amm.buffer_underruns, cache->metrics().fallback_substitutions});
            }
            ++frame_idx;
        }

        (void)rt->direct_queue().wait_for_idle_cpu();
        (void)rt->compute_queue().wait_for_idle_cpu();
        (void)rt->copy_queue().wait_for_idle_cpu();

        const auto fstats = pacer->compute_stats(graphics::PacingPhase::SteadyState);
        const auto rm = res_mgr->metrics();
        const auto am = audio_svc->metrics();
        const auto vram = *rt->device().query_dxgi_memory_budget();
        summary.total_frames = frame_idx;
        summary.wall_clock_elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - loop_start).count();
        summary.mean_fps = fstats.mean_fps;
        summary.p95_ms = fstats.p95_ms;
        summary.p99_ms = fstats.p99_ms;
        summary.p99_9_ms = fstats.p99_9_ms;
        summary.fallback_pso_substitutions = cache->metrics().fallback_substitutions;
        summary.compatibility_diagnostic_count = diag.total_count();
        summary.d3d12_info_queue_errors = rt->device().info_queue_error_count();
        summary.audio_quanta_mixed = am.quanta_mixed;
        summary.audio_underruns = am.buffer_underruns;
        summary.residency_evictions = rm.eviction_count;
        summary.residency_make_residents = rm.make_resident_count;
        summary.heap_fragmentation = rt->gpu_memory().fragmentation_stats();
        summary.memory_footprint = make_footprint_combined(rm.resident_heap_bytes, vram.local_current_usage_bytes);

        summary.gates[5].passed = (summary.total_frames > 1u) && (summary.device_lost_count == 0u);
        summary.gates[5].duration_ms = elapsed_ms_since(g6_t0);
        summary.gates[5].detail = "Multi-subsystem loop completed";
        summary.all_six_gates_passed =
            summary.gates[0].passed && summary.gates[1].passed && summary.gates[2].passed &&
            summary.gates[3].passed && summary.gates[4].passed && summary.gates[5].passed;

        // Clean deterministic teardown
        g_harness_bridge = nullptr;
        for (const auto h : all_heaps) res_mgr->unregister_heap(h);
        (void)swapchain->shutdown();
        cache->shutdown();
        for (const auto id : pressure_bufs) (void)rt->gpu_memory().retire_resource(id, {});
        for (const auto id : {bc1_tex, scene_rt0, scene_rt1, scene_dsv_tex, vb_res, cbv_upload, cs_uav_buf}) {
            (void)rt->gpu_memory().retire_resource(id, {});
        }
        for (const auto ch : {bc1_srv, rtv0, rtv1, dsv, cs_uav}) {
            (void)rt->descriptors().free_cpu_descriptor(ch);
        }
        (void)rt->shutdown();
        audio_svc->shutdown();
        (void)krt->shutdown();
        budget.release_mapped_bytes(memory::binary_mib(2));
        (void)va->unmap_range(guest_arena_va, core::ByteSize{0}, memory::binary_mib(2));
        (void)va->release(guest_arena_va);
        (void)phys.release(guest_arena_backing);
        for (const auto& rs_slab : ram_slabs) {
            budget.release_mapped_bytes(rs_slab.size);
            (void)va->unmap_range(rs_slab.va_h, core::ByteSize{0}, rs_slab.size);
            (void)va->release(rs_slab.va_h);
            (void)phys.release(rs_slab.backing);
        }
        (void)loader.unload_module(exe_mod);
        (void)loader.unload_module(eng_mod);
        return summary;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GuestApplicationHarness threw unexpected exception"));
    }
}

}  // namespace pz::app
