# SPDX-License-Identifier: GPL-3.0-or-later
# Private runtime instance (ADR-062), package R3: regression tests that always run the guest with
# GuestProcessConfig::private_runtime.
#   payload_m11_private_runtime_app   the /MD console guest (built like the other M11 conformance guests)
#   pz_m11_private_runtime_tests      gtest executable; re-launches itself as the guest runner
# Included from the root CMakeLists.txt after cmake/m11_abi.cmake (pz_m11_add_md_console_payload).

if(NOT TARGET pz_abi)
    return()
endif()

if(MSVC AND COMMAND pz_m11_add_md_console_payload)
    pz_m11_add_md_console_payload(payload_m11_private_runtime_app m11_private_runtime_app.cpp
        m11_private_runtime_app.exe)
endif()

if(PZ_BUILD_TESTS)
    add_executable(pz_m11_private_runtime_tests
        tests/m11/m11_private_runtime_tests.cpp
    )
    target_link_libraries(pz_m11_private_runtime_tests PRIVATE
        pz_abi
        GTest::gtest
    )
    if(MSVC AND TARGET payload_m11_private_runtime_app)
        add_dependencies(pz_m11_private_runtime_tests payload_m11_private_runtime_app payload_m11_e3_exit)
        target_compile_definitions(pz_m11_private_runtime_tests PRIVATE
            PZ_M11_CONSOLE_DIR="${PZ_M11_CONSOLE_DIR}"
        )
    endif()
    pz_set_compiler_warnings(pz_m11_private_runtime_tests)
    pz_configure_sanitizers(pz_m11_private_runtime_tests)
    gtest_discover_tests(pz_m11_private_runtime_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 600)
endif()
