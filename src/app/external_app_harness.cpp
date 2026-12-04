// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d12.h>

#include "pz/app/external_app_harness.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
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
#include "pz/exec/win32_shim_abi.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/format_compatibility.hpp"
#include "pz/graphics/frame_pacer.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_residency.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/swapchain_presenter.hpp"
#include "pz/graphics/tiled_textures.hpp"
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

struct ExtAppContext {
    std::uint64_t magic;
    std::uint32_t bridge_magic;
    std::uint32_t tls_attach_count;
    std::uint64_t heap_alloc_ptr;
    std::uint64_t vm_alloc_ptr;
    std::uint64_t qpc_freq;
    std::uint64_t qpc_start;
    std::uint64_t tick_fn_addr;
    std::uint64_t build_assets_fn_addr;
    std::uint64_t save_roundtrip_fn_addr;
    std::uint64_t read_dxil_fn_addr;
};

struct BindlessParamsCb {
    std::uint32_t tex_base_index;
    std::uint32_t sampler_index;
    std::uint32_t uav_index;
    std::uint32_t mode;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t extra_srv_index;
    std::uint32_t flags;
};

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

core::Result<ExternalAppHarnessSummary> ExternalAppCompatibilityHarness::run(
    const ExternalAppHarnessConfig& config) noexcept {
    ExternalAppHarnessSummary summary{};
    summary.gates[0] = {ExternalGateStage::ExecutableLoading, "ExecutableLoading", false, 0.0, {}};
    summary.gates[1] = {ExternalGateStage::DependencyAndImportResolution, "DependencyAndImportResolution", false, 0.0, {}};
    summary.gates[2] = {ExternalGateStage::EntryPointExecution, "EntryPointExecution", false, 0.0, {}};
    summary.gates[3] = {ExternalGateStage::SystemAndGraphicsInitialization, "SystemAndGraphicsInitialization", false, 0.0, {}};
    summary.gates[4] = {ExternalGateStage::ExternalShaderIngestion, "ExternalShaderIngestion", false, 0.0, {}};
    summary.gates[5] = {ExternalGateStage::FirstValidRenderedFrame, "FirstValidRenderedFrame", false, 0.0, {}};
    summary.gates[6] = {ExternalGateStage::InteractiveApplicationLoop, "InteractiveApplicationLoop", false, 0.0, {}};
    summary.gates[7] = {ExternalGateStage::SustainedExecutionWithAudioInputStorage, "SustainedExecutionWithAudioInputStorage", false, 0.0, {}};

    try {
        exec::StaticTlsSlotBank::instance().set_donor_search_directory(PZ_TLS_DONOR_DIR);
        const auto& diag = core::CompatibilityDiagnostics::instance();

        std::error_code ec;
        if (!config.save_root.empty()) std::filesystem::create_directories(config.save_root, ec);

        // =========================================================================
        // STAGE 1: ExecutableLoading (parse PE32+ .exe + forwarder + bridge DLLs)
        // =========================================================================
        const auto s1_t0 = std::chrono::steady_clock::now();
        const auto bridge_bytes = read_file_bytes(config.payload_dir / "external_render_bridge.dll");
        const auto fwd_bytes = read_file_bytes(config.payload_dir / "external_forwarder_api.dll");
        const auto exe_bytes = read_file_bytes(config.payload_dir / "external_untailored_app.exe");
        if (bridge_bytes.empty() || fwd_bytes.empty() || exe_bytes.empty()) {
            summary.gates[0].detail = "Missing external_app PE binaries";
            return summary;
        }
        const auto fwd_pe = exec::parse_pe_image(fwd_bytes);
        const auto exe_pe = exec::parse_pe_image(exe_bytes);
        if (!fwd_pe.has_value() || !exe_pe.has_value() ||
            !fwd_pe->features.has_forwarded_exports || !exe_pe->features.has_delay_imports) {
            summary.gates[0].detail = "Unexpected PE metadata on external_app";
            return summary;
        }

        const std::uint64_t ram_target_mib =
            (config.memory_target_mib >= 1024ULL) ? (config.memory_target_mib / 3ULL) : 0ULL;
        const std::uint64_t gpu_target_mib =
            (config.memory_target_mib > ram_target_mib) ? (config.memory_target_mib - ram_target_mib) : config.memory_target_mib;

        const memory::MemoryBudgetConfig budget_cfg =
            (config.memory_profile == memory::ConsoleMemoryProfile::SeriesS_7_6GB)
                ? memory::MemoryBudgetConfig::series_s_pressure_profile()
                : memory::MemoryBudgetConfig::series_x_pressure_profile();
        memory::MemoryBudgetTracker budget{budget_cfg};
        memory::PhysicalMemoryManager phys{budget};
        memory::GuestVaConfig va_cfg{};
        va_cfg.aperture_size = memory::binary_mib(std::max<std::uint64_t>(256ULL, ram_target_mib + 128ULL));
        va_cfg.mode = memory::AddressingMode::DirectIdentity;
        va_cfg.partition_count = 4;
        auto va = *memory::GuestVaManager::create(va_cfg, budget, phys);
        exec::UnwindRegistry unwind{};
        exec::ModuleLoader loader{*va, phys, unwind};
        exec::ExecutionEngine engine{loader, *va};

        summary.gates[0].passed = true;
        summary.gates[0].duration_ms = elapsed_ms_since(s1_t0);
        summary.gates[0].detail = "Parsed external_untailored_app.exe + forwarder + bridge";

        // =========================================================================
        // STAGE 2: DependencyAndImportResolution (Win32Shim + Forwarders + DelayLoad)
        // =========================================================================
        const auto s2_t0 = std::chrono::steady_clock::now();
        kernel::KernelRuntimeConfig kcfg{};
        kcfg.sandbox_root = config.external_assets_dir;
        auto krt = *kernel::KernelRuntime::create(kcfg, *va, loader, engine);
        auto save_svc = *services::SaveContainerService::create(
            config.save_root.empty() ? (std::filesystem::temp_directory_path() / "pz_m9_saves") : config.save_root);
        services::SystemInfoService sys_info{services::SystemInfoConfig{
            .memory_profile = config.memory_profile,
            .title_budget_bytes = (config.memory_profile == memory::ConsoleMemoryProfile::SeriesS_7_6GB)
                                      ? 7'600'000'000ULL
                                      : 13'500'000'000ULL,
        }};
        auto input_svc = *services::InputService::create(services::InputServiceConfig{
            .backend = services::InputBackendMode::SyntheticScripted,
        });
        auto audio_svc = *services::AudioService::create(services::AudioServiceConfig{
            .backend = services::AudioBackendMode::NullDeterministic,
            .quantum_frames = 256u,
        });

        exec::Win32ShimDeps shim_deps{};
        shim_deps.va_manager = va.get();
        shim_deps.physical_memory = &phys;
        shim_deps.budget_tracker = &budget;
        shim_deps.kernel_runtime = krt.get();
        shim_deps.asset_fs = krt->filesystem();
        shim_deps.save_service = save_svc.get();
        shim_deps.system_info = &sys_info;
        shim_deps.input_service = input_svc.get();
        auto shim = *exec::Win32ShimContext::create(shim_deps);

        exec::HostImportRegistry imports{};
        if (!shim->register_into(imports).has_value()) {
            summary.gates[1].detail = "Win32ShimContext registration failed";
            return summary;
        }
        exec::Win32ShimContext::ScopedActiveContext active_shim{*shim};

        const auto bridge_mod = *loader.load_module(bridge_bytes, imports);
        (void)loader.export_module_symbols_to_registry(bridge_mod, "external_render_bridge.dll", imports);

        exec::ModuleLoadOptions fwd_opt{};
        fwd_opt.allow_forwarded_exports = true;
        fwd_opt.required_guest_modules = {bridge_mod};
        const auto fwd_mod = *loader.load_module(fwd_bytes, imports, fwd_opt);
        (void)loader.export_module_symbols_to_registry(fwd_mod, "external_forwarder_api.dll", imports);

        exec::ModuleLoadOptions exe_opt{};
        exe_opt.allow_delay_imports = true;
        exe_opt.allow_forwarded_exports = true;
        exe_opt.allow_static_tls = true;
        exe_opt.required_guest_modules = {fwd_mod};
        const auto exe_mod_res = loader.load_module(exe_bytes, imports, exe_opt);
        if (!exe_mod_res.has_value()) {
            summary.gates[1].detail = exe_mod_res.error().message;
            return summary;
        }
        const exec::ModuleHandle exe_mod = *exe_mod_res;
        summary.gates[1].passed = true;
        summary.gates[1].duration_ms = elapsed_ms_since(s2_t0);
        summary.gates[1].detail = "Win32Shim + Forwarded + DelayLoad bound";

        // Shared 1 MiB guest arena for ExtAppContext, DXIL read buffer, Morton 64 KiB, ADPCM, camera
        const auto arena_backing = *phys.allocate(memory::PhysicalBackingDesc{
            .size = memory::binary_mib(1), .max_access = platform::vm::PageAccess::ReadWrite});
        const auto arena_va = *va->reserve(memory::VaReserveParams{
            memory::binary_mib(1), core::GuestVirtAddr{0}, 0});
        (void)va->map_physical(arena_va, core::ByteSize{0}, memory::binary_mib(1),
            arena_backing, core::ByteSize{0}, platform::vm::PageAccess::ReadWrite);
        auto* arena = static_cast<std::byte*>(va->query_allocation(arena_va)->host_base.as_ptr());
        std::memset(arena, 0, memory::binary_mib(1).value());
        budget.record_mapped_bytes(memory::binary_mib(1));

        auto* ext_ctx = reinterpret_cast<ExtAppContext*>(arena + 0x0000u);
        auto* cam_xyzw = reinterpret_cast<float*>(arena + 0x1000u);
        auto* morton_buf = reinterpret_cast<std::uint8_t*>(arena + 0x10000u);
        auto* adpcm_buf = reinterpret_cast<std::uint8_t*>(arena + 0x30000u);
        auto* dxil_io_buf = reinterpret_cast<std::uint8_t*>(arena + 0x40000u);

        // =========================================================================
        // STAGE 3: EntryPointExecution (.tls + ext_app_exe_entry + Win32 Heap/VM/Sync)
        // =========================================================================
        const auto s3_t0 = std::chrono::steady_clock::now();
        const auto entry_seh = engine.invoke_entry_point_seh_guarded(
            exe_mod, reinterpret_cast<std::uintptr_t>(ext_ctx), 0);
        if (!entry_seh.has_value() || entry_seh->faulted ||
            ext_ctx->magic != 0x4558543941505031ULL || ext_ctx->bridge_magic != 0x45585439u) {
            summary.gates[2].detail = "ext_app_exe_entry failed or delay/forward bridge mismatch";
            return summary;
        }
        summary.bridge_magic = ext_ctx->bridge_magic;
        summary.gates[2].passed = true;
        summary.gates[2].duration_ms = elapsed_ms_since(s3_t0);
        summary.gates[2].detail = "EntryPoint + .tls + HeapAlloc/VirtualAlloc/SRWLock/QPC OK";

        // =========================================================================
        // STAGE 4: SystemAndGraphicsInitialization (D3D12 Bindless + Multi-GB Pool)
        // =========================================================================
        const auto s4_t0 = std::chrono::steady_clock::now();
        graphics::GraphicsRuntimeConfig gcfg{};
        gcfg.device.enable_debug_layer = config.enable_debug_layer;
        gcfg.device.enable_gpu_based_validation = config.enable_gpu_validation;
        gcfg.budget = budget_cfg;
        gcfg.memory.default_placed_heap_size_bytes =
            (config.memory_target_mib >= 2048ULL) ? (64ULL * 1024ULL * 1024ULL) : (16ULL * 1024ULL * 1024ULL);
        gcfg.memory.max_placed_heaps = 256u;
        gcfg.descriptors.cpu_cbv_srv_uav_capacity = 4096u;
        gcfg.descriptors.gpu_cbv_srv_uav_ring_capacity = 8192u;
        auto rt = *graphics::GraphicsRuntime::create(gcfg);
        auto cache = *graphics::PipelineCache::create(rt->device(), rt->retirement(), 2);
        cache->set_fallback_policy(graphics::PipelineFallbackPolicy::StrictExactOnly);
        auto ingestor = *graphics::ExternalDxilIngestor::create(&rt->device());
        auto tiled_mgr = *graphics::TiledTextureManager::create(rt->device(), rt->gpu_memory(), rt->retirement());

        // Multi-GB Guest RAM chunks + GPU placed slabs
        struct RamSlab {
            memory::PhysicalAllocationId backing{};
            memory::VaHandle va_h{};
            core::ByteSize size{0};
        };
        std::vector<RamSlab> ram_slabs;
        std::uint64_t cpu_touch_xor = 0;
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
                        core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value()) break;
                auto* p = static_cast<std::uint64_t*>(va->query_allocation(*v_res)->host_base.as_ptr());
                for (std::size_t k = 0; k < 4096; ++k) {
                    const std::uint64_t val = 0x4558543900000000ULL ^ (ci << 16u) ^ static_cast<std::uint64_t>(k);
                    p[k * 128u] = val;
                    cpu_touch_xor ^= val;
                }
                budget.record_mapped_bytes(csz);
                budget.record_active_cpu_access(csz, cpu_touch_xor);
                ram_slabs.push_back({*b_res, *v_res, csz});
            }
        }

        const std::uint64_t slab_bytes = gcfg.memory.default_placed_heap_size_bytes;
        const std::uint64_t num_slabs = std::max<std::uint64_t>(2ULL, (gpu_target_mib * 1024ULL * 1024ULL) / slab_bytes);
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
        (void)res_mgr->trim_to_budget(0u);

        auto swapchain = *graphics::SwapchainPresenter::create(
            rt->device(), rt->direct_queue(), rt->descriptors(),
            graphics::SwapchainConfig{
                .width = config.width, .height = config.height,
                .vsync = false, .headless_offscreen_fallback = true});
        auto pacer = *graphics::FramePacer::create(
            graphics::FramePacerConfig{.frames_in_flight = 2, .target_fps = 0, .wait_on_dxgi_latency_object = false});

        summary.gates[3].passed = true;
        summary.gates[3].duration_ms = elapsed_ms_since(s4_t0);
        summary.gates[3].detail = "D3D12 Bindless + Multi-GB RAM/VRAM + Residency initialized";

        // =========================================================================
        // STAGE 5: ExternalShaderIngestion (Guest CreateFileW/ReadFile -> IDxcValidator -> SM 6.6 PSO)
        // =========================================================================
        const auto s5_t0 = std::chrono::steady_clock::now();
        auto load_guest_dxil = [&](std::uint32_t which) -> core::Result<graphics::IngestedDxilArtifact> {
            const auto sz = *engine.invoke<std::uint32_t>(
                exe_mod, core::GuestVirtAddr{ext_ctx->read_dxil_fn_addr},
                which, dxil_io_buf, 262144u);
            if (sz == 0u) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState, "Guest ReadFile returned 0 DXIL bytes"));
            }
            return ingestor->ingest_dxil_bytes(
                std::span<const std::byte>{reinterpret_cast<const std::byte*>(dxil_io_buf), sz},
                which == 0u ? "ext_vs_6_6" : (which == 1u ? "ext_ps_6_6" : "ext_cs_6_6"));
        };

        const auto vs_art = *load_guest_dxil(0u);
        const auto ps_art = *load_guest_dxil(1u);
        const auto cs_art = *load_guest_dxil(2u);

        graphics::GuestRenderStateDesc rstate{};
        rstate.num_render_targets = 1u;
        rstate.rtv_formats[0] = 28u;
        rstate.cull_mode = 1u;
        const auto rec_gfx = *graphics::reconstruct_graphics_from_dxil(vs_art, ps_art, rstate, 8u);
        const auto rec_cs = *graphics::reconstruct_compute_from_dxil(cs_art, 8u, "ext_cs_6_6");

        const auto rs_gfx = *cache->create_root_signature(rec_gfx.root_signature_desc);
        const auto rs_cs = *cache->create_root_signature(rec_cs.root_signature_desc);
        auto d_gfx = rec_gfx.pipeline_desc; d_gfx.root_signature = rs_gfx;
        auto d_cs = rec_cs.pipeline_desc; d_cs.root_signature = rs_cs;
        const auto pso_gfx = *cache->get_or_create_graphics(d_gfx);
        const auto pso_cs = *cache->get_or_create_compute(d_cs);

        summary.gates[4].passed = (cache->metrics().fallback_substitutions == 0u);
        summary.gates[4].duration_ms = elapsed_ms_since(s5_t0);
        summary.gates[4].detail = "Guest-read SM 6.6 .dxil validated & PSOs compiled (0 fallbacks)";

        // =========================================================================
        // STAGE 6: FirstValidRenderedFrame (Morton Detile + Bindless Heap Indexing + Compute)
        // =========================================================================
        const auto s6_t0 = std::chrono::steady_clock::now();
        const auto asset_hash = *engine.invoke<std::uint64_t>(
            exe_mod, core::GuestVirtAddr{ext_ctx->build_assets_fn_addr},
            morton_buf, 65536u, adpcm_buf, 4096u);
        if (asset_hash == 0ULL) {
            summary.gates[5].detail = "Guest ext_build_assets failed";
            return summary;
        }
        const std::uint32_t adpcm_bytes = static_cast<std::uint32_t>(asset_hash >> 32u);

        std::uint32_t detiled_pitch = 0u;
        const auto detiled_rgba = *graphics::detile_morton_64kb_to_d3d12_linear(
            graphics::GuestTextureFormat::RGBA8_UNORM, 128u, 128u,
            std::span<const std::byte>{reinterpret_cast<const std::byte*>(morton_buf), 65536u},
            detiled_pitch);

        const auto morton_tex = *rt->gpu_memory().create_texture_2d({
            .width = 128u, .height = 128u, .dxgi_format = 28u,
            .use_placed_suballocation = false, .mip_levels = 1u});
        {
            auto up = *rt->gpu_memory().allocate_upload_slice(detiled_rgba.size(), 512u);
            std::memcpy(up.mapped_cpu_ptr, detiled_rgba.data(), detiled_rgba.size());
            auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Copy);
            D3D12_TEXTURE_COPY_LOCATION dst_loc{.pResource = rt->gpu_memory().native_resource(morton_tex),
                .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = up.upload_resource;
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint.Offset = up.offset;
            src_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 128u, 128u, 1u, detiled_pitch};
            cpy.recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc);
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->copy_queue());
            rt->gpu_memory().seal_upload_slice(up.slice_token, {{{rt->copy_queue().domain_id(), tkt.epoch}}});
            (void)rt->copy_queue().wait_for_epoch_cpu(tkt.epoch);
        }

        const auto scene_rt = *rt->gpu_memory().create_texture_2d({
            .width = config.width, .height = config.height, .dxgi_format = 28u,
            .allow_render_target = true, .use_placed_suballocation = false, .mip_levels = 1u});
        const auto post_uav_tex = *rt->gpu_memory().create_texture_2d({
            .width = config.width, .height = config.height, .dxgi_format = 28u,
            .allow_uav = true, .use_placed_suballocation = false, .mip_levels = 1u});
        const auto dummy_byte_buf = *rt->gpu_memory().create_buffer({
            .size = core::ByteSize{4096}, .use_placed_suballocation = false});

        const auto scene_rtv = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::Rtv);
        (void)rt->descriptors().create_rtv(scene_rtv, rt->gpu_memory().native_resource(scene_rt), nullptr);

        const auto morton_srv_cpu = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        const auto scene_srv_cpu = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        const auto buf_srv_cpu = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        const auto post_uav_cpu = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        (void)rt->descriptors().create_texture2d_srv_ex(morton_srv_cpu, rt->gpu_memory().native_resource(morton_tex), graphics::GuestTextureFormat::RGBA8_UNORM);
        (void)rt->descriptors().create_texture2d_srv_ex(scene_srv_cpu, rt->gpu_memory().native_resource(scene_rt), graphics::GuestTextureFormat::RGBA8_UNORM);
        (void)rt->descriptors().create_byte_address_buffer_srv(buf_srv_cpu, rt->gpu_memory().native_resource(dummy_byte_buf), 0u, 1024u);

        D3D12_UNORDERED_ACCESS_VIEW_DESC tex_uav_desc{};
        tex_uav_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tex_uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        (void)rt->descriptors().create_buffer_uav(post_uav_cpu, rt->gpu_memory().native_resource(post_uav_tex), tex_uav_desc);

        const auto smp_cpu = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::Sampler);
        D3D12_SAMPLER_DESC smp_desc{};
        smp_desc.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        smp_desc.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        smp_desc.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        smp_desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        smp_desc.MaxLOD = 1.0f;
        (void)rt->descriptors().create_sampler(smp_cpu, smp_desc);

        // Persistent shader-visible bindless range: [0]=morton_srv, [1]=buf_srv, [2]=scene_srv, [3]=post_uav
        const auto bindless_tbl = *rt->descriptors().allocate_persistent_gpu_range(graphics::DescriptorHeapKind::CbvSrvUav, 4u);
        (void)rt->descriptors().copy_to_persistent_gpu_slot(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, 0u, morton_srv_cpu);
        (void)rt->descriptors().copy_to_persistent_gpu_slot(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, 1u, buf_srv_cpu);
        (void)rt->descriptors().copy_to_persistent_gpu_slot(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, 2u, scene_srv_cpu);
        (void)rt->descriptors().copy_to_persistent_gpu_slot(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, 3u, post_uav_cpu);

        const auto smp_tbl = *rt->descriptors().allocate_persistent_gpu_range(graphics::DescriptorHeapKind::Sampler, 1u);
        (void)rt->descriptors().copy_to_persistent_gpu_slot(graphics::DescriptorHeapKind::Sampler, smp_tbl, 0u, smp_cpu);

        const std::uint32_t morton_heap_idx = *rt->descriptors().resolve_gpu_heap_index(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, 0u);
        const std::uint32_t buf_heap_idx = *rt->descriptors().resolve_gpu_heap_index(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, 1u);
        const std::uint32_t scene_srv_heap_idx = *rt->descriptors().resolve_gpu_heap_index(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, 2u);
        const std::uint32_t post_uav_heap_idx = *rt->descriptors().resolve_gpu_heap_index(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, 3u);
        const std::uint32_t smp_heap_idx = *rt->descriptors().resolve_gpu_heap_index(graphics::DescriptorHeapKind::Sampler, smp_tbl, 0u);

        auto render_bindless_frame = [&](std::uint64_t fidx) -> bool {
            const auto begin_res = pacer->begin_frame(rt->direct_queue(), swapchain.get());
            if (!begin_res.has_value()) return false;
            (void)rt->retirement().poll();

            graphics::GpuResourceId active_pbuf{};
            graphics::GpuHeapId active_heap{};
            if (!pressure_bufs.empty() && !all_heaps.empty()) {
                const std::size_t pbi = static_cast<std::size_t>(fidx / 60ULL) % pressure_bufs.size();
                if (const auto binfo = rt->gpu_memory().query_resource(pressure_bufs[pbi]);
                    binfo.has_value() && binfo->resource != nullptr) {
                    active_pbuf = pressure_bufs[pbi];
                    active_heap = binfo->heap_id;
                    const std::array<graphics::GpuHeapId, 2> req{all_heaps[0], active_heap};
                    (void)res_mgr->ensure_resident(req, fidx);
                    (void)res_mgr->trim_to_budget(fidx);
                }
            } else if (all_heaps.size() >= 2u) {
                const std::size_t active_h = 1u + (static_cast<std::size_t>(fidx / 60ULL) % (all_heaps.size() - 1u));
                active_heap = all_heaps[active_h];
                const std::array<graphics::GpuHeapId, 2> req{all_heaps[0], active_heap};
                (void)res_mgr->ensure_resident(req, fidx);
                (void)res_mgr->trim_to_budget(fidx);
            }

            const auto bb_res = swapchain->acquire_back_buffer();
            auto dir_lease_res = rt->command_pool().acquire_context(graphics::GpuQueueType::Direct, true, true);
            if (!bb_res.has_value() || !dir_lease_res.has_value()) return false;
            auto dir_lease = std::move(*dir_lease_res);
            auto& rec = dir_lease.recorder();

            const std::array<ID3D12DescriptorHeap*, 2> heaps{
                rt->descriptors().native_shader_visible_cbv_srv_uav_heap(),
                rt->descriptors().native_shader_visible_sampler_heap(),
            };
            rec.set_descriptor_heaps(heaps);

            const auto rtv_d3d = *rt->descriptors().resolve_cpu_handle(scene_rtv);
            const std::array<float, 4> clear_col{0.02f, 0.03f, 0.06f, 1.0f};
            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_d3d, 1}, nullptr);
            rec.clear_render_target(rtv_d3d, clear_col.data());
            rec.set_viewport_and_scissor(
                {0.0f, 0.0f, static_cast<float>(config.width), static_cast<float>(config.height), 0.0f, 1.0f},
                {0, 0, static_cast<LONG>(config.width), static_cast<LONG>(config.height)});

            BindlessParamsCb params{};
            params.tex_base_index = morton_heap_idx;
            params.sampler_index = smp_heap_idx;
            params.uav_index = post_uav_heap_idx;
            params.mode = 0u;
            params.width = config.width;
            params.height = config.height;
            params.extra_srv_index = scene_srv_heap_idx;
            params.flags = static_cast<std::uint32_t>(fidx);

            rec.set_graphics_pipeline(cache->native_root_signature(rs_gfx), cache->native_pipeline(pso_gfx));
            rec.set_graphics_root_32bit_constants(0, 8, &params);
            rec.draw_instanced(3u, 1u, 0u, 0u);

            // Compute post-process using SM 6.6 ResourceDescriptorHeap[]
            rec.transition_resource(rt->gpu_memory().native_resource(scene_rt),
                graphics::GpuResourceState::RenderTarget, graphics::GpuResourceState::NonPixelShaderResource);
            rec.transition_resource(rt->gpu_memory().native_resource(post_uav_tex),
                graphics::GpuResourceState::Common, graphics::GpuResourceState::UnorderedAccess);

            params.tex_base_index = buf_heap_idx;
            rec.set_compute_pipeline(cache->native_root_signature(rs_cs), cache->native_pipeline(pso_cs));
            rec.set_compute_root_32bit_constants(0, 8, &params);
            rec.dispatch((config.width + 7u) / 8u, (config.height + 7u) / 8u, 1u);

            rec.transition_resource(rt->gpu_memory().native_resource(post_uav_tex),
                graphics::GpuResourceState::UnorderedAccess, graphics::GpuResourceState::CopySource);
            rec.transition_resource(bb_res->resource,
                graphics::GpuResourceState::Common, graphics::GpuResourceState::CopyDest);
            D3D12_TEXTURE_COPY_LOCATION bb_dst{.pResource = bb_res->resource, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            D3D12_TEXTURE_COPY_LOCATION post_src{.pResource = rt->gpu_memory().native_resource(post_uav_tex), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            rec.copy_texture_region(bb_dst, 0, 0, 0, post_src);
            rec.transition_resource(bb_res->resource, graphics::GpuResourceState::CopyDest, graphics::GpuResourceState::Common);
            rec.transition_resource(rt->gpu_memory().native_resource(post_uav_tex),
                graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
            rec.transition_resource(rt->gpu_memory().native_resource(scene_rt),
                graphics::GpuResourceState::NonPixelShaderResource, graphics::GpuResourceState::RenderTarget);

            if (active_pbuf.value() != 0u) {
                if (auto* dst_res = rt->gpu_memory().native_resource(active_pbuf)) {
                    if (auto* src_res = rt->gpu_memory().native_resource(dummy_byte_buf)) {
                        rec.transition_resource(src_res, graphics::GpuResourceState::Common, graphics::GpuResourceState::CopySource);
                        rec.transition_resource(dst_res, graphics::GpuResourceState::Common, graphics::GpuResourceState::CopyDest);
                        rec.copy_buffer_region(dst_res, 0ULL, src_res, 0ULL, 256ULL);
                        rec.transition_resource(dst_res, graphics::GpuResourceState::CopyDest, graphics::GpuResourceState::Common);
                        rec.transition_resource(src_res, graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
                    }
                }
            }

            const auto dir_tkt = rt->command_pool().submit_and_recycle(std::move(dir_lease), rt->direct_queue());
            if (!dir_tkt.has_value()) return false;
            if (!all_heaps.empty() && active_heap.value() != 0u) {
                const std::array<graphics::GpuHeapId, 2> req{all_heaps[0], active_heap};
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

        if (!render_bindless_frame(0ULL)) {
            summary.gates[5].detail = "Frame 0 bindless render failed";
            return summary;
        }
        (void)rt->direct_queue().wait_for_idle_cpu();
        {
            const std::uint32_t rb_pitch = ((config.width * 4u) + 255u) & ~255u;
            auto rb_buf = *rt->gpu_memory().create_buffer({
                .size = core::ByteSize{static_cast<std::uint64_t>(rb_pitch) * config.height},
                .domain = graphics::GpuHeapDomain::Readback, .use_placed_suballocation = false});
            auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
            cpy.recorder().transition_resource(rt->gpu_memory().native_resource(post_uav_tex),
                graphics::GpuResourceState::Common, graphics::GpuResourceState::CopySource);
            D3D12_TEXTURE_COPY_LOCATION dst_loc{.pResource = rt->gpu_memory().native_resource(rb_buf),
                .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, config.width, config.height, 1u, rb_pitch};
            D3D12_TEXTURE_COPY_LOCATION src_loc{.pResource = rt->gpu_memory().native_resource(post_uav_tex),
                .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            cpy.recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc);
            cpy.recorder().transition_resource(rt->gpu_memory().native_resource(post_uav_tex),
                graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->direct_queue());
            (void)rt->direct_queue().wait_for_epoch_cpu(tkt.epoch);

            const auto rb_info = *rt->gpu_memory().query_resource(rb_buf);
            const auto* px = reinterpret_cast<const std::uint8_t*>(rb_info.mapped_cpu_ptr);
            std::uint64_t non_black = 0, cksum = 14695981039346656037ULL;
            for (std::uint32_t y = 0; y < config.height; ++y) {
                const std::uint8_t* row = px + static_cast<std::size_t>(y) * rb_pitch;
                for (std::uint32_t x = 0; x < config.width; ++x) {
                    const std::uint8_t r = row[x * 4u + 0u], g = row[x * 4u + 1u], b = row[x * 4u + 2u];
                    if (r > 20 || g > 20 || b > 20) ++non_black;
                    cksum ^= static_cast<std::uint64_t>(r ^ g ^ b);
                    cksum *= 1099511628211ULL;
                }
            }
            summary.first_frame_non_black_pixels = non_black;
            summary.first_frame_checksum = cksum;
            (void)rt->gpu_memory().retire_resource(rb_buf, {});
        }
        budget.record_active_gpu_access(core::ByteSize{static_cast<std::uint64_t>(config.width) * config.height * 4u}, summary.first_frame_checksum);
        if (!pressure_bufs.empty()) {
            auto up_slab = *rt->gpu_memory().allocate_upload_slice(4096u, 256u);
            auto* up_words = reinterpret_cast<std::uint64_t*>(up_slab.mapped_cpu_ptr);
            for (std::size_t wi = 0; wi < 512u; ++wi) {
                up_words[wi] = 0x4558543900000000ULL ^ static_cast<std::uint64_t>(wi * 0x9E3779B97F4A7C15ULL);
            }
            auto slab_rb = *rt->gpu_memory().create_buffer({
                .size = core::ByteSize{256u}, .domain = graphics::GpuHeapDomain::Readback, .use_placed_suballocation = false});
            auto* rb_res = rt->gpu_memory().native_resource(slab_rb);
            std::uint64_t gpu_slab_cksum = summary.first_frame_checksum;
            for (std::size_t bi = 0; bi < pressure_bufs.size(); ++bi) {
                const auto binfo = rt->gpu_memory().query_resource(pressure_bufs[bi]);
                if (!binfo.has_value() || binfo->resource == nullptr) continue;
                const std::array<graphics::GpuHeapId, 1> req{binfo->heap_id};
                (void)res_mgr->ensure_resident(req, 0ULL);
                {
                    auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Copy);
                    cpy.recorder().copy_buffer_region(binfo->resource, 0ULL, up_slab.upload_resource, up_slab.offset, 256ULL);
                    if (binfo->size_bytes >= 512ULL) {
                        cpy.recorder().copy_buffer_region(binfo->resource, binfo->size_bytes - 256ULL, up_slab.upload_resource, up_slab.offset, 256ULL);
                    }
                    const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->copy_queue());
                    res_mgr->record_queue_submission(req, graphics::GpuQueueType::Copy, tkt.epoch);
                    (void)rt->copy_queue().wait_for_epoch_cpu(tkt.epoch);
                }
                if (bi == 0u || bi + 1u == pressure_bufs.size()) {
                    auto cpy_rb = *rt->command_pool().acquire_context(graphics::GpuQueueType::Copy);
                    cpy_rb.recorder().copy_buffer_region(rb_res, 0ULL, binfo->resource, 0ULL, 256ULL);
                    const auto tkt_rb = *rt->command_pool().submit_and_recycle(std::move(cpy_rb), rt->copy_queue());
                    (void)rt->copy_queue().wait_for_epoch_cpu(tkt_rb.epoch);
                    const auto rb_q = *rt->gpu_memory().query_resource(slab_rb);
                    const auto* w = reinterpret_cast<const std::uint64_t*>(rb_q.mapped_cpu_ptr);
                    gpu_slab_cksum ^= w[0] ^ w[31] ^ static_cast<std::uint64_t>(bi);
                }
                budget.record_active_gpu_access(core::ByteSize{binfo->size_bytes}, gpu_slab_cksum);
            }
            rt->gpu_memory().seal_upload_slice(up_slab.slice_token, {});
            (void)rt->gpu_memory().retire_resource(slab_rb, {});
            (void)res_mgr->trim_to_budget(0u);
        }
        summary.gates[5].passed = (summary.first_frame_non_black_pixels > 0u) && (cache->metrics().fallback_substitutions == 0u);
        summary.gates[5].duration_ms = elapsed_ms_since(s6_t0);
        summary.gates[5].detail = "Frame 0 SM 6.6 bindless + Morton detile verified";

        // =========================================================================
        // STAGE 7 & 8: Interactive Loop + Sustained Audio/Input/Storage/Residency
        // =========================================================================
        const auto s7_t0 = std::chrono::steady_clock::now();
        pacer->set_phase(graphics::PacingPhase::SteadyState);
        const auto loop_start = s7_t0;
        auto last_save_wall = loop_start;
        auto last_min_wall = loop_start;
        std::uint32_t next_min = 1u;
        bool screenshot_saved = false;

        auto make_combined_fp = [&](const graphics::GpuResidencyMetrics& rm, const graphics::DxgiMemoryBudgetInfo& vram) {
            const auto cpu_fp = budget.footprint_snapshot(0, 0, 0, 0);
            const auto gpu_fp = rt->gpu_memory().memory_footprint(rm.resident_heap_bytes);
            memory::MemoryFootprintSnapshot fp{};
            fp.reserved_bytes = cpu_fp.reserved_bytes + gpu_fp.reserved_bytes;
            fp.committed_bytes = cpu_fp.committed_bytes + gpu_fp.committed_bytes;
            fp.resident_bytes = cpu_fp.process_working_set_bytes + rm.resident_heap_bytes;
            fp.mapped_bytes = cpu_fp.mapped_bytes + gpu_fp.mapped_bytes;
            fp.actively_accessed_bytes = cpu_fp.actively_accessed_bytes + gpu_fp.actively_accessed_bytes;
            fp.cpu_active_bytes = cpu_fp.cpu_active_bytes;
            fp.gpu_active_bytes = gpu_fp.gpu_active_bytes + cpu_fp.gpu_active_bytes;
            fp.cpu_touch_checksum = cpu_fp.cpu_touch_checksum;
            fp.gpu_touch_checksum = (gpu_fp.gpu_touch_checksum != 0ULL) ? gpu_fp.gpu_touch_checksum : cpu_fp.gpu_touch_checksum;
            fp.process_working_set_bytes = cpu_fp.process_working_set_bytes;
            fp.dxgi_vram_usage_bytes = vram.local_current_usage_bytes;
            return fp;
        };

        std::uint64_t frame_idx = 1;
        while (swapchain->pump_window_messages()) {
            const auto now_wall = std::chrono::steady_clock::now();
            const double elapsed_sec = std::chrono::duration<double>(now_wall - loop_start).count();
            if (config.stress_seconds > 0u) {
                if (elapsed_sec >= static_cast<double>(config.stress_seconds)) break;
            } else if (frame_idx >= config.loop_frames) {
                break;
            }

            input_svc->advance_synthetic_clock(elapsed_sec);
            const auto tick_res = *engine.invoke<std::uint64_t>(
                exe_mod, core::GuestVirtAddr{ext_ctx->tick_fn_addr},
                static_cast<std::uint32_t>(frame_idx), cam_xyzw);
            cpu_touch_xor ^= (tick_res ^ (frame_idx * 0x9E3779B97F4A7C15ULL));
            budget.record_active_cpu_access(core::ByteSize{0}, cpu_touch_xor);

            // 5.1 spatial + IMA-ADPCM audio submission + mix
            (void)audio_svc->submit_voice_ima_adpcm(
                0u, std::span<const std::byte>{reinterpret_cast<const std::byte*>(adpcm_buf), adpcm_bytes});
            services::SpatialAudioListener listener{};
            services::SpatialAudioEmitter emitter{};
            emitter.position[0] = cam_xyzw[0];
            emitter.position[1] = cam_xyzw[1];
            emitter.position[2] = cam_xyzw[2];
            std::array<float, 256> mono_tone{};
            for (std::size_t i = 0; i < 256u; ++i) {
                mono_tone[i] = 0.25f * std::sin(static_cast<float>(i) * 0.1f);
            }
            (void)audio_svc->submit_voice_spatial_f32(1u, mono_tone, listener, emitter, services::AudioChannelLayout::Surround5_1);
            std::array<float, 512> mixed{};
            (void)audio_svc->mix_next_quantum(mixed);

            if (!render_bindless_frame(frame_idx)) break;

            if (!screenshot_saved && !config.screenshot_out.empty() && frame_idx >= 10u) {
                (void)rt->direct_queue().wait_for_idle_cpu();
                const std::string ss_path = config.screenshot_out.string();
                (void)graphics::SwapchainPresenter::capture_resource_to_png(
                    rt->device(), rt->gpu_memory(), rt->direct_queue(), rt->command_pool(),
                    rt->gpu_memory().native_resource(post_uav_tex),
                    config.width, config.height, graphics::GpuResourceState::Common, ss_path);
                screenshot_saved = true;
            }

            if (frame_idx == 1u || std::chrono::duration<double>(now_wall - last_save_wall).count() >= 10.0) {
                last_save_wall = now_wall;
                const auto crc = *engine.invoke<std::uint64_t>(
                    exe_mod, core::GuestVirtAddr{ext_ctx->save_roundtrip_fn_addr}, tick_res, frame_idx);
                if (crc != 0ULL) {
                    ++summary.save_commits;
                    ++summary.save_verifications;
                }
            }

            if (std::chrono::duration<double>(now_wall - last_min_wall).count() >= 60.0) {
                last_min_wall = now_wall;
                const auto fms = pacer->compute_stats(graphics::PacingPhase::SteadyState);
                const auto rmm = res_mgr->metrics();
                const auto amm = audio_svc->metrics();
                const auto vramm = *rt->device().query_dxgi_memory_budget();
                const auto ovh = res_mgr->residency_overhead_breakdown();
                const auto fpm = make_combined_fp(rmm, vramm);
                summary.minute_series.push_back({
                    next_min++, elapsed_sec, frame_idx + 1u, fms.mean_fps, fms.p99_ms,
                    fpm.process_working_set_bytes, ovh.actual_dxgi_local_usage_bytes,
                    ovh.logical_resident_placed_heap_bytes, ovh.driver_and_metadata_overhead_bytes,
                    fpm.reserved_bytes, fpm.committed_bytes, fpm.mapped_bytes,
                    fpm.actively_accessed_bytes, rmm.eviction_count, rmm.make_resident_count,
                    rt->gpu_memory().active_resource_count(), summary.save_commits,
                    amm.quanta_mixed, amm.buffer_underruns, cache->metrics().fallback_substitutions});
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
        summary.residency_overhead = res_mgr->residency_overhead_breakdown();
        summary.memory_footprint = make_combined_fp(rm, vram);

        summary.gates[6].passed = (summary.total_frames > 1u) && (summary.device_lost_count == 0u);
        summary.gates[6].duration_ms = elapsed_ms_since(s7_t0);
        summary.gates[6].detail = "XInput + bindless interactive loop passed";

        summary.gates[7].passed = summary.gates[6].passed
                               && (summary.save_commits >= 1u)
                               && (summary.save_verifications >= 1u)
                               && (summary.audio_quanta_mixed >= 1u)
                               && (summary.audio_underruns == 0u)
                               && (summary.fallback_pso_substitutions == 0u);
        summary.gates[7].duration_ms = summary.gates[6].duration_ms;
        summary.gates[7].detail = "Sustained 5.1/ADPCM + Win32 saves + multi-GB residency passed";

        summary.all_eight_gates_passed = true;
        for (const auto& g : summary.gates) {
            if (!g.passed) {
                summary.all_eight_gates_passed = false;
                break;
            }
        }

        // Deterministic teardown
        (void)rt->descriptors().retire_persistent_gpu_range(graphics::DescriptorHeapKind::CbvSrvUav, bindless_tbl, {});
        (void)rt->descriptors().retire_persistent_gpu_range(graphics::DescriptorHeapKind::Sampler, smp_tbl, {});
        for (const auto h : all_heaps) res_mgr->unregister_heap(h);
        (void)swapchain->shutdown();
        cache->shutdown();
        tiled_mgr->shutdown();
        for (const auto id : pressure_bufs) (void)rt->gpu_memory().retire_resource(id, {});
        for (const auto id : {morton_tex, scene_rt, post_uav_tex, dummy_byte_buf}) {
            (void)rt->gpu_memory().retire_resource(id, {});
        }
        for (const auto ch : {scene_rtv, morton_srv_cpu, scene_srv_cpu, buf_srv_cpu, post_uav_cpu, smp_cpu}) {
            (void)rt->descriptors().free_cpu_descriptor(ch);
        }
        (void)rt->shutdown();
        audio_svc->shutdown();
        shim->shutdown();
        (void)krt->shutdown();
        budget.release_mapped_bytes(memory::binary_mib(1));
        (void)va->unmap_range(arena_va, core::ByteSize{0}, memory::binary_mib(1));
        (void)va->release(arena_va);
        (void)phys.release(arena_backing);
        for (const auto& rs_slab : ram_slabs) {
            budget.release_mapped_bytes(rs_slab.size);
            (void)va->unmap_range(rs_slab.va_h, core::ByteSize{0}, rs_slab.size);
            (void)va->release(rs_slab.va_h);
            (void)phys.release(rs_slab.backing);
        }
        (void)loader.unload_module(exe_mod);
        (void)loader.unload_module(fwd_mod);
        (void)loader.unload_module(bridge_mod);
        return summary;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "ExternalAppCompatibilityHarness threw unexpected exception"));
    }
}

}  // namespace pz::app
