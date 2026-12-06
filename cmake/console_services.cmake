# SPDX-License-Identifier: GPL-3.0-or-later
# ADR-064 console integration: the game-runtime service areas (task queues and async blocks, system,
# analytics, user, game, storage, package, game save) of the console runtime provider, their probe guest and one targeted test. Included
# optionally from the root CMakeLists.txt right after cmake/console_runtime.cmake, whose
# pz_abi_console library gets the extra sources (console_services.cpp is listed there).

include_guard(GLOBAL)

if(NOT TARGET pz_abi_console)
    return()
endif()

target_sources(pz_abi_console PRIVATE
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_tasks.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_system.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_user.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_game.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_storage.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_package.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_gamesave.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_network.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_display.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_gameui.cpp
    ${PROJECT_SOURCE_DIR}/src/abi/console/console_service_speech.cpp
)

add_subdirectory(${PROJECT_SOURCE_DIR}/tests/exec/payloads/console_services ${CMAKE_BINARY_DIR}/console_services_payloads)

if(PZ_BUILD_TESTS AND TARGET console_services_app AND TARGET console_services_nostorage_app AND TARGET pz_abi AND TARGET pz_win32_shim AND TARGET GTest::gtest_main)
    add_executable(pz_console_services_tests
        ${PROJECT_SOURCE_DIR}/tests/console/console_services_tests.cpp
        ${PROJECT_SOURCE_DIR}/tests/console/console_title_tests.cpp
    )
    add_dependencies(pz_console_services_tests console_services_app console_services_s_app console_services_nostorage_app)
    target_link_libraries(pz_console_services_tests PRIVATE
        pz_abi_console
        pz_abi
        pz_win32_shim
        GTest::gtest_main
    )
    target_include_directories(pz_console_services_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/abi/console)
    target_compile_definitions(pz_console_services_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
        PZ_CONSOLE_SERVICES_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads/console_services"
    )
    pz_set_compiler_warnings(pz_console_services_tests)
    pz_configure_sanitizers(pz_console_services_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_console_services_tests DISCOVERY_TIMEOUT 60)
endif()
