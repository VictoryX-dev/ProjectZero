# SPDX-License-Identifier: GPL-3.0-or-later
# ADR-064 console services probe guest: a freestanding program (no C runtime, zero pz headers) that
# initialises the game runtime the way a title's stub does and calls the task-queue, system and
# analytics areas through their function tables. The import library is generated from a .def file; no
# DLL exists. Never instrumented with ASan or /RTC; built in its own directory scope so the flag
# stripping below stays local.
if(NOT MSVC)
    return()
endif()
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

set(PZ_CONSOLE_SERVICES_PAYLOAD_OUT "${CMAKE_BINARY_DIR}/payloads/console_services")
set(PZ_CONSOLE_SERVICES_IMPLIB_DIR "${CMAKE_CURRENT_BINARY_DIR}/implib")
add_custom_command(
    OUTPUT "${PZ_CONSOLE_SERVICES_IMPLIB_DIR}/xgameruntime.lib"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_CONSOLE_SERVICES_IMPLIB_DIR}"
    COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${CMAKE_CURRENT_SOURCE_DIR}/xgameruntime.def"
            "/out:${PZ_CONSOLE_SERVICES_IMPLIB_DIR}/xgameruntime.lib"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/xgameruntime.def"
    COMMENT "Generating import library xgameruntime.lib for the console services probe guest"
    VERBATIM
)
add_custom_target(console_services_implibs DEPENDS "${PZ_CONSOLE_SERVICES_IMPLIB_DIR}/xgameruntime.lib")

# One probe guest executable built from console_services_app.c.
function(pz_console_services_guest target)
    add_executable(${target} console_services_app.c)
    add_dependencies(${target} console_services_implibs)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${PZ_CONSOLE_SERVICES_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PZ_CONSOLE_SERVICES_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PZ_CONSOLE_SERVICES_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PZ_CONSOLE_SERVICES_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PZ_CONSOLE_SERVICES_PAYLOAD_OUT}"
    )
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN)
    target_link_libraries(${target} PRIVATE "${PZ_CONSOLE_SERVICES_IMPLIB_DIR}/xgameruntime.lib" kernel32)
    target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
    )
    target_link_options(${target} PRIVATE
        /NODEFAULTLIB /ENTRY:ConsoleServicesEntry /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:WINDOWS
    )

    # G1 authorization manifest, so the gate runner can be pointed at the probe by hand.
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
                "-DEXE=$<TARGET_FILE:${target}>"
                "-DOUT=${PZ_CONSOLE_SERVICES_PAYLOAD_OUT}/${target}.manifest.json"
                -P "${PROJECT_SOURCE_DIR}/tests/exec/payloads/m11/windowed/gen_manifest.cmake"
        COMMENT "Writing the authorization manifest for ${target}"
        VERBATIM
    )
endfunction()

pz_console_services_guest(console_services_app)
# The same probe expecting the Series S device form (a run with console profile Series S).
pz_console_services_guest(console_services_s_app)
target_compile_definitions(console_services_s_app PRIVATE PZ_SERIES_S=1)

# The same probe for a run without usable persistent storage (no data root, or one inside the package).
pz_console_services_guest(console_services_nostorage_app)
target_compile_definitions(console_services_nostorage_app PRIVATE PZ_NO_STORAGE=1)
