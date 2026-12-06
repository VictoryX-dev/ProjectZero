// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include "m11_gate_test_support.hpp"

namespace {

using namespace pz::app;
using namespace m11gate;

// ---------------------------------------------------------------------------------------
// G3
// ---------------------------------------------------------------------------------------

EntryFacts good_entry() {
    EntryFacts f;
    f.entry_invoked = true;
    f.on_guest_main_thread = true;
    f.guest_thread_id = 42;
    f.image_has_static_tls = true;
    f.static_tls_initialized = true;
    f.tls_slot = 0;
    f.initializer_tables_started = 4;
    f.initializer_tables_completed = 4;
    f.initializer_entries_run = 31;
    f.first_service_event_reached = true;
    return f;
}

TEST(GateEvalG3, AbsentFactsAreNotReached) {
    EXPECT_EQ(AppCompatGate::evaluate_g3(std::nullopt).state, GateState::NotReached);
}

TEST(GateEvalG3, PassesWithCompleteFacts) {
    const GateResult r = AppCompatGate::evaluate_g3(good_entry());
    EXPECT_EQ(r.state, GateState::Passed) << r.summary;
    EXPECT_EQ(*find_evidence(r, "thread.id"), "42");
    EXPECT_EQ(*find_evidence(r, "initializers.tables_completed"), "4");
}

// Process-attach TLS callbacks are judged from the loader record: all of them ran, on the guest main
// thread. Without the record the gate says so and does not judge.
TEST(GateEvalG3, TlsCallbacksAreJudgedOnlyWhenObservable) {
    {
        auto f = good_entry();
        f.tls_callbacks_observable = false;
        f.tls_callbacks_in_image = 2;
        const GateResult r = AppCompatGate::evaluate_g3(f);
        EXPECT_EQ(r.state, GateState::Passed) << r.summary;
        EXPECT_EQ(find_evidence(r, "tls.callbacks_in_image"), nullptr);
        EXPECT_EQ(find_evidence(r, "tls.callbacks_run")->rfind("not observable", 0), 0u);
    }
    {
        auto f = good_entry();
        f.tls_callbacks_observable = true;
        f.tls_callbacks_in_image = 2;
        f.tls_callbacks_run = 2;
        f.tls_callbacks_thread_id = f.guest_thread_id;
        const GateResult r = AppCompatGate::evaluate_g3(f);
        EXPECT_EQ(r.state, GateState::Passed) << r.summary;
        EXPECT_EQ(*find_evidence(r, "tls.callbacks_in_image"), "2");
        EXPECT_EQ(*find_evidence(r, "tls.callbacks_run"), "2");
        EXPECT_EQ(*find_evidence(r, "tls.callbacks_thread_id"), "42");
    }
    {
        auto f = good_entry();
        f.tls_callbacks_observable = true;  // an image without TLS callbacks: 0 of 0, nothing to judge
        const GateResult r = AppCompatGate::evaluate_g3(f);
        EXPECT_EQ(r.state, GateState::Passed) << r.summary;
        EXPECT_EQ(*find_evidence(r, "tls.callbacks_run"), "0");
    }
    {
        auto f = good_entry();
        f.tls_callbacks_observable = true;
        f.tls_callbacks_in_image = 2;
        f.tls_callbacks_run = 1;
        f.tls_callbacks_thread_id = f.guest_thread_id;
        const GateResult r = AppCompatGate::evaluate_g3(f);
        EXPECT_EQ(r.state, GateState::Failed);
        EXPECT_TRUE(has_diag(r, "G3_TLS_CALLBACKS_NOT_RUN"));
        EXPECT_FALSE(has_diag(r, "G3_TLS_CALLBACKS_WRONG_THREAD"));
    }
    {
        auto f = good_entry();
        f.tls_callbacks_observable = true;
        f.tls_callbacks_in_image = 1;
        f.tls_callbacks_run = 1;
        f.tls_callbacks_thread_id = f.guest_thread_id + 1u;  // e.g. the embedder's thread (W2A-6)
        const GateResult r = AppCompatGate::evaluate_g3(f);
        EXPECT_EQ(r.state, GateState::Failed);
        EXPECT_TRUE(has_diag(r, "G3_TLS_CALLBACKS_WRONG_THREAD"));
    }
}

TEST(GateEvalG3, FailureModes) {
    {
        auto f = good_entry();
        f.entry_invoked = false;
        EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g3(f), "G3_ENTRY_NOT_INVOKED"));
    }
    {
        auto f = good_entry();
        f.on_guest_main_thread = false;
        EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g3(f), "G3_WRONG_THREAD"));
    }
    {
        auto f = good_entry();
        f.static_tls_initialized = false;
        EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g3(f), "G3_TLS_NOT_INITIALIZED"));
        f.image_has_static_tls = false;  // no static TLS => nothing to initialize
        EXPECT_EQ(AppCompatGate::evaluate_g3(f).state, GateState::Passed);
    }
    {
        auto f = good_entry();
        f.initializer_tables_completed = 3;
        EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g3(f), "G3_INITIALIZERS_INCOMPLETE"));
    }
    {
        auto f = good_entry();
        f.first_service_event_reached = false;
        f.fault = GuestFaultFacts{0xC0000005u, 0x140001000ull, "access violation"};
        const GateResult r = AppCompatGate::evaluate_g3(f);
        EXPECT_EQ(r.state, GateState::Failed);
        EXPECT_TRUE(has_diag(r, "G3_FAULT_BEFORE_FIRST_SERVICE_EVENT"));
        // A fault after the first service event is not a G3 failure.
        f.first_service_event_reached = true;
        EXPECT_EQ(AppCompatGate::evaluate_g3(f).state, GateState::Passed);
    }
    {
        auto f = good_entry();
        f.first_service_event_reached = false;
        EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g3(f), "G3_NO_PROGRESS"));
        f.exited_normally = true;  // normal exit before any service event is acceptable
        EXPECT_EQ(AppCompatGate::evaluate_g3(f).state, GateState::Passed);
    }
}

// ---------------------------------------------------------------------------------------
// G4
// ---------------------------------------------------------------------------------------

ServiceFacts good_services() {
    ServiceFacts f;
    f.windowed_application = true;
    f.heap_calls = 100;
    f.file_calls = 3;
    f.thread_calls = 1;
    f.window_classes_registered = 1;
    f.windows_created = 1;
    return f;
}

