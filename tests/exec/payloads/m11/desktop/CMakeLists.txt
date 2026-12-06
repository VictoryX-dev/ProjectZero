# SPDX-License-Identifier: GPL-3.0-or-later
# Milestone 11-A WP-D freestanding guest: an unmodified Win32 + D3D12 windowed application (zero pz
# headers, no CRT) that renders a vertex-coloured triangle from WM_PAINT. Never instrumented with
# ASan or /RTC; built in its own directory scope so the flag stripping below stays local.
if(MSVC)
    foreach(cfg_var
        CMAKE_C_FLAGS_DEBUG
        CMAKE_C_FLAGS_RELEASE
        CMAKE_C_FLAGS_RELWITHDEBINFO
        CMAKE_C_FLAGS_MINSIZEREL
    )
        string(REPLACE "/RTC1" "" ${cfg_var} "${${cfg_var}}")
        string(REPLACE "/RTCs" "" ${cfg_var} "${${cfg_var}}")
        string(REPLACE "/RTCu" "" ${cfg_var} "${${cfg_var}}")
        string(REPLACE "/Od" "" ${cfg_var} "${${cfg_var}}")
        string(REPLACE "/Ob0" "" ${cfg_var} "${${cfg_var}}")
    endforeach()
endif()

add_executable(m11_desktop_triangle_app
    m11_desktop_triangle_app.c
)
set_target_properties(m11_desktop_triangle_app PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/payloads"
    OUTPUT_NAME "m11_desktop_triangle_app"
)
target_link_libraries(m11_desktop_triangle_app PRIVATE
    d3d12
    dxgi
    d3dcompiler
    user32
    kernel32
)
if(MSVC)
    target_compile_options(m11_desktop_triangle_app PRIVATE
        $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
    )
    target_link_options(m11_desktop_triangle_app PRIVATE
        /NODEFAULTLIB /ENTRY:M11DesktopEntry /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:WINDOWS
    )
endif()

# D-4 regression guest (W2B-1 / W2B-2): an ordinary /MD C++ windowed program, release runtime in
# every configuration, never instrumented (no /RTC, no ASan): compiled with the configured MSVC
# compiler directly so that no flag of this build configuration can reach it.
if(MSVC)
    set(PZ_M11_DESKTOP_EXIT_DIR "${CMAKE_BINARY_DIR}/payloads/m11_desktop_exit")
    set(PZ_M11_DESKTOP_EXIT_EXE "${PZ_M11_DESKTOP_EXIT_DIR}/m11_desktop_exit_app.exe")
    set(PZ_M11_DESKTOP_EXIT_DIR "${PZ_M11_DESKTOP_EXIT_DIR}" PARENT_SCOPE)
    set(objdir "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_desktop_exit_app")
    add_custom_command(
        OUTPUT "${PZ_M11_DESKTOP_EXIT_EXE}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_DESKTOP_EXIT_DIR}" "${objdir}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHsc /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DUNICODE /D_UNICODE
                "/Fo${objdir}/" "/Fd${objdir}/vc.pdb" "/Fe${PZ_M11_DESKTOP_EXIT_EXE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/m11_desktop_exit_app.cpp"
                /link /SUBSYSTEM:WINDOWS /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${objdir}/m11_desktop_exit_app.pdb"
                d3d12.lib dxgi.lib d3dcompiler.lib user32.lib
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/m11_desktop_exit_app.cpp"
        COMMENT "Building M11 /MD desktop regression guest m11_desktop_exit_app.exe"
        VERBATIM
    )
    add_custom_target(m11_desktop_exit_app ALL DEPENDS "${PZ_M11_DESKTOP_EXIT_EXE}")

    # D-5 regression guest (W2B-14): faults inside window procedures, per dispatch path. Same
    # directory as the D-4 guest. /EHs (not /EHsc): its C++ exceptions cross extern "C" USER32 frames.
    set(PZ_M11_DESKTOP_FAULT_EXE "${PZ_M11_DESKTOP_EXIT_DIR}/m11_desktop_fault_app.exe")
    set(fault_objdir "${CMAKE_BINARY_DIR}/payloads/m11_obj/m11_desktop_fault_app")
    add_custom_command(
        OUTPUT "${PZ_M11_DESKTOP_FAULT_EXE}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_M11_DESKTOP_EXIT_DIR}" "${fault_objdir}"
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /std:c++latest /EHs /O2 /MD /GS /W4 /WX /permissive-
                /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DUNICODE /D_UNICODE
                "/Fo${fault_objdir}/" "/Fd${fault_objdir}/vc.pdb" "/Fe${PZ_M11_DESKTOP_FAULT_EXE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/m11_desktop_fault_app.cpp"
                /link /SUBSYSTEM:WINDOWS /INCREMENTAL:NO /DYNAMICBASE /NXCOMPAT /MANIFEST:NO
                "/PDB:${fault_objdir}/m11_desktop_fault_app.pdb"
                user32.lib
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/m11_desktop_fault_app.cpp"
        COMMENT "Building M11 /MD desktop regression guest m11_desktop_fault_app.exe"
        VERBATIM
    )
    add_custom_target(m11_desktop_fault_app ALL DEPENDS "${PZ_M11_DESKTOP_FAULT_EXE}")
endif()