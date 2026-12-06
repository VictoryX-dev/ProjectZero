# SPDX-License-Identifier: GPL-3.0-or-later
# Verifier V3-A: reproducers for the Win32 surface of private-runtime mode (ADR-062). Owned by V3-A.
#   payload_m11_v3a_app       stock /MD console guest (same flags as the other M11 guests)
#   pz_m11_verify3a_tests     gtest executable; re-launches itself as the in-process guest runner

if(MSVC AND TARGET pz_abi AND DEFINED PZ_M11_CONSOLE_DIR)
    set(PZ_M11_V3A_DIR "${CMAKE_BINARY_DIR}/payloads/m11_verify3a")
    set(PZ_M11_V3A_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/verify3a/m11_v3a_app.cpp")
    set(PZ_M11_V3A_APP "${PZ_M11_V3A_DIR}/m11_v3a_app.exe")
    set(PZ_M11_V3A_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_v3a_app")
    add_custom_command(
        OUTPUT "${PZ_M11_V3A_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_V3A_DIR}" "${PZ_M11_V3A_OBJ}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_V3A_OBJ}/" "/Fd${PZ_M11_V3A_OBJ}/vc.pdb" "/Fe${PZ_M11_V3A_APP}"
                "${PZ_M11_V3A_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_V3A_OBJ}/m11_v3a_app.pdb"
        DEPENDS "${PZ_M11_V3A_SRC}"
        COMMENT "Building V3-A verifier guest m11_v3a_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_v3a_app ALL DEPENDS "${PZ_M11_V3A_APP}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest)
        add_executable(pz_m11_verify3a_tests tests/m11/m11_verify3a_tests.cpp)
        target_link_libraries(pz_m11_verify3a_tests PRIVATE pz_abi GTest::gtest)
        add_dependencies(pz_m11_verify3a_tests payload_m11_v3a_app)
        target_compile_definitions(pz_m11_verify3a_tests PRIVATE PZ_M11_V3A_DIR="${PZ_M11_V3A_DIR}")
        if(DEFINED PZ_M11_RTMATRIX_DIR AND TARGET payload_m11_rtmatrix_app)
            add_dependencies(pz_m11_verify3a_tests payload_m11_rtmatrix_app)
            target_compile_definitions(pz_m11_verify3a_tests PRIVATE PZ_M11_RTMATRIX_DIR="${PZ_M11_RTMATRIX_DIR}")
        endif()
        if(DEFINED PZ_M11_GATE_DIR)
            target_compile_definitions(pz_m11_verify3a_tests PRIVATE PZ_M11_GATE_DIR="${PZ_M11_GATE_DIR}")
        endif()
        pz_set_compiler_warnings(pz_m11_verify3a_tests)
        pz_configure_sanitizers(pz_m11_verify3a_tests)
        gtest_discover_tests(pz_m11_verify3a_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 900)
    endif()
endif()