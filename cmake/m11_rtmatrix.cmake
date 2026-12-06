# SPDX-License-Identifier: GPL-3.0-or-later
# Runtime conformance matrix (package R5): build wiring.
# Owned exclusively by that package. Included from the root CMakeLists.txt after the other M11 work packages.
#
#   payload_m11_rtmatrix_app   the 80-case guest (stock /MD console EXE, built like the other M11 guests)
#   pz_m11_rtmatrix_host       runs one case as a guest in private-runtime mode (one child process per case)
#   pz_m11_rtmatrix_tests      one test per case: native run versus private-runtime guest run

if(MSVC AND TARGET pz_abi)
    set(PZ_M11_RTMATRIX_DIR "${CMAKE_BINARY_DIR}/payloads/m11_rtmatrix")
    set(PZ_M11_RTMATRIX_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/rtmatrix/m11_rtmatrix_app.cpp")
    set(PZ_M11_RTMATRIX_APP "${PZ_M11_RTMATRIX_DIR}/m11_rtmatrix_app.exe")
    set(PZ_M11_RTMATRIX_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_rtmatrix_app")

    # Stock /MD console program: release runtime in every configuration, no /RTC, no sanitizer, no
    # Project Zero headers (same flags as pz_m11_add_md_console_payload in cmake/m11_abi.cmake).
    add_custom_command(
        OUTPUT "${PZ_M11_RTMATRIX_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_RTMATRIX_DIR}" "${PZ_M11_RTMATRIX_OBJ}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_RTMATRIX_OBJ}/" "/Fd${PZ_M11_RTMATRIX_OBJ}/vc.pdb" "/Fe${PZ_M11_RTMATRIX_APP}"
                "${PZ_M11_RTMATRIX_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_RTMATRIX_OBJ}/m11_rtmatrix_app.pdb"
        DEPENDS "${PZ_M11_RTMATRIX_SRC}"
        COMMENT "Building M11 runtime conformance matrix guest m11_rtmatrix_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_rtmatrix_app ALL DEPENDS "${PZ_M11_RTMATRIX_APP}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest_main)
        add_executable(pz_m11_rtmatrix_host tests/m11/m11_rtmatrix_host.cpp)
        target_link_libraries(pz_m11_rtmatrix_host PRIVATE pz_abi)
        pz_set_compiler_warnings(pz_m11_rtmatrix_host)
        pz_configure_sanitizers(pz_m11_rtmatrix_host)

        add_executable(pz_m11_rtmatrix_tests tests/m11/m11_rtmatrix_tests.cpp)
        target_link_libraries(pz_m11_rtmatrix_tests PRIVATE GTest::gtest_main)
        add_dependencies(pz_m11_rtmatrix_tests pz_m11_rtmatrix_host payload_m11_rtmatrix_app)
        target_compile_definitions(pz_m11_rtmatrix_tests PRIVATE
            PZ_M11_RTMATRIX_APP="${PZ_M11_RTMATRIX_APP}"
            PZ_M11_RTMATRIX_HOST="$<TARGET_FILE:pz_m11_rtmatrix_host>"
        )
        pz_set_compiler_warnings(pz_m11_rtmatrix_tests)
        pz_configure_sanitizers(pz_m11_rtmatrix_tests)
        # Slowest cases take a few seconds (stranded threads drain for two seconds); 180 s is the
        # ceiling for a loaded machine, not the expectation.
        gtest_discover_tests(pz_m11_rtmatrix_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 180)
    endif()
endif()