TEST(GateEvalG4, Behaviour) {
    EXPECT_EQ(AppCompatGate::evaluate_g4(std::nullopt).state, GateState::NotReached);
    EXPECT_EQ(AppCompatGate::evaluate_g4(good_services()).state, GateState::Passed);

    auto rejected = good_services();
    rejected.rejections.push_back({"USER32.dll", "CreateMenu", "menus are out of scope"});
    const GateResult r = AppCompatGate::evaluate_g4(rejected);
    EXPECT_EQ(r.state, GateState::Failed);
    ASSERT_EQ(r.diagnostics.size(), 1u);
    EXPECT_EQ(r.diagnostics[0].code, "G4_SERVICE_REJECTED");
    EXPECT_EQ(r.diagnostics[0].module, "USER32.dll");
    EXPECT_EQ(r.diagnostics[0].symbol, "CreateMenu");

    auto no_class = good_services();
    no_class.window_classes_registered = 0;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g4(no_class), "G4_NO_WINDOW_CLASS"));
    auto no_window = good_services();
    no_window.windows_created = 0;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g4(no_window), "G4_NO_WINDOW"));

    auto console = good_services();
    console.windowed_application = false;
    console.window_classes_registered = 0;
    console.windows_created = 0;
    EXPECT_EQ(AppCompatGate::evaluate_g4(console).state, GateState::Passed);

    ServiceFacts idle;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g4(idle), "G4_NO_SERVICE_ACTIVITY"));
}

// ---------------------------------------------------------------------------------------
// G5
// ---------------------------------------------------------------------------------------

GraphicsFacts good_graphics() {
    GraphicsFacts f;
    f.created_through_bridge = true;
    f.debug_layer_enabled = true;
    f.device_created = true;
    f.adapter_description = "AMD Radeon RX 9070 XT";
    f.feature_level = 0xB000;
    f.command_queue_created = true;
    f.swapchain_created = true;
    f.swapchain_window_provider_owned = true;
    f.swapchain_width = 1280;
    f.swapchain_height = 720;
    f.swapchain_format = 28;
    f.swapchain_buffer_count = 2;
    f.swapchain_swap_effect = 4;
    f.info_queue_warning_messages = 2;
    return f;
}

TEST(GateEvalG5, Behaviour) {
    EXPECT_EQ(AppCompatGate::evaluate_g5(std::nullopt).state, GateState::NotReached);
    const GateResult ok = AppCompatGate::evaluate_g5(good_graphics());
    EXPECT_EQ(ok.state, GateState::Passed) << ok.summary;
    EXPECT_EQ(*find_evidence(ok, "adapter.description"), "AMD Radeon RX 9070 XT");
    EXPECT_EQ(*find_evidence(ok, "swapchain.width"), "1280");

    auto f = good_graphics();
    f.debug_layer_enabled = false;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g5(f), "G5_DEBUG_LAYER_DISABLED"));
    f = good_graphics();
    f.device_created = false;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g5(f), "G5_NO_DEVICE"));
    f = good_graphics();
    f.created_through_bridge = false;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g5(f), "G5_NOT_THROUGH_BRIDGE"));
    f = good_graphics();
    f.command_queue_created = false;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g5(f), "G5_NO_COMMAND_QUEUE"));
    f = good_graphics();
    f.swapchain_created = false;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g5(f), "G5_NO_SWAPCHAIN"));
    f = good_graphics();
    f.swapchain_window_provider_owned = false;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g5(f), "G5_SWAPCHAIN_WINDOW_NOT_PROVIDER_OWNED"));
    f = good_graphics();
    f.info_queue_error_messages = 1;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g5(f), "G5_DEBUG_LAYER_ERRORS"));
    f = good_graphics();
    f.info_queue_corruption_messages = 1;
    EXPECT_EQ(AppCompatGate::evaluate_g5(f).state, GateState::Failed);
}

// ---- WP-G3 (W2B-7): multi-device / multi-swapchain honesty, most specific diagnostic first ----

GraphicsDeviceFacts device(std::string adapter, bool debug = true, bool info_queue = true, bool software = false) {
    GraphicsDeviceFacts d;
    d.adapter_description = std::move(adapter);
    d.software_adapter = software;
    d.debug_layer_enabled = debug;
    d.info_queue_available = info_queue;
    d.feature_level = 0xB000;
    return d;
}

// good_graphics() as the guest-run path fills it: two devices observed, both with the debug layer.
GraphicsFacts good_multi_device_graphics() {
    GraphicsFacts f = good_graphics();
    f.devices = {device("AMD Radeon RX 9070 XT"), device("NVIDIA GeForce RTX 5090")};
    f.devices_created = 2;
    f.swapchains_created = 2;
    f.swapchain_id = 2;
    f.frame_swapchain_id = 2;
    return f;
}

TEST(GateEvalG5, NoDeviceIsTheFirstAndOnlyDeviceDiagnostic) {
    GraphicsFacts f;  // the guest created no device (and so no debug layer, queue or swapchain)
    const GateResult r = AppCompatGate::evaluate_g5(f);
    ASSERT_EQ(r.state, GateState::Failed);
    ASSERT_FALSE(r.diagnostics.empty());
    EXPECT_EQ(r.diagnostics.front().code, "G5_NO_DEVICE");
    EXPECT_FALSE(has_diag(r, "G5_DEBUG_LAYER_DISABLED")) << "the debug layer is a property of a device";
    // The summary names the count and every code (never only the first failure); the message is the diagnostic's.
    EXPECT_NE(r.diagnostics.front().message.find("no D3D12 device was created"), std::string::npos);
    EXPECT_EQ(r.summary, "3 check(s) failed: G5_NO_DEVICE, G5_NO_COMMAND_QUEUE, G5_NO_SWAPCHAIN");
}

