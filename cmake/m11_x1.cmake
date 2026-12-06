# SPDX-License-Identifier: GPL-3.0-or-later
# Fix worker X1: differential tests of the V3A fixes (native vs private-runtime guest). Owned by fix worker X1.
#   payload_m11_x1_app        stock /MD console guest (same flags as the other M11 guests)
#   pz_m11_x1_tests           gtest executable; re-launches itself as the in-process guest runner

if(MSVC AND TARGET pz_abi AND DEFINED PZ_M11_CONSOLE_DIR)
    set(PZ_M11_X1_DIR "${CMAKE_BINARY_DIR}/payloads/m11_x1")
    set(PZ_M11_X1_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/x1/m11_x1_app.cpp")
    set(PZ_M11_X1_APP "${PZ_M11_X1_DIR}/m11_x1_app.exe")
    set(PZ_M11_X1_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_x1_app")
    add_custom_command(
        OUTPUT "${PZ_M11_X1_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_X1_DIR}" "${PZ_M11_X1_OBJ}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_X1_OBJ}/" "/Fd${PZ_M11_X1_OBJ}/vc.pdb" "/Fe${PZ_M11_X1_APP}"
                "${PZ_M11_X1_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_X1_OBJ}/m11_x1_app.pdb"
        DEPENDS "${PZ_M11_X1_SRC}"
        COMMENT "Building X1 guest m11_x1_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_x1_app ALL DEPENDS "${PZ_M11_X1_APP}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest)
        add_executable(pz_m11_x1_tests tests/m11/m11_x1_tests.cpp)
        target_link_libraries(pz_m11_x1_tests PRIVATE pz_abi GTest::gtest)
        add_dependencies(pz_m11_x1_tests payload_m11_x1_app)
        target_compile_definitions(pz_m11_x1_tests PRIVATE PZ_M11_X1_DIR="${PZ_M11_X1_DIR}")
        if(DEFINED PZ_M11_RTMATRIX_DIR AND TARGET payload_m11_rtmatrix_app)
            add_dependencies(pz_m11_x1_tests payload_m11_rtmatrix_app)
            target_compile_definitions(pz_m11_x1_tests PRIVATE PZ_M11_RTMATRIX_DIR="${PZ_M11_RTMATRIX_DIR}")
        endif()
        if(DEFINED PZ_M11_GATE_DIR)
            target_compile_definitions(pz_m11_x1_tests PRIVATE PZ_M11_GATE_DIR="${PZ_M11_GATE_DIR}")
        endif()
        pz_set_compiler_warnings(pz_m11_x1_tests)
        pz_configure_sanitizers(pz_m11_x1_tests)
        gtest_discover_tests(pz_m11_x1_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 900)
    endif()
endif()