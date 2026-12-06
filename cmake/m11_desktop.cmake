# SPDX-License-Identifier: GPL-3.0-or-later
# Milestone 11-A build wiring for work package "m11_desktop" (see docs/architecture/milestone-11-guest-process-runtime-spec.md, section 6).
# Owned exclusively by that work package. Included from the root CMakeLists.txt after all M1-M10 targets exist.
#
# pz_abi_desktop: WindowProvider (USER32/GDI32) and DxgiBridge (dxgi/d3d12/D3DCompiler_47) ABI providers.
# pz_m11_desktop_tests: host-side unit tests plus the freestanding guest EXE end-to-end test.

include_guard(GLOBAL)

if(NOT WIN32 OR NOT TARGET pz_exec OR NOT TARGET pz_kernel)
    return()
endif()

add_library(pz_abi_desktop STATIC
    ${PROJECT_SOURCE_DIR}/src/abi/window/window_provider.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/dxgi/dxgi_bridge.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/dxgi/dxgi_proxies.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/dxgi/d3dcompiler_bridge.cpp
)
target_include_directories(pz_abi_desktop PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(pz_abi_desktop
    PUBLIC
        pz_core
        pz_exec
        pz_kernel
    PRIVATE
        user32
        gdi32
        dxguid
)
target_compile_definitions(pz_abi_desktop PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
pz_set_compiler_warnings(pz_abi_desktop)
pz_configure_sanitizers(pz_abi_desktop)

# Freestanding guest EXE (zero pz headers). Built in its own directory scope so the runtime-check
# and debug-optimisation flags can be stripped from the C flags without affecting other targets.
add_subdirectory(${PROJECT_SOURCE_DIR}/tests/exec/payloads/m11/desktop ${CMAKE_BINARY_DIR}/m11_desktop_payloads)

if(PZ_BUILD_TESTS AND TARGET pz_win32_shim AND TARGET pz_abi AND TARGET GTest::gtest_main)
    add_executable(pz_m11_desktop_tests
        ${PROJECT_SOURCE_DIR}/tests/m11/m11_desktop_test_support.cpp
        ${PROJECT_SOURCE_DIR}/tests/m11/m11_desktop_window_tests.cpp
        ${PROJECT_SOURCE_DIR}/tests/m11/m11_desktop_dxgi_tests.cpp
        ${PROJECT_SOURCE_DIR}/tests/m11/m11_desktop_e2e_tests.cpp
        ${PROJECT_SOURCE_DIR}/tests/m11/m11_desktop_exit_tests.cpp
        ${PROJECT_SOURCE_DIR}/tests/m11/m11_desktop_fault_tests.cpp
    )
    if(TARGET m11_desktop_triangle_app)
        add_dependencies(pz_m11_desktop_tests m11_desktop_triangle_app)
    endif()
    if(TARGET m11_desktop_exit_app)
        add_dependencies(pz_m11_desktop_tests m11_desktop_exit_app)
    endif()
    if(TARGET m11_desktop_fault_app)
        add_dependencies(pz_m11_desktop_tests m11_desktop_fault_app)
    endif()
    target_link_libraries(pz_m11_desktop_tests PRIVATE
        pz_abi_desktop
        pz_abi  # GuestProcess (D-4 exit regression tests run real guests).
        pz_win32_shim
        user32
        d3d12
        dxgi
        dxguid
        d3dcompiler
        GTest::gtest_main
    )
    target_compile_definitions(pz_m11_desktop_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
        PZ_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads"
        PZ_M11_DESKTOP_EXIT_DIR="${CMAKE_BINARY_DIR}/payloads/m11_desktop_exit"
    )
    pz_set_compiler_warnings(pz_m11_desktop_tests)
    pz_configure_sanitizers(pz_m11_desktop_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_m11_desktop_tests DISCOVERY_TIMEOUT 60)
endif()
