# SPDX-License-Identifier: GPL-3.0-or-later
# Runtime side of the shared configuration schema (schemas/pz-config.schema.json): pz_runtime_config
# reads the effective configuration document the launcher passes with --config.
# JSON parsing: nlohmann/json (MIT), a pinned release, header-only; a local copy under
# third_party/nlohmann_json is used when present, otherwise the release archive is fetched.

include_guard(GLOBAL)

if(NOT TARGET nlohmann_json::nlohmann_json)
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    set(JSON_Install OFF CACHE INTERNAL "")
    if(EXISTS "${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/CMakeLists.txt")
        add_subdirectory(${PROJECT_SOURCE_DIR}/third_party/nlohmann_json ${CMAKE_BINARY_DIR}/nlohmann_json EXCLUDE_FROM_ALL SYSTEM)
    else()
        include(FetchContent)
        FetchContent_Declare(
            nlohmann_json
            URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
            SYSTEM
            EXCLUDE_FROM_ALL
        )
        FetchContent_MakeAvailable(nlohmann_json)
    endif()
endif()

# Names of gamepad controls and keys (input.keyboardBindings is validated with them, and the console input
# source maps with them). Windows only: the key codes are the Windows virtual keys.
add_library(pz_input_names STATIC ${PROJECT_SOURCE_DIR}/src/abi/console/console_input_names.cpp)
target_include_directories(pz_input_names PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(pz_input_names PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
pz_set_compiler_warnings(pz_input_names)
pz_configure_sanitizers(pz_input_names)
if(TARGET pz_abi_console)
    target_link_libraries(pz_abi_console PUBLIC pz_input_names)
endif()

add_library(pz_runtime_config STATIC ${PROJECT_SOURCE_DIR}/src/app/runtime_config.cpp)
target_include_directories(pz_runtime_config PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(pz_runtime_config PRIVATE nlohmann_json::nlohmann_json pz_input_names)
pz_set_compiler_warnings(pz_runtime_config)
pz_configure_sanitizers(pz_runtime_config)

if(PZ_BUILD_TESTS AND TARGET GTest::gtest_main)
    add_executable(pz_runtime_config_tests ${PROJECT_SOURCE_DIR}/tests/app/runtime_config_tests.cpp)
    target_link_libraries(pz_runtime_config_tests PRIVATE pz_runtime_config GTest::gtest_main)
    pz_set_compiler_warnings(pz_runtime_config_tests)
    pz_configure_sanitizers(pz_runtime_config_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_runtime_config_tests DISCOVERY_TIMEOUT 60)
endif()
