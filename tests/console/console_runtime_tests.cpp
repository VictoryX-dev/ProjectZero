// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063: targeted tests of the console runtime provider. A probe guest that imports console-only
// modules (xgameruntime.dll, d3d12_xs.dll) and loads the game runtime by name runs through
// GuestProcess; the test states how far a console-style program gets today. A copy guest proves the
// upload -> GPU -> readback path byte for byte (committed and placed buffers, a texture round trip), and
// a shader guest hands the device compute shader containers this file builds, to pin path A's policy for
// packed precompiled programs.

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "pz/abi/console_runtime.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/graphics/console_shader.hpp"

namespace {

using namespace pz::abi;

TEST(ConsoleRuntime, ProbeGuestReachesConsoleDeviceCreation) {
    auto console = ConsoleRuntimeProvider::create();
    ASSERT_TRUE(console.has_value());

    GuestProcessConfig gc{};
    gc.host_package_root = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR};
    gc.exe_relative_path = L"console_probe_app.exe";
    gc.providers = {console->get()};
    gc.timeout = std::chrono::seconds{30};
    auto gp = GuestProcess::create(std::move(gc));
    ASSERT_TRUE(gp.has_value()) << gp.error().message;
    auto loaded = (*gp)->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().detail << " " << loaded.error().module << "!" << loaded.error().symbol;
    auto status = (*gp)->run();
    ASSERT_TRUE(status.has_value()) << status.error().message;
    (*gp)->teardown();

    const ConsoleRuntimeCounters c = (*console)->counters();
    EXPECT_EQ(status->reason, GuestExitReason::ReturnedFromEntry);
    if (status->exit_code == 0x600Eu && c.device_create_refused == 1u) {
        // Only on a machine without a hardware D3D12 adapter: the refusal names why.
        GTEST_SKIP() << "console device refused: " << (*console)->device_refusal_reason();
    }
    if (status->exit_code == 0x600Cu) {
        // Only when the build found no dxc.exe (with dxil.dll) to compile the probe's shaders.
        GTEST_SKIP() << "the probe was built without its shaders (no dxc.exe at build time): its draw steps did not run";
    }
    // 0x600D: every step worked, and the console device, a command queue, allocator and list answered
    // the probe's calls through their function tables; an empty list ran on the host GPU and the queue's
    // fence signal completed; a list cleared a render target, copied it into a read-back buffer and an
    // upload buffer into another, and the guest found the clear colour and its own bytes there; two root
    // signatures serialized through d3d12_xs and two pipelines (a plain description and a stream) drew a
    // triangle coloured by a root constant buffer view plus root constants and a quad sampling a texture
    // through descriptor tables, and the pixels read back are those colours and the clear colour outside;
    // a heap took a placed buffer and a placed render target, a compute dispatch read an upload buffer
    // through a root view and wrote the placed buffer through a root unordered access view, a draw took
    // its vertices from the placed buffer into the placed target, and the guest found the dispatch's words
    // and the draw's colour read back (0x1xx names the step that failed).
    EXPECT_EQ(status->exit_code, 0x600Du);

    EXPECT_EQ(c.runtime_initialize_calls, 1u);
    EXPECT_EQ(c.runtime_uninitialize_calls, 1u);
    EXPECT_EQ(c.api_initialize_calls, 1u);
    EXPECT_EQ(c.api_uninitialize_calls, 1u);
    EXPECT_EQ(c.api_queries, 1u);
    EXPECT_EQ(c.api_queries_unimplemented, 1u);
    EXPECT_EQ(c.error_reports, 1u);
    EXPECT_EQ(c.device_create_calls, 1u);
    EXPECT_EQ(c.device_create_refused, 0u);
    EXPECT_EQ(c.devices_created, 1u);
    // One more fence, queue, allocator and list for step 7e.
    EXPECT_EQ(c.fences_created, 5u);
    EXPECT_EQ(c.queues_created, 4u);
    EXPECT_EQ(c.allocators_created, 4u);
    EXPECT_EQ(c.lists_created, 4u);
    // Committed only. Step 7c: render target, depth texture, two read-back buffers, upload; step 7d:
    // render target, texture, read-back buffer, upload; step 7e: upload, read-back buffer.
    EXPECT_EQ(c.resources_created, 11u);
    // Step 7c: render target, depth, views, shader-visible views; 7d: render target, shader-visible views,
    // shader-visible samplers; 7e: render target.
    EXPECT_EQ(c.descriptor_heaps_created, 8u);
    EXPECT_EQ(c.heaps_created, 1u);
    EXPECT_EQ(c.placed_resources_created, 2u);
    EXPECT_EQ(c.dispatches_recorded, 1u);
    // Step 7e: a compute and a draw root signature, a compute and a graphics pipeline.
    EXPECT_EQ(c.root_signatures_created, 4u);
    EXPECT_EQ(c.pipelines_created, 4u);
    EXPECT_EQ(c.pipeline_create_refused, 0u);
    EXPECT_EQ(c.shaders_path_a_plain, 7u);
    EXPECT_EQ(c.shaders_path_a_additions, 0u);
    EXPECT_EQ(c.shaders_refused, 0u);
    // Step 7d: two draws; step 7e: a dispatch and a draw.
    EXPECT_EQ(c.draws_recorded, 4u);
    EXPECT_EQ(c.graphics_method_gap_calls, 0u);
    EXPECT_TRUE((*console)->device_refusal_reason().empty());

    // Every shader of every pipeline took path A as a plain DXIL container (the probe's shaders are dxc
    // output without console additions).
    const auto paths = (*console)->console_shader_paths();
    ASSERT_EQ(paths.size(), 7u);
    const std::string plain = " shader: path A, plain DXIL container passed to the host unchanged (bitcode-passthrough 1)";
    EXPECT_EQ(paths[0], "pipeline 1 (CreateGraphicsPipelineState) vertex" + plain);
    EXPECT_EQ(paths[1], "pipeline 1 (CreateGraphicsPipelineState) pixel" + plain);
    EXPECT_EQ(paths[2], "pipeline 2 (CreatePipelineState) vertex" + plain);
    EXPECT_EQ(paths[3], "pipeline 2 (CreatePipelineState) pixel" + plain);
    EXPECT_EQ(paths[4], "pipeline 3 (CreateComputePipelineState) compute" + plain);
    EXPECT_EQ(paths[5], "pipeline 4 (CreateGraphicsPipelineState) vertex" + plain);
    EXPECT_EQ(paths[6], "pipeline 4 (CreateGraphicsPipelineState) pixel" + plain);

    // Nothing the probe did was refused or recorded (CreateQueryHeap, 0x138, made its heap).
    const auto gaps = (*console)->unimplemented_device_methods();
    std::string listed;
    for (const auto& g : gaps) {
        listed += g + "; ";
    }
    EXPECT_TRUE(gaps.empty()) << listed;

    const auto asked = (*console)->unimplemented_api_queries();
    ASSERT_EQ(asked.size(), 1u);
    EXPECT_EQ(console_guid_text(asked[0].provider), "70726f62-0001-4000-8000-505a70726f62");
    EXPECT_EQ(console_guid_text(asked[0].interface_id), "70726f62-0002-4000-8000-505a70726f62");

    const auto reports = (*console)->error_reports();
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0], "0x80070032: console probe: runtime area not available");
}

// ---- running a console guest with the debug layer --------------------------------------------------------

struct GuestRun {
    bool ran{false};  // false: skip, `why` says why
    std::string why;
    GuestExitReason reason{};
    std::uint32_t exit_code{0};
    ConsoleRuntimeCounters c{};
    ConsolePresentation p{};
    std::vector<std::string> gaps;
    std::vector<std::string> paths;
    HostObjectRetention kept{};
};

// Runs `exe` of `package` under a console provider with the D3D12 debug layer (hidden window).
GuestRun run_console_guest(const std::filesystem::path& package, const wchar_t* exe) {
    GuestRun r;
    ConsoleRuntimeConfig cfg{};
    cfg.enable_debug_layer = true;
    cfg.hidden_window = true;
    cfg.max_error_texts = 16u;
    auto console = ConsoleRuntimeProvider::create(cfg);
    if (!console.has_value()) {
        r.why = "the console provider was not created";
        return r;
    }
    GuestProcessConfig gc{};
    gc.host_package_root = package;
    gc.exe_relative_path = exe;
    gc.providers = {console->get()};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    if (!gp.has_value()) {
        r.why = "the guest process was not created: " + std::string{gp.error().message};
        return r;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        r.why = "the guest was not loaded: " + std::string{loaded.error().detail};
        return r;
    }
    auto status = (*gp)->run();
    if (!status.has_value()) {
        r.why = "the guest did not run: " + std::string{status.error().message};
        return r;
    }
    (*gp)->teardown();
    r.c = (*console)->counters();
    r.p = (*console)->presentation();
    r.gaps = (*console)->unimplemented_device_methods();
    r.paths = (*console)->console_shader_paths();
    r.kept = (*console)->unreleased_host_objects();
    if (status->exit_code == 0x600Eu && r.c.device_create_refused == 1u) {
        r.why = "console device refused: " + (*console)->device_refusal_reason();
        return r;
    }
    r.reason = status->reason;
    r.exit_code = status->exit_code;
    r.ran = true;
    return r;
}

// The limit of a render target, depth or unordered access texture in the title's own memory that cannot be detiled
// here (a render target or depth texture of the default layout is in a pipe / bank XOR mode), recorded once.
constexpr const char* kHostOnlyTitleTexture =
    "d3d12_xs device resource at an address (0x428): a render target, depth or unordered access texture in the "
    "title's own memory that cannot be detiled here (several planes or samples, or a pipe / bank XOR swizzle mode) "
    "keeps its contents on the host alone: contents written by the GPU are not copied back to the title's memory, "
    "and what the title wrote there is not uploaded";

std::string joined(const std::vector<std::string>& lines) {
    std::string all;
    for (const auto& l : lines) {
        all += l + "\n";
    }
    return all;
}

// The host device was clean (no debug-layer error, not removed) and everything was let go at exit.
void expect_clean_host(const GuestRun& r) {
    EXPECT_TRUE(r.p.host_device_created);
    EXPECT_TRUE(r.p.debug_layer_active) << "the D3D12 debug layer is not available (Graphics Tools not installed?)";
    EXPECT_EQ(r.p.debug_errors, 0u) << joined(r.p.debug_error_texts);
    EXPECT_FALSE(r.p.device_removed);
    EXPECT_TRUE(r.p.torn_down);
    EXPECT_EQ(r.p.host_device_references_left, 0u);
    EXPECT_EQ(r.p.host_objects_abandoned, 0u);
    EXPECT_TRUE(r.kept.evaluated);
    EXPECT_EQ(r.kept.total, 0u);
}

// ---- upload -> GPU -> readback ----------------------------------------------------------------------------

