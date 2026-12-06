# SPDX-License-Identifier: GPL-3.0-or-later
# Verifier V3-B (independent verification of ADR-062: runtime lifecycle, heap, locks, exit paths, state
# between guests). Owned by the verifier; included last from the root CMakeLists.txt.
#
#   payload_m11_v3b_apps     two stock /MD console guests (m11_v3b_app.exe, m11_v3b_ppl_app.exe)
#   pz_m11_verify3b_host     runs one guest case in private-runtime mode in a child process of the test
#   pz_m11_verify3b_tests    native run versus private-runtime run, one test per claim

if(MSVC AND TARGET pz_abi)
    set(PZ_M11_V3B_DIR "${CMAKE_BINARY_DIR}/payloads/m11_verify3b")
    set(PZ_M11_V3B_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/verify3b")
    set(PZ_M11_V3B_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_verify3b")
    set(PZ_M11_V3B_APP "${PZ_M11_V3B_DIR}/m11_v3b_app.exe")
    set(PZ_M11_V3B_PPL "${PZ_M11_V3B_DIR}/m11_v3b_ppl_app.exe")
    # Pass 4: X10 / X11 re-check guest.
    set(PZ_M11_V3B_P4 "${PZ_M11_V3B_DIR}/m11_v3b_p4.exe")

    # Same flags as the other M11 conformance guests (release runtime in every configuration, no sanitizer).
    foreach(app IN ITEMS m11_v3b_app m11_v3b_ppl_app m11_v3b_p4)
        add_custom_command(
            OUTPUT "${PZ_M11_V3B_DIR}/${app}.exe"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_V3B_DIR}" "${PZ_M11_V3B_OBJ}/${app}"
            COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /permissive-
                    /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /wd4535 /wd4702
                    "/Fo${PZ_M11_V3B_OBJ}/${app}/" "/Fd${PZ_M11_V3B_OBJ}/${app}/vc.pdb" "/Fe${PZ_M11_V3B_DIR}/${app}.exe"
                    "${PZ_M11_V3B_SRC}/${app}.cpp"
                    /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                    "/PDB:${PZ_M11_V3B_OBJ}/${app}/${app}.pdb"
            DEPENDS "${PZ_M11_V3B_SRC}/${app}.cpp"
            COMMENT "Building verifier V3-B guest ${app}.exe"
            VERBATIM
        )
    endforeach()
    # Pass 3: a guest DLL with its own /GS check (X4 false-negative probe, case x_gs_dll).
    set(PZ_M11_V3B_GSDLL "${PZ_M11_V3B_DIR}/m11_v3b_gsdll.dll")
    add_custom_command(
        OUTPUT "${PZ_M11_V3B_GSDLL}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_V3B_DIR}" "${PZ_M11_V3B_OBJ}/m11_v3b_gsdll"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /permissive- /LD
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_V3B_OBJ}/m11_v3b_gsdll/" "/Fd${PZ_M11_V3B_OBJ}/m11_v3b_gsdll/vc.pdb" "/Fe${PZ_M11_V3B_GSDLL}"
                "${PZ_M11_V3B_SRC}/m11_v3b_gsdll.cpp"
                /link /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_V3B_OBJ}/m11_v3b_gsdll/m11_v3b_gsdll.pdb"
                "/IMPLIB:${PZ_M11_V3B_OBJ}/m11_v3b_gsdll/m11_v3b_gsdll.lib"
        DEPENDS "${PZ_M11_V3B_SRC}/m11_v3b_gsdll.cpp"
        COMMENT "Building verifier V3-B guest DLL m11_v3b_gsdll.dll"
        VERBATIM
    )
    # ... and an EXE that imports it statically (LoadLibrary of an application DLL is refused in private mode).
    set(PZ_M11_V3B_GSEXE "${PZ_M11_V3B_DIR}/m11_v3b_gsexe.exe")
    add_custom_command(
        OUTPUT "${PZ_M11_V3B_GSEXE}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_V3B_OBJ}/m11_v3b_gsexe"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_V3B_OBJ}/m11_v3b_gsexe/" "/Fd${PZ_M11_V3B_OBJ}/m11_v3b_gsexe/vc.pdb" "/Fe${PZ_M11_V3B_GSEXE}"
                "${PZ_M11_V3B_SRC}/m11_v3b_gsexe.cpp"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_V3B_OBJ}/m11_v3b_gsexe/m11_v3b_gsexe.pdb"
                "${PZ_M11_V3B_OBJ}/m11_v3b_gsdll/m11_v3b_gsdll.lib"
        DEPENDS "${PZ_M11_V3B_SRC}/m11_v3b_gsexe.cpp" "${PZ_M11_V3B_GSDLL}"
        COMMENT "Building verifier V3-B guest m11_v3b_gsexe.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_v3b_apps ALL DEPENDS "${PZ_M11_V3B_APP}" "${PZ_M11_V3B_PPL}" "${PZ_M11_V3B_GSDLL}"
                                                      "${PZ_M11_V3B_GSEXE}" "${PZ_M11_V3B_P4}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest_main)
        add_executable(pz_m11_verify3b_host tests/m11/m11_verify3b_host.cpp)
        target_link_libraries(pz_m11_verify3b_host PRIVATE pz_abi psapi dbghelp)
        # Pass 3: "gfx" mode (windowed guests with the window provider and DXGI bridge, debug layer on or off).
        if(TARGET pz_m11_gate_run AND TARGET pz_win32_shim)
            target_link_libraries(pz_m11_verify3b_host PRIVATE pz_m11_gate_run pz_win32_shim)
            target_compile_definitions(pz_m11_verify3b_host PRIVATE PZ_V3B_GFX=1)
        endif()
        # A PDB, so that PZ_V3B_STACKS can name the host frames of a stranded thread (file:line).
        target_link_options(pz_m11_verify3b_host PRIVATE /DEBUG)
        pz_set_compiler_warnings(pz_m11_verify3b_host)
        pz_configure_sanitizers(pz_m11_verify3b_host)

        add_executable(pz_m11_verify3b_tests tests/m11/m11_verify3b_tests.cpp)
        target_link_libraries(pz_m11_verify3b_tests PRIVATE GTest::gtest_main)
        add_dependencies(pz_m11_verify3b_tests pz_m11_verify3b_host payload_m11_v3b_apps)
        target_compile_definitions(pz_m11_verify3b_tests PRIVATE
            PZ_M11_V3B_APP="${PZ_M11_V3B_APP}"
            PZ_M11_V3B_PPL="${PZ_M11_V3B_PPL}"
            PZ_M11_V3B_GSDLL="${PZ_M11_V3B_GSDLL}"
            PZ_M11_V3B_GSEXE="${PZ_M11_V3B_GSEXE}"
            PZ_M11_V3B_P4="${PZ_M11_V3B_P4}"
            PZ_M11_V3B_HOST="$<TARGET_FILE:pz_m11_verify3b_host>"
        )
        # Pass 2: the windowed D3D12 guest ended by the host's timeout, measured with the endurance tool (V3B-17).
        if(TARGET pz_m11_endurance AND TARGET m11_md_windowed_d3d12_app)
            add_dependencies(pz_m11_verify3b_tests pz_m11_endurance m11_md_windowed_d3d12_app)
            target_compile_definitions(pz_m11_verify3b_tests PRIVATE
                PZ_M11_V3B_ENDURANCE="$<TARGET_FILE:pz_m11_endurance>"
                PZ_M11_V3B_WINDOWED="${CMAKE_BINARY_DIR}/payloads/m11_windowed/m11_md_windowed_d3d12_app.exe"
            )
        endif()
        if(TARGET pz_m11_gate_run AND TARGET pz_win32_shim)
            target_compile_definitions(pz_m11_verify3b_tests PRIVATE PZ_M11_V3B_GFX=1)
        endif()
        pz_set_compiler_warnings(pz_m11_verify3b_tests)
        pz_configure_sanitizers(pz_m11_verify3b_tests)
        gtest_discover_tests(pz_m11_verify3b_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 900 LABELS "verify3b")
    endif()
endif()
