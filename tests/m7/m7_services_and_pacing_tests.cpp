// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/kernel/guest_thread.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/audio_service.hpp"
#include "pz/services/input_service.hpp"

namespace pz::m7::tests {
namespace {

struct GuestServicesBridge {
    services::InputService* input{nullptr};
    services::AudioService* audio{nullptr};
    std::uint64_t reported_ticks{0};
};
GuestServicesBridge* g_svc_bridge = nullptr;

extern "C" std::uint64_t pz_host_m7_poll_gamepad(std::uint32_t port, void* out_snapshot) {
    if (g_svc_bridge == nullptr || g_svc_bridge->input == nullptr || out_snapshot == nullptr) {
        return 1ULL;
    }
    auto res = g_svc_bridge->input->poll_port(port);
    if (!res.has_value()) {
        return 2ULL;
    }
    std::memcpy(out_snapshot, &(*res), sizeof(services::GamepadSnapshot));
    return 0ULL;
}

extern "C" std::uint64_t pz_host_m7_submit_audio(
    std::uint32_t voice_id,
    const float* interleaved_stereo_f32,
    std::uint32_t frame_count,
    float gain) {
    if (g_svc_bridge == nullptr || g_svc_bridge->audio == nullptr ||
        interleaved_stereo_f32 == nullptr || frame_count == 0u) {
        return 1ULL;
    }
    const std::span<const float> samples{
        interleaved_stereo_f32, static_cast<std::size_t>(frame_count) * 2u};
    auto res = g_svc_bridge->audio->submit_voice_f32(
        voice_id, samples, services::AudioVoiceParams{.gain = gain, .pan = 0.0f});
    return res.has_value() ? 0ULL : 2ULL;
}

extern "C" void pz_host_m7_report_checksum(
    std::uint32_t worker_idx,
    std::uint64_t tick_count,
    std::uint64_t frame_idx) {
    (void)worker_idx;
    (void)frame_idx;
    if (g_svc_bridge != nullptr) {
        g_svc_bridge->reported_ticks += tick_count;
    }
}

TEST(M7ServicesAndPacingTest, InputAndAudioServicesDeadzoneMixingAndClamping) {
    // 1. Radial deadzone math
    float ox = 0.0f;
    float oy = 0.0f;
    services::InputService::normalize_radial_deadzone(0.10f, 0.10f, 0.20f, ox, oy);
    EXPECT_FLOAT_EQ(ox, 0.0f);
    EXPECT_FLOAT_EQ(oy, 0.0f);

    services::InputService::normalize_radial_deadzone(0.60f, 0.0f, 0.20f, ox, oy);
    EXPECT_NEAR(ox, 0.50f, 1e-4f);
    EXPECT_FLOAT_EQ(oy, 0.0f);

    auto in_res = services::InputService::create(services::InputServiceConfig{
        .backend = services::InputBackendMode::SyntheticScripted,
    });
    ASSERT_TRUE(in_res.has_value()) << in_res.error().message;
    auto input = std::move(*in_res);

    input->advance_synthetic_clock(1.25);
    const auto snap = input->poll_port(0);
    ASSERT_TRUE(snap.has_value());
    EXPECT_TRUE(snap->connected);
    EXPECT_FALSE(input->poll_port(services::kMaxGamepadPorts).has_value());

    ASSERT_TRUE(input->set_vibration(0, services::VibrationState{0.5f, 0.25f}).has_value());
    const auto vib = input->query_vibration(0);
    ASSERT_TRUE(vib.has_value());
    EXPECT_FLOAT_EQ(vib->low_freq_motor, 0.5f);

    // Host XInput probe must never crash even if no physical controller is attached
    auto xinput_res = services::InputService::create(services::InputServiceConfig{
        .backend = services::InputBackendMode::HostXInputDynamic,
    });
    ASSERT_TRUE(xinput_res.has_value());
    EXPECT_TRUE((*xinput_res)->poll_port(0).has_value());

    // 2. AudioService 48 kHz multi-voice mixing + [-1, +1] clamping
    auto aud_res = services::AudioService::create(services::AudioServiceConfig{
        .backend = services::AudioBackendMode::NullDeterministic,
        .quantum_frames = 480,
        .voice_ring_frames = 4800,
        .master_gain = 1.0f,
    });
    ASSERT_TRUE(aud_res.has_value()) << aud_res.error().message;
    auto audio = std::move(*aud_res);

    std::vector<float> loud_voice(480u * 2u, 0.85f);
    ASSERT_TRUE(audio->submit_voice_f32(0, loud_voice, {.gain = 1.0f, .pan = 0.0f}).has_value());
    ASSERT_TRUE(audio->submit_voice_f32(1, loud_voice, {.gain = 1.0f, .pan = 0.0f}).has_value());

    std::vector<float> mixed(480u * 2u, 0.0f);
    const auto frames_mixed = audio->mix_next_quantum(mixed);
    ASSERT_TRUE(frames_mixed.has_value());
    EXPECT_EQ(*frames_mixed, 480u);
    for (const float s : mixed) {
        EXPECT_LE(s, 1.0f);
        EXPECT_GE(s, -1.0f);
    }

    const auto am = audio->metrics();
    EXPECT_EQ(am.quanta_mixed, 1u);
    EXPECT_EQ(am.frames_mixed, 480u);
    EXPECT_EQ(am.voice_submissions, 2u);
    audio->shutdown();
}

TEST(M7ServicesAndPacingTest, GuestHeavyPayloadDrivesInputAudioAndStaticTls) {
    exec::StaticTlsSlotBank::instance().set_donor_search_directory(PZ_TLS_DONOR_DIR);

    auto input = *services::InputService::create();
    auto audio = *services::AudioService::create();
    GuestServicesBridge bridge{input.get(), audio.get(), 0ULL};
    g_svc_bridge = &bridge;

    memory::MemoryBudgetTracker budget{memory::MemoryBudgetConfig::series_s_pressure_profile()};
    memory::PhysicalMemoryManager phys{budget};
    memory::GuestVaConfig va_cfg{};
    va_cfg.aperture_size = memory::binary_mib(32);
    va_cfg.mode = memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *memory::GuestVaManager::create(va_cfg, budget, phys);
    exec::UnwindRegistry unwind{};
    exec::ModuleLoader loader{*va, phys, unwind};
    exec::ExecutionEngine engine{loader, *va};

    kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = std::filesystem::temp_directory_path();
    auto krt = *kernel::KernelRuntime::create(kcfg, *va, loader, engine);

    exec::HostImportRegistry imports{};
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_guest_poll_gamepad",
        &pz_host_m7_poll_gamepad).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_guest_submit_audio_frames",
        &pz_host_m7_submit_audio).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_report_checksum",
        &pz_host_m7_report_checksum).has_value());

    const auto payload_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m7_heavy_workload.dll";
    std::ifstream mfile(payload_path, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(mfile.is_open()) << payload_path.string();
    std::vector<std::byte> mod_bytes(static_cast<std::size_t>(mfile.tellg()));
    mfile.seekg(0, std::ios::beg);
    mfile.read(reinterpret_cast<char*>(mod_bytes.data()), static_cast<std::streamsize>(mod_bytes.size()));

    auto mod = *loader.load_module(mod_bytes, imports);
    auto entry_fn = *loader.resolve_export(mod, "pz_m7_heavy_worker_tick");

    auto backing = *phys.allocate(memory::PhysicalBackingDesc{
        .size = memory::binary_kib(64),
        .max_access = platform::vm::PageAccess::ReadWrite,
    });
    auto va_h = *va->reserve(memory::VaReserveParams{memory::binary_kib(64), core::GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(va_h, core::ByteSize{0}, memory::binary_kib(64), backing,
        core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value());
    auto* base = static_cast<std::byte*>(va->query_allocation(va_h)->host_base.as_ptr());

    struct PzM7HeavyWorkerArgs {
        std::uint32_t worker_index;
        std::uint32_t frame_index;
        std::uint32_t audio_frames;
        std::uint32_t submit_audio;
        std::uint64_t out_gamepad_ptr;
    };
    auto* args = reinterpret_cast<PzM7HeavyWorkerArgs*>(base);
    auto* snap_out = reinterpret_cast<services::GamepadSnapshot*>(base + 1024);
    *args = PzM7HeavyWorkerArgs{
        .worker_index = 0,
        .frame_index = 1,
        .audio_frames = 256,
        .submit_audio = 1,
        .out_gamepad_ptr = reinterpret_cast<std::uintptr_t>(snap_out),
    };

    kernel::GuestThreadDesc td{};
    td.module = mod;
    td.entry_point = entry_fn;
    td.arg0 = reinterpret_cast<std::uintptr_t>(args);
    auto thr = *krt->threads().create_thread(td);
    ASSERT_EQ(krt->threads().join_thread(thr.first, core::Duration{5'000'000'000ULL})->status,
        kernel::WaitStatus::Signaled);
    auto thr_obj = *krt->handles().resolve_as<kernel::GuestThread>(
        thr.first, kernel::KernelObjectType::Thread, kernel::kAccessAll);
    EXPECT_EQ(thr_obj->info().exit_code, 0ULL);
    EXPECT_TRUE(krt->handles().close(thr.first).has_value());

    EXPECT_TRUE(snap_out->connected);
    EXPECT_EQ(bridge.reported_ticks, 1ULL);
    EXPECT_GE(input->metrics().total_polls, 1u);
    EXPECT_GE(audio->metrics().voice_submissions, 1u);

    std::vector<float> mixed(480u * 2u, 0.0f);
    EXPECT_EQ(*audio->mix_next_quantum(mixed), 480u);

    EXPECT_TRUE(loader.unload_module(mod).has_value());
    EXPECT_TRUE(va->release(va_h).has_value());
    EXPECT_TRUE(phys.release(backing).has_value());
    EXPECT_TRUE(krt->shutdown().has_value());
    audio->shutdown();
    g_svc_bridge = nullptr;
}

}  // namespace
}  // namespace pz::m7::tests
