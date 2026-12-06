# SPDX-License-Identifier: GPL-3.0-or-later
# Work package F1 (the flip, ADR-062): gate G3 / G4 evidence in the guest-private runtime.
#   payload_m11_f1_init_app   stock /MD console guest whose static initializers fault, throw, exit or fail
#                             (with its G1 manifest)
#   pz_m11_f1_tests           gtest executable; re-launches itself as the gate-run runner

if(MSVC AND TARGET pz_m11_gate_run AND DEFINED PZ_M11_CONSOLE_DIR)
    set(PZ_M11_F1_DIR "${CMAKE_BINARY_DIR}/payloads/m11_f1")
    set(PZ_M11_F1_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/f1/m11_f1_init_app.cpp")
    set(PZ_M11_F1_APP "${PZ_M11_F1_DIR}/m11_f1_init_app.exe")
    set(PZ_M11_F1_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_f1_init_app")
    set(PZ_M11_F1_GEN_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/windowed/gen_manifest.cmake")
    add_custom_command(
        OUTPUT "${PZ_M11_F1_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_F1_DIR}" "${PZ_M11_F1_OBJ}"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${PZ_M11_F1_DIR}/m11_f1_init_app.manifest.json"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_F1_OBJ}/" "/Fd${PZ_M11_F1_OBJ}/vc.pdb" "/Fe${PZ_M11_F1_APP}"
                "${PZ_M11_F1_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_F1_OBJ}/m11_f1_init_app.pdb"
        COMMAND "${CMAKE_COMMAND}" "-DEXE=${PZ_M11_F1_APP}"
                "-DOUT=${PZ_M11_F1_DIR}/m11_f1_init_app.manifest.json" -P "${PZ_M11_F1_GEN_MANIFEST}"
        DEPENDS "${PZ_M11_F1_SRC}" "${PZ_M11_F1_GEN_MANIFEST}"
        COMMENT "Building F1 guest m11_f1_init_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_f1_init_app ALL DEPENDS "${PZ_M11_F1_APP}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest)
        add_executable(pz_m11_f1_tests tests/m11/m11_f1_tests.cpp)
        target_link_libraries(pz_m11_f1_tests PRIVATE pz_m11_gate_run GTest::gtest)
        add_dependencies(pz_m11_f1_tests payload_m11_f1_init_app payload_m11_md_console_app)
        target_compile_definitions(pz_m11_f1_tests PRIVATE
            PZ_M11_F1_DIR="${PZ_M11_F1_DIR}"
            PZ_M11_CONSOLE_DIR="${PZ_M11_CONSOLE_DIR}"
            PZ_M11_WINDOWED_DIR="${CMAKE_BINARY_DIR}/payloads/m11_windowed"
        )
        pz_set_compiler_warnings(pz_m11_f1_tests)
        pz_configure_sanitizers(pz_m11_f1_tests)
        gtest_discover_tests(pz_m11_f1_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 900)
    endif()
endif()
