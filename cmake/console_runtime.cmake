# SPDX-License-Identifier: GPL-3.0-or-later
# ADR-063 console integration: the console runtime provider (xgameruntime.dll / d3d12_xs.dll entry
# points), its guests (the probe, the frame guest) and their targeted tests. Included from the root CMakeLists.txt before
# cmake/m11_gate.cmake, which links the provider into the gate runner.

include_guard(GLOBAL)

if(NOT WIN32 OR NOT TARGET pz_exec OR NOT TARGET pz_kernel OR NOT TARGET pz_graphics)
    return()
endif()

add_library(pz_abi_console STATIC
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_runtime.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_device.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_commands.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_resources.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_recording.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_pipeline.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_query.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_indirect.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_draw.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_frame.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_memory.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_layout.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_xg.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_services.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_title.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_input.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_input_source.cpp
)
target_include_directories(pz_abi_console PUBLIC ${PROJECT_SOURCE_DIR}/include)
# Console texture layouts (GFX10.3; resource allocation info, xg_xs.dll) belong to the graphics library.
target_sources(pz_graphics PRIVATE ${PROJECT_SOURCE_DIR}/src/graphics/console_texture_layout.cpp)
# pz_graphics: console shaders go through its path A (pz/graphics/console_shader.hpp).
# xinput: the default controller source of gameinput.dll (a system library; nothing is bundled).
target_link_libraries(pz_abi_console PUBLIC pz_core pz_exec PRIVATE pz_graphics d3d12 dxgi dxguid xinput)
target_compile_definitions(pz_abi_console PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
pz_set_compiler_warnings(pz_abi_console)
pz_configure_sanitizers(pz_abi_console)

add_subdirectory(${PROJECT_SOURCE_DIR}/tests/exec/payloads/console ${CMAKE_BINARY_DIR}/console_payloads)
add_subdirectory(${PROJECT_SOURCE_DIR}/tests/exec/payloads/console_input ${CMAKE_BINARY_DIR}/console_input_payloads)

if(PZ_BUILD_TESTS AND TARGET console_probe_app AND TARGET pz_abi AND TARGET pz_win32_shim AND TARGET GTest::gtest_main)
    add_executable(pz_console_runtime_tests
        ${PROJECT_SOURCE_DIR}/tests/console/console_runtime_tests.cpp
        ${PROJECT_SOURCE_DIR}/tests/console/console_frame_tests.cpp
        ${PROJECT_SOURCE_DIR}/tests/console/console_texture_layout_tests.cpp
        ${PROJECT_SOURCE_DIR}/tests/console/console_change_detection_bench.cpp
        ${PROJECT_SOURCE_DIR}/tests/console/console_swizzle_diagnostic_tests.cpp
    )
    add_dependencies(pz_console_runtime_tests console_probe_app console_copy_app console_shader_app console_memory_app console_layout_app console_xg_app console_swizzle_app)
    if(TARGET console_frame_newer_app)
        add_dependencies(pz_console_runtime_tests console_frame_newer_app)
    endif()
    if(TARGET console_frame_app)
        add_dependencies(pz_console_runtime_tests console_frame_app)
        # The shader container tests build their containers from the probe's compiled compute shader
        # (console_probe_cs.h, generated with the guests' shaders; only where dxc.exe was found).
        target_include_directories(pz_console_runtime_tests PRIVATE "${CMAKE_BINARY_DIR}/console_payloads/generated")
        target_compile_definitions(pz_console_runtime_tests PRIVATE PZ_CONSOLE_PROBE_CS_AVAILABLE=1)
    endif()
    if(TARGET console_frame_long_app)
        add_dependencies(pz_console_runtime_tests console_frame_long_app)
    endif()
    if(TARGET console_pipeline_app)
        add_dependencies(pz_console_runtime_tests console_pipeline_app console_pipeline_newer_app)
    endif()
    # pz_graphics / windowscodecs: the frame test writes the captured frame as PNG (SwapchainPresenter).
    target_link_libraries(pz_console_runtime_tests PRIVATE
        pz_abi_console
        pz_abi
        pz_win32_shim
        pz_graphics
        windowscodecs
        user32
        GTest::gtest_main
    )
    target_compile_definitions(pz_console_runtime_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
        PZ_CONSOLE_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads/console"
        PZ_CONSOLE_FRAME_PNG_DIR="${CMAKE_BINARY_DIR}"
    )
    pz_set_compiler_warnings(pz_console_runtime_tests)
    pz_configure_sanitizers(pz_console_runtime_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_console_runtime_tests DISCOVERY_TIMEOUT 60)
endif()

# Console input (gameinput.dll): its probe guests and targeted tests.
if(PZ_BUILD_TESTS AND TARGET console_input_app AND TARGET pz_abi AND TARGET pz_win32_shim AND TARGET GTest::gtest_main)
    add_executable(pz_console_input_tests
        ${PROJECT_SOURCE_DIR}/tests/console/console_input_tests.cpp
    )
    add_dependencies(pz_console_input_tests console_input_app console_input_none_app console_input_keys_app console_input_rumble_app)
    target_link_libraries(pz_console_input_tests PRIVATE
        pz_abi_console
        pz_abi
        pz_win32_shim
        GTest::gtest_main
    )
    target_compile_definitions(pz_console_input_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
        PZ_CONSOLE_INPUT_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads/console_input"
    )
    pz_set_compiler_warnings(pz_console_input_tests)
    pz_configure_sanitizers(pz_console_input_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_console_input_tests DISCOVERY_TIMEOUT 60)
endif()

include(${PROJECT_SOURCE_DIR}/cmake/console_coherency.cmake)
