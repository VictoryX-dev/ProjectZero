# SPDX-License-Identifier: GPL-3.0-or-later
# Fix worker X9: protections the host's teardown and fault containment depend on (guest heap, guest stack, image
# unwind data), the virtual-memory limit's charge per reservation and the NUL grammar (V3A-12, V3A-13, V3A-14,
# V3A-16) - native vs guest. Owned by fix worker X9.
#   payload_m11_x9_app        stock /MD console guest (same flags as the other M11 guests)
#   pz_m11_x9_tests           gtest executable; re-launches itself as the in-process guest runner

if(MSVC AND TARGET pz_abi AND DEFINED PZ_M11_CONSOLE_DIR)
    set(PZ_M11_X9_DIR "${CMAKE_BINARY_DIR}/payloads/m11_x9")
    set(PZ_M11_X9_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/x9/m11_x9_app.cpp")
    set(PZ_M11_X9_APP "${PZ_M11_X9_DIR}/m11_x9_app.exe")
    set(PZ_M11_X9_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_x9_app")
    add_custom_command(
        OUTPUT "${PZ_M11_X9_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_X9_DIR}" "${PZ_M11_X9_OBJ}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_X9_OBJ}/" "/Fd${PZ_M11_X9_OBJ}/vc.pdb" "/Fe${PZ_M11_X9_APP}"
                "${PZ_M11_X9_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_X9_OBJ}/m11_x9_app.pdb"
        DEPENDS "${PZ_M11_X9_SRC}"
        COMMENT "Building X9 guest m11_x9_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_x9_app ALL DEPENDS "${PZ_M11_X9_APP}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest)
        add_executable(pz_m11_x9_tests tests/m11/m11_x9_tests.cpp)
        target_link_libraries(pz_m11_x9_tests PRIVATE pz_abi GTest::gtest)
        add_dependencies(pz_m11_x9_tests payload_m11_x9_app)
        target_compile_definitions(pz_m11_x9_tests PRIVATE PZ_M11_X9_DIR="${PZ_M11_X9_DIR}")
        pz_set_compiler_warnings(pz_m11_x9_tests)
        pz_configure_sanitizers(pz_m11_x9_tests)
        gtest_discover_tests(pz_m11_x9_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 900)
    endif()
endif()