TEST(GateEvalG5, EveryObservedDeviceIsListedAndMustHaveTheDebugLayer) {
    const GateResult ok = AppCompatGate::evaluate_g5(good_multi_device_graphics());
    EXPECT_EQ(ok.state, GateState::Passed) << ok.summary;
    EXPECT_EQ(*find_evidence(ok, "devices.observed"), "2");
    EXPECT_EQ(*find_evidence(ok, "adapter.0.description"), "AMD Radeon RX 9070 XT");
    EXPECT_EQ(*find_evidence(ok, "adapter.1.description"), "NVIDIA GeForce RTX 5090");
    EXPECT_EQ(*find_evidence(ok, "adapter.1.class"), "hardware");
    EXPECT_EQ(*find_evidence(ok, "adapter.1.debug_layer_enabled"), "true");

    // The second device lacks the debug layer: the first device's state must not hide it.
    auto f = good_multi_device_graphics();
    f.devices[1].debug_layer_enabled = false;
    GateResult r = AppCompatGate::evaluate_g5(f);
    EXPECT_EQ(r.state, GateState::Failed);
    ASSERT_TRUE(has_diag(r, "G5_DEBUG_LAYER_DISABLED"));
    for (const auto& d : r.diagnostics) {
        if (d.code == "G5_DEBUG_LAYER_DISABLED") {
            EXPECT_NE(d.message.find("device 1 on adapter \"NVIDIA GeForce RTX 5090\""), std::string::npos) << d.message;
        }
    }
    // Debug layer without its info queue on one device fails too.
    f = good_multi_device_graphics();
    f.devices[0].info_queue_available = false;
    r = AppCompatGate::evaluate_g5(f);
    ASSERT_TRUE(has_diag(r, "G5_DEBUG_LAYER_DISABLED"));
    EXPECT_NE(r.diagnostics.front().message.find("no info queue"), std::string::npos) << r.diagnostics.front().message;

    // A software adapter among several devices is named, not the first adapter.
    f = good_multi_device_graphics();
    f.devices[1] = device("Microsoft Basic Render Driver", true, true, true);
    f.software_adapter = true;
    r = AppCompatGate::evaluate_g5(f);
    ASSERT_TRUE(has_diag(r, "G5_SOFTWARE_ADAPTER"));
    EXPECT_NE(r.diagnostics.front().message.find("Microsoft Basic Render Driver"), std::string::npos);
    EXPECT_NE(r.summary.find("G5_SOFTWARE_ADAPTER"), std::string::npos) << r.summary;
    EXPECT_EQ(*find_evidence(r, "adapter.1.class"), "software");
}

TEST(GateEvalG5, MoreDevicesCreatedThanObservedFails) {
    auto f = good_multi_device_graphics();
    f.devices_created = 3;
    const GateResult r = AppCompatGate::evaluate_g5(f);
    EXPECT_EQ(r.state, GateState::Failed);
    ASSERT_TRUE(has_diag(r, "G5_DEVICE_NOT_OBSERVED"));
    EXPECT_NE(r.diagnostics.front().message.find("3 D3D12 device(s) were created but only 2 were observed"),
              std::string::npos);
    EXPECT_NE(r.summary.find("G5_DEVICE_NOT_OBSERVED"), std::string::npos) << r.summary;
}

TEST(GateEvalG5, SwapchainFactsMustBelongToTheCapturedFramesSwapchain) {
    auto f = good_multi_device_graphics();
    f.swapchain_id = 1;  // facts of swapchain 1, frame captured from swapchain 2
    const GateResult r = AppCompatGate::evaluate_g5(f);
    EXPECT_EQ(r.state, GateState::Failed);
    ASSERT_TRUE(has_diag(r, "G5_SWAPCHAIN_NOT_THE_CAPTURED_ONE"));
    EXPECT_NE(r.diagnostics.front().message.find("came from swapchain 2, but the swapchain facts belong to swapchain 1"),
              std::string::npos);
    EXPECT_NE(r.summary.find("G5_SWAPCHAIN_NOT_THE_CAPTURED_ONE"), std::string::npos) << r.summary;
    EXPECT_EQ(*find_evidence(r, "swapchain.id"), "1");
    EXPECT_EQ(*find_evidence(r, "swapchain.captured_frame_swapchain_id"), "2");
    f.swapchain_id.reset();  // the frame's swapchain was never recorded by the bridge
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g5(f), "G5_SWAPCHAIN_NOT_THE_CAPTURED_ONE"));
}

// ---- WP-G3 (W2B-3): optional-API probes are G4 evidence, not rejections ----

TEST(GateEvalG4, DynamicLookupMissesAreEvidenceNotRejections) {
    auto f = good_services();
    f.dynamic_lookup_misses = 9;
    for (int i = 0; i < 8; ++i) {
        f.dynamic_lookup_miss_names.push_back("kernel32.dll!Optional" + std::to_string(i));
    }
    GateResult r = AppCompatGate::evaluate_g4(f);
    EXPECT_EQ(r.state, GateState::Passed) << r.summary;
    EXPECT_EQ(*find_evidence(r, "services.dynamic_lookup_misses"), "9");
    EXPECT_EQ(*find_evidence(r, "services.dynamic_lookup_miss.1"), "kernel32.dll!Optional0");
    EXPECT_EQ(*find_evidence(r, "services.dynamic_lookup_miss.8"), "kernel32.dll!Optional7");
    EXPECT_EQ(find_evidence(r, "services.dynamic_lookup_miss.9"), nullptr);
    f.dynamic_lookup_misses_lower_bound = true;
    r = AppCompatGate::evaluate_g4(f);
    EXPECT_EQ(r.state, GateState::Passed);
    EXPECT_EQ(find_evidence(r, "services.dynamic_lookup_misses")->rfind("9 (lower bound", 0), 0u);
    EXPECT_EQ(*find_evidence(AppCompatGate::evaluate_g4(good_services()), "services.dynamic_lookup_misses"), "0");
}

// ---------------------------------------------------------------------------------------
// G6
// ---------------------------------------------------------------------------------------

PipelineFacts good_pipeline() {
    PipelineFacts f;
    f.debug_layer_enabled = true;
    f.shader_compiles_requested = 2;
    f.shader_compiles_succeeded = 2;
    f.pipeline_creation_messages = 1;
    return f;
}

TEST(GateEvalG6, Behaviour) {
    EXPECT_EQ(AppCompatGate::evaluate_g6(std::nullopt).state, GateState::NotReached);
    EXPECT_EQ(AppCompatGate::evaluate_g6(good_pipeline()).state, GateState::Passed);

    auto f = good_pipeline();
    f.pipeline_creation_messages = 0;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g6(f), "G6_NO_PIPELINE_STATE"));
    f = good_pipeline();
    f.shader_compiles_succeeded = 1;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g6(f), "G6_SHADER_COMPILE_FAILED"));
    f = good_pipeline();
    f.shader_compiles_succeeded = 3;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g6(f), "G6_COMPILE_COUNT_INCONSISTENT"));
    f = good_pipeline();
    f.info_queue_error_messages = 2;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g6(f), "G6_DEBUG_LAYER_ERRORS"));
    f = good_pipeline();
    f.info_queue_corruption_messages = 1;
    EXPECT_EQ(AppCompatGate::evaluate_g6(f).state, GateState::Failed);
    f = good_pipeline();
    f.debug_layer_enabled = false;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g6(f), "G6_DEBUG_LAYER_DISABLED"));
}