// console_copy_app.c: memory the guest writes through an upload mapping reaches the GPU, and what the GPU
// copies into readback memory is what the guest reads through its mapping once the fence was reached -
// for committed buffers (whole and in part, through a default-heap buffer), for a buffer -> texture ->
// buffer round trip at the texture's copyable footprint, for buffers placed in an upload and a
// readback heap the guest made, and for buffers over the guest's own memory (device 0x428), which the GPU
// reads and writes at the addresses the guest chose; views of that memory without a resource (0x230 /
// 0x238) are made; and for a texture in the guest's own memory (0x428, 64 KiB display layout, two mips)
// whose texels the guest writes with xg_xs.dll: the GPU copies what the guest wrote, both times it wrote
// (the runtime uploads the memory when it changed); then that texture's second mip, written a third time, is
// sampled through a placed shader resource view (0x230) by a draw whose every pixel is one texel; then (step 9) a
// second direct queue and a copy queue: targets filled by copies with no barrier (implicit promotion, a copy queue's
// decay) and one sampled on the second queue while it is held behind a wait for a CPU signal and the CPU reads it
// (read back in its read state, with no transition and no wait for the held queue). Every byte is compared by the
// guest (0x3xx names the step that failed); the debug layer checks every transition (expect_clean_host).
TEST(ConsoleRuntime, UploadAndReadbackCopiesCarryEveryByte) {
    const GuestRun r = run_console_guest(std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR}, L"console_copy_app.exe");
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    std::printf("console copy: adapter \"%s\" (software %s)\n", r.p.adapter_description.c_str(),
                r.p.software_adapter ? "yes" : "no");
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << "0x3xx names the guest's step that failed";

    EXPECT_EQ(r.c.devices_created, 1u);
    // The direct queue, its allocator, list and fence; step 9's second direct queue and copy queue, each with its
    // own allocator, list and fence, and the fence the second queue waits for (signalled by the CPU); step 10's
    // 70 queues made and released one after the other, the queue made after them, and 64 queues live at once.
    EXPECT_EQ(r.c.fences_created, 1u + 3u);
    EXPECT_EQ(r.c.queues_created, 1u + 2u + 70u + 1u + 64u);
    EXPECT_EQ(r.c.allocators_created, 1u + 2u);
    EXPECT_EQ(r.c.lists_created, 1u + 2u);
    // Committed: upload, default and two readback buffers (1); texture, upload and readback buffer (2);
    // the default-heap relays (3, 4). Heaps: one upload, one readback, a buffer placed in each. Two buffers
    // over the guest's memory, two buffer views of it and a texture view (its texture made for it), in one
    // descriptor heap. The title texture (5) and its readback buffer; one texture computer, two mips written
    // three times. The draw (6): its target, vertex and readback buffers, view / sampler / render target
    // heaps, one pipeline; its view of the title texture is the one the title made (no new texture). Step 7: a
    // render target in the guest's memory, its render target and view heaps, its texture computer (one copy of
    // the CPU's texels into it, two of the expected bytes), the draw into it and the draw sampling it. Step 8: a
    // texture in XMemVirtualAlloc memory (two copies of texels into it) and a render target on a physical page,
    // both at an address (not counted as created), the render target heap, three draws (into it twice, into step 7's
    // target once), three copies of expected bytes. Step 9: two render targets in the guest's memory (at an address),
    // a render target heap and a view heap for the first, its view by address, two draws (into it on the first queue,
    // sampling it on the second), three copies of expected bytes (one per part). Step 10: one copy of expected
    // bytes.
    EXPECT_EQ(r.c.resources_created, 13u);
    EXPECT_EQ(r.c.heaps_created, 2u);
    EXPECT_EQ(r.c.placed_resources_created, 2u);
    // Three buffers, the render target, the title texture, the view's texture, step 7's render target, step 8's
    // texture and physical-page render target, step 9's two render targets.
    EXPECT_EQ(r.c.resources_at_address, 9u + 2u);
    // The adapter's memory is classified at device creation; the three 4 KiB buffers over the guest's memory
    // are counted in its class alone (in place on UMA, over the bus on a discrete adapter).
    ASSERT_GE(r.c.host_adapter_memory, 1u);
    ASSERT_LE(r.c.host_adapter_memory, 3u);
    const bool uma = r.c.host_adapter_memory != 1u;
    EXPECT_EQ(r.c.title_buffer_bytes_in_place, uma ? 3u * 4096u : 0u);
    EXPECT_EQ(r.c.title_buffer_bytes_over_bus, uma ? 0u : 3u * 4096u);
    EXPECT_EQ(r.c.placed_views_created, 5u + 1u);
    EXPECT_EQ(r.c.texture_computers_created, 2u);
    EXPECT_EQ(r.c.texture_copies, 14u + 3u + 1u);
    EXPECT_EQ(r.c.descriptor_heaps_created, 7u + 2u);
    EXPECT_EQ(r.c.pipelines_created, 1u);
    EXPECT_EQ(r.c.draws_recorded, 6u + 2u);
    EXPECT_EQ(r.c.graphics_method_gap_calls, 0u);
    // The coherency of the textures in the guest's memory (the view's texture of step 4, one subresource; the
    // two-mip texture of steps 5 and 6; step 7's render target, one 64 KiB subresource; step 8's texture in
    // XMemVirtualAlloc memory and render target on a physical page, one 64 KiB subresource each; step 9's two
    // render targets, one 64 KiB subresource each). Each subresource is uploaded once when first used (4 + 2 + 2)
    // and once after each CPU write to it that a later submission reads (steps 5 and 6 rewrite both mips, step 7
    // the target, step 8a its texture: 6; step 8d's file read into the physical target, a CPU change too (7 in
    // all), is read by step 9's first submission: 1), never while synchronised: step 8a's copy with nothing changed
    // uploads nothing. Every submission counts each synchronised, CPU-owned subresource it may read as an upload
    // avoided: 8 up to step 7, then step 8's six submissions 4 + 5 + 4 + 5 + 6 + 6 (8a's three copies, the draws of
    // 8b, 8c and 8d), then step 9's five 5 + 7 + 6 + 7 + 8 (9a's copy: the six of step 8 but the physical target
    // and the new target, both uploaded; 9b's draw: those six and 9a's target, read back; the second queue's
    // sampling: the six, 9a's target being the GPU's; 9c's transition: the six and 9a's target again (read back),
    // the second target uploaded; the copy queue's copy: all eight), then step 10's copy on the queue made after
    // 70 came and went: all eight (the copy its 64th live queue does not run is not a submission the component
    // sees).
    const auto& tt = r.c.title_textures;
    EXPECT_EQ(tt.textures, 5u + 2u);
    EXPECT_EQ(tt.cpu_dirtied, 7u);
    EXPECT_EQ(tt.uploads, 12u + 3u);
    EXPECT_EQ(tt.bytes_uploaded, 409600u + 5u * 65536u + 3u * 65536u);
    EXPECT_EQ(tt.uploads_avoided, 8u + 30u + 33u + 8u);
    // Four GPU writes made a target the GPU's: step 7's draw, 8b's and 8d's draws into the physical page and 8c's
    // into step 7's target again. Each is read back once, on the CPU's first touch: a read fault (7, 8b through the
    // view mapped while the GPU owned the page, 8c) or the file read's prepare_cpu_access (8d). One readback serves
    // both views of the physical page. Step 9: three more, each read back on a read fault - 9a's copy into the first
    // target (from copy destination), 9b's draw into it (from its read state, while the second queue holds work that
    // samples it: no stall) and 9c's copy-queue copy into the second (from COMMON). Step 10: one more, the copy on
    // the queue that got a domain a released queue gave back (its write tracked: read back on a read fault).
    EXPECT_EQ(tt.to_gpu_owned, 4u + 3u + 1u);
    EXPECT_EQ(tt.to_cpu_owned, 4u + 3u + 1u);
    EXPECT_EQ(tt.readbacks, 4u + 3u + 1u);
    EXPECT_EQ(tt.bytes_read_back, (4u + 3u + 1u) * 65536u);
    EXPECT_EQ(tt.readbacks_avoided, 0u);
    EXPECT_EQ(tt.faults, 3u + 3u + 1u);
    EXPECT_EQ(tt.cpu_access_prepared, 1u);
    EXPECT_EQ(tt.stalled_waits, 0u);
    EXPECT_EQ(tt.alias_synchronisations, 0u);
    // Every close claims the pages first (the title keeps its own protection): step 7 and 8c one run of the private
    // target, 8b the first view and then the view mapped later, 8d both adjacent views in one run. Protection calls:
    // step 7 closes and unclaims (2); 8b closes each view (2) and unclaims both in one run (1); 8c closes,
    // unclaims, makes writable the target the title made read-only and gives that back (4); 8d closes the run over
    // both views (one refused call across the two views, then one per view: 3) and unclaims it (1); step 9's three
    // closes of a private target and step 10's one each claim one run and close and unclaim it (4 x 2).
    EXPECT_EQ(tt.claims, 5u + 3u + 1u);
    EXPECT_EQ(tt.claims_refused, 0u);
    EXPECT_EQ(tt.protection_changes, 2u + 3u + 4u + 4u + 4u * 2u);
    // Step 8a's XMemVirtualAlloc memory is write-watched (16 pages). The rest is hashed: plain VirtualAlloc
    // memory (step 4's 4 pages, step 5's 32, step 7's 16, step 9's 2 x 16) and both views of the physical page
    // (2 x 16).
    EXPECT_EQ(tt.pages_write_watched, 16u);
    EXPECT_EQ(tt.pages_hashed, 4u + 32u + 16u + 2u * 16u + 32u);
    // One 64 KiB host view of the physical page, unmapped again by the end of the guest process.
    EXPECT_EQ(tt.host_views_mapped, 1u);
    EXPECT_EQ(tt.host_views_unmapped, 1u);
    std::printf("console copy: protection %llu calls, %llu ns; claims %llu calls, %llu ns\n",
                static_cast<unsigned long long>(tt.protection_changes), static_cast<unsigned long long>(tt.protect_ns),
                static_cast<unsigned long long>(tt.claims), static_cast<unsigned long long>(tt.claim_ns));

    // What the guest asked for that is refused, each recorded: Map of the default-heap buffer (no CPU memory on
    // the host, no pointer handed out). The limit of a render target texture in the guest's own memory (made,
    // its contents on the host alone) is recorded. No copy, barrier, upload or other call was refused.
    // Step 10: the queues made while every coherency domain was in use, and the copy one of them did not run.
    ASSERT_EQ(r.gaps.size(), 4u) << joined(r.gaps);
    EXPECT_EQ(r.gaps[0],
              "d3d12_xs resource Map: a resource the host CPU cannot reach (not in a CPU-visible heap) is not implemented");
    EXPECT_EQ(r.gaps[1], kHostOnlyTitleTexture);
    EXPECT_EQ(r.gaps[2], "d3d12_xs device CreateCommandQueue: a queue made while every completion domain of the "
                         "title-texture coherency is in use has none: its submissions that write or re-state a texture "
                         "in the title's own memory are not run");
    EXPECT_EQ(r.gaps[3], "d3d12_xs command queue ExecuteCommandLists: lists that write or re-state a texture in the "
                         "title's own memory on a queue without a completion domain of the title-texture coherency "
                         "(submission not run)");
    expect_clean_host(r);
}

