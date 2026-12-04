# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.28)

project(ProjectZero VERSION 0.1.0 LANGUAGES C CXX)
enable_language(ASM_MASM)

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

# Milestone 3: Freestanding synthetic guest payloads & reference library
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/CMakeLists.txt")
    add_subdirectory(tests/exec/payloads)

    add_library(pz_payload_reference STATIC
        tests/exec/payloads/payload_reference.c
    )
    pz_set_compiler_warnings(pz_payload_reference)
    pz_configure_sanitizers(pz_payload_reference)
endif()

if(TARGET pz_memory
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/exec/pe_parser.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/exec/win64_abi_verify.asm")
    add_library(pz_exec STATIC
        src/exec/pe_parser.cpp
        src/exec/host_imports.cpp
        src/exec/module_loader.cpp
        src/exec/security_policy.cpp
        src/exec/unwind_registry.cpp
        src/exec/execution_context.cpp
        src/exec/win64_abi.cpp
        src/exec/win64_abi_verify.asm
        src/exec/execution_engine.cpp
        src/exec/seh_guard.cpp
    )
    target_link_libraries(pz_exec PUBLIC
        pz_core
        pz_platform_vm
        pz_memory
    )
    pz_set_compiler_warnings(pz_exec)
    pz_configure_sanitizers(pz_exec)

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/pe_parser_and_fuzzer_tests.cpp")
        add_executable(pz_exec_tests
            tests/exec/child_process_harness.cpp
            tests/exec/pe_parser_and_fuzzer_tests.cpp
            tests/exec/module_loader_and_memory_tests.cpp
            tests/exec/abi_tls_unwind_exec_tests.cpp
        )
        target_link_libraries(pz_exec_tests PRIVATE
            pz_exec
            pz_payload_reference
            GTest::gtest
        )
        target_compile_definitions(pz_exec_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        add_dependencies(pz_exec_tests
            payload_a_minimal
            payload_b_args_simd
            payload_c_globals_bss
            payload_d_reloc
            payload_e_nested
            payload_f_imports
            payload_g_multithread_tls
            payload_h_unwind_seh
            payload_bad_abi
        )
        pz_set_compiler_warnings(pz_exec_tests)
        pz_configure_sanitizers(pz_exec_tests)

        gtest_discover_tests(pz_exec_tests)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/native_exec_bench.cpp")
        add_executable(pz_exec_benchmarks
            benchmarks/native_exec_bench.cpp
        )
        target_link_libraries(pz_exec_benchmarks PRIVATE
            pz_exec
            pz_payload_reference
        )
        target_compile_definitions(pz_exec_benchmarks PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        add_dependencies(pz_exec_benchmarks
            payload_a_minimal
            payload_b_args_simd
            payload_c_globals_bss
            payload_d_reloc
            payload_e_nested
            payload_f_imports
            payload_g_multithread_tls
            payload_h_unwind_seh
            payload_bad_abi
        )
        pz_set_compiler_warnings(pz_exec_benchmarks)
        pz_configure_sanitizers(pz_exec_benchmarks)
    endif()
endif()

# Milestone 4: Kernel Compatibility & Asynchronous I/O (pz_kernel)
if(TARGET pz_exec
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/kernel_object.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/kernel_runtime.cpp")
    add_library(pz_kernel STATIC
        src/kernel/kernel_object.cpp
        src/kernel/handle_table.cpp
        src/kernel/sync_primitives.cpp
        src/kernel/guest_thread.cpp
        src/kernel/timer_and_timeline.cpp
        src/kernel/filesystem.cpp
        src/kernel/async_io.cpp
        src/kernel/kernel_runtime.cpp
    )
    target_link_libraries(pz_kernel PUBLIC
        pz_core
        pz_platform_vm
        pz_memory
        pz_exec
    )
    pz_set_compiler_warnings(pz_kernel)
    pz_configure_sanitizers(pz_kernel)

    if(PZ_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/kernel/handle_and_sync_tests.cpp")
        add_executable(pz_kernel_tests
            tests/kernel/handle_and_sync_tests.cpp
            tests/kernel/thread_tls_timeline_tests.cpp
            tests/kernel/async_io_and_fs_tests.cpp
            tests/kernel/integrated_workload_and_fuzz_tests.cpp
        )
        target_link_libraries(pz_kernel_tests PRIVATE
            pz_kernel
            GTest::gtest
        )
        target_compile_definitions(pz_kernel_tests PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        add_dependencies(pz_kernel_tests
            payload_a_minimal
            payload_f_imports
            payload_g_multithread_tls
            payload_tls_static_rejected
            payload_m4_integrated
        )
        pz_set_compiler_warnings(pz_kernel_tests)
        pz_configure_sanitizers(pz_kernel_tests)

        gtest_discover_tests(pz_kernel_tests)
    endif()

    if(PZ_BUILD_BENCHMARKS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/kernel_compat_bench.cpp")
        add_executable(pz_kernel_benchmarks
            benchmarks/kernel_compat_bench.cpp
        )
        target_link_libraries(pz_kernel_benchmarks PRIVATE
            pz_kernel
        )
        target_compile_definitions(pz_kernel_benchmarks PRIVATE
            PZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"
        )
        pz_set_compiler_warnings(pz_kernel_benchmarks)
        pz_configure_sanitizers(pz_kernel_benchmarks)
    endif()
endif()