// WP-G3 (W2B-10 gate side): a lost debug-message observation is never "clean".
TEST(GateEvalG5, DebugObservationLostFailsBeforeAnyCleanDebugLayerClaim) {
    auto f = good_graphics();
    ASSERT_EQ(AppCompatGate::evaluate_g5(f).state, GateState::Passed);
    f.info_queue_observation_lost = 2;
    f.info_queue_observation_loss_reasons = {"message callback unregistered by the guest", "storage filter replaced"};
    const GateResult r = AppCompatGate::evaluate_g5(f);
    EXPECT_EQ(r.state, GateState::Failed);
    ASSERT_FALSE(r.diagnostics.empty());
    EXPECT_EQ(r.diagnostics.front().code, "G5_DEBUG_OBSERVATION_LOST");
    EXPECT_EQ(r.summary.find("clean debug layer"), std::string::npos) << r.summary;
    EXPECT_EQ(*find_evidence(r, "infoqueue.observation_lost"), "2");
    EXPECT_EQ(*find_evidence(r, "infoqueue.observation_loss.1"), "message callback unregistered by the guest");
    EXPECT_EQ(*find_evidence(r, "infoqueue.observation_loss.2"), "storage filter replaced");
}

TEST(GateEvalG6, DebugObservationLostFailsG6) {
    auto f = good_pipeline();
    f.info_queue_observation_lost = 1;
    f.info_queue_observation_loss_reasons = {"info queue cleared by the guest"};
    const GateResult r = AppCompatGate::evaluate_g6(f);
    EXPECT_EQ(r.state, GateState::Failed);
    EXPECT_TRUE(has_diag(r, "G6_DEBUG_OBSERVATION_LOST"));
    EXPECT_EQ(*find_evidence(r, "infoqueue.observation_lost"), "1");
    EXPECT_EQ(*find_evidence(r, "infoqueue.observation_loss.1"), "info queue cleared by the guest");
    f.info_queue_observation_lost = 0;
    EXPECT_EQ(AppCompatGate::evaluate_g6(f).state, GateState::Passed);
}

// ---------------------------------------------------------------------------------------
// Image criteria (G7)
// ---------------------------------------------------------------------------------------

RgbaImage solid(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a = 255) {
    RgbaImage img;
    img.width = w;
    img.height = h;
    img.rgba.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
        img.rgba[i * 4 + 0] = r;
        img.rgba[i * 4 + 1] = g;
        img.rgba[i * 4 + 2] = b;
        img.rgba[i * 4 + 3] = a;
    }
    return img;
}

// 100x100 = 10000 pixels: `differing` pixels get a second colour.
RgbaImage with_differing(std::size_t differing) {
    RgbaImage img = solid(100, 100, 0, 51, 102);
    for (std::size_t i = 0; i < differing; ++i) {
        img.rgba[i * 4 + 0] = 255;
    }
    return img;
}

TEST(GateImageCriteria, UniformImageIsNotNonUniform) {
    const auto stats = analyze_rgba8(solid(64, 64, 0, 51, 102));
    ASSERT_TRUE(stats.has_value());
    EXPECT_EQ(stats->distinct_colors, 1u);
    EXPECT_EQ(stats->differing_from_modal, 0u);
    EXPECT_FALSE(stats->non_uniform);
    EXPECT_EQ(stats->modal_color_rgba, 0x003366FFu);
}

TEST(GateImageCriteria, OnePercentBoundary) {
    const auto below = analyze_rgba8(with_differing(99));  // 0.99 %
    ASSERT_TRUE(below.has_value());
    EXPECT_EQ(below->distinct_colors, 2u);
    EXPECT_EQ(below->differing_from_modal, 99u);
    EXPECT_FALSE(below->non_uniform);

    const auto exact = analyze_rgba8(with_differing(100));  // exactly 1 %
    ASSERT_TRUE(exact.has_value());
    EXPECT_TRUE(exact->non_uniform);

    const auto above = analyze_rgba8(with_differing(101));
    ASSERT_TRUE(above.has_value());
    EXPECT_TRUE(above->non_uniform);
}

TEST(GateImageCriteria, ModalColourIsTheMostFrequentNotTheFirst) {
    RgbaImage img = solid(10, 10, 1, 2, 3);
    for (std::size_t i = 0; i < 30; ++i) {  // 30 pixels of another colour, 70 modal
        img.rgba[i * 4 + 0] = 9;
    }
    const auto stats = analyze_rgba8(img);
    ASSERT_TRUE(stats.has_value());
    EXPECT_EQ(stats->modal_pixel_count, 70u);
    EXPECT_EQ(stats->modal_color_rgba, 0x010203FFu);
    EXPECT_EQ(stats->differing_from_modal, 30u);
}

TEST(GateImageCriteria, InvalidImagesAreRejected) {
    RgbaImage bad;
    EXPECT_FALSE(analyze_rgba8(bad).has_value());
    bad = solid(4, 4, 0, 0, 0);
    bad.rgba.pop_back();
    EXPECT_FALSE(analyze_rgba8(bad).has_value());
    bad = solid(4, 4, 0, 0, 0);
    bad.width = RgbaImage::kMaxDimension + 1;
    EXPECT_FALSE(analyze_rgba8(bad).has_value());
}