// ---- console memory (xmem.dll, console_memory.cpp) ----------------------------------------------------------

struct MemoryRun {
    std::string why;  // empty: ran
    GuestExitReason reason{};
    std::uint32_t exit_code{0};
    ConsoleRuntimeCounters c{};
    std::vector<std::string> gaps;
    std::vector<std::string> limit_refusals;  // VirtualAlloc refusals at the guest's virtual-memory limit
    std::uint64_t provider_refusals{0};        // GetProcAddress misses of a console module
};

MemoryRun run_memory_guest(pz::core::TargetConsoleProfile profile) {
    MemoryRun r;
    ConsoleRuntimeConfig cfg{};
    cfg.hidden_window = true;
    cfg.profile = profile;
    auto console = ConsoleRuntimeProvider::create(cfg);
    if (!console.has_value()) {
        r.why = "the console provider was not created";
        return r;
    }
    GuestProcessConfig gc{};
    gc.host_package_root = std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR};
    gc.exe_relative_path = L"console_memory_app.exe";
    gc.providers = {console->get()};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    if (!gp.has_value()) {
        r.why = "the guest process was not created: " + std::string{gp.error().message};
        return r;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        r.why = "the guest was not loaded: " + std::string{loaded.error().detail};
        return r;
    }
    auto status = (*gp)->run();
    if (!status.has_value()) {
        r.why = "the guest did not run: " + std::string{status.error().message};
        return r;
    }
    for (const auto& f : (*gp)->run_facts().refusals) {
        if (f.function == "VirtualAlloc" && f.detail.find("virtual-memory limit") != std::string::npos) {
            r.limit_refusals.push_back(f.detail);
        }
        if (f.function == "GetProcAddress") {
            ++r.provider_refusals;
        }
    }
    (*gp)->teardown();
    r.reason = status->reason;
    r.exit_code = status->exit_code;
    r.c = (*console)->counters();
    r.gaps = (*console)->unimplemented_memory_calls();
    return r;
}

// console_memory_app.c: virtual memory with the console's flags (address ranges, 2 MiB pages, a commit
// inside a reservation with a GPU access bit) as the guest's own reservations its VirtualFree releases;
// the query reporting the flags; the system allocator (aligned and 32-bit blocks); XMemAlloc / XMemFree
// through the hooks the exe exports; the working-set limit of the configured profile and memory transfer;
// the guest's virtual-memory limit is that profile's budget too (10 GB of address space fits Series X, not
// Series S); xmem.dll loaded by name is the module the imports came from; a 64 KiB-page reservation and
// physical pages are handed out and given back (0x7xx names the guest's step that failed).
void expect_memory_run(const MemoryRun& r, std::uint32_t profile_code) {
    ASSERT_TRUE(r.why.empty()) << r.why;
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, profile_code) << "0x7xx names the guest's step that failed";
    // Six XMemVirtualAlloc reservations and one commit, the 32-bit block's and the 64 KiB-page one included.
    EXPECT_EQ(r.c.memory_virtual_allocations, 7u);
    // The 64 KiB bit without the large-page bit (host AWE memory) is refused and recorded.
    EXPECT_EQ(r.c.memory_virtual_refused, 1u);
    // Aligned, 32-bit, the one left open, the hook's.
    EXPECT_EQ(r.c.memory_blocks_allocated, 4u);
    EXPECT_EQ(r.c.memory_blocks_open, 1u);
    EXPECT_EQ(r.c.memory_allocation_hook_calls, 2u);
    EXPECT_EQ(r.c.memory_working_set_queries, 2u);
    EXPECT_EQ(r.c.memory_method_gap_calls, 1u);
    ASSERT_EQ(r.gaps.size(), 1u) << joined(r.gaps);
    EXPECT_EQ(r.gaps[0], "xmem.dll XMemVirtualAlloc: the allocation type 0x00400000 without 0x20000000 (host AWE "
                         "memory) is not implemented");
    EXPECT_EQ(r.provider_refusals, 0u);
    if (profile_code == 0u) {
        EXPECT_TRUE(r.limit_refusals.empty()) << joined(r.limit_refusals);
    } else {
        ASSERT_EQ(r.limit_refusals.size(), 1u) << joined(r.limit_refusals);
        EXPECT_NE(r.limit_refusals[0].find("virtual-memory limit of 7600000000 bytes"), std::string::npos)
            << r.limit_refusals[0];
    }
}

