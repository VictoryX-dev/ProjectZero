# SPDX-License-Identifier: GPL-3.0-or-later
# Fix package X14: V3A-21 (the initializer loops walk ranges as ucrtbase does), V3A-22 (runtime DLL name forms,
# recorded refusals of runtime DLLs outside the closure, address-to-module answers for _initterm / _initterm_e),
# V3A-23 (issued-handle table capacity and its recorded refusal), V3A-24 (a failing _initterm_e after start-up through
# the gates, pinned). Native vs guest.
#   payload_m11_x14_app       stock /MD console guest built with /EHs (a try/catch around _initterm is a real one),
#                             with its G1 manifest
#   payload_m11_x14_reject    stock /MD console guest whose load fails on a Rejected import (GetComputerNameW)
#                             after the private runtime was prepared
#   pz_m11_x14_tests          gtest executable; re-launches itself as the in-process guest runner / gate runner

if(MSVC AND TARGET pz_m11_gate_run AND TARGET pz_abi)
    set(PZ_M11_X14_DIR "${CMAKE_BINARY_DIR}/payloads/m11_x14")
    set(PZ_M11_X14_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/x14/m11_x14_app.cpp")
    set(PZ_M11_X14_APP "${PZ_M11_X14_DIR}/m11_x14_app.exe")
    set(PZ_M11_X14_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_x14_app")
    set(PZ_M11_X14_GEN_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/windowed/gen_manifest.cmake")
    add_custom_command(
        OUTPUT "${PZ_M11_X14_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_X14_DIR}" "${PZ_M11_X14_OBJ}"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${PZ_M11_X14_DIR}/m11_x14_app.manifest.json"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHs /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_X14_OBJ}/" "/Fd${PZ_M11_X14_OBJ}/vc.pdb" "/Fe${PZ_M11_X14_APP}"
                "${PZ_M11_X14_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_X14_OBJ}/m11_x14_app.pdb"
        COMMAND "${CMAKE_COMMAND}" "-DEXE=${PZ_M11_X14_APP}"
                "-DOUT=${PZ_M11_X14_DIR}/m11_x14_app.manifest.json" -P "${PZ_M11_X14_GEN_MANIFEST}"
        DEPENDS "${PZ_M11_X14_SRC}" "${PZ_M11_X14_GEN_MANIFEST}"
        COMMENT "Building X14 guest m11_x14_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_x14_app ALL DEPENDS "${PZ_M11_X14_APP}")

    # A guest whose load fails after the private runtime was prepared (it imports KERNEL32!GetComputerNameW).
    set(PZ_M11_X14_REJECT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/x14/m11_x14_reject.cpp")
    set(PZ_M11_X14_REJECT "${PZ_M11_X14_DIR}/m11_x14_reject.exe")
    set(PZ_M11_X14_REJECT_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_x14_reject")
    add_custom_command(
        OUTPUT "${PZ_M11_X14_REJECT}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_X14_DIR}" "${PZ_M11_X14_REJECT_OBJ}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG
                "/Fo${PZ_M11_X14_REJECT_OBJ}/" "/Fd${PZ_M11_X14_REJECT_OBJ}/vc.pdb" "/Fe${PZ_M11_X14_REJECT}"
                "${PZ_M11_X14_REJECT_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_X14_REJECT_OBJ}/m11_x14_reject.pdb"
        DEPENDS "${PZ_M11_X14_REJECT_SRC}"
        COMMENT "Building X14 guest m11_x14_reject.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_x14_reject ALL DEPENDS "${PZ_M11_X14_REJECT}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest)
        add_executable(pz_m11_x14_tests tests/m11/m11_x14_tests.cpp)
        target_link_libraries(pz_m11_x14_tests PRIVATE pz_m11_gate_run pz_abi GTest::gtest)
        add_dependencies(pz_m11_x14_tests payload_m11_x14_app payload_m11_x14_reject)
        target_compile_definitions(pz_m11_x14_tests PRIVATE PZ_M11_X14_DIR="${PZ_M11_X14_DIR}")
        pz_set_compiler_warnings(pz_m11_x14_tests)
        pz_configure_sanitizers(pz_m11_x14_tests)
        gtest_discover_tests(pz_m11_x14_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 900)
    endif()
endif()