TEST(GateImageCriteria, Fnv1a64KnownVectorsAndImageHash) {
    const auto hash = [](std::string_view s) {
        return fnv1a64(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
    };
    EXPECT_EQ(hash(""), 0xcbf29ce484222325ull);
    EXPECT_EQ(hash("a"), 0xaf63dc4c8601ec8cull);
    EXPECT_EQ(hash("foobar"), 0x85944171f73967e8ull);
    const RgbaImage img = with_differing(10);
    EXPECT_EQ(analyze_rgba8(img)->fnv1a64, fnv1a64(img.rgba));
}

TEST(GateImageCriteria, DifferentialTolerance) {
    const RgbaImage a = solid(8, 8, 100, 100, 100);
    RgbaImage b = a;
    const auto same = diff_rgba8(a, b, 0);
    ASSERT_TRUE(same.has_value());
    EXPECT_TRUE(same->within_tolerance);
    EXPECT_EQ(same->max_channel_difference, 0u);
    EXPECT_EQ(same->mismatching_pixels, 0u);

    b.rgba[0] = 103;          // pixel 0, R +3
    b.rgba[4 * 5 + 2] = 96;   // pixel 5, B -4
    const auto tight = diff_rgba8(a, b, 2);
    ASSERT_TRUE(tight.has_value());
    EXPECT_FALSE(tight->within_tolerance);
    EXPECT_EQ(tight->max_channel_difference, 4u);
    EXPECT_EQ(tight->mismatching_pixels, 2u);

    const auto edge = diff_rgba8(a, b, 3);  // 3 is within tolerance, 4 is not
    EXPECT_EQ(edge->mismatching_pixels, 1u);
    EXPECT_FALSE(edge->within_tolerance);

    const auto loose = diff_rgba8(a, b, 4);
    EXPECT_TRUE(loose->within_tolerance);
    EXPECT_EQ(loose->max_channel_difference, 4u);

    b.rgba[3] = 0;  // alpha channel participates
    EXPECT_EQ(diff_rgba8(a, b, 4)->mismatching_pixels, 1u);
    EXPECT_EQ(diff_rgba8(a, b, 4)->max_channel_difference, 255u);

    const RgbaImage other = solid(8, 4, 0, 0, 0);
    EXPECT_FALSE(diff_rgba8(a, other, 0).has_value());
}

// ---------------------------------------------------------------------------------------
// G7
// ---------------------------------------------------------------------------------------

FrameFacts good_frame() {
    FrameFacts f;
    f.capture = with_differing(500);
    f.present_index = 2;
    f.present_hresult = 0;
    f.device_removed = false;
    f.debug_layer_error_count = 0;
    f.capture_png_path = "frame2.png";
    return f;
}

TEST(GateEvalG7, Behaviour) {
    EXPECT_EQ(AppCompatGate::evaluate_g7(std::nullopt).state, GateState::NotReached);
    const GateResult ok = AppCompatGate::evaluate_g7(good_frame());
    EXPECT_EQ(ok.state, GateState::Passed) << ok.summary;
    EXPECT_EQ(*find_evidence(ok, "image.distinct_colors"), "2");
    EXPECT_EQ(*find_evidence(ok, "capture.png"), "frame2.png");
    EXPECT_NE(find_evidence(ok, "image.fnv1a64"), nullptr);

    auto f = good_frame();
    f.capture = solid(100, 100, 0, 51, 102);
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g7(f), "G7_UNIFORM_IMAGE"));
    f = good_frame();
    f.capture = with_differing(99);
    EXPECT_EQ(AppCompatGate::evaluate_g7(f).state, GateState::Failed);
    f.capture = with_differing(100);
    EXPECT_EQ(AppCompatGate::evaluate_g7(f).state, GateState::Passed);

    f = good_frame();
    f.present_hresult = static_cast<std::int32_t>(0x887A0005u);
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g7(f), "G7_PRESENT_FAILED"));
    f = good_frame();
    f.device_removed = true;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g7(f), "G7_DEVICE_REMOVED"));
    f = good_frame();
    f.debug_layer_error_count = 1;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g7(f), "G7_DEBUG_LAYER_ERRORS"));
    f = good_frame();
    f.capture.reset();
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g7(f), "G7_NO_CAPTURE"));
    f = good_frame();
    f.capture->rgba.pop_back();
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g7(f), "G7_CAPTURE_INVALID"));
}

// WP-G3 (W2B-7): the judged present must be the captured one (same swapchain).
TEST(GateEvalG7, JudgedPresentMustComeFromTheCapturedSwapchain) {
    auto f = good_frame();
    f.capture_swapchain_id = 2;
    f.present_swapchain_id = 2;
    GateResult r = AppCompatGate::evaluate_g7(f);
    EXPECT_EQ(r.state, GateState::Passed) << r.summary;
    EXPECT_EQ(*find_evidence(r, "capture.swapchain_id"), "2");
    EXPECT_EQ(*find_evidence(r, "present.swapchain_id"), "2");
    f.present_swapchain_id = 1;
    r = AppCompatGate::evaluate_g7(f);
    EXPECT_EQ(r.state, GateState::Failed);
    ASSERT_TRUE(has_diag(r, "G7_SWAPCHAIN_MISMATCH"));
    EXPECT_NE(r.diagnostics.front().message.find("captured from swapchain 2 but its completion was reported for swapchain 1"),
              std::string::npos);
    EXPECT_EQ(r.summary, "1 check(s) failed: G7_SWAPCHAIN_MISMATCH");
}

TEST(GateEvalG7, FnvReportedByProviderMustMatch) {
    auto f = good_frame();
    f.reported_fnv1a64 = analyze_rgba8(*f.capture)->fnv1a64;
    EXPECT_EQ(AppCompatGate::evaluate_g7(f).state, GateState::Passed);
    *f.reported_fnv1a64 ^= 1u;
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g7(f), "G7_FNV_MISMATCH"));
}

TEST(GateEvalG7, DifferentialAgainstReference) {
    auto f = good_frame();
    f.reference = *f.capture;
    f.per_channel_tolerance = 0;
    GateResult r = AppCompatGate::evaluate_g7(f);
    EXPECT_EQ(r.state, GateState::Passed) << r.summary;
    EXPECT_EQ(*find_evidence(r, "reference.mismatching_pixels"), "0");
    EXPECT_EQ(*find_evidence(r, "reference.max_channel_difference"), "0");

    f.reference->rgba[2] = static_cast<std::uint8_t>(f.reference->rgba[2] + 5);
    r = AppCompatGate::evaluate_g7(f);
    EXPECT_EQ(r.state, GateState::Failed);
    EXPECT_TRUE(has_diag(r, "G7_DIFFERENTIAL_EXCEEDED"));
    EXPECT_EQ(*find_evidence(r, "reference.max_channel_difference"), "5");
    EXPECT_EQ(*find_evidence(r, "reference.mismatching_pixels"), "1");

    f.per_channel_tolerance = 5;
    EXPECT_EQ(AppCompatGate::evaluate_g7(f).state, GateState::Passed);

    f.reference = solid(10, 10, 0, 0, 0);  // dimension mismatch
    EXPECT_TRUE(has_diag(AppCompatGate::evaluate_g7(f), "G7_DIFFERENTIAL_ERROR"));
}