TEST(ConsoleRuntime, MemoryCallsFollowTheConsoleFlagsAndTheSeriesXProfile) {
    expect_memory_run(run_memory_guest(pz::core::TargetConsoleProfile::SeriesX), 0u);
}

TEST(ConsoleRuntime, MemoryWorkingSetFollowsTheSeriesSProfile) {
    expect_memory_run(run_memory_guest(pz::core::TargetConsoleProfile::SeriesS), 1u);
}

// ---- console resource layouts (console_layout.cpp) ---------------------------------------------------------

// console_layout_app.c: GetResourceAllocationInfo / GetResourceAllocationInfo2 answer console sizes (buffers
// 64 KiB, textures their GFX10.3 layout, placed one after the other) and GetCustomHeapProperties the unified,
// cache-coherent answer; layouts without a console form answer UINT64_MAX and are recorded (0x8xx names the
// guest's step that failed).
TEST(ConsoleRuntime, ResourceAllocationInfoAnswersConsoleLayouts) {
    const GuestRun r = run_console_guest(std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR}, L"console_layout_app.exe");
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << "0x8xx names the guest's step that failed";
    EXPECT_EQ(r.c.devices_created, 1u);
    EXPECT_EQ(r.c.graphics_method_gap_calls, 0u);
    ASSERT_EQ(r.gaps.size(), 2u) << joined(r.gaps);
    EXPECT_EQ(r.gaps[0], "d3d12_xs device GetResourceAllocationInfo: a texture of layout 0x00000003 (64 KiB standard "
                         "swizzle or no console layout value) is not implemented (size UINT64_MAX)");
    EXPECT_EQ(r.gaps[1], "d3d12_xs device GetResourceAllocationInfo: a texture of format 0x00000006 (no console layout) "
                         "is not implemented (size UINT64_MAX)");
    expect_clean_host(r);
}

// ---- xg_xs.dll: the console's texture layout library (console_xg.cpp) ------------------------------------

// console_xg_app.c: the library loads by name; its suggested swizzle modes; a 256x256 BC7 texture's layout,
// size, mip offsets and 64 KiB tiling as ReVIctory's tests have them, and every mip copied into the tiled
// memory and back unchanged; an element offset of a linear texture. Refused and recorded: a computer method
// titles are not known to call, a copy in a pipe / bank XOR mode, the 64 KiB standard swizzle layout (0x9xx
// names the guest's step that failed). No graphics device is made.
TEST(ConsoleRuntime, TextureLibraryLaysOutAndCopiesConsoleTextures) {
    const GuestRun r = run_console_guest(std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR}, L"console_xg_app.exe");
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << "0x9xx names the guest's step that failed";
    EXPECT_EQ(r.c.devices_created, 0u);
    EXPECT_EQ(r.c.texture_computers_created, 4u);
    EXPECT_EQ(r.c.texture_copies, 18u);  // nine mips in, nine out
    EXPECT_EQ(r.c.graphics_method_gap_calls, 1u);
    ASSERT_EQ(r.gaps.size(), 3u) << joined(r.gaps);
    EXPECT_EQ(r.gaps[0], "xg_xs.dll texture computer method 0x38 (element coordinate) is not implemented (E_NOTIMPL)");
    EXPECT_EQ(r.gaps[1], "xg_xs.dll texture computer copy into a subresource (0x40): a copy of swizzle mode 0x0000001B "
                         "or a multisampled layout is not implemented (E_NOTIMPL)");
    EXPECT_EQ(r.gaps[2], "xg_xs.dll XGCreateTextureComputer: a texture of layout 0x00000003 (64 KiB standard swizzle "
                         "or no console layout value) is not implemented (E_INVALIDARG)");
}

// ---- pipeline states and the device slots around them (console_pipeline_app.c) ----------------------------

#if defined(PZ_CONSOLE_PROBE_CS_AVAILABLE)
// console_pipeline_app.c: integer render targets with blending on, from the plain description and from a
// stream: the host pipelines blend nothing there (the console does not blend integer targets), and every
// pixel read back is the last draw's words as they are; a compute pipeline X (0x1f0) without extensions
// runs and writes what the plain one does, one with an extension is refused; a console sampler (0x1e8)
// filters as described, one with a comparison function is refused; occlusion and timestamp queries run on
// the host and resolve into the guest's buffer (2048 samples passed, time moving on), a pipeline statistics
// heap is refused (0x5xx names the guest's step that failed).
TEST(ConsoleRuntime, PipelineStatesDrawAsTheConsoleDoes) {
    const GuestRun r = run_console_guest(std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR}, L"console_pipeline_app.exe");
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << "0x5xx names the guest's step that failed";
    EXPECT_EQ(r.c.devices_created, 1u);
    EXPECT_EQ(r.c.pipelines_created, 4u);         // two integer-target ones, compute X, the sampling one
    EXPECT_EQ(r.c.pipeline_create_refused, 1u);   // compute X with an extension
    EXPECT_EQ(r.c.draws_recorded, 8u);            // six draws, one dispatch, one indirect execution
    EXPECT_EQ(r.c.resources_at_address, 1u);      // the render target in the guest's memory; its view finds it
    // Blending off on the integer target of each integer pipeline, listed with its paths.
    std::size_t unblended = 0;
    for (const auto& line : r.paths) {
        if (line.find("render target 0: integer format 30, blending off (the console does not blend integer "
                      "targets)") != std::string::npos) {
            ++unblended;
        }
    }
    EXPECT_EQ(unblended, 2u) << joined(r.paths);
    ASSERT_EQ(r.gaps.size(), 5u) << joined(r.gaps);
    EXPECT_EQ(r.gaps[0], "d3d12_xs device CreateComputePipelineStateX (0x1f0): console shader extensions are not "
                         "implemented (their settings are not known here; not made)");
    EXPECT_EQ(r.gaps[1], "d3d12_xs device CreateSamplerX (0x1e8): a console sampler whose comparison function 4 is "
                         "not implemented (whether the shader compares is its instruction's choice on the console) "
                         "(not made)");
    EXPECT_EQ(r.gaps[2], "d3d12_xs device CreateQueryHeap (0x138): query heap type 2 is not implemented (its console "
                         "results are not known to match the host's; not made)");
    EXPECT_EQ(r.gaps[3], "d3d12_xs device CreateCommandSignature (0x148): argument type 3 is not implemented (its "
                         "records hold console GPU addresses the host would read untranslated) (not made)");
    EXPECT_EQ(r.gaps[4], kHostOnlyTitleTexture);
    expect_clean_host(r);
}

