# SPDX-License-Identifier: GPL-3.0-or-later
# Package R2: handle provenance and the private-mode import policy - build wiring.
# Owned exclusively by that package. Included from the root CMakeLists.txt after cmake/m11_abi.cmake.
#
#   payload_m11_private_win32_app   guest for the provenance probe and CREATE_SUSPENDED (stock /MD console EXE,
#                                   built like the other M11 guests)
#   pz_m11_private_win32_tests      in-process private-runtime guests compared with native runs

if(MSVC AND TARGET pz_abi AND DEFINED PZ_M11_CONSOLE_DIR AND TARGET payload_m11_e2_probe)
    set(PZ_M11_PRIVATE_WIN32_DIR "${CMAKE_BINARY_DIR}/payloads/m11_private_win32")
    set(PZ_M11_PRIVATE_WIN32_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/private_win32/m11_private_win32_app.cpp")
    set(PZ_M11_PRIVATE_WIN32_APP "${PZ_M11_PRIVATE_WIN32_DIR}/m11_private_win32_app.exe")
    set(PZ_M11_PRIVATE_WIN32_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_private_win32_app")

    # Same flags as pz_m11_add_md_console_payload in cmake/m11_abi.cmake: release runtime in every
    # configuration, no /RTC, no sanitizer, no Project Zero headers.
    add_custom_command(
        OUTPUT "${PZ_M11_PRIVATE_WIN32_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_PRIVATE_WIN32_DIR}" "${PZ_M11_PRIVATE_WIN32_OBJ}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_PRIVATE_WIN32_OBJ}/" "/Fd${PZ_M11_PRIVATE_WIN32_OBJ}/vc.pdb" "/Fe${PZ_M11_PRIVATE_WIN32_APP}"
                "${PZ_M11_PRIVATE_WIN32_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_PRIVATE_WIN32_OBJ}/m11_private_win32_app.pdb"
        DEPENDS "${PZ_M11_PRIVATE_WIN32_SRC}"
        COMMENT "Building M11 private-runtime provenance guest m11_private_win32_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_private_win32_app ALL DEPENDS "${PZ_M11_PRIVATE_WIN32_APP}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest_main)
        add_executable(pz_m11_private_win32_tests tests/m11/m11_private_win32_tests.cpp)
        target_link_libraries(pz_m11_private_win32_tests PRIVATE pz_abi GTest::gtest_main)
        add_dependencies(pz_m11_private_win32_tests payload_m11_private_win32_app payload_m11_e2_probe)
        target_compile_definitions(pz_m11_private_win32_tests PRIVATE
            PZ_M11_PRIVATE_WIN32_DIR="${PZ_M11_PRIVATE_WIN32_DIR}"
            PZ_M11_CONSOLE_DIR="${PZ_M11_CONSOLE_DIR}"
        )
        pz_set_compiler_warnings(pz_m11_private_win32_tests)
        pz_configure_sanitizers(pz_m11_private_win32_tests)
        gtest_discover_tests(pz_m11_private_win32_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 300)
    endif()
endif()
