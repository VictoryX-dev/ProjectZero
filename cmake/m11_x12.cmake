# SPDX-License-Identifier: GPL-3.0-or-later
# Fix worker X12: the host's end of a guest and the guest-suspension table (V3B-25 / V3B-26 / V3B-28), native vs guest.
# Owned by fix worker X12.
#   payload_m11_x12_app       stock /MD console guest (same flags as the other M11 guests)
#   pz_m11_x12_tests          gtest executable; re-launches itself as the in-process guest runner

if(MSVC AND TARGET pz_abi AND DEFINED PZ_M11_CONSOLE_DIR)
    set(PZ_M11_X12_DIR "${CMAKE_BINARY_DIR}/payloads/m11_x12")
    set(PZ_M11_X12_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/x12/m11_x12_app.cpp")
    set(PZ_M11_X12_APP "${PZ_M11_X12_DIR}/m11_x12_app.exe")
    set(PZ_M11_X12_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_x12_app")
    add_custom_command(
        OUTPUT "${PZ_M11_X12_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_X12_DIR}" "${PZ_M11_X12_OBJ}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_X12_OBJ}/" "/Fd${PZ_M11_X12_OBJ}/vc.pdb" "/Fe${PZ_M11_X12_APP}"
                "${PZ_M11_X12_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_X12_OBJ}/m11_x12_app.pdb"
        DEPENDS "${PZ_M11_X12_SRC}"
        COMMENT "Building X12 guest m11_x12_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_x12_app ALL DEPENDS "${PZ_M11_X12_APP}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest)
        add_executable(pz_m11_x12_tests tests/m11/m11_x12_tests.cpp)
        target_link_libraries(pz_m11_x12_tests PRIVATE pz_abi GTest::gtest)
        add_dependencies(pz_m11_x12_tests payload_m11_x12_app)
        target_compile_definitions(pz_m11_x12_tests PRIVATE PZ_M11_X12_DIR="${PZ_M11_X12_DIR}")
        pz_set_compiler_warnings(pz_m11_x12_tests)
        pz_configure_sanitizers(pz_m11_x12_tests)
        gtest_discover_tests(pz_m11_x12_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 900)
    endif()
endif()