// console_pipeline_newer_app (console_pipeline_app.c with PZ_NEWER_LAYOUTS): the same steps on a device created
// as ID3D12Device11, whose queues and lists have the newer layouts (ReVIctory device.rs `NEWER`, queue.rs /
// list.rs `newer_slot`): every draw, copy, query, the indirect execution at its newer slot (0x1e8) and the queue
// signals at theirs (0x80) run and read back as on the older layouts. Of the methods only the newer layouts
// have (step 9), the queue's two markers (0x70 / 0x78) are served; the list's sample mask (0x470), barrier
// groups (0x490) and upload allocation (0x4a0, null) are each recorded once as gaps, nothing else.
TEST(ConsoleRuntime, NewerQueueAndListLayoutsRunTheSameWork) {
    const GuestRun r = run_console_guest(std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR}, L"console_pipeline_newer_app.exe");
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << "0x5xx names the guest's step that failed";
    EXPECT_EQ(r.c.devices_created, 1u);
    EXPECT_EQ(r.c.queues_created, 1u);
    EXPECT_EQ(r.c.lists_created, 1u);
    EXPECT_EQ(r.c.pipelines_created, 4u);
    EXPECT_EQ(r.c.pipeline_create_refused, 1u);
    EXPECT_EQ(r.c.draws_recorded, 8u);  // six draws, one dispatch, one indirect execution
    EXPECT_EQ(r.c.resources_at_address, 1u);
    EXPECT_EQ(r.c.graphics_method_gap_calls, 3u);  // step 9: 0x4a0, 0x470, 0x490
    ASSERT_EQ(r.gaps.size(), 8u) << joined(r.gaps);
    EXPECT_EQ(r.gaps[0], "d3d12_xs device CreateComputePipelineStateX (0x1f0): console shader extensions are not "
                         "implemented (their settings are not known here; not made)");
    EXPECT_EQ(r.gaps[1], "d3d12_xs device CreateSamplerX (0x1e8): a console sampler whose comparison function 4 is "
                         "not implemented (whether the shader compares is its instruction's choice on the console) "
                         "(not made)");
    EXPECT_EQ(r.gaps[2], "d3d12_xs device CreateQueryHeap (0x138): query heap type 2 is not implemented (its console "
                         "results are not known to match the host's; not made)");
    EXPECT_EQ(r.gaps[3], "d3d12_xs device CreateCommandSignature (0x148): argument type 3 is not implemented (its "
                         "records hold console GPU addresses the host would read untranslated) (not made)");
    EXPECT_EQ(r.gaps[4], kHostOnlyTitleTexture);
    EXPECT_EQ(r.gaps[5], "d3d12_xs command list method at table offset 0x4a0 not implemented");
    EXPECT_EQ(r.gaps[6], "d3d12_xs command list method at table offset 0x470 not implemented");
    EXPECT_EQ(r.gaps[7], "d3d12_xs command list method at table offset 0x490 not implemented");
    expect_clean_host(r);
}
#endif  // PZ_CONSOLE_PROBE_CS_AVAILABLE

// ---- path A's policy for packed precompiled programs (console_pipeline.cpp) -------------------------------

#if defined(PZ_CONSOLE_PROBE_CS_AVAILABLE)

// cs_fill of console_probe_shaders.hlsl, compiled to DXIL at build time (generated header).
namespace probe_cs {
#include "console_probe_cs.h"
}

using Bytes = std::vector<std::uint8_t>;

std::uint32_t rd32(const Bytes& b, std::size_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}
void wr32(Bytes& b, std::uint32_t v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    b.insert(b.end(), p, p + 4);
}
void wr64(Bytes& b, std::uint64_t v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    b.insert(b.end(), p, p + 8);
}
void set32(Bytes& b, std::size_t at, std::uint32_t v) {
    std::memcpy(b.data() + at, &v, 4);
}
void set64(Bytes& b, std::size_t at, std::uint64_t v) {
    std::memcpy(b.data() + at, &v, 8);
}
void pad4(Bytes& b) {
    b.resize((b.size() + 3u) & ~std::size_t{3u}, std::uint8_t{0});
}

constexpr std::uint32_t kDxilPart = 0x4C495844u;  // "DXIL"

// The parts of a DXBC container (public container layout: magic, digest, version, size, part count,
// part offsets; each part a fourcc, a size and its bytes).
struct Parts {
    Bytes digest;
    std::uint32_t version{0};
    std::vector<std::pair<std::uint32_t, Bytes>> parts;
};

Parts split(const Bytes& c) {
    Parts s;
    s.digest.assign(c.begin() + 4, c.begin() + 20);
    s.version = rd32(c, 0x14);
    const std::uint32_t count = rd32(c, 0x1C);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t off = rd32(c, 0x20 + 4 * i);
        const std::uint32_t size = rd32(c, off + 4);
        s.parts.emplace_back(rd32(c, off), Bytes(c.begin() + off + 8, c.begin() + off + 8 + size));
    }
    return s;
}

Bytes join(const Parts& s) {
    Bytes out = {'D', 'X', 'B', 'C'};
    out.insert(out.end(), s.digest.begin(), s.digest.end());
    wr32(out, s.version);
    std::size_t total = 0x20 + 4 * s.parts.size();
    for (const auto& p : s.parts) {
        total += 8 + p.second.size();
    }
    wr32(out, static_cast<std::uint32_t>(total));
    wr32(out, static_cast<std::uint32_t>(s.parts.size()));
    std::size_t off = 0x20 + 4 * s.parts.size();
    for (const auto& p : s.parts) {
        wr32(out, static_cast<std::uint32_t>(off));
        off += 8 + p.second.size();
    }
    for (const auto& p : s.parts) {
        wr32(out, p.first);
        wr32(out, static_cast<std::uint32_t>(p.second.size()));
        out.insert(out.end(), p.second.begin(), p.second.end());
    }
    return out;
}

