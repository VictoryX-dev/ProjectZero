# SPDX-License-Identifier: GPL-3.0-or-later
# Fix worker X2 (verifier V3-B findings V3B-4, V3B-5, V3B-9, V3B-11): tests of the private-runtime
# lifecycle fixes. Included after cmake/m11_verify3b.cmake (it reuses the verifier's guests and host).
#
#   payload_m11_x2_apps   two stock /MD console programs: m11_x2_app.exe (guest), m11_x2_concrt_probe.exe
#                         (native measurement of concrt140's run-time use of combase.dll)
#   pz_m11_x2_tests       the tests

if(MSVC AND TARGET pz_abi AND TARGET payload_m11_v3b_apps)
    set(PZ_M11_X2_DIR "${CMAKE_BINARY_DIR}/payloads/m11_x2")
    set(PZ_M11_X2_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/x2")
    set(PZ_M11_X2_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_x2")

    # Same flags as the other M11 conformance guests (release runtime in every configuration, no sanitizer).
    foreach(app IN ITEMS m11_x2_app m11_x2_concrt_probe)
        add_custom_command(
            OUTPUT "${PZ_M11_X2_DIR}/${app}.exe"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_X2_DIR}" "${PZ_M11_X2_OBJ}/${app}"
            COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /permissive-
                    /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /wd4244
                    "/Fo${PZ_M11_X2_OBJ}/${app}/" "/Fd${PZ_M11_X2_OBJ}/${app}/vc.pdb" "/Fe${PZ_M11_X2_DIR}/${app}.exe"
                    "${PZ_M11_X2_SRC}/${app}.cpp"
                    /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                    "/PDB:${PZ_M11_X2_OBJ}/${app}/${app}.pdb"
            DEPENDS "${PZ_M11_X2_SRC}/${app}.cpp"
            COMMENT "Building X2 guest ${app}.exe"
            VERBATIM
        )
    endforeach()
    add_custom_target(payload_m11_x2_apps ALL
        DEPENDS "${PZ_M11_X2_DIR}/m11_x2_app.exe" "${PZ_M11_X2_DIR}/m11_x2_concrt_probe.exe")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest_main AND TARGET pz_m11_verify3b_host)
        add_executable(pz_m11_x2_tests tests/m11/m11_x2_tests.cpp)
        target_link_libraries(pz_m11_x2_tests PRIVATE pz_abi GTest::gtest_main)
        add_dependencies(pz_m11_x2_tests payload_m11_x2_apps payload_m11_v3b_apps pz_m11_verify3b_host)
        target_compile_definitions(pz_m11_x2_tests PRIVATE
            PZ_M11_X2_APP="${PZ_M11_X2_DIR}/m11_x2_app.exe"
            PZ_M11_X2_PROBE="${PZ_M11_X2_DIR}/m11_x2_concrt_probe.exe"
            PZ_M11_V3B_APP="${PZ_M11_V3B_APP}"
            PZ_M11_V3B_PPL="${PZ_M11_V3B_PPL}"
            PZ_M11_V3B_HOST="$<TARGET_FILE:pz_m11_verify3b_host>"
        )
        pz_set_compiler_warnings(pz_m11_x2_tests)
        pz_configure_sanitizers(pz_m11_x2_tests)
        gtest_discover_tests(pz_m11_x2_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 300 LABELS "x2")
    endif()
endif()
