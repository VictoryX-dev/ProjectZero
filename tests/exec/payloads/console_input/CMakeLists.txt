# SPDX-License-Identifier: GPL-3.0-or-later
# ADR-064 console input probe guests: freestanding programs (no C runtime, zero pz headers) that import
# gameinput.dll!GameInputCreate by ordinal the way a title does and poll the gamepad through the
# object function tables. The import library is generated from a .def file; no DLL exists. Never
# instrumented with ASan or /RTC; built in its own directory scope so the flag stripping below stays
# local.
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

set(PZ_CONSOLE_INPUT_PAYLOAD_OUT "${CMAKE_BINARY_DIR}/payloads/console_input")
set(PZ_CONSOLE_INPUT_IMPLIB_DIR "${CMAKE_CURRENT_BINARY_DIR}/implib")
add_custom_command(
    OUTPUT "${PZ_CONSOLE_INPUT_IMPLIB_DIR}/gameinput.lib"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_CONSOLE_INPUT_IMPLIB_DIR}"
    COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${CMAKE_CURRENT_SOURCE_DIR}/gameinput.def"
            "/out:${PZ_CONSOLE_INPUT_IMPLIB_DIR}/gameinput.lib"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/gameinput.def"
    COMMENT "Generating import library gameinput.lib for the console input probe guest"
    VERBATIM
)
add_custom_target(console_input_implibs DEPENDS "${PZ_CONSOLE_INPUT_IMPLIB_DIR}/gameinput.lib")

# One probe guest executable built from console_input_app.c.
function(pz_console_input_guest target)
    add_executable(${target} console_input_app.c)
    add_dependencies(${target} console_input_implibs)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${PZ_CONSOLE_INPUT_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PZ_CONSOLE_INPUT_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PZ_CONSOLE_INPUT_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PZ_CONSOLE_INPUT_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PZ_CONSOLE_INPUT_PAYLOAD_OUT}"
    )
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN)
    target_link_libraries(${target} PRIVATE "${PZ_CONSOLE_INPUT_IMPLIB_DIR}/gameinput.lib" kernel32)
    target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
    )
    target_link_options(${target} PRIVATE
        /NODEFAULTLIB /ENTRY:ConsoleInputEntry /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:WINDOWS
    )

    # G1 authorization manifest, so the gate runner can be pointed at the probe by hand.
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
                "-DEXE=$<TARGET_FILE:${target}>"
                "-DOUT=${PZ_CONSOLE_INPUT_PAYLOAD_OUT}/${target}.manifest.json"
                -P "${PROJECT_SOURCE_DIR}/tests/exec/payloads/m11/windowed/gen_manifest.cmake"
        COMMENT "Writing the authorization manifest for ${target}"
        VERBATIM
    )
endfunction()

pz_console_input_guest(console_input_app)
# The same probe for a run in which no controller is ever connected.
pz_console_input_guest(console_input_none_app)
target_compile_definitions(console_input_none_app PRIVATE PZ_NO_PAD=1)
# The keyboard reading kind: the host keyboard as a device of its own.
pz_console_input_guest(console_input_keys_app)
target_compile_definitions(console_input_keys_app PRIVATE PZ_KEYS=1)
# Rumble of a pad's device.
pz_console_input_guest(console_input_rumble_app)
target_compile_definitions(console_input_rumble_app PRIVATE PZ_RUMBLE=1)
