# SPDX-License-Identifier: GPL-3.0-or-later
# Coherency of the textures a title keeps in its own memory between its CPU and the host GPU
# (src/abi/console/console_coherency.cpp) and its gate to the core's guest-memory observation
# (console_memory_gate.cpp): a library of its own, linked into the console provider, and its
# targeted tests (suite ConsoleCoherency; ConsoleProtectionCost, a measurement, runs only when named).
# Included from cmake/console_runtime.cmake.

include_guard(GLOBAL)

if(NOT WIN32 OR NOT TARGET pz_memory)
    return()
endif()

add_library(pz_console_coherency STATIC
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_coherency.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_memory_gate.cpp
)
target_include_directories(pz_console_coherency PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(pz_console_coherency PUBLIC pz_core pz_memory)
target_compile_definitions(pz_console_coherency PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
pz_set_compiler_warnings(pz_console_coherency)
pz_configure_sanitizers(pz_console_coherency)

if(TARGET pz_abi_console)
    target_link_libraries(pz_abi_console PRIVATE pz_console_coherency)
endif()

if(PZ_BUILD_TESTS AND TARGET GTest::gtest_main)
    add_executable(pz_console_coherency_tests ${PROJECT_SOURCE_DIR}/tests/console/console_coherency_tests.cpp)
    target_include_directories(pz_console_coherency_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/abi/console)
    target_link_libraries(pz_console_coherency_tests PRIVATE pz_console_coherency GTest::gtest_main)
    target_compile_definitions(pz_console_coherency_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
        PZ_PROTECTION_COST_OUT="${CMAKE_BINARY_DIR}/console_protection_cost.txt"
    )
    pz_set_compiler_warnings(pz_console_coherency_tests)
    pz_configure_sanitizers(pz_console_coherency_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_console_coherency_tests DISCOVERY_TIMEOUT 60)
endif()