// ---------------------------------------------------------------------------------------
// complete_report
// ---------------------------------------------------------------------------------------

TEST(GateObserver, CompleteReportEvaluatesFactsInOrderAndStopsAtTheFirstFailure) {
    AppGateReport report = AppGateReport::begin("x.exe", "base");
    for (const GateId id : {GateId::G1, GateId::G2}) {
        GateResult g;
        g.id = id;
        g.state = GateState::Passed;
        report.record(g);
    }
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    auto bad_graphics = good_graphics();
    bad_graphics.swapchain_created = false;
    obs.graphics = bad_graphics;
    obs.pipeline = good_pipeline();
    obs.frame = good_frame();
    AppCompatGate::complete_report(report, &obs);
    EXPECT_EQ(report.gates[2].state, GateState::Passed);
    EXPECT_EQ(report.gates[3].state, GateState::Passed);
    EXPECT_EQ(report.gates[4].state, GateState::Failed);
    EXPECT_EQ(report.gates[5].state, GateState::NotReached);
    EXPECT_EQ(report.gates[6].state, GateState::NotReached);
    EXPECT_NE(report.gates[5].summary.find("blocked by G5"), std::string::npos);
    EXPECT_FALSE(report.all_evaluated_gates_passed());
}

TEST(GateObserver, AllGatesPassOnlyWithFactsForEveryGate) {
    AppGateReport report = AppGateReport::begin("x.exe", "base");
    for (const GateId id : {GateId::G1, GateId::G2}) {
        GateResult g;
        g.id = id;
        g.state = GateState::Passed;
        report.record(g);
    }
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    obs.graphics = good_graphics();
    obs.pipeline = good_pipeline();
    obs.frame = good_frame();
    AppCompatGate::complete_report(report, &obs);
    EXPECT_EQ(report.count(GateState::Passed), 7u);
    EXPECT_EQ(report.count(GateState::NotReached), 3u);
    EXPECT_TRUE(report.all_evaluated_gates_passed());

    // Missing facts for G4 leave G4 NotReached and block everything after it.
    AppGateReport partial = AppGateReport::begin("x.exe", "base");
    for (const GateId id : {GateId::G1, GateId::G2}) {
        GateResult g;
        g.id = id;
        g.state = GateState::Passed;
        partial.record(g);
    }
    obs.services.reset();
    AppCompatGate::complete_report(partial, &obs);
    EXPECT_EQ(partial.gates[2].state, GateState::Passed);
    for (std::size_t i = 3; i < kGateCount; ++i) {
        EXPECT_EQ(partial.gates[i].state, GateState::NotReached) << i;
    }
}

// ---------------------------------------------------------------------------------------
// Guest fault attribution
// ---------------------------------------------------------------------------------------

AppGateReport report_with_g1_g2_passed() {
    AppGateReport report = AppGateReport::begin("x.exe", "base");
    for (const GateId id : {GateId::G1, GateId::G2}) {
        GateResult g;
        g.id = id;
        g.state = GateState::Passed;
        report.record(g);
    }
    return report;
}

GuestFaultFacts av_fault() {
    return GuestFaultFacts{0xC0000005u, 0x140001000ull, "access violation reading 0x0"};
}

void expect_fault_attributed(const GateResult& g) {
    EXPECT_EQ(g.state, GateState::Failed);
    ASSERT_TRUE(has_diag(g, "GUEST_FAULT"));
    for (const auto& d : g.diagnostics) {
        if (d.code != "GUEST_FAULT") continue;
        EXPECT_NE(d.message.find("0xC0000005"), std::string::npos) << d.message;
        EXPECT_NE(d.message.find("0x0000000140001000"), std::string::npos) << d.message;
        EXPECT_NE(d.message.find("access violation reading 0x0"), std::string::npos) << d.message;
    }
    ASSERT_NE(find_evidence(g, "fault.code"), nullptr);
    EXPECT_EQ(*find_evidence(g, "fault.code"), "0xC0000005");
    ASSERT_NE(find_evidence(g, "fault.address"), nullptr);
    EXPECT_EQ(*find_evidence(g, "fault.address"), "0x0000000140001000");
    ASSERT_NE(find_evidence(g, "fault.description"), nullptr);
    EXPECT_EQ(*find_evidence(g, "fault.description"), "access violation reading 0x0");
}

TEST(GateFault, BeforeFirstServiceEventFailsG3AsBefore) {
    // Legacy location: EntryFacts::fault.
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.entry->first_service_event_reached = false;
    obs.entry->fault = av_fault();
    AppCompatGate::complete_report(report, &obs);
    EXPECT_EQ(report.gates[2].state, GateState::Failed);
    EXPECT_TRUE(has_diag(report.gates[2], "G3_FAULT_BEFORE_FIRST_SERVICE_EVENT"));
    expect_fault_attributed(report.gates[2]);
    for (std::size_t i = 3; i < kGateCount; ++i) {
        EXPECT_EQ(report.gates[i].state, GateState::NotReached) << i;
    }
    EXPECT_FALSE(report.fault_after_last_gate.has_value());

    // Authoritative location: GuestRunObserver::fault, entry facts without a fault.
    AppGateReport report2 = report_with_g1_g2_passed();
    GuestRunObserver obs2;
    obs2.entry = good_entry();
    obs2.entry->first_service_event_reached = false;
    obs2.fault = av_fault();
    AppCompatGate::complete_report(report2, &obs2);
    EXPECT_EQ(report2.gates[2].state, GateState::Failed);
    EXPECT_TRUE(has_diag(report2.gates[2], "G3_FAULT_BEFORE_FIRST_SERVICE_EVENT"));
    expect_fault_attributed(report2.gates[2]);
}

