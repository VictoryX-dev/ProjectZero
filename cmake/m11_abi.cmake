# SPDX-License-Identifier: GPL-3.0-or-later
# Milestone 11-A build wiring for work package "m11_abi" (see docs/architecture/milestone-11-guest-process-runtime-spec.md, section 6).
# Owned exclusively by that work package. Included from the root CMakeLists.txt after all M1-M10 targets exist.

if(NOT TARGET pz_win32_shim)
    message(STATUS "m11_abi: pz_win32_shim not available; skipping pz_abi")
    return()
endif()

# --- pz_abi: provider framework, import ledger, guest process, C/C++ runtime provider --------------
set(PZ_ABI_SOURCES
    src/abi/core/import_ledger.cpp
    src/abi/core/guest_runtime.cpp
    src/abi/core/kernel32_provider.cpp
    src/abi/core/guest_process.cpp
    src/abi/core/private_runtime.cpp
    src/abi/core/private_win32.cpp
    src/abi/core/private_heap.cpp
    src/abi/core/private_sync.cpp
)
add_library(pz_abi STATIC ${PZ_ABI_SOURCES})
target_include_directories(pz_abi PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/abi")
target_link_libraries(pz_abi PUBLIC
    pz_win32_shim
    pz_exec
    pz_kernel
    pz_services
)
pz_set_compiler_warnings(pz_abi)
pz_configure_sanitizers(pz_abi)

# --- Conformance guests ------------------------------------------------------------------------------
# Ordinary MSVC console programs built exactly as an application would be: release /MD runtime in
# every configuration, no /RTC, never instrumented with ASan, no Project Zero headers. They are
# compiled with the configured MSVC compiler directly so that no project-wide flag (/RTC1, /MDd,
# /fsanitize=address) can leak into them.
if(MSVC)
    set(PZ_M11_CONSOLE_DIR "${CMAKE_BINARY_DIR}/payloads/m11_console")
    set(PZ_M11_CONSOLE_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/console")

    # pz_m11_add_md_console_payload(<target> <source> <exe> [SUBSYSTEM <CONSOLE|WINDOWS>]
    #                               [STACK <reserve bytes>] [DEFINES <d>...])
    function(pz_m11_add_md_console_payload target_name source_name exe_name)
        cmake_parse_arguments(PARSE_ARGV 3 arg "" "SUBSYSTEM;STACK" "DEFINES")
        if(NOT arg_SUBSYSTEM)
            set(arg_SUBSYSTEM CONSOLE)
        endif()
        set(defs "")
        foreach(d IN LISTS arg_DEFINES)
            list(APPEND defs "/D${d}")
        endforeach()
        set(link_extra "")
        if(arg_STACK)
            list(APPEND link_extra "/STACK:${arg_STACK}")
        endif()
        set(out "${PZ_M11_CONSOLE_DIR}/${exe_name}")
        set(objdir "${CMAKE_BINARY_DIR}/payloads/m11_obj/${target_name}")
        add_custom_command(
            OUTPUT "${out}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_CONSOLE_DIR}" "${objdir}"
            COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                    /DNDEBUG /D_CRT_SECURE_NO_WARNINGS ${defs}
                    "/Fo${objdir}/" "/Fd${objdir}/vc.pdb" "/Fe${out}"
                    "${PZ_M11_CONSOLE_SRC}/${source_name}"
                    /link /SUBSYSTEM:${arg_SUBSYSTEM} /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                    ${link_extra} "/PDB:${objdir}/${target_name}.pdb"
            DEPENDS "${PZ_M11_CONSOLE_SRC}/${source_name}"
            COMMENT "Building M11 /MD conformance guest ${exe_name}"
            VERBATIM
        )
        add_custom_target(${target_name} ALL DEPENDS "${out}")
    endfunction()

    pz_m11_add_md_console_payload(payload_m11_md_console_app m11_md_console_app.cpp m11_md_console_app.exe)
    pz_m11_add_md_console_payload(payload_m11_probe_app m11_probe_app.cpp m11_probe_app.exe)
    pz_m11_add_md_console_payload(payload_m11_startup_main m11_startup_app.cpp m11_startup_main.exe
        DEFINES PZ_STARTUP_MAIN)
    pz_m11_add_md_console_payload(payload_m11_startup_wmain m11_startup_app.cpp m11_startup_wmain.exe
        DEFINES PZ_STARTUP_WMAIN)
    pz_m11_add_md_console_payload(payload_m11_startup_winmain m11_startup_app.cpp m11_startup_winmain.exe
        SUBSYSTEM WINDOWS DEFINES PZ_STARTUP_WINMAIN)
    pz_m11_add_md_console_payload(payload_m11_startup_wwinmain m11_startup_app.cpp m11_startup_wwinmain.exe
        SUBSYSTEM WINDOWS DEFINES PZ_STARTUP_WWINMAIN)
    # WP-E2 (ADR-061) regression guest, built with the default and with a 64 MiB stack reserve.
    pz_m11_add_md_console_payload(payload_m11_e2_probe m11_e2_probe_app.cpp m11_e2_probe_app.exe)
    pz_m11_add_md_console_payload(payload_m11_e2_bigstack m11_e2_probe_app.cpp m11_e2_bigstack_app.exe
        STACK 67108864)
    # An x64 guest importing _set_SSE2_enable, which the x64 ucrtbase does not export: linked against a
    # one-entry import library generated here (the SDK's x64 import library has no such entry).
    set(PZ_M11_SSE2_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/payload_m11_e2_sse2")
    set(PZ_M11_SSE2_DEF "${PZ_M11_SSE2_OBJ}/m11_crt_math_sse2.def")
    set(PZ_M11_SSE2_LIB "${PZ_M11_SSE2_OBJ}/m11_crt_math_sse2.lib")
    file(MAKE_DIRECTORY "${PZ_M11_SSE2_OBJ}")
    file(WRITE "${PZ_M11_SSE2_DEF}" "LIBRARY api-ms-win-crt-math-l1-1-0.dll\nEXPORTS\n    _set_SSE2_enable\n")
    add_custom_command(
        OUTPUT "${PZ_M11_CONSOLE_DIR}/m11_e2_sse2_app.exe"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_CONSOLE_DIR}" "${PZ_M11_SSE2_OBJ}"
        COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${PZ_M11_SSE2_DEF}" "/out:${PZ_M11_SSE2_LIB}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG "/Fo${PZ_M11_SSE2_OBJ}/" "/Fd${PZ_M11_SSE2_OBJ}/vc.pdb"
                "/Fe${PZ_M11_CONSOLE_DIR}/m11_e2_sse2_app.exe"
                "${PZ_M11_CONSOLE_SRC}/m11_e2_sse2_app.cpp"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "${PZ_M11_SSE2_LIB}" "/PDB:${PZ_M11_SSE2_OBJ}/payload_m11_e2_sse2.pdb"
        DEPENDS "${PZ_M11_CONSOLE_SRC}/m11_e2_sse2_app.cpp" "${PZ_M11_SSE2_DEF}"
        COMMENT "Building M11 /MD conformance guest m11_e2_sse2_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_e2_sse2 ALL DEPENDS "${PZ_M11_CONSOLE_DIR}/m11_e2_sse2_app.exe")
    # WP-E3 (verification wave 2) regression guests: exit paths and a TLS-callback guest.
    pz_m11_add_md_console_payload(payload_m11_e3_exit m11_e3_exit_app.cpp m11_e3_exit_app.exe)
    pz_m11_add_md_console_payload(payload_m11_e3_tlscb m11_e3_tlscb_app.cpp m11_e3_tlscb_app.exe)

    add_custom_command(
        OUTPUT "${PZ_M11_CONSOLE_DIR}/m11_console_asset.txt"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_CONSOLE_DIR}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${PZ_M11_CONSOLE_SRC}/m11_console_asset.txt" "${PZ_M11_CONSOLE_DIR}/m11_console_asset.txt"
        DEPENDS "${PZ_M11_CONSOLE_SRC}/m11_console_asset.txt"
        VERBATIM
    )
    add_custom_target(payload_m11_console_asset ALL DEPENDS "${PZ_M11_CONSOLE_DIR}/m11_console_asset.txt")
endif()

# --- Tests ----------------------------------------------------------------------------------------
if(PZ_BUILD_TESTS)
    # Out-of-process runner: executes one guest in-process and reports its exit status, so tests
    # can compare stdout and the exit code with a native run of the same EXE.
    add_executable(pz_m11_guest_runner
        tests/m11/m11_abi_guest_runner.cpp
    )
    target_link_libraries(pz_m11_guest_runner PRIVATE pz_abi)
    pz_set_compiler_warnings(pz_m11_guest_runner)
    pz_configure_sanitizers(pz_m11_guest_runner)

    add_executable(pz_m11_abi_tests
        tests/m11/m11_abi_framework_tests.cpp
        tests/m11/m11_abi_guest_process_tests.cpp
        tests/m11/m11_abi_e2_regression_tests.cpp
        tests/m11/m11_abi_e3_exit_tests.cpp
    )
    target_link_libraries(pz_m11_abi_tests PRIVATE
        pz_abi
        GTest::gtest_main
    )
    add_dependencies(pz_m11_abi_tests payload_f_imports pz_m11_guest_runner)
    target_compile_definitions(pz_m11_abi_tests PRIVATE
        PZ_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads"
        PZ_M11_RUNNER="$<TARGET_FILE:pz_m11_guest_runner>"
    )
    if(MSVC)
        add_dependencies(pz_m11_abi_tests
            payload_m11_md_console_app
            payload_m11_probe_app
            payload_m11_startup_main
            payload_m11_startup_wmain
            payload_m11_startup_winmain
            payload_m11_startup_wwinmain
            payload_m11_console_asset
            payload_m11_e2_probe
            payload_m11_e2_bigstack
            payload_m11_e2_sse2
            payload_m11_e3_exit
            payload_m11_e3_tlscb
        )
        target_compile_definitions(pz_m11_abi_tests PRIVATE
            PZ_M11_CONSOLE_DIR="${PZ_M11_CONSOLE_DIR}"
        )
    endif()
    pz_set_compiler_warnings(pz_m11_abi_tests)
    pz_configure_sanitizers(pz_m11_abi_tests)
    gtest_discover_tests(pz_m11_abi_tests DISCOVERY_TIMEOUT 60)
endif()