Bytes plain_container() {
    return Bytes(std::begin(probe_cs::kProbeCs), std::end(probe_cs::kProbeCs));
}

// The console layout of the probe's DXIL part (the layout tests/m9/console_shader_tests.cpp builds,
// ReVIctory's reading of it): the program header, an XDAT index right after it listing `blobs` (kind,
// bytes), the bitcode, then the blobs. `offsets` receives each blob's offset in the part.
Bytes console_container(const std::vector<std::pair<std::uint32_t, Bytes>>& blobs, std::vector<std::uint32_t>* offsets) {
    Parts s = split(plain_container());
    Bytes program;
    for (const auto& p : s.parts) {
        if (p.first == kDxilPart) {
            program = p.second;
        }
    }
    const Bytes bitcode(program.begin() + 8 + rd32(program, 16), program.begin() + 8 + rd32(program, 16) + rd32(program, 20));
    const std::size_t bitcode_at = 0x18 + 12 + 12 * blobs.size();
    std::size_t at = (bitcode_at + bitcode.size() + 3u) & ~std::size_t{3u};
    Bytes part;
    wr32(part, rd32(program, 0));  // program version
    wr32(part, 0);                 // size in dwords, set below
    wr32(part, kDxilPart);
    wr32(part, rd32(program, 12));  // DXIL version
    wr32(part, static_cast<std::uint32_t>(bitcode_at - 8));
    wr32(part, static_cast<std::uint32_t>(bitcode.size()));
    part.insert(part.end(), {'X', 'D', 'A', 'T'});
    wr32(part, static_cast<std::uint32_t>(blobs.size()));
    wr32(part, 0x24);
    for (const auto& b : blobs) {
        if (offsets != nullptr) {
            offsets->push_back(static_cast<std::uint32_t>(at));
        }
        wr32(part, b.first);
        wr32(part, static_cast<std::uint32_t>(at));
        wr32(part, static_cast<std::uint32_t>(b.second.size()));
        at += b.second.size();
    }
    part.insert(part.end(), bitcode.begin(), bitcode.end());
    pad4(part);
    for (const auto& b : blobs) {
        part.insert(part.end(), b.second.begin(), b.second.end());
    }
    pad4(part);
    set32(part, 4, static_cast<std::uint32_t>(part.size() / 4));
    for (auto& p : s.parts) {
        if (p.first == kDxilPart) {
            p.second = part;
        }
    }
    return join(s);
}

