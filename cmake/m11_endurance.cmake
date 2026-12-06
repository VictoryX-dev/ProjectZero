# SPDX-License-Identifier: GPL-3.0-or-later
# Milestone 11-A build wiring for work package "m11_endurance" (repeated guest process create/run/destroy cycles with gate evidence).
# Owned exclusively by that work package. Included from the root CMakeLists.txt after all M1-M10 targets and the other M11 work packages exist.

if(WIN32 AND TARGET pz_m11_gate_run AND TARGET pz_win32_shim)
    # Build-time baseline commit recorded in the telemetry (set by cmake/m11_gate.cmake; override with -DPZ_GATE_BASELINE_COMMIT=...).
    if(NOT DEFINED PZ_GATE_BASELINE_COMMIT)
        set(PZ_GATE_BASELINE_COMMIT "unknown")
    endif()

    # Pure parts: argument parsing, statistics, criteria, JSON, atomic write, process sampling. No guest is run here.
    add_library(pz_m11_endurance_core STATIC
        tests/m11/m11_endurance_core.cpp
        tests/m11/m11_endurance_process.cpp
    )
    target_include_directories(pz_m11_endurance_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/tests/m11")
    target_link_libraries(pz_m11_endurance_core PUBLIC psapi)
    pz_set_compiler_warnings(pz_m11_endurance_core)
    pz_configure_sanitizers(pz_m11_endurance_core)

    add_executable(pz_m11_endurance tests/m11/m11_endurance_main.cpp)
    target_link_libraries(pz_m11_endurance PRIVATE pz_m11_endurance_core pz_m11_gate_run pz_win32_shim)
    target_compile_definitions(pz_m11_endurance PRIVATE
        PZ_GATE_BASELINE_COMMIT="${PZ_GATE_BASELINE_COMMIT}"
    )
    pz_set_compiler_warnings(pz_m11_endurance)
    pz_configure_sanitizers(pz_m11_endurance)

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest_main AND DEFINED PZ_M11_CONSOLE_DIR
       AND TARGET m11_md_windowed_d3d12_app AND TARGET payload_m11_md_console_app AND TARGET payload_m11_console_manifest)
        add_executable(pz_m11_endurance_tests tests/m11/m11_endurance_tests.cpp)
        add_dependencies(pz_m11_endurance_tests
            pz_m11_endurance
            m11_md_windowed_d3d12_app
            payload_m11_md_console_app
            payload_m11_console_asset
            payload_m11_console_manifest
        )
        target_link_libraries(pz_m11_endurance_tests PRIVATE pz_m11_endurance_core GTest::gtest_main)
        target_compile_definitions(pz_m11_endurance_tests PRIVATE
            PZ_M11_WINDOWED_DIR="${CMAKE_BINARY_DIR}/payloads/m11_windowed"
            PZ_M11_CONSOLE_DIR="${PZ_M11_CONSOLE_DIR}"
            PZ_M11_ENDURANCE_TOOL="$<TARGET_FILE:pz_m11_endurance>"
        )
        pz_set_compiler_warnings(pz_m11_endurance_tests)
        pz_configure_sanitizers(pz_m11_endurance_tests)
        gtest_discover_tests(pz_m11_endurance_tests DISCOVERY_TIMEOUT 60)
    endif()
endif()