TEST(GateFault, AfterG3PassedAttributesToTheFirstGateWithoutFacts) {
    for (const bool legacy_location : {false, true}) {
        AppGateReport report = report_with_g1_g2_passed();
        GuestRunObserver obs;
        obs.entry = good_entry();  // first service event reached: G3 passes despite the fault
        obs.services = good_services();
        // No graphics, pipeline or frame facts.
        if (legacy_location) {
            obs.entry->fault = av_fault();
        } else {
            obs.fault = av_fault();
        }
        AppCompatGate::complete_report(report, &obs);
        EXPECT_EQ(report.gates[2].state, GateState::Passed) << legacy_location;
        EXPECT_EQ(report.gates[3].state, GateState::Passed) << legacy_location;
        EXPECT_EQ(report.gates[4].state, GateState::Failed) << legacy_location;
        expect_fault_attributed(report.gates[4]);
        EXPECT_EQ(report.gates[5].state, GateState::NotReached);
        EXPECT_EQ(report.gates[6].state, GateState::NotReached);
        EXPECT_FALSE(report.fault_after_last_gate.has_value());
        ASSERT_TRUE(report.highest_passed_gate().has_value());
        EXPECT_EQ(*report.highest_passed_gate(), GateId::G4);
        EXPECT_EQ(report.guest_fault_gate, "G5");
        EXPECT_TRUE(report.guest_ended_by_fault);
    }
}

// WP-G3 (W2B-12): G5..G7 of a guest that is not a graphics application are NotReached because they
// do not apply; a fault after G4 is not a failed graphics gate.
TEST(GateFault, AfterG4PassedInANonGraphicsApplicationFailsNoGraphicsGate) {
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    obs.graphics_absent_reason = "not a graphics application: the image imports neither d3d12.dll nor dxgi.dll";
    obs.fault = av_fault();
    AppCompatGate::complete_report(report, &obs);
    EXPECT_EQ(report.count(GateState::Passed), 4u);
    EXPECT_EQ(report.count(GateState::Failed), 0u);
    for (std::size_t i = 4; i <= 6; ++i) {
        EXPECT_EQ(report.gates[i].state, GateState::NotReached) << i;
        EXPECT_EQ(report.gates[i].summary.rfind("not a graphics application", 0), 0u) << report.gates[i].summary;
        EXPECT_FALSE(has_diag(report.gates[i], "GUEST_FAULT")) << i;
    }
    EXPECT_EQ(report.guest_fault_gate, "after_last_applicable_gate");
    ASSERT_TRUE(report.guest_fault.has_value());
    EXPECT_FALSE(report.fault_after_last_gate.has_value()) << "not after the first valid frame";
    EXPECT_TRUE(report.guest_ended_by_fault);
    const auto parsed = json::parse(report_to_json(report));
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    EXPECT_EQ(parsed->find("guest_fault")->find("attributed_to")->text, "after_last_applicable_gate");
    EXPECT_TRUE(parsed->find("guest_ended_by_fault")->boolean);

    // A fault before G4 passed is still attributed to the applicable gate.
    AppGateReport early = report_with_g1_g2_passed();
    obs.services = ServiceFacts{};  // no service activity: G4 fails on its own
    AppCompatGate::complete_report(early, &obs);
    EXPECT_EQ(early.guest_fault_gate, "G4");
    expect_fault_attributed(early.gates[3]);
}

// WP-G3 (W2B-15): a fault that prevented the device is the leading G5 diagnostic, and the summary
// names it.
TEST(GateFault, FaultBeforeTheDeviceLeadsTheG5Diagnostics) {
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    obs.graphics = GraphicsFacts{};  // factory created, then the fault: no device, queue or swapchain
    obs.pipeline = PipelineFacts{};
    obs.frame = FrameFacts{};
    obs.fault = av_fault();
    AppCompatGate::complete_report(report, &obs);
    const GateResult& g5 = report.gates[4];
    ASSERT_EQ(g5.state, GateState::Failed);
    ASSERT_GE(g5.diagnostics.size(), 2u);
    EXPECT_EQ(g5.diagnostics[0].code, "GUEST_FAULT");
    EXPECT_EQ(g5.diagnostics[1].code, "G5_NO_DEVICE");
    EXPECT_EQ(g5.summary.rfind("guest fault 0xC0000005 at 0x0000000140001000", 0), 0u) << g5.summary;
    EXPECT_NE(g5.summary.find("access violation reading 0x0"), std::string::npos) << g5.summary;
    EXPECT_EQ(report.guest_fault_gate, "G5");
}

TEST(GateFault, GuestEndedByFaultFollowsTheExitReason) {
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    obs.exit_reason = "UnhandledFault";  // no fault record captured, the exit reason alone decides
    AppCompatGate::complete_report(report, &obs);
    EXPECT_TRUE(report.guest_ended_by_fault);
    AppGateReport clean = report_with_g1_g2_passed();
    obs.exit_reason = "ExitRequested";
    AppCompatGate::complete_report(clean, &obs);
    EXPECT_FALSE(clean.guest_ended_by_fault);
    EXPECT_NE(report_to_json(clean).find("\"guest_ended_by_fault\": false"), std::string::npos);
}

TEST(GateFault, ObserverFaultTakesPrecedenceOverEntryFault) {
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.entry->fault = GuestFaultFacts{0x11111111u, 0x1ull, "stale entry fault"};
    obs.services = good_services();
    obs.fault = av_fault();
    AppCompatGate::complete_report(report, &obs);
    expect_fault_attributed(report.gates[4]);
}

TEST(GateFault, DuringG4WithItsOwnRejectionCarriesBothDiagnostics) {
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    obs.services->rejections.push_back({"USER32.dll", "CreateMenu", "menus are out of scope"});
    obs.fault = av_fault();
    AppCompatGate::complete_report(report, &obs);
    EXPECT_EQ(report.gates[2].state, GateState::Passed);
    const GateResult& g4 = report.gates[3];
    EXPECT_EQ(g4.state, GateState::Failed);
    EXPECT_TRUE(has_diag(g4, "G4_SERVICE_REJECTED"));
    expect_fault_attributed(g4);
    EXPECT_EQ(*find_evidence(g4, "services.rejection_count"), "1");
    for (std::size_t i = 4; i < kGateCount; ++i) {
        EXPECT_EQ(report.gates[i].state, GateState::NotReached) << i;
    }

    // Later gates WITH facts are blocked by the sequencing rule, not evaluated.
    AppGateReport blocked = report_with_g1_g2_passed();
    obs.graphics = good_graphics();
    obs.pipeline = good_pipeline();
    obs.frame = good_frame();
    AppCompatGate::complete_report(blocked, &obs);
    EXPECT_EQ(blocked.gates[3].state, GateState::Failed);
    for (std::size_t i = 4; i <= 6; ++i) {
        EXPECT_EQ(blocked.gates[i].state, GateState::NotReached) << i;
        EXPECT_NE(blocked.gates[i].summary.find("blocked by G4"), std::string::npos) << i;
    }
}

