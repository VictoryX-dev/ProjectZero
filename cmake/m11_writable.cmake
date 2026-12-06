# SPDX-License-Identifier: GPL-3.0-or-later
# The writable mounted drive (GuestProcessServices::mount_writable_drive) - build wiring.
# Included from the root CMakeLists.txt after cmake/m11_abi.cmake.
#
#   payload_m11_writable_drive_app   stock /MD console guest that works on the mounted drive (KERNEL32 and the C /
#                                    C++ runtime) and checks what stays refused
#   pz_m11_writable_drive_tests      in-process guests; a test provider mounts a temporary directory

if(MSVC AND TARGET pz_abi)
    set(PZ_M11_WRITABLE_DIR "${CMAKE_BINARY_DIR}/payloads/m11_writable")
    set(PZ_M11_WRITABLE_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/writable/m11_writable_drive_app.cpp")
    set(PZ_M11_WRITABLE_APP "${PZ_M11_WRITABLE_DIR}/m11_writable_drive_app.exe")
    set(PZ_M11_WRITABLE_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_writable_drive_app")

    # Same flags as pz_m11_add_md_console_payload in cmake/m11_abi.cmake: release runtime in every
    # configuration, no /RTC, no sanitizer, no Project Zero headers.
    add_custom_command(
        OUTPUT "${PZ_M11_WRITABLE_APP}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_WRITABLE_DIR}" "${PZ_M11_WRITABLE_OBJ}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
                "/Fo${PZ_M11_WRITABLE_OBJ}/" "/Fd${PZ_M11_WRITABLE_OBJ}/vc.pdb" "/Fe${PZ_M11_WRITABLE_APP}"
                "${PZ_M11_WRITABLE_SRC}"
                /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${PZ_M11_WRITABLE_OBJ}/m11_writable_drive_app.pdb"
        DEPENDS "${PZ_M11_WRITABLE_SRC}"
        COMMENT "Building M11 writable-drive guest m11_writable_drive_app.exe"
        VERBATIM
    )
    add_custom_target(payload_m11_writable_drive_app ALL DEPENDS "${PZ_M11_WRITABLE_APP}")

    if(PZ_BUILD_TESTS AND TARGET GTest::gtest_main)
        add_executable(pz_m11_writable_drive_tests tests/m11/m11_writable_drive_tests.cpp)
        target_link_libraries(pz_m11_writable_drive_tests PRIVATE pz_abi GTest::gtest_main)
        add_dependencies(pz_m11_writable_drive_tests payload_m11_writable_drive_app)
        target_compile_definitions(pz_m11_writable_drive_tests PRIVATE PZ_M11_WRITABLE_DIR="${PZ_M11_WRITABLE_DIR}")
        pz_set_compiler_warnings(pz_m11_writable_drive_tests)
        pz_configure_sanitizers(pz_m11_writable_drive_tests)
        gtest_discover_tests(pz_m11_writable_drive_tests DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 300)
    endif()
endif()
