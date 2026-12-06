# SPDX-License-Identifier: GPL-3.0-or-later
# Milestone 11-A build wiring for work package "m11_gate" (see docs/architecture/milestone-11-guest-process-runtime-spec.md, section 6).
# Owned exclusively by that work package. Included from the root CMakeLists.txt after all M1-M10 targets exist.

if(WIN32 AND TARGET pz_exec)
    # Build-time baseline commit recorded in gate reports (override with -DPZ_GATE_BASELINE_COMMIT=...).
    if(NOT DEFINED PZ_GATE_BASELINE_COMMIT)
        find_package(Git QUIET)
        set(PZ_GATE_BASELINE_COMMIT "unknown")
        if(GIT_FOUND)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                OUTPUT_VARIABLE PZ_GATE_GIT_HEAD
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
                RESULT_VARIABLE PZ_GATE_GIT_RESULT
            )
            if(PZ_GATE_GIT_RESULT EQUAL 0 AND PZ_GATE_GIT_HEAD)
                set(PZ_GATE_BASELINE_COMMIT "${PZ_GATE_GIT_HEAD}")
            endif()
        endif()
    endif()

    add_library(pz_m11_gate STATIC src/app/app_compat_gate.cpp)
    target_link_libraries(pz_m11_gate PUBLIC pz_exec pz_core bcrypt)
    pz_set_compiler_warnings(pz_m11_gate)
    pz_configure_sanitizers(pz_m11_gate)

    # WP-G2: G1..G7 from a real guest run (GuestProcess + WindowProvider + DxgiBridge).
    set(PZ_M11_GATE_GUEST_RUN OFF)
    if(TARGET pz_abi AND TARGET pz_abi_desktop)
        set(PZ_M11_GATE_GUEST_RUN ON)
        add_library(pz_m11_gate_run STATIC src/app/app_gate_guest_run.cpp)
        target_link_libraries(pz_m11_gate_run PUBLIC pz_m11_gate pz_abi pz_abi_desktop pz_abi_console)
        if(TARGET pz_overlay)
            target_link_libraries(pz_m11_gate_run PUBLIC pz_overlay)
            target_compile_definitions(pz_m11_gate_run PRIVATE PZ_HAS_OVERLAY=1)
        endif()
        pz_set_compiler_warnings(pz_m11_gate_run)
        pz_configure_sanitizers(pz_m11_gate_run)
    endif()

    if(TARGET pz_win32_shim AND PZ_M11_GATE_GUEST_RUN)
        add_executable(pz_app_gate_runner src/app/app_gate_runner.cpp)
        target_link_libraries(pz_app_gate_runner PRIVATE pz_m11_gate_run pz_win32_shim pz_runtime_config)
        target_compile_definitions(pz_app_gate_runner PRIVATE
            PZ_GATE_BASELINE_COMMIT="${PZ_GATE_BASELINE_COMMIT}"
            PZ_RUNTIME_VERSION="${PROJECT_VERSION}"
        )
        pz_set_compiler_warnings(pz_app_gate_runner)
        pz_configure_sanitizers(pz_app_gate_runner)
    endif()

    if(PZ_BUILD_TESTS)
        # In-tree windowed D3D12 conformance guest (own directory scope: /MD, no /RTC1, no ASan).
        add_subdirectory(tests/exec/payloads/m11/windowed "${CMAKE_CURRENT_BINARY_DIR}/m11_windowed_app")

        if(TARGET pz_win32_shim)
            add_executable(pz_m11_gate_tests
                tests/m11/m11_gate_g1_g2_tests.cpp
                tests/m11/m11_gate_evaluator_tests.cpp
                tests/m11/m11_gate_report_tests.cpp
                # G1 at scale: images synthesized by the exec test-side PE writer (tests/exec/large_pe_synth.*).
                tests/m11/m11_gate_large_image_tests.cpp
                tests/exec/large_pe_synth.cpp
            )
            add_dependencies(pz_m11_gate_tests m11_md_windowed_d3d12_app)
            target_link_libraries(pz_m11_gate_tests PRIVATE
                pz_m11_gate
                pz_win32_shim
                windowscodecs
                ole32
                uuid
                GTest::gtest_main
            )
            target_compile_definitions(pz_m11_gate_tests PRIVATE
                PZ_M11_WINDOWED_DIR="${CMAKE_BINARY_DIR}/payloads/m11_windowed"
                PZ_GATE_BASELINE_COMMIT="${PZ_GATE_BASELINE_COMMIT}"
            )
            pz_set_compiler_warnings(pz_m11_gate_tests)
            pz_configure_sanitizers(pz_m11_gate_tests)
            # The --require-gate tests launch the real runner binary from the build tree.
            add_dependencies(pz_m11_gate_tests pz_app_gate_runner)
            # Listing the tests takes ~50 ms, but the first run of a freshly linked debug binary has
            # exceeded CMake's 5 s default while other builds were loading the machine.
            gtest_discover_tests(pz_m11_gate_tests DISCOVERY_TIMEOUT 60)
        endif()

        # --- WP-G2 gate conformance guests (ordinary /MD programs, compiled directly with the
        # configured MSVC compiler like the m11_abi console guests, so no project flag leaks in) ---
        if(MSVC AND PZ_M11_GATE_GUEST_RUN AND DEFINED PZ_M11_CONSOLE_DIR)
            set(PZ_M11_GATE_DIR "${CMAKE_BINARY_DIR}/payloads/m11_gate")
            set(PZ_M11_GATE_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/gate")
            set(PZ_M11_GEN_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/windowed/gen_manifest.cmake")

            # pz_m11_add_gate_payload(<target> <source> <exe> [NO_MANIFEST] [SUBSYSTEM <s>] [DEFINES ...] [LIBS ...])
            function(pz_m11_add_gate_payload target_name source_name exe_name)
                cmake_parse_arguments(PARSE_ARGV 3 arg "NO_MANIFEST" "SUBSYSTEM" "DEFINES;LIBS")
                if(NOT arg_SUBSYSTEM)
                    set(arg_SUBSYSTEM CONSOLE)
                endif()
                set(defs "")
                foreach(d IN LISTS arg_DEFINES)
                    list(APPEND defs "/D${d}")
                endforeach()
                set(out "${PZ_M11_GATE_DIR}/${exe_name}")
                get_filename_component(stem "${exe_name}" NAME_WE)
                set(objdir "${CMAKE_BINARY_DIR}/payloads/m11_gate_obj/${target_name}")
                set(manifest_cmd "")
                if(NOT arg_NO_MANIFEST)
                    set(manifest_cmd COMMAND "${CMAKE_COMMAND}" "-DEXE=${out}"
                        "-DOUT=${PZ_M11_GATE_DIR}/${stem}.manifest.json" -P "${PZ_M11_GEN_MANIFEST}")
                endif()
                add_custom_command(
                    OUTPUT "${out}"
                    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_GATE_DIR}" "${objdir}"
                    COMMAND "${CMAKE_COMMAND}" -E rm -f "${PZ_M11_GATE_DIR}/${stem}.manifest.json"
                    COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                            /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DUNICODE /D_UNICODE
                            ${defs}
                            "/Fo${objdir}/" "/Fd${objdir}/vc.pdb" "/Fe${out}"
                            "${PZ_M11_GATE_SRC}/${source_name}"
                            /link /SUBSYSTEM:${arg_SUBSYSTEM} /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                            "/PDB:${objdir}/${target_name}.pdb" ${arg_LIBS}
                    ${manifest_cmd}
                    DEPENDS "${PZ_M11_GATE_SRC}/${source_name}" "${PZ_M11_GEN_MANIFEST}"
                    COMMENT "Building M11 gate conformance guest ${exe_name}"
                    VERBATIM
                )
                add_custom_target(${target_name} ALL DEPENDS "${out}")
            endfunction()

            pz_m11_add_gate_payload(payload_m11_gate_marker m11_gate_probe_app.cpp m11_gate_marker_app.exe
                NO_MANIFEST DEFINES PZ_GATE_MARKER)
            pz_m11_add_gate_payload(payload_m11_gate_unlisted m11_gate_probe_app.cpp m11_gate_unlisted_app.exe
                DEFINES PZ_GATE_UNLISTED)
            pz_m11_add_gate_payload(payload_m11_gate_fault m11_gate_probe_app.cpp m11_gate_fault_app.exe
                DEFINES PZ_GATE_FAULT LIBS user32.lib)
            pz_m11_add_gate_payload(payload_m11_gate_dynlookup m11_gate_probe_app.cpp m11_gate_dynlookup_app.exe
                DEFINES PZ_GATE_DYNLOOKUP)
            pz_m11_add_gate_payload(payload_m11_gate_strand m11_gate_probe_app.cpp m11_gate_strand_app.exe
                DEFINES PZ_GATE_STRAND)
            pz_m11_add_gate_payload(payload_m11_gate_exit m11_gate_exit_app.cpp m11_gate_exit_app.exe)
            pz_m11_add_gate_payload(payload_m11_gate_warp m11_gate_warp_app.cpp m11_gate_warp_app.exe
                LIBS user32.lib d3d12.lib dxgi.lib d3dcompiler.lib)

            # The WARP guest compiles the windowed guest's shaders.hlsl from its own package.
            add_custom_command(
                OUTPUT "${PZ_M11_GATE_DIR}/shaders.hlsl"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_GATE_DIR}"
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                        "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/windowed/shaders.hlsl"
                        "${PZ_M11_GATE_DIR}/shaders.hlsl"
                DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/windowed/shaders.hlsl"
                VERBATIM
            )
            add_custom_target(payload_m11_gate_shaders ALL DEPENDS "${PZ_M11_GATE_DIR}/shaders.hlsl")

            # G1 manifest for the stock console guest of WP-E (generated like the windowed app's).
            add_custom_command(
                OUTPUT "${PZ_M11_CONSOLE_DIR}/m11_md_console_app.manifest.json"
                COMMAND "${CMAKE_COMMAND}" "-DEXE=${PZ_M11_CONSOLE_DIR}/m11_md_console_app.exe"
                        "-DOUT=${PZ_M11_CONSOLE_DIR}/m11_md_console_app.manifest.json" -P "${PZ_M11_GEN_MANIFEST}"
                DEPENDS "${PZ_M11_CONSOLE_DIR}/m11_md_console_app.exe" "${PZ_M11_GEN_MANIFEST}"
                VERBATIM
            )
            add_custom_target(payload_m11_console_manifest ALL
                DEPENDS "${PZ_M11_CONSOLE_DIR}/m11_md_console_app.manifest.json")
            add_dependencies(payload_m11_console_manifest payload_m11_md_console_app)

            add_executable(pz_m11_gate_run_tests
                tests/m11/m11_gate_guest_run_tests.cpp
                tests/m11/m11_gate_exit_path_tests.cpp
                tests/m11/m11_gate_provider_tests.cpp
            )
            add_dependencies(pz_m11_gate_run_tests
                m11_md_windowed_d3d12_app
                payload_m11_md_console_app
                payload_m11_console_asset
                payload_m11_console_manifest
                payload_m11_gate_marker
                payload_m11_gate_unlisted
                payload_m11_gate_fault
                payload_m11_gate_dynlookup
                payload_m11_gate_exit
                payload_m11_gate_warp
                payload_m11_gate_shaders
                pz_app_gate_runner
            )
            target_include_directories(pz_m11_gate_run_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/abi")
            target_link_libraries(pz_m11_gate_run_tests PRIVATE
                pz_m11_gate_run
                user32
                d3d12
                dxgi
                GTest::gtest_main
            )
            target_compile_definitions(pz_m11_gate_run_tests PRIVATE
                PZ_M11_WINDOWED_DIR="${CMAKE_BINARY_DIR}/payloads/m11_windowed"
                PZ_M11_CONSOLE_DIR="${PZ_M11_CONSOLE_DIR}"
                PZ_M11_GATE_DIR="${PZ_M11_GATE_DIR}"
                PZ_APP_GATE_RUNNER="$<TARGET_FILE:pz_app_gate_runner>"
                PZ_CONSOLE_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads/console"
                PZ_CONSOLE_SERVICES_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads/console_services"
            )
            # The Series S services probe (cmake/console_services.cmake): the title-manifest test.
            if(TARGET console_services_s_app)
                add_dependencies(pz_m11_gate_run_tests console_services_s_app)
            endif()
            # The console memory guest (tests/exec/payloads/console): calls xmem.dll methods that are recorded gaps.
            if(TARGET console_memory_app)
                add_dependencies(pz_m11_gate_run_tests console_memory_app)
            endif()
            # The console frame guest (cmake/console_runtime.cmake; absent without dxc.exe: the test skips).
            if(TARGET console_frame_app)
                add_dependencies(pz_m11_gate_run_tests console_frame_app)
            endif()
            if(TARGET console_frame_newer_app)
                add_dependencies(pz_m11_gate_run_tests console_frame_newer_app)
            endif()
            # The swizzle guest: the diagnostic texture swizzle parameters through the gate.
            if(TARGET console_swizzle_app)
                add_dependencies(pz_m11_gate_run_tests console_swizzle_app)
            endif()
            # W2A-6 end-to-end test: the console guest with its own TLS callback.
            if(TARGET payload_m11_e3_tlscb AND DEFINED PZ_M11_CONSOLE_DIR)
                add_dependencies(pz_m11_gate_run_tests payload_m11_e3_tlscb)
                target_compile_definitions(pz_m11_gate_run_tests PRIVATE
                    PZ_M11_E3_TLSCB_EXE="${PZ_M11_CONSOLE_DIR}/m11_e3_tlscb_app.exe")
            endif()
            # W2B-10 end-to-end test: the desktop regression guest that removes the debug observation.
            if(TARGET m11_desktop_exit_app AND DEFINED PZ_M11_DESKTOP_EXIT_DIR)
                add_dependencies(pz_m11_gate_run_tests m11_desktop_exit_app)
                target_compile_definitions(pz_m11_gate_run_tests PRIVATE
                    PZ_M11_DESKTOP_EXIT_DIR="${PZ_M11_DESKTOP_EXIT_DIR}")
            endif()
            # The exit-path tests read guest stdout through the WP-E guest runner (out of process).
            if(TARGET pz_m11_guest_runner)
                add_dependencies(pz_m11_gate_run_tests pz_m11_guest_runner)
                target_compile_definitions(pz_m11_gate_run_tests PRIVATE
                    PZ_M11_RUNNER="$<TARGET_FILE:pz_m11_guest_runner>")
            endif()
            pz_set_compiler_warnings(pz_m11_gate_run_tests)
            pz_configure_sanitizers(pz_m11_gate_run_tests)
            gtest_discover_tests(pz_m11_gate_run_tests DISCOVERY_TIMEOUT 60)

            # WP-G3 (W2B-6): a guest that strands a thread poisons its host process on purpose (the
            # runtime and providers are leaked, later gate runs are refused), so it has its own test
            # executable and never shares a process with the other gate-run tests.
            add_executable(pz_m11_gate_strand_tests tests/m11/m11_gate_strand_tests.cpp)
            add_dependencies(pz_m11_gate_strand_tests payload_m11_gate_strand payload_m11_gate_marker
                pz_app_gate_runner)
            target_link_libraries(pz_m11_gate_strand_tests PRIVATE pz_m11_gate_run GTest::gtest_main)
            target_compile_definitions(pz_m11_gate_strand_tests PRIVATE
                PZ_M11_WINDOWED_DIR="${CMAKE_BINARY_DIR}/payloads/m11_windowed"
                PZ_M11_GATE_DIR="${PZ_M11_GATE_DIR}"
                PZ_APP_GATE_RUNNER="$<TARGET_FILE:pz_app_gate_runner>"
            )
            pz_set_compiler_warnings(pz_m11_gate_strand_tests)
            pz_configure_sanitizers(pz_m11_gate_strand_tests)
            gtest_discover_tests(pz_m11_gate_strand_tests DISCOVERY_TIMEOUT 60)
        endif()
    endif()
endif()
