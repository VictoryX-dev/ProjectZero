# SPDX-License-Identifier: GPL-3.0-or-later
# Fix worker X7 (V3B-17): host objects a windowed D3D12 guest keeps alive when it ends without releasing them, and
# host state over repeated windowed guest runs. Owned by fix worker X7.
#   m11_x7_windowed_app   windowed D3D12 guest with selectable ends (tests/exec/payloads/m11/x7)
#   pz_m11_x7_tests       gtest executable; re-launches itself as the in-process gate-run host (--x7-host)

if(WIN32 AND TARGET pz_m11_gate_run AND TARGET pz_win32_shim AND TARGET m11_md_windowed_d3d12_app)
    add_subdirectory(tests/exec/payloads/m11/x7 "${CMAKE_CURRENT_BINARY_DIR}/m11_x7_app")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest)
        add_executable(pz_m11_x7_tests tests/m11/m11_x7_tests.cpp)
        target_link_libraries(pz_m11_x7_tests PRIVATE pz_m11_gate_run pz_win32_shim psapi GTest::gtest)
        add_dependencies(pz_m11_x7_tests m11_x7_windowed_app m11_md_windowed_d3d12_app)
        target_compile_definitions(pz_m11_x7_tests PRIVATE
            WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
            PZ_M11_X7_DIR="${CMAKE_BINARY_DIR}/payloads/m11_x7"
            PZ_M11_WINDOWED_DIR="${CMAKE_BINARY_DIR}/payloads/m11_windowed"
        )
        pz_set_compiler_warnings(pz_m11_x7_tests)
        pz_configure_sanitizers(pz_m11_x7_tests)
        gtest_discover_tests(pz_m11_x7_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 1800)
    endif()
endif()