TEST(GateFault, AfterAllGatesPassedIsRecordedAndEmittedInJson) {
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    obs.graphics = good_graphics();
    obs.pipeline = good_pipeline();
    obs.frame = good_frame();
    obs.fault = av_fault();
    AppCompatGate::complete_report(report, &obs);
    EXPECT_EQ(report.count(GateState::Passed), 7u);
    EXPECT_EQ(report.count(GateState::Failed), 0u);
    for (std::size_t i = 2; i <= 6; ++i) {
        EXPECT_FALSE(has_diag(report.gates[i], "GUEST_FAULT")) << i;
    }
    ASSERT_TRUE(report.fault_after_last_gate.has_value());
    EXPECT_EQ(report.fault_after_last_gate->fault_code, 0xC0000005u);
    EXPECT_EQ(report.fault_after_last_gate->address, 0x140001000ull);
    EXPECT_EQ(report.fault_after_last_gate->description, "access violation reading 0x0");

    const auto parsed = json::parse(report_to_json(report));
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    const json::Value* f = parsed->find("fault_after_last_gate");
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(f->kind, json::Kind::Object);
    EXPECT_EQ(f->find("code")->text, "0xC0000005");
    EXPECT_EQ(f->find("address")->text, "0x0000000140001000");
    EXPECT_EQ(f->find("description")->text, "access violation reading 0x0");
    EXPECT_EQ(parsed->find("highest_passed_gate")->text, "G7");
    // W2B-13: the gates stay Passed, but the run is not clean.
    EXPECT_TRUE(report.guest_ended_by_fault);
    ASSERT_NE(parsed->find("guest_ended_by_fault"), nullptr);
    EXPECT_EQ(parsed->find("guest_ended_by_fault")->kind, json::Kind::Bool);
    EXPECT_TRUE(parsed->find("guest_ended_by_fault")->boolean);

    // Legacy location behaves identically.
    AppGateReport legacy = report_with_g1_g2_passed();
    obs.fault.reset();
    obs.entry->fault = av_fault();
    AppCompatGate::complete_report(legacy, &obs);
    EXPECT_TRUE(legacy.fault_after_last_gate.has_value());
}

TEST(GateFault, NoFaultLeavesEverythingUnchangedAndJsonMemberNull) {
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    obs.graphics = good_graphics();
    obs.pipeline = good_pipeline();
    obs.frame = good_frame();
    AppCompatGate::complete_report(report, &obs);
    EXPECT_EQ(report.count(GateState::Passed), 7u);
    EXPECT_FALSE(report.fault_after_last_gate.has_value());
    const auto parsed = json::parse(report_to_json(report));
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    const json::Value* f = parsed->find("fault_after_last_gate");
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(f->kind, json::Kind::Null);

    AppGateReport none = report_with_g1_g2_passed();
    AppCompatGate::complete_report(none, nullptr);
    EXPECT_FALSE(none.fault_after_last_gate.has_value());
}

// ---------------------------------------------------------------------------------------
// highest_passed_gate / passed_through
// ---------------------------------------------------------------------------------------

TEST(GateReportProgress, HighestPassedGateAndPassedThrough) {
    AppGateReport fresh = AppGateReport::begin("x.exe", "base");
    EXPECT_FALSE(fresh.highest_passed_gate().has_value());
    for (std::size_t i = 0; i < kGateCount; ++i) {
        EXPECT_FALSE(fresh.passed_through(static_cast<GateId>(i))) << i;
    }

    // Only G1 passed: all_evaluated_gates_passed() is true, but the application got no further.
    AppGateReport only_g1 = AppGateReport::begin("x.exe", "base");
    GateResult g1;
    g1.id = GateId::G1;
    g1.state = GateState::Passed;
    only_g1.record(g1);
    AppCompatGate::complete_report(only_g1, nullptr);
    EXPECT_TRUE(only_g1.all_evaluated_gates_passed());
    ASSERT_TRUE(only_g1.highest_passed_gate().has_value());
    EXPECT_EQ(*only_g1.highest_passed_gate(), GateId::G1);
    EXPECT_TRUE(only_g1.passed_through(GateId::G1));
    EXPECT_FALSE(only_g1.passed_through(GateId::G2));
    EXPECT_FALSE(only_g1.passed_through(GateId::G10));

    // G1 failed: nothing passed.
    AppGateReport g1_failed = AppGateReport::begin("x.exe", "base");
    GateResult bad;
    bad.id = GateId::G1;
    bad.state = GateState::Failed;
    g1_failed.record(bad);
    EXPECT_FALSE(g1_failed.highest_passed_gate().has_value());
    EXPECT_FALSE(g1_failed.passed_through(GateId::G1));

    // G1..G4 passed, G5 failed.
    AppGateReport report = report_with_g1_g2_passed();
    GuestRunObserver obs;
    obs.entry = good_entry();
    obs.services = good_services();
    auto bad_graphics = good_graphics();
    bad_graphics.swapchain_created = false;
    obs.graphics = bad_graphics;
    obs.pipeline = good_pipeline();
    obs.frame = good_frame();
    AppCompatGate::complete_report(report, &obs);
    ASSERT_TRUE(report.highest_passed_gate().has_value());
    EXPECT_EQ(*report.highest_passed_gate(), GateId::G4);
    EXPECT_TRUE(report.passed_through(GateId::G1));
    EXPECT_TRUE(report.passed_through(GateId::G4));
    EXPECT_FALSE(report.passed_through(GateId::G5));
    EXPECT_FALSE(report.passed_through(GateId::G7));

    // All of G1..G7 passed.
    AppGateReport full = report_with_g1_g2_passed();
    obs.graphics = good_graphics();
    AppCompatGate::complete_report(full, &obs);
    EXPECT_EQ(*full.highest_passed_gate(), GateId::G7);
    EXPECT_TRUE(full.passed_through(GateId::G7));
    EXPECT_FALSE(full.passed_through(GateId::G8));

    // "Unbroken run": a Passed gate after a non-Passed gate does not count (constructed directly).
    AppGateReport hole = AppGateReport::begin("x.exe", "base");
    hole.gates[0].state = GateState::Passed;
    hole.gates[2].state = GateState::Passed;
    EXPECT_EQ(*hole.highest_passed_gate(), GateId::G1);
    EXPECT_FALSE(hole.passed_through(GateId::G3));
}

}  // namespace
