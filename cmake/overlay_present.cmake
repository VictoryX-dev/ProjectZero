# SPDX-License-Identifier: GPL-3.0-or-later
# Overlay as a present hook of the DXGI bridge: end-to-end test through the gate run
# (run_application_gates with the in-tree windowed D3D12 guest). Included optionally from the root
# CMakeLists.txt after the gate targets exist.

include_guard(GLOBAL)

if(PZ_BUILD_TESTS AND TARGET pz_overlay AND TARGET pz_m11_gate_run AND TARGET GTest::gtest_main AND
   TARGET m11_md_windowed_d3d12_app AND
   EXISTS "${PROJECT_SOURCE_DIR}/tests/overlay/overlay_present_tests.cpp")
    add_executable(pz_overlay_present_tests
        ${PROJECT_SOURCE_DIR}/tests/overlay/overlay_present_tests.cpp
    )
    add_dependencies(pz_overlay_present_tests m11_md_windowed_d3d12_app)
    target_link_libraries(pz_overlay_present_tests PRIVATE
        pz_m11_gate_run
        pz_overlay
        user32
        d3d12
        dxgi
        GTest::gtest_main
    )
    target_compile_definitions(pz_overlay_present_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX
        PZ_M11_WINDOWED_DIR="${CMAKE_BINARY_DIR}/payloads/m11_windowed"
        PZ_OVERLAY_PRESENT_OUTPUT_DIR="${CMAKE_BINARY_DIR}/overlay_test_output"
        PZ_CONSOLE_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads/console"
    )
    if(TARGET console_frame_app)
        add_dependencies(pz_overlay_present_tests console_frame_app)
    endif()
    pz_set_compiler_warnings(pz_overlay_present_tests)
    pz_configure_sanitizers(pz_overlay_present_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_overlay_present_tests DISCOVERY_TIMEOUT 60)
endif()
