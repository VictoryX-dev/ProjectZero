# SPDX-License-Identifier: GPL-3.0-or-later
# Milestone 11-A build wiring for work package "m11_tls" (ADR-060: static TLS templates inside merged sections).
# Owned exclusively by that work package. Included from the root CMakeLists.txt after all M1-M10 targets and the other M11 work packages exist.

if(NOT MSVC OR NOT PZ_BUILD_TESTS OR NOT TARGET pz_kernel)
    return()
endif()

set(PZ_M11_TLS_DIR "${CMAKE_BINARY_DIR}/payloads/m11_tls")
set(PZ_M11_TLS_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tests/exec/payloads/m11/tls")
set(PZ_M11_TLS_OBJ "${CMAKE_BINARY_DIR}/payloads/m11_tls_obj")

# --- Stock-toolchain conformance guest --------------------------------------------------------------
# Built exactly like the M11 console conformance guests (cmake/m11_abi.cmake): the configured MSVC
# compiler invoked directly with release /MD /O2 in every configuration, no /RTC, never instrumented
# with ASan, no Project Zero headers, default linker options. The reference linker merges its
# .tls/.tls$/.tls$ZZZ contributions into .rdata.
add_custom_command(
    OUTPUT "${PZ_M11_TLS_DIR}/m11_tls_stock_app.exe"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_TLS_DIR}" "${PZ_M11_TLS_OBJ}/stock_app"
    COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
            /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
            "/Fo${PZ_M11_TLS_OBJ}/stock_app/" "/Fd${PZ_M11_TLS_OBJ}/stock_app/vc.pdb"
            "/Fe${PZ_M11_TLS_DIR}/m11_tls_stock_app.exe"
            "${PZ_M11_TLS_SRC}/m11_tls_stock_app.cpp"
            /link /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
            "/PDB:${PZ_M11_TLS_OBJ}/stock_app/m11_tls_stock_app.pdb"
    DEPENDS "${PZ_M11_TLS_SRC}/m11_tls_stock_app.cpp"
    COMMENT "Building M11 /MD static-TLS conformance guest m11_tls_stock_app.exe"
    VERBATIM
)
add_custom_target(payload_m11_tls_stock_app ALL DEPENDS "${PZ_M11_TLS_DIR}/m11_tls_stock_app.exe")

# --- Freestanding slot-polluter payload -------------------------------------------------------------
# Same flags as pz_add_freestanding_payload (tests/exec/payloads/CMakeLists.txt), compiled directly so
# that no configuration flag (/RTC1, /Od, /fsanitize=address) of this directory scope reaches it.
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/payloads/payload_m11_tls_slot_polluter.dll"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/payloads" "${PZ_M11_TLS_OBJ}/polluter"
    COMMAND "${CMAKE_C_COMPILER}" /nologo /W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd /LD
            "/Fo${PZ_M11_TLS_OBJ}/polluter/" "/Fd${PZ_M11_TLS_OBJ}/polluter/vc.pdb"
            "/Fe${CMAKE_BINARY_DIR}/payloads/payload_m11_tls_slot_polluter.dll"
            "${PZ_M11_TLS_SRC}/m11_tls_slot_polluter.c"
            /link /DLL /NODEFAULTLIB /NOENTRY /INCREMENTAL:NO /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO
            "/IMPLIB:${PZ_M11_TLS_OBJ}/polluter/payload_m11_tls_slot_polluter.lib"
            "/PDB:${PZ_M11_TLS_OBJ}/polluter/payload_m11_tls_slot_polluter.pdb"
    DEPENDS "${PZ_M11_TLS_SRC}/m11_tls_slot_polluter.c"
    COMMENT "Building M11 freestanding static-TLS payload payload_m11_tls_slot_polluter.dll"
    VERBATIM
)
add_custom_target(payload_m11_tls_slot_polluter ALL
    DEPENDS "${CMAKE_BINARY_DIR}/payloads/payload_m11_tls_slot_polluter.dll")

# --- Tests ------------------------------------------------------------------------------------------
# Loader-level tests: ADR-060 acceptance/rejection rules on patched in-memory images and donor-slot
# zeroing (item 2) with the Milestone 4 payload.
add_executable(pz_m11_tls_tests
    tests/m11/m11_tls_loader_tests.cpp
)
target_link_libraries(pz_m11_tls_tests PRIVATE
    pz_kernel
    GTest::gtest_main
)
add_dependencies(pz_m11_tls_tests
    payload_m7_static_tls
    payload_tls_static_rejected
    payload_m11_tls_slot_polluter
    payload_m11_tls_stock_app
)
target_compile_definitions(pz_m11_tls_tests PRIVATE
    PZ_PAYLOAD_DIR="${CMAKE_BINARY_DIR}/payloads"
    PZ_TLS_DONOR_DIR="${CMAKE_BINARY_DIR}"
    PZ_M11_TLS_DIR="${PZ_M11_TLS_DIR}"
)
pz_set_compiler_warnings(pz_m11_tls_tests)
pz_configure_sanitizers(pz_m11_tls_tests)
gtest_discover_tests(pz_m11_tls_tests DISCOVERY_TIMEOUT 60)

# Stock-guest differential test: the same EXE natively and through pz::abi::GuestProcess
# (out of process via pz_m11_guest_runner from cmake/m11_abi.cmake).
if(TARGET pz_abi AND TARGET pz_m11_guest_runner)
    add_executable(pz_m11_tls_guest_tests
        tests/m11/m11_tls_stock_guest_tests.cpp
    )
    target_link_libraries(pz_m11_tls_guest_tests PRIVATE
        pz_abi
        GTest::gtest_main
    )
    add_dependencies(pz_m11_tls_guest_tests payload_m11_tls_stock_app pz_m11_guest_runner)
    target_compile_definitions(pz_m11_tls_guest_tests PRIVATE
        PZ_M11_TLS_DIR="${PZ_M11_TLS_DIR}"
        PZ_M11_RUNNER="$<TARGET_FILE:pz_m11_guest_runner>"
    )
    pz_set_compiler_warnings(pz_m11_tls_guest_tests)
    pz_configure_sanitizers(pz_m11_tls_guest_tests)
    gtest_discover_tests(pz_m11_tls_guest_tests DISCOVERY_TIMEOUT 60)
endif()
