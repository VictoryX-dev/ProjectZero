# SPDX-License-Identifier: GPL-3.0-or-later
# ADR-064 console physical pages (xmem.dll physical-page calls, the guest's own pages in private_win32.cpp):
# the guest console_physmem_app and its targeted tests (suite ConsolePhysicalMemory); the guest memory
# observer and services (GuestProcessServices) with the guest console_memobs_app (suite GuestMemoryObserver).
# Included from the root CMakeLists.txt after cmake/console_runtime.cmake (the provider library pz_abi_console).

include_guard(GLOBAL)

if(NOT WIN32 OR NOT TARGET pz_abi_console)
    return()
endif()

add_subdirectory(${PROJECT_SOURCE_DIR}/tests/exec/payloads/console_physmem ${CMAKE_BINARY_DIR}/console_physmem_payloads)

if(PZ_BUILD_TESTS AND TARGET console_physmem_app AND TARGET pz_abi AND TARGET pz_win32_shim AND TARGET GTest::gtest_main)
    add_executable(pz_console_physical_memory_tests
        ${PROJECT_SOURCE_DIR}/tests/console/console_physical_memory_tests.cpp
    )
    add_dependencies(pz_console_physical_memory_tests console_physmem_app)
    target_link_libraries(pz_console_physical_memory_tests PRIVATE
        pz_abi_console
        pz_abi
        pz_win32_shim
        pz_graphics
        GTest::gtest_main
    )
    target_compile_definitions(pz_console_physical_memory_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
        PZ_CONSOLE_PHYSMEM_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads/console_physmem"
    )
    pz_set_compiler_warnings(pz_console_physical_memory_tests)
    pz_configure_sanitizers(pz_console_physical_memory_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_console_physical_memory_tests DISCOVERY_TIMEOUT 60)
endif()

# The guest memory observer and services: pz_abi only (the test provider reaches the guest's physical pages
# itself), so the suite does not depend on the console provider library.
if(PZ_BUILD_TESTS AND TARGET console_memobs_app AND TARGET pz_abi AND TARGET GTest::gtest_main)
    add_executable(pz_guest_memory_observer_tests
        ${PROJECT_SOURCE_DIR}/tests/console/console_guest_memory_observer_tests.cpp
    )
    add_dependencies(pz_guest_memory_observer_tests console_memobs_app)
    target_link_libraries(pz_guest_memory_observer_tests PRIVATE
        pz_abi
        GTest::gtest_main
    )
    target_compile_definitions(pz_guest_memory_observer_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
        PZ_CONSOLE_PHYSMEM_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads/console_physmem"
    )
    pz_set_compiler_warnings(pz_guest_memory_observer_tests)
    pz_configure_sanitizers(pz_guest_memory_observer_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_guest_memory_observer_tests DISCOVERY_TIMEOUT 60)
endif()
