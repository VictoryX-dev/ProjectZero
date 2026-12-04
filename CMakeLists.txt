cmake_minimum_required(VERSION 3.28)

project(ProjectZero VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PZ_BUILD_TESTS "Build Project Zero unit tests" ON)
option(PZ_BUILD_BENCHMARKS "Build Project Zero benchmarks" ON)
option(PZ_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(PZ_ENABLE_ASAN "Enable AddressSanitizer" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)

if(PZ_ENABLE_ASAN AND MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # MSVC /fsanitize=address is incompatible with /RTC1 (default in Debug)
    string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    string(REPLACE "/RTCs" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    string(REPLACE "/RTCu" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
endif()

add_library(pz_core STATIC
    src/core/cpu_features.cpp
    src/core/platform_caps.cpp
    src/core/time.cpp
    src/core/config.cpp
    src/core/log.cpp
)
target_include_directories(pz_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_compile_definitions(pz_core PUBLIC
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _UNICODE
    UNICODE
)
target_compile_features(pz_core PUBLIC cxx_std_23)
pz_set_compiler_warnings(pz_core)
pz_configure_sanitizers(pz_core)

add_library(pz_platform_vm STATIC
    src/platform/virtual_memory.cpp
)
target_link_libraries(pz_platform_vm PUBLIC pz_core)
pz_set_compiler_warnings(pz_platform_vm)
pz_configure_sanitizers(pz_platform_vm)

if(PZ_BUILD_TESTS)
    enable_testing()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/googletest/CMakeLists.txt")
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        add_subdirectory(third_party/googletest EXCLUDE_FROM_ALL)
    else()
        include(FetchContent)
        FetchContent_Declare(
            googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
        )
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()

    if(TARGET gtest)
        pz_configure_sanitizers(gtest)
    endif()
    if(TARGET gtest_main)
        pz_configure_sanitizers(gtest_main)
    endif()

    add_executable(pz_tests
        tests/checked_math_tests.cpp
        tests/core_runtime_tests.cpp
        tests/virtual_memory_tests.cpp
    )
    target_link_libraries(pz_tests PRIVATE
        pz_core
        pz_platform_vm
        GTest::gtest_main
    )
    pz_set_compiler_warnings(pz_tests)
    pz_configure_sanitizers(pz_tests)

    include(GoogleTest)
    gtest_discover_tests(pz_tests)
endif()

if(PZ_BUILD_BENCHMARKS)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/foundation_bench.cpp")
        add_executable(pz_benchmarks
            benchmarks/foundation_bench.cpp
        )
        target_link_libraries(pz_benchmarks PRIVATE
            pz_core
            pz_platform_vm
        )
        pz_set_compiler_warnings(pz_benchmarks)
        pz_configure_sanitizers(pz_benchmarks)
    else()
        message(STATUS "benchmarks/foundation_bench.cpp not found yet; skipping pz_benchmarks target")
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/memory/os_memory_interface.cpp")
    add_library(pz_memory STATIC
        src/memory/os_memory_interface.cpp
        src/memory/memory_budget.cpp
        src/memory/physical_memory.cpp
        src/memory/guest_va_manager.cpp
        src/memory/persistent_arena.cpp
        src/memory/retirement_manager.cpp
        src/memory/coherency_model.cpp
    )
    target_link_libraries(pz_memory PUBLIC
        pz_core
        pz_platform_vm
    )
    pz_set_compiler_warnings(pz_memory)
    pz_configure_sanitizers(pz_memory)

    if(PZ_BUILD_TESTS)
        add_executable(pz_memory_tests
            tests/memory/budget_and_arena_tests.cpp
            tests/memory/guest_va_and_alias_tests.cpp
            tests/memory/coherency_and_retirement_tests.cpp
            tests/memory/randomized_model_tests.cpp
        )
        target_link_libraries(pz_memory_tests PRIVATE
            pz_memory
            GTest::gtest_main
        )
        pz_set_compiler_warnings(pz_memory_tests)
        pz_configure_sanitizers(pz_memory_tests)

        gtest_discover_tests(pz_memory_tests)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/memory_core_bench.cpp")
        add_executable(pz_memory_benchmarks
            benchmarks/memory_core_bench.cpp
        )
        target_link_libraries(pz_memory_benchmarks PRIVATE
            pz_memory
        )
        pz_set_compiler_warnings(pz_memory_benchmarks)
        pz_configure_sanitizers(pz_memory_benchmarks)
    endif()
endif()