// A precompiled program blob ("FSSM", the layout ReVIctory's native.rs reads and tests/m9 builds): one
// program record whose used-resource table lists `used` ({class 0 SRV / 1 sampler / 2 CBV / 3 UAV,
// register}).
Bytes fssm(const std::vector<std::pair<std::uint8_t, std::uint32_t>>& used) {
    Bytes payload;
    wr64(payload, 6);
    for (int i = 0; i < 12; ++i) {
        wr64(payload, 0xDEADBEEFDEADBEEFull);
    }
    const std::size_t record_at = payload.size();
    set64(payload, 0x30, record_at);
    payload.resize(record_at + 0x54, std::uint8_t{0});
    const std::size_t code_at = payload.size();
    wr32(payload, 0xBF810000u);
    const std::size_t layout_at = payload.size();
    wr32(payload, 1);
    wr32(payload, 0);
    wr32(payload, 2);
    wr32(payload, 0);
    wr32(payload, 0);
    const std::size_t used_at = payload.size();
    for (const auto& u : used) {
        Bytes e;
        e.push_back(u.first);
        e.resize(4, std::uint8_t{0});
        wr32(e, 0);
        wr32(e, u.second);
        wr32(e, 1);
        e.resize(20, std::uint8_t{0});
        payload.insert(payload.end(), e.begin(), e.end());
    }
    set64(payload, record_at + 0x00, code_at);
    set64(payload, record_at + 0x08, 4);
    set32(payload, record_at + 0x14, 0);
    set64(payload, record_at + 0x28, layout_at);
    set64(payload, record_at + 0x30, used_at);
    set32(payload, record_at + 0x38, 1);
    set32(payload, record_at + 0x3C, static_cast<std::uint32_t>(used.size()));
    Bytes out = {'F', 'S', 'S', 'M'};
    wr32(out, 0x101);
    wr64(out, payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// What cs_fill binds: t1 (SRV), u0 (UAV), b2 (CBV) - its precompiled program uses exactly those.
Bytes matching_fssm() {
    return fssm({{0u, 1u}, {3u, 0u}, {2u, 2u}});
}

// A zlib stream (RFC 1950) of stored deflate blocks (RFC 1951, block type 0): no compressor needed.
Bytes stored_zlib(const Bytes& plain) {
    Bytes s = {0x78u, 0x01u};
    std::size_t at = 0;
    do {
        const std::size_t n = std::min<std::size_t>(65535u, plain.size() - at);
        s.push_back(static_cast<std::uint8_t>(at + n == plain.size() ? 1u : 0u));
        s.push_back(static_cast<std::uint8_t>(n & 0xffu));
        s.push_back(static_cast<std::uint8_t>(n >> 8));
        s.push_back(static_cast<std::uint8_t>(~n & 0xffu));
        s.push_back(static_cast<std::uint8_t>((~n >> 8) & 0xffu));
        s.insert(s.end(), plain.begin() + static_cast<std::ptrdiff_t>(at), plain.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    } while (at < plain.size());
    std::uint32_t a = 1u;
    std::uint32_t b = 0u;
    for (const std::uint8_t byte : plain) {
        a = (a + byte) % 65521u;
        b = (b + a) % 65521u;
    }
    const std::uint32_t adler = (b << 16) | a;
    for (int shift = 24; shift >= 0; shift -= 8) {
        s.push_back(static_cast<std::uint8_t>(adler >> shift));
    }
    return s;
}

// A packed precompiled program: "XBCH", version, packed and unpacked sizes, the zlib stream.
Bytes xbch(const Bytes& plain, std::uint32_t version = 3u) {
    const Bytes stream = stored_zlib(plain);
    Bytes b = {'X', 'B', 'C', 'H'};
    wr32(b, version);
    wr64(b, stream.size());
    wr64(b, plain.size());
    b.insert(b.end(), stream.begin(), stream.end());
    return b;
}

std::string hex8(std::uint32_t v) {
    char buf[16]{};
    (void)std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(v));
    return buf;
}

// console_shader_app.exe and the container as shader.bin in a package directory of their own.
class ShaderPackage {
public:
    explicit ShaderPackage(const Bytes& container, const char* name) {
        dir_ = std::filesystem::temp_directory_path() /
               ("pz_console_shader_" + std::to_string(GetCurrentProcessId()) + "_" + name);
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::create_directories(dir_);
        std::filesystem::copy_file(std::filesystem::path{PZ_CONSOLE_PAYLOAD_DIR} / "console_shader_app.exe",
                                   dir_ / "console_shader_app.exe");
        std::ofstream f(dir_ / "shader.bin", std::ios::binary);
        f.write(reinterpret_cast<const char*>(container.data()), static_cast<std::streamsize>(container.size()));
    }
    ~ShaderPackage() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    ShaderPackage(const ShaderPackage&) = delete;
    ShaderPackage& operator=(const ShaderPackage&) = delete;
    [[nodiscard]] const std::filesystem::path& dir() const { return dir_; }

private:
    std::filesystem::path dir_;
};

constexpr std::uint32_t kRefusedCleanly = 0x4F0u;
const std::string kPathHead = "pipeline 1 (CreateComputePipelineState) compute shader: ";

// The container `container` refused by path A with exactly `why`: the guest got E_INVALIDARG and no
// object, the path record and the device's refusal record state that reason, nothing was made.
void expect_refused_with(const Bytes& container, const char* name, const std::string& why) {
    const ShaderPackage package{container, name};
    const GuestRun r = run_console_guest(package.dir(), L"console_shader_app.exe");
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    ASSERT_EQ(r.exit_code, kRefusedCleanly) << "0x4xx names the guest's step that failed\n" << joined(r.paths);
    ASSERT_EQ(r.paths.size(), 1u) << joined(r.paths);
    EXPECT_EQ(r.paths[0], kPathHead + "refused - " + why);
    const std::string refusal = "d3d12_xs CreateComputePipelineState: pipeline 1 refused: compute shader refused by path A: " + why;
    EXPECT_NE(std::find(r.gaps.begin(), r.gaps.end(), refusal), r.gaps.end()) << joined(r.gaps);
    EXPECT_EQ(r.c.shaders_refused, 1u);
    EXPECT_EQ(r.c.pipeline_create_refused, 1u);
    EXPECT_EQ(r.c.pipelines_created, 0u);
    EXPECT_EQ(r.c.shaders_path_a_additions, 0u);
    EXPECT_EQ(r.c.dispatches_recorded, 0u);
    expect_clean_host(r);
}

// A packed precompiled program whose blob cannot be decoded (an XBCH version this runtime does not know)
// refuses the shader with the blob's place, size and the decoder's reason. Without inflate in the build
// the shader is refused before that, for that reason.
TEST(ConsoleRuntime, PackedProgramThatCannotBeDecodedRefusesTheShader) {
    const Bytes blob = xbch(matching_fssm(), 9u);
    std::vector<std::uint32_t> offsets;
    const Bytes container = console_container({{0x0Du, blob}}, &offsets);
    ASSERT_EQ(offsets.size(), 1u);
    const std::string why =
        pz::graphics::console_shader_has_inflate()
            ? "a packed precompiled program (at DXIL payload offset " + hex8(offsets[0]) + ", " +
                  std::to_string(blob.size()) + " bytes) could not be decoded: unknown XBCH version"
            : "console addition kind 0x0D (packed precompiled program): this build cannot inflate it, so its tables "
              "cannot be compared with the bitcode's bindings";
    expect_refused_with(container, "undecodable", why);
}

// A packed precompiled program that decodes, in a container whose tables as a whole cannot be decoded (a
// raw precompiled program that is not one): the packed program is left undecoded - not counted as
// decoded and not reported as a failure of its own - and the shader is refused for it, never let through
// uncompared. Without inflate in the build the shader is refused before that, for that reason.
TEST(ConsoleRuntime, PackedProgramLeftUndecodedRefusesTheShader) {
    const Bytes not_a_program(64u, std::uint8_t{7});
    const Bytes container = console_container({{0x0Du, xbch(matching_fssm())}, {0x0Cu, not_a_program}}, nullptr);
    const std::string why =
        pz::graphics::console_shader_has_inflate()
            ? std::string{"1 packed precompiled program(s) in the container but 0 decoded"}
            : std::string{"console addition kind 0x0D (packed precompiled program): this build cannot inflate it, so "
                          "its tables cannot be compared with the bitcode's bindings"};
    expect_refused_with(container, "undecoded", why);
}

// A packed precompiled program this build inflates, whose tables list exactly the bitcode's bindings: the
// shader is accepted (the additions removed and listed, the shader's own bitcode to the host), and the
// pipeline made from it runs - its dispatch wrote the expected words, read back by the guest.
TEST(ConsoleRuntime, PackedProgramThatDecodesAndMatchesIsAccepted) {
    if (!pz::graphics::console_shader_has_inflate()) {
        GTEST_SKIP() << "this build has no inflate (zlib): a packed precompiled program is always refused";
    }
    const Bytes container = console_container({{0x0Du, xbch(matching_fssm())}}, nullptr);
    const ShaderPackage package{container, "accepted"};
    const GuestRun r = run_console_guest(package.dir(), L"console_shader_app.exe");
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << "0x4xx names the guest's step that failed\n" << joined(r.paths) << joined(r.gaps);
    ASSERT_EQ(r.paths.size(), 1u) << joined(r.paths);
    EXPECT_EQ(r.paths[0], kPathHead + "path A, console additions removed and listed (0x0D), the shader's own bitcode "
                                      "passed to the host (bitcode-passthrough 1)");
    EXPECT_EQ(r.c.shaders_path_a_additions, 1u);
    EXPECT_EQ(r.c.shaders_path_a_plain, 0u);
    EXPECT_EQ(r.c.shaders_refused, 0u);
    EXPECT_EQ(r.c.pipeline_create_refused, 0u);
    EXPECT_EQ(r.c.pipelines_created, 1u);
    EXPECT_EQ(r.c.dispatches_recorded, 1u);
    EXPECT_TRUE(r.gaps.empty()) << joined(r.gaps);
    expect_clean_host(r);
}

#endif  // PZ_CONSOLE_PROBE_CS_AVAILABLE

}  // namespace
