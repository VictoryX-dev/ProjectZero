# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.28)

project(ProjectZero VERSION 0.1.0 LANGUAGES C CXX)
enable_language(ASM_MASM)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PZ_BUILD_TESTS "Build Project Zero unit tests" ON)
option(PZ_BUILD_BENCHMARKS "Build Project Zero benchmarks" ON)
option(PZ_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(PZ_ENABLE_ASAN "Enable AddressSanitizer" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)

if(PZ_ENABLE_ASAN AND MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # MSVC /fsanitize=address is incompatible with /RTC1 (default in Debug)
    string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    string(REPLACE "/RTCs" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    string(REPLACE "/RTCu" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
endif()

set(PZ_CORE_SOURCES
    src/core/cpu_features.cpp
    src/core/platform_caps.cpp
    src/core/time.cpp
    src/core/config.cpp
    src/core/log.cpp
)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/compatibility_matrix.cpp")
    list(APPEND PZ_CORE_SOURCES src/core/compatibility_matrix.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/compatibility_diagnostics.cpp")
    list(APPEND PZ_CORE_SOURCES src/core/compatibility_diagnostics.cpp)
endif()
add_library(pz_core STATIC ${PZ_CORE_SOURCES})
target_include_directories(pz_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_compile_definitions(pz_core PUBLIC
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _UNICODE
    UNICODE
)
target_compile_features(pz_core PUBLIC cxx_std_23)
pz_set_compiler_warnings(pz_core)
pz_configure_sanitizers(pz_core)

add_library(pz_platform_vm STATIC
    src/platform/virtual_memory.cpp
)
target_link_libraries(pz_platform_vm PUBLIC pz_core)
pz_set_compiler_warnings(pz_platform_vm)
pz_configure_sanitizers(pz_platform_vm)

if(PZ_BUILD_TESTS)
    enable_testing()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/googletest/CMakeLists.txt")
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        add_subdirectory(third_party/googletest EXCLUDE_FROM_ALL)
    else()
        include(FetchContent)
        FetchContent_Declare(
            googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
        )
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()

    if(TARGET gtest)
        pz_configure_sanitizers(gtest)
    endif()
    if(TARGET gtest_main)
        pz_configure_sanitizers(gtest_main)
    endif()

    add_executable(pz_tests
        tests/checked_math_tests.cpp
        tests/core_runtime_tests.cpp
        tests/virtual_memory_tests.cpp
    )
    target_link_libraries(pz_tests PRIVATE
        pz_core
        pz_platform_vm
        GTest::gtest_main
    )
    pz_set_compiler_warnings(pz_tests)
    pz_configure_sanitizers(pz_tests)

    include(GoogleTest)
    gtest_discover_tests(pz_tests DISCOVERY_TIMEOUT 60)
endif()

if(PZ_BUILD_BENCHMARKS)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/foundation_bench.cpp")
        add_executable(pz_benchmarks
            benchmarks/foundation_bench.cpp
        )
        target_link_libraries(pz_benchmarks PRIVATE
            pz_core
            pz_platform_vm
        )
        pz_set_compiler_warnings(pz_benchmarks)
        pz_configure_sanitizers(pz_benchmarks)
    else()
        message(STATUS "benchmarks/foundation_bench.cpp not found yet; skipping pz_benchmarks target")
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/memory/os_memory_interface.cpp")
    add_library(pz_memory STATIC
        src/memory/os_memory_interface.cpp
        src/memory/memory_budget.cpp
        src/memory/physical_memory.cpp
        src/memory/guest_va_manager.cpp
        src/memory/persistent_arena.cpp
        src/memory/retirement_manager.cpp
        src/memory/coherency_model.cpp
    )
    target_link_libraries(pz_memory PUBLIC
        pz_core
        pz_platform_vm
    )
    pz_set_compiler_warnings(pz_memory)
    pz_configure_sanitizers(pz_memory)

    if(PZ_BUILD_TESTS)
        add_executable(pz_memory_tests
            tests/memory/budget_and_arena_tests.cpp
            tests/memory/guest_va_and_alias_tests.cpp
            tests/memory/coherency_and_retirement_tests.cpp
            tests/memory/randomized_model_tests.cpp
        )
        target_link_libraries(pz_memory_tests PRIVATE
            pz_memory
            GTest::gtest_main
        )
        pz_set_compiler_warnings(pz_memory_tests)
        pz_configure_sanitizers(pz_memory_tests)

        gtest_discover_tests(pz_memory_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/memory_core_bench.cpp")
        add_executable(pz_memory_benchmarks
            benchmarks/memory_core_bench.cpp
        )
        target_link_libraries(pz_memory_benchmarks PRIVATE
            pz_memory
        )
        pz_set_compiler_warnings(pz_memory_benchmarks)
        pz_configure_sanitizers(pz_memory_benchmarks)
    endif()
endif()

# Milestone 3: Freestanding synthetic guest payloads & reference library
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/CMakeLists.txt")
    add_subdirectory(tests/exec/payloads)

    add_library(pz_payload_reference STATIC
        tests/exec/payloads/payload_reference.c
    )
    pz_set_compiler_warnings(pz_payload_reference)
    pz_configure_sanitizers(pz_payload_reference)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/exec/tls_donor/CMakeLists.txt")
    add_subdirectory(src/exec/tls_donor)
endif()

if(TARGET pz_memory
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/exec/pe_parser.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/exec/win64_abi_verify.asm")
    set(PZ_EXEC_SOURCES
        src/exec/pe_parser.cpp
        src/exec/host_imports.cpp
        src/exec/module_loader.cpp
        src/exec/security_policy.cpp
        src/exec/unwind_registry.cpp
        src/exec/execution_context.cpp
        src/exec/win64_abi.cpp
        src/exec/win64_abi_verify.asm
        src/exec/execution_engine.cpp
        src/exec/seh_guard.cpp
    )
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/exec/static_tls.cpp")
        list(APPEND PZ_EXEC_SOURCES src/exec/static_tls.cpp)
    endif()
    add_library(pz_exec STATIC ${PZ_EXEC_SOURCES})
    if(TARGET pz_tls_donor_0)
        add_dependencies(pz_exec
            pz_tls_donor_0 pz_tls_donor_1 pz_tls_donor_2 pz_tls_donor_3
            pz_tls_donor_4 pz_tls_donor_5 pz_tls_donor_6 pz_tls_donor_7
        )
        target_compile_definitions(pz_exec PRIVATE
            PZ_TLS_DONOR_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        )
    endif()
    target_link_libraries(pz_exec PUBLIC
        pz_core
        pz_platform_vm
        pz_memory
    )
    pz_set_compiler_warnings(pz_exec)
    pz_configure_sanitizers(pz_exec)

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/pe_parser_and_fuzzer_tests.cpp")
        add_executable(pz_exec_tests
            tests/exec/child_process_harness.cpp
            tests/exec/pe_parser_and_fuzzer_tests.cpp
            tests/exec/module_loader_and_memory_tests.cpp
            tests/exec/abi_tls_unwind_exec_tests.cpp
            tests/exec/large_pe_synth.cpp
            tests/exec/large_pe_loader_tests.cpp
            tests/exec/large_pe_loader_bench_tests.cpp
        )
        target_link_libraries(pz_exec_tests PRIVATE
            pz_exec
            pz_payload_reference
            GTest::gtest
        )
        target_compile_definitions(pz_exec_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        add_dependencies(pz_exec_tests
            payload_a_minimal
            payload_b_args_simd
            payload_c_globals_bss
            payload_d_reloc
            payload_e_nested
            payload_f_imports
            payload_g_multithread_tls
            payload_h_unwind_seh
            payload_bad_abi
        )
        pz_set_compiler_warnings(pz_exec_tests)
        pz_configure_sanitizers(pz_exec_tests)

        gtest_discover_tests(pz_exec_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/native_exec_bench.cpp")
        add_executable(pz_exec_benchmarks
            benchmarks/native_exec_bench.cpp
        )
        target_link_libraries(pz_exec_benchmarks PRIVATE
            pz_exec
            pz_payload_reference
        )
        target_compile_definitions(pz_exec_benchmarks PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        add_dependencies(pz_exec_benchmarks
            payload_a_minimal
            payload_b_args_simd
            payload_c_globals_bss
            payload_d_reloc
            payload_e_nested
            payload_f_imports
            payload_g_multithread_tls
            payload_h_unwind_seh
            payload_bad_abi
        )
        pz_set_compiler_warnings(pz_exec_benchmarks)
        pz_configure_sanitizers(pz_exec_benchmarks)
    endif()
endif()

# Milestone 4: Kernel Compatibility & Asynchronous I/O (pz_kernel)
if(TARGET pz_exec
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/kernel_object.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/kernel_runtime.cpp")
    add_library(pz_kernel STATIC
        src/kernel/kernel_object.cpp
        src/kernel/handle_table.cpp
        src/kernel/sync_primitives.cpp
        src/kernel/guest_thread.cpp
        src/kernel/timer_and_timeline.cpp
        src/kernel/filesystem.cpp
        src/kernel/async_io.cpp
        src/kernel/kernel_runtime.cpp
    )
    target_link_libraries(pz_kernel PUBLIC
        pz_core
        pz_platform_vm
        pz_memory
        pz_exec
    )
    pz_set_compiler_warnings(pz_kernel)
    pz_configure_sanitizers(pz_kernel)

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/kernel/handle_and_sync_tests.cpp")
        add_executable(pz_kernel_tests
            tests/kernel/handle_and_sync_tests.cpp
            tests/kernel/thread_tls_timeline_tests.cpp
            tests/kernel/async_io_and_fs_tests.cpp
            tests/kernel/integrated_workload_and_fuzz_tests.cpp
        )
        target_link_libraries(pz_kernel_tests PRIVATE
            pz_kernel
            GTest::gtest
        )
        target_compile_definitions(pz_kernel_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        add_dependencies(pz_kernel_tests
            payload_a_minimal
            payload_f_imports
            payload_g_multithread_tls
            payload_tls_static_rejected
            payload_m4_integrated
        )
        pz_set_compiler_warnings(pz_kernel_tests)
        pz_configure_sanitizers(pz_kernel_tests)

        gtest_discover_tests(pz_kernel_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/kernel_compat_bench.cpp")
        add_executable(pz_kernel_benchmarks
            benchmarks/kernel_compat_bench.cpp
        )
        target_link_libraries(pz_kernel_benchmarks PRIVATE
            pz_kernel
        )
        target_compile_definitions(pz_kernel_benchmarks PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        pz_set_compiler_warnings(pz_kernel_benchmarks)
        pz_configure_sanitizers(pz_kernel_benchmarks)
    endif()
endif()

# Milestone 5: Direct3D 12 Graphics Foundation (pz_graphics) & DXC Shaders
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/buffer_hash_cs.hlsl")
    find_program(PZ_DXC_EXECUTABLE dxc
        HINTS "C:/Program Files (x86)/Windows Kits/10/bin/10.0.22621.0/x64"
        REQUIRED
    )

    set(PZ_GENERATED_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
    file(MAKE_DIRECTORY "${PZ_GENERATED_SHADER_DIR}")

    function(pz_compile_hlsl out_list src_file profile entry out_header array_name)
        set(out_path "${PZ_GENERATED_SHADER_DIR}/${out_header}")
        add_custom_command(
            OUTPUT "${out_path}"
            COMMAND "${PZ_DXC_EXECUTABLE}" -WX -Ges -O3 -Qstrip_reflect
                -T ${profile} -E ${entry}
                -Fh "${out_path}" -Vn ${array_name}
                "${CMAKE_CURRENT_SOURCE_DIR}/${src_file}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${src_file}"
            COMMENT "Compiling HLSL ${src_file} (${profile}:${entry})"
            VERBATIM
        )
        list(APPEND ${out_list} "${out_path}")
        set(${out_list} "${${out_list}}" PARENT_SCOPE)
    endfunction()

    set(PZ_SHADER_HEADERS "")
    pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/buffer_hash_cs.hlsl" "cs_6_0" "main" "buffer_hash_cs.hpp" "kBufferHashCsDxil")
    pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/offscreen_tri_vs_ps.hlsl" "vs_6_0" "vs_main" "offscreen_tri_vs.hpp" "kOffscreenTriVsDxil")
    pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/offscreen_tri_vs_ps.hlsl" "ps_6_0" "ps_main" "offscreen_tri_ps.hpp" "kOffscreenTriPsDxil")
    pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/textured_quad_vs_ps.hlsl" "vs_6_0" "vs_main" "textured_quad_vs.hpp" "kTexturedQuadVsDxil")
    pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/textured_quad_vs_ps.hlsl" "ps_6_0" "ps_main" "textured_quad_ps.hpp" "kTexturedQuadPsDxil")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_mesh_vs_ps.hlsl")
        pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/scene_mesh_vs_ps.hlsl" "vs_6_0" "vs_main" "scene_mesh_vs.hpp" "kSceneMeshVsDxil")
        pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/scene_mesh_vs_ps.hlsl" "ps_6_0" "ps_main" "scene_mesh_ps.hpp" "kSceneMeshPsDxil")
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/scene_cull_indirect_cs.hlsl")
        pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/scene_cull_indirect_cs.hlsl" "cs_6_0" "main" "scene_cull_indirect_cs.hpp" "kSceneCullIndirectCsDxil")
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/hud_overlay_vs_ps.hlsl")
        pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/hud_overlay_vs_ps.hlsl" "vs_6_0" "vs_main" "hud_overlay_vs.hpp" "kHudOverlayVsDxil")
        pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/hud_overlay_vs_ps.hlsl" "ps_6_0" "ps_main" "hud_overlay_ps.hpp" "kHudOverlayPsDxil")
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/m7_async_particle_sim_cs.hlsl")
        pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/m7_async_particle_sim_cs.hlsl" "cs_6_0" "main" "m7_async_particle_sim_cs.hpp" "kM7AsyncParticleSimCsDxil")
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/m7_heavy_scene_vs_ps.hlsl")
        pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/m7_heavy_scene_vs_ps.hlsl" "vs_6_0" "vs_main" "m7_heavy_scene_vs.hpp" "kM7HeavySceneVsDxil")
        pz_compile_hlsl(PZ_SHADER_HEADERS "shaders/m7_heavy_scene_vs_ps.hlsl" "ps_6_0" "ps_main" "m7_heavy_scene_ps.hpp" "kM7HeavyScenePsDxil")
    endif()

    add_custom_target(pz_generated_shaders DEPENDS ${PZ_SHADER_HEADERS})
endif()

# Milestone 7: Extended System Services (pz_services: InputService & AudioService)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/services/input_service.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/services/audio_service.cpp")
    set(PZ_SERVICES_SOURCES
        src/services/input_service.cpp
        src/services/audio_service.cpp
    )
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/services/save_container.cpp")
        list(APPEND PZ_SERVICES_SOURCES src/services/save_container.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/services/system_services.cpp")
        list(APPEND PZ_SERVICES_SOURCES src/services/system_services.cpp)
    endif()
    add_library(pz_services STATIC ${PZ_SERVICES_SOURCES})
    target_link_libraries(pz_services PUBLIC
        pz_core
    )
    target_link_libraries(pz_services PRIVATE
        ole32
        avrt
    )
    pz_set_compiler_warnings(pz_services)
    pz_configure_sanitizers(pz_services)
endif()

if(TARGET pz_kernel
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/d3d12_device.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/graphics_runtime.cpp")
    set(PZ_GRAPHICS_SOURCES
        src/graphics/d3d12_device.cpp
        src/graphics/gpu_memory.cpp
        src/graphics/gpu_coherency.cpp
        src/graphics/gpu_queues.cpp
        src/graphics/descriptors.cpp
        src/graphics/command_submission.cpp
        src/graphics/graphics_runtime.cpp
        src/graphics/subresource_state.cpp
        src/graphics/pipeline_cache.cpp
        src/graphics/execute_indirect.cpp
        src/graphics/guest_command_stream.cpp
        src/graphics/asset_streamer.cpp
        src/graphics/swapchain_presenter.cpp
        src/graphics/frame_pacer.cpp
        src/graphics/frame_telemetry.cpp
    )
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/gpu_residency.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/gpu_residency.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/shader_translation.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/shader_translation.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/format_compatibility.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/format_compatibility.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/differential_validator.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/differential_validator.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/dxil_ingestion.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/dxil_ingestion.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/console_shader.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/console_shader.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/tiled_textures.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/tiled_textures.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/raytracing.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/raytracing.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/advanced_graphics.cpp")
        list(APPEND PZ_GRAPHICS_SOURCES src/graphics/advanced_graphics.cpp)
    endif()

    add_library(pz_graphics STATIC ${PZ_GRAPHICS_SOURCES})
    add_dependencies(pz_graphics pz_generated_shaders)
    target_include_directories(pz_graphics PUBLIC
        "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
    )
    target_link_libraries(pz_graphics PUBLIC
        pz_core
        pz_platform_vm
        pz_memory
        pz_exec
        pz_kernel
    )
    if(TARGET pz_services)
        target_link_libraries(pz_graphics PUBLIC pz_services)
    endif()
    target_link_libraries(pz_graphics PRIVATE
        d3d12
        dxgi
        dxguid
        windowscodecs
        ole32
        user32
    )
    pz_set_compiler_warnings(pz_graphics)
    pz_configure_sanitizers(pz_graphics)

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/graphics/device_memory_descriptor_tests.cpp")
        add_executable(pz_graphics_tests
            tests/graphics/device_memory_descriptor_tests.cpp
            tests/graphics/compute_render_pipeline_tests.cpp
            tests/graphics/coherency_and_integrated_tests.cpp
        )
        add_dependencies(pz_graphics_tests
            pz_generated_shaders
            payload_m5_graphics
        )
        target_include_directories(pz_graphics_tests PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_graphics_tests PRIVATE
            pz_graphics
            GTest::gtest_main
        )
        target_compile_definitions(pz_graphics_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        pz_set_compiler_warnings(pz_graphics_tests)
        pz_configure_sanitizers(pz_graphics_tests)

        gtest_discover_tests(pz_graphics_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/d3d12_graphics_bench.cpp")
        add_executable(pz_graphics_benchmarks
            benchmarks/d3d12_graphics_bench.cpp
        )
        add_dependencies(pz_graphics_benchmarks pz_generated_shaders)
        target_include_directories(pz_graphics_benchmarks PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_graphics_benchmarks PRIVATE
            pz_graphics
        )
        pz_set_compiler_warnings(pz_graphics_benchmarks)
        pz_configure_sanitizers(pz_graphics_benchmarks)
    endif()

    # Milestone 6: Graphics Execution, Presentation, Frame Pacing & Synthetic Scene App
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/synthetic_scene_app.cpp")
        add_executable(pz_synthetic_scene_app
            src/app/synthetic_scene_app.cpp
        )
        add_dependencies(pz_synthetic_scene_app
            pz_generated_shaders
            payload_m6_scene_app
        )
        target_include_directories(pz_synthetic_scene_app PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_synthetic_scene_app PRIVATE
            pz_graphics
        )
        target_compile_definitions(pz_synthetic_scene_app PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        pz_set_compiler_warnings(pz_synthetic_scene_app)
        pz_configure_sanitizers(pz_synthetic_scene_app)
    endif()

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/graphics/m6_command_and_pso_tests.cpp")
        set(PZ_M6_TEST_SOURCES
            tests/graphics/m6_command_and_pso_tests.cpp
        )
        foreach(m6_test_src
            tests/graphics/m6_subresource_and_indirect_tests.cpp
            tests/graphics/m6_streaming_and_coherency_tests.cpp
            tests/graphics/m6_swapchain_pacing_and_scene_tests.cpp
        )
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${m6_test_src}")
                list(APPEND PZ_M6_TEST_SOURCES "${m6_test_src}")
            endif()
        endforeach()

        add_executable(pz_m6_tests ${PZ_M6_TEST_SOURCES})
        add_dependencies(pz_m6_tests
            pz_generated_shaders
            payload_m6_scene_app
        )
        target_include_directories(pz_m6_tests PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m6_tests PRIVATE
            pz_graphics
            GTest::gtest_main
        )
        target_compile_definitions(pz_m6_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        pz_set_compiler_warnings(pz_m6_tests)
        pz_configure_sanitizers(pz_m6_tests)

        gtest_discover_tests(pz_m6_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/m6_execution_pacing_bench.cpp")
        add_executable(pz_m6_benchmarks
            benchmarks/m6_execution_pacing_bench.cpp
        )
        add_dependencies(pz_m6_benchmarks pz_generated_shaders)
        target_include_directories(pz_m6_benchmarks PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m6_benchmarks PRIVATE
            pz_graphics
        )
        pz_set_compiler_warnings(pz_m6_benchmarks)
        pz_configure_sanitizers(pz_m6_benchmarks)
    endif()

    # Milestone 7: Scale, Residency Pressure, Static TLS & Extended Services
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/m7_heavy_workload_app.cpp")
        add_executable(pz_m7_heavy_workload_app
            src/app/m7_heavy_workload_app.cpp
        )
        add_dependencies(pz_m7_heavy_workload_app
            pz_generated_shaders
            payload_m7_heavy_workload
        )
        target_include_directories(pz_m7_heavy_workload_app PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m7_heavy_workload_app PRIVATE
            pz_graphics
        )
        target_compile_definitions(pz_m7_heavy_workload_app PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
            PZ_TLS_DONOR_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        )
        pz_set_compiler_warnings(pz_m7_heavy_workload_app)
        pz_configure_sanitizers(pz_m7_heavy_workload_app)
    endif()

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/m7/m7_static_tls_and_compat_tests.cpp")
        set(PZ_M7_TEST_SOURCES
            tests/m7/m7_static_tls_and_compat_tests.cpp
        )
        foreach(m7_test_src
            tests/m7/m7_residency_and_budget_tests.cpp
            tests/m7/m7_scale_compute_pso_tests.cpp
            tests/m7/m7_services_and_pacing_tests.cpp
        )
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${m7_test_src}")
                list(APPEND PZ_M7_TEST_SOURCES "${m7_test_src}")
            endif()
        endforeach()

        add_executable(pz_m7_tests ${PZ_M7_TEST_SOURCES})
        add_dependencies(pz_m7_tests
            pz_generated_shaders
            payload_m7_static_tls
            payload_m7_heavy_workload
            payload_tls_static_rejected
        )
        target_include_directories(pz_m7_tests PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m7_tests PRIVATE
            pz_graphics
            GTest::gtest_main
        )
        target_compile_definitions(pz_m7_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
            PZ_TLS_DONOR_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        )
        pz_set_compiler_warnings(pz_m7_tests)
        pz_configure_sanitizers(pz_m7_tests)

        gtest_discover_tests(pz_m7_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/m7_scale_contention_bench.cpp")
        add_executable(pz_m7_benchmarks
            benchmarks/m7_scale_contention_bench.cpp
        )
        add_dependencies(pz_m7_benchmarks pz_generated_shaders)
        target_include_directories(pz_m7_benchmarks PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m7_benchmarks PRIVATE
            pz_graphics
        )
        pz_set_compiler_warnings(pz_m7_benchmarks)
        pz_configure_sanitizers(pz_m7_benchmarks)
    endif()

    # Milestone 8: GuestApplicationHarness, Complex App Runner, M8 Tests & M8 Benchmarks
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/guest_app_harness.cpp")
        add_library(pz_m8_app_harness STATIC
            src/app/guest_app_harness.cpp
        )
        add_dependencies(pz_m8_app_harness
            pz_generated_shaders
            pz_tls_donor_0 pz_tls_donor_1 pz_tls_donor_2 pz_tls_donor_3
            pz_tls_donor_4 pz_tls_donor_5 pz_tls_donor_6 pz_tls_donor_7
        )
        target_include_directories(pz_m8_app_harness PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m8_app_harness PUBLIC
            pz_graphics
        )
        target_compile_definitions(pz_m8_app_harness PUBLIC
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
            PZ_TLS_DONOR_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        )
        pz_set_compiler_warnings(pz_m8_app_harness)
        pz_configure_sanitizers(pz_m8_app_harness)
    endif()

    if(TARGET pz_m8_app_harness AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/m8_complex_app_runner.cpp")
        add_executable(pz_m8_complex_app_runner
            src/app/m8_complex_app_runner.cpp
        )
        if(TARGET payload_m8_complex_app)
            add_dependencies(pz_m8_complex_app_runner payload_m8_complex_app payload_m8_engine_lib)
        endif()
        target_link_libraries(pz_m8_complex_app_runner PRIVATE
            pz_m8_app_harness
            psapi
        )
        pz_set_compiler_warnings(pz_m8_complex_app_runner)
        pz_configure_sanitizers(pz_m8_complex_app_runner)
    endif()

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/m8/m8_shader_ir_and_pipeline_tests.cpp")
        set(PZ_M8_TEST_SOURCES
            tests/m8/m8_shader_ir_and_pipeline_tests.cpp
        )
        foreach(m8_test_src
            tests/m8/m8_formats_render_and_diff_tests.cpp
            tests/m8/m8_exe_imports_save_diag_tests.cpp
            tests/m8/m8_multigb_memory_and_app_gate_tests.cpp
        )
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${m8_test_src}")
                list(APPEND PZ_M8_TEST_SOURCES "${m8_test_src}")
            endif()
        endforeach()
        add_executable(pz_m8_tests ${PZ_M8_TEST_SOURCES})
        if(TARGET payload_m8_illegal_insn)
            add_dependencies(pz_m8_tests payload_m8_illegal_insn)
        endif()
        if(TARGET payload_m8_complex_app)
            add_dependencies(pz_m8_tests payload_m8_complex_app payload_m8_engine_lib)
        endif()
        target_include_directories(pz_m8_tests PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        if(TARGET pz_m8_app_harness)
            target_link_libraries(pz_m8_tests PRIVATE pz_m8_app_harness)
        else()
            target_link_libraries(pz_m8_tests PRIVATE pz_graphics)
        endif()
        target_link_libraries(pz_m8_tests PRIVATE GTest::gtest_main)
        target_compile_definitions(pz_m8_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
            PZ_TLS_DONOR_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        )
        pz_set_compiler_warnings(pz_m8_tests)
        pz_configure_sanitizers(pz_m8_tests)
        gtest_discover_tests(pz_m8_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/m8_compat_memory_bench.cpp")
        add_executable(pz_m8_benchmarks
            benchmarks/m8_compat_memory_bench.cpp
        )
        add_dependencies(pz_m8_benchmarks pz_generated_shaders)
        target_include_directories(pz_m8_benchmarks PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m8_benchmarks PRIVATE
            pz_graphics
            psapi
        )
        pz_set_compiler_warnings(pz_m8_benchmarks)
        pz_configure_sanitizers(pz_m8_benchmarks)
    endif()

    # Milestone 9: External Precompiled SM 6.6 DXIL, ExternalAppCompatibilityHarness, M9 Tests & Benchmarks
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/m9_external_bindless_sm66.hlsl")
        set(PZ_EXTERNAL_DXIL_DIR "${CMAKE_CURRENT_BINARY_DIR}/external_assets/shaders")
        file(MAKE_DIRECTORY "${PZ_EXTERNAL_DXIL_DIR}")
        set(PZ_M9_DXIL_OUTPUTS)
        function(pz_compile_dxil_binary out_list src_file profile entry out_file strip_reflect)
            set(out_path "${PZ_EXTERNAL_DXIL_DIR}/${out_file}")
            set(extra_flags)
            if(NOT "${entry}" STREQUAL "")
                list(APPEND extra_flags -E ${entry})
            endif()
            if(strip_reflect)
                list(APPEND extra_flags -Qstrip_reflect)
            endif()
            add_custom_command(
                OUTPUT "${out_path}"
                COMMAND "${PZ_DXC_EXECUTABLE}" -WX -Ges -O3 ${extra_flags}
                    -T ${profile}
                    -Fo "${out_path}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/${src_file}"
                DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${src_file}"
                COMMENT "Compiling external DXIL ${out_file} (${profile}:${entry})"
                VERBATIM
            )
            list(APPEND ${out_list} "${out_path}")
            set(${out_list} "${${out_list}}" PARENT_SCOPE)
        endfunction()

        pz_compile_dxil_binary(PZ_M9_DXIL_OUTPUTS "shaders/m9_external_bindless_sm66.hlsl" "vs_6_6" "vs_main" "m9_external_bindless_sm66_vs.dxil" FALSE)
        pz_compile_dxil_binary(PZ_M9_DXIL_OUTPUTS "shaders/m9_external_bindless_sm66.hlsl" "ps_6_6" "ps_main" "m9_external_bindless_sm66_ps.dxil" FALSE)
        pz_compile_dxil_binary(PZ_M9_DXIL_OUTPUTS "shaders/m9_external_bindless_sm66.hlsl" "cs_6_6" "cs_main" "m9_external_bindless_sm66_cs.dxil" FALSE)
        pz_compile_dxil_binary(PZ_M9_DXIL_OUTPUTS "shaders/m9_external_bindless_sm66.hlsl" "vs_6_6" "vs_main" "m9_external_bindless_sm66_vs_stripped.dxil" TRUE)
        pz_compile_dxil_binary(PZ_M9_DXIL_OUTPUTS "shaders/m9_external_bindless_sm66.hlsl" "ps_6_6" "ps_main" "m9_external_bindless_sm66_ps_stripped.dxil" TRUE)
        pz_compile_dxil_binary(PZ_M9_DXIL_OUTPUTS "shaders/m9_external_bindless_sm66.hlsl" "cs_6_6" "cs_main" "m9_external_bindless_sm66_cs_stripped.dxil" TRUE)
        add_custom_target(pz_m9_external_dxil DEPENDS ${PZ_M9_DXIL_OUTPUTS})
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/exec/win32_shim_abi.cpp" AND TARGET pz_kernel AND TARGET pz_services)
        add_library(pz_win32_shim STATIC
            src/exec/win32_shim_abi.cpp
        )
        target_link_libraries(pz_win32_shim PUBLIC
            pz_exec
            pz_kernel
            pz_services
        )
        pz_set_compiler_warnings(pz_win32_shim)
        pz_configure_sanitizers(pz_win32_shim)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/external_app_harness.cpp")
        add_library(pz_m9_app_harness STATIC
            src/app/external_app_harness.cpp
        )
        add_dependencies(pz_m9_app_harness
            pz_generated_shaders
            pz_tls_donor_0 pz_tls_donor_1 pz_tls_donor_2 pz_tls_donor_3
            pz_tls_donor_4 pz_tls_donor_5 pz_tls_donor_6 pz_tls_donor_7
        )
        if(TARGET pz_m9_external_dxil)
            add_dependencies(pz_m9_app_harness pz_m9_external_dxil)
        endif()
        target_include_directories(pz_m9_app_harness PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m9_app_harness PUBLIC
            pz_graphics
        )
        if(TARGET pz_win32_shim)
            target_link_libraries(pz_m9_app_harness PUBLIC pz_win32_shim)
        endif()
        target_compile_definitions(pz_m9_app_harness PUBLIC
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
            PZ_EXTERNAL_ASSETS_DIR="${CMAKE_CURRENT_BINARY_DIR}/external_assets"
            PZ_TLS_DONOR_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        )
        pz_set_compiler_warnings(pz_m9_app_harness)
        pz_configure_sanitizers(pz_m9_app_harness)
    endif()

    if(TARGET pz_m9_app_harness AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/m9_external_app_runner.cpp")
        add_executable(pz_m9_external_app_runner
            src/app/m9_external_app_runner.cpp
        )
        if(TARGET external_untailored_app)
            add_dependencies(pz_m9_external_app_runner
                external_untailored_app external_forwarder_api external_render_bridge)
        endif()
        target_link_libraries(pz_m9_external_app_runner PRIVATE
            pz_m9_app_harness
            psapi
        )
        pz_set_compiler_warnings(pz_m9_external_app_runner)
        pz_configure_sanitizers(pz_m9_external_app_runner)
    endif()

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/m9/m9_dxil_bindless_tiled_diff_tests.cpp")
        set(PZ_M9_TEST_SOURCES
            tests/m9/m9_dxil_bindless_tiled_diff_tests.cpp
        )
        foreach(m9_test_src
            tests/m9/m9_pe_delay_forward_win32_tests.cpp
            tests/m9/m9_spatial_adpcm_audio_tests.cpp
            tests/m9/m9_full_budget_and_8stage_gate_tests.cpp
            tests/m9/console_shader_tests.cpp
        )
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${m9_test_src}")
                list(APPEND PZ_M9_TEST_SOURCES "${m9_test_src}")
            endif()
        endforeach()
        add_executable(pz_m9_tests ${PZ_M9_TEST_SOURCES})
        if(TARGET external_untailored_app)
            add_dependencies(pz_m9_tests
                external_untailored_app external_forwarder_api external_render_bridge)
        endif()
        if(TARGET pz_m9_external_dxil)
            add_dependencies(pz_m9_tests pz_m9_external_dxil)
        endif()
        target_include_directories(pz_m9_tests PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        if(TARGET pz_m9_app_harness)
            target_link_libraries(pz_m9_tests PRIVATE pz_m9_app_harness)
        else()
            target_link_libraries(pz_m9_tests PRIVATE pz_graphics)
            if(TARGET pz_win32_shim)
                target_link_libraries(pz_m9_tests PRIVATE pz_win32_shim)
            endif()
        endif()
        target_link_libraries(pz_m9_tests PRIVATE GTest::gtest_main)
        target_compile_definitions(pz_m9_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
            PZ_EXTERNAL_ASSETS_DIR="${CMAKE_CURRENT_BINARY_DIR}/external_assets"
            PZ_TLS_DONOR_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        )
        pz_set_compiler_warnings(pz_m9_tests)
        pz_configure_sanitizers(pz_m9_tests)
        gtest_discover_tests(pz_m9_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/m9_full_budget_compat_bench.cpp")
        add_executable(pz_m9_benchmarks
            benchmarks/m9_full_budget_compat_bench.cpp
        )
        add_dependencies(pz_m9_benchmarks pz_generated_shaders)
        if(TARGET pz_m9_external_dxil)
            add_dependencies(pz_m9_benchmarks pz_m9_external_dxil)
        endif()
        target_include_directories(pz_m9_benchmarks PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m9_benchmarks PRIVATE
            pz_graphics
            psapi
        )
        target_compile_definitions(pz_m9_benchmarks PRIVATE
            PZ_EXTERNAL_ASSETS_DIR="${CMAKE_CURRENT_BINARY_DIR}/external_assets"
        )
        pz_set_compiler_warnings(pz_m9_benchmarks)
        pz_configure_sanitizers(pz_m9_benchmarks)
    endif()

    # Milestone 10: Production DXR (1.0/1.1), Mesh/Amplification Shaders, VRS, Sampler Feedback,
    # Enhanced Barriers, Independent Binary Audit & Flagship Runner
    set(PZ_M10_DXIL_OUTPUTS)
    if(COMMAND pz_compile_dxil_binary)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/m10_dxr_reflections_lib.hlsl")
            pz_compile_dxil_binary(PZ_M10_DXIL_OUTPUTS "shaders/m10_dxr_reflections_lib.hlsl" "lib_6_5" "" "m10_dxr_reflections_lib.dxil" FALSE)
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/m10_rayquery_shadows_cs.hlsl")
            pz_compile_dxil_binary(PZ_M10_DXIL_OUTPUTS "shaders/m10_rayquery_shadows_cs.hlsl" "cs_6_5" "cs_main" "m10_rayquery_shadows_cs.dxil" FALSE)
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/m10_meshlet_cull_as_ms_ps.hlsl")
            pz_compile_dxil_binary(PZ_M10_DXIL_OUTPUTS "shaders/m10_meshlet_cull_as_ms_ps.hlsl" "as_6_5" "as_main" "m10_meshlet_cull_as.dxil" FALSE)
            pz_compile_dxil_binary(PZ_M10_DXIL_OUTPUTS "shaders/m10_meshlet_cull_as_ms_ps.hlsl" "ms_6_5" "ms_main" "m10_meshlet_cull_ms.dxil" FALSE)
            pz_compile_dxil_binary(PZ_M10_DXIL_OUTPUTS "shaders/m10_meshlet_cull_as_ms_ps.hlsl" "ps_6_5" "ps_main" "m10_meshlet_cull_ps.dxil" FALSE)
        endif()
    endif()
    if(PZ_M10_DXIL_OUTPUTS)
        add_custom_target(pz_m10_external_dxil DEPENDS ${PZ_M10_DXIL_OUTPUTS})
    endif()

    set(PZ_M10_HARNESS_SOURCES)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/independent_app_audit.cpp")
        list(APPEND PZ_M10_HARNESS_SOURCES src/app/independent_app_audit.cpp)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/m10_integrated_app.cpp")
        list(APPEND PZ_M10_HARNESS_SOURCES src/app/m10_integrated_app.cpp)
    endif()
    if(PZ_M10_HARNESS_SOURCES)
        add_library(pz_m10_app_harness STATIC ${PZ_M10_HARNESS_SOURCES})
        add_dependencies(pz_m10_app_harness pz_generated_shaders)
        if(TARGET pz_m10_external_dxil)
            add_dependencies(pz_m10_app_harness pz_m10_external_dxil)
        endif()
        target_include_directories(pz_m10_app_harness PUBLIC
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m10_app_harness PUBLIC
            pz_graphics
            pz_services
            psapi
        )
        if(TARGET pz_win32_shim)
            target_link_libraries(pz_m10_app_harness PUBLIC pz_win32_shim)
        endif()
        target_compile_definitions(pz_m10_app_harness PUBLIC
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
            PZ_EXTERNAL_ASSETS_DIR="${CMAKE_CURRENT_BINARY_DIR}/external_assets"
        )
        pz_set_compiler_warnings(pz_m10_app_harness)
        pz_configure_sanitizers(pz_m10_app_harness)
    endif()

    if(TARGET pz_m10_app_harness AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/m10_flagship_runner.cpp")
        add_executable(pz_m10_flagship_runner
            src/app/m10_flagship_runner.cpp
        )
        if(TARGET pz_m10_external_dxil)
            add_dependencies(pz_m10_flagship_runner pz_m10_external_dxil)
        endif()
        target_link_libraries(pz_m10_flagship_runner PRIVATE
            pz_m10_app_harness
        )
        pz_set_compiler_warnings(pz_m10_flagship_runner)
        pz_configure_sanitizers(pz_m10_flagship_runner)
    endif()

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/m10/m10_dxr_blas_tlas_sbt_tests.cpp")
        set(PZ_M10_TEST_SOURCES
            tests/m10/m10_dxr_blas_tlas_sbt_tests.cpp
        )
        foreach(m10_test_src IN ITEMS
            tests/m10/m10_mesh_vrs_feedback_barriers_tests.cpp
            tests/m10/m10_differential_dxr_mesh_tests.cpp
            tests/m10/m10_independent_binary_and_flagship_tests.cpp
            tests/m10/m10_host_binary_audit_cpu_tests.cpp
        )
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${m10_test_src}")
                list(APPEND PZ_M10_TEST_SOURCES "${m10_test_src}")
            endif()
        endforeach()
        add_executable(pz_m10_tests ${PZ_M10_TEST_SOURCES})
        if(TARGET standalone_win32_d3d12_app)
            add_dependencies(pz_m10_tests standalone_win32_d3d12_app)
        endif()
        if(TARGET pz_m10_external_dxil)
            add_dependencies(pz_m10_tests pz_m10_external_dxil)
        endif()
        target_include_directories(pz_m10_tests PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        if(TARGET pz_m10_app_harness)
            target_link_libraries(pz_m10_tests PRIVATE pz_m10_app_harness)
        else()
            target_link_libraries(pz_m10_tests PRIVATE pz_graphics)
            if(TARGET pz_win32_shim)
                target_link_libraries(pz_m10_tests PRIVATE pz_win32_shim)
            endif()
        endif()
        target_link_libraries(pz_m10_tests PRIVATE GTest::gtest_main)
        target_compile_definitions(pz_m10_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
            PZ_EXTERNAL_ASSETS_DIR="${CMAKE_CURRENT_BINARY_DIR}/external_assets"
        )
        pz_set_compiler_warnings(pz_m10_tests)
        pz_configure_sanitizers(pz_m10_tests)
        gtest_discover_tests(pz_m10_tests DISCOVERY_TIMEOUT 60)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/m10_dxr_advanced_bench.cpp")
        add_executable(pz_m10_benchmarks
            benchmarks/m10_dxr_advanced_bench.cpp
        )
        add_dependencies(pz_m10_benchmarks pz_generated_shaders)
        if(TARGET pz_m10_external_dxil)
            add_dependencies(pz_m10_benchmarks pz_m10_external_dxil)
        endif()
        target_include_directories(pz_m10_benchmarks PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
        )
        target_link_libraries(pz_m10_benchmarks PRIVATE
            pz_graphics
            psapi
        )
        target_compile_definitions(pz_m10_benchmarks PRIVATE
            PZ_EXTERNAL_ASSETS_DIR="${CMAKE_CURRENT_BINARY_DIR}/external_assets"
        )
        pz_set_compiler_warnings(pz_m10_benchmarks)
        pz_configure_sanitizers(pz_m10_benchmarks)
    endif()
endif()

# Milestone 11-A: ABI providers, desktop window/DXGI bridge and application gates.
# Each file is owned by one work package (milestone-11-guest-process-runtime-spec.md, section 6).
include(cmake/console_shader_deps.cmake OPTIONAL)
include(cmake/m11_abi.cmake)
include(cmake/m11_desktop.cmake)
include(cmake/console_runtime.cmake)
include(cmake/console_services.cmake OPTIONAL)
include(cmake/console_physical_memory.cmake OPTIONAL)
include(cmake/sdl3.cmake OPTIONAL)
# The overlay build file is taken only once its test source exists, so that an overlay workstream
# in progress cannot break the configure step of everything else.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/overlay/overlay_tests.cpp")
    include(cmake/overlay.cmake OPTIONAL)
endif()
include(cmake/runtime_config.cmake)
include(cmake/m11_gate.cmake)
include(cmake/overlay_present.cmake OPTIONAL)
include(cmake/m11_tls.cmake)
include(cmake/m11_endurance.cmake)
include(cmake/m11_rtmatrix.cmake)
include(cmake/m11_private_runtime.cmake)
include(cmake/m11_private_win32.cmake)
include(cmake/m11_verify3a.cmake)
include(cmake/m11_x1.cmake)
include(cmake/m11_verify3b.cmake)
include(cmake/m11_x2.cmake)
include(cmake/m11_x3.cmake)
include(cmake/m11_x4.cmake)
include(cmake/m11_x5.cmake)
include(cmake/m11_x6.cmake)
include(cmake/m11_x7.cmake)
include(cmake/m11_x8.cmake)
include(cmake/m11_x9.cmake)
include(cmake/m11_x10.cmake)
include(cmake/m11_x12.cmake)
include(cmake/m11_x13.cmake)
include(cmake/m11_f1.cmake)
include(cmake/m11_x14.cmake)
include(cmake/m11_writable.cmake)
