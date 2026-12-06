# SPDX-License-Identifier: GPL-3.0-or-later
# ADR-063 console guests: the probe (console_probe_app) and the frame guest (console_frame_app), freestanding
# programs (no C runtime, zero pz headers, shared parts in console_guest_common.h) that import from
# console-only modules. The import libraries are generated from .def files; no DLL exists.
# Never instrumented with ASan or /RTC; built in its own directory scope so the flag stripping below
# stays local.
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

set(PZ_CONSOLE_PAYLOAD_OUT "${CMAKE_BINARY_DIR}/payloads/console")
set(PZ_CONSOLE_IMPLIB_DIR "${CMAKE_CURRENT_BINARY_DIR}/implib")
set(PZ_CONSOLE_IMPLIBS "")
foreach(mod IN ITEMS xgameruntime d3d12_xs xmem xg_xs)
    add_custom_command(
        OUTPUT "${PZ_CONSOLE_IMPLIB_DIR}/${mod}.lib"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_CONSOLE_IMPLIB_DIR}"
        COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${CMAKE_CURRENT_SOURCE_DIR}/${mod}.def"
                "/out:${PZ_CONSOLE_IMPLIB_DIR}/${mod}.lib"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${mod}.def"
        COMMENT "Generating import library ${mod}.lib for the console probe guest"
        VERBATIM
    )
    list(APPEND PZ_CONSOLE_IMPLIBS "${PZ_CONSOLE_IMPLIB_DIR}/${mod}.lib")
endforeach()
add_custom_target(console_probe_implibs DEPENDS ${PZ_CONSOLE_IMPLIBS})

# The shaders of steps 7d and 7e (console_probe_shaders.hlsl): DXIL compiled at build time with the Windows SDK's
# dxc.exe, looked for in the SDK bin directory of the active toolchain first (dxil.dll next to it signs
# the output), into generated headers in the build tree. Without dxc.exe and dxil.dll configure still
# succeeds: the probe is built without its draw steps and says so with its exit code (0x600C), which
# the console runtime test reports as a skip.
set(PZ_CONSOLE_PROBE_DXC_HINTS "")
if(DEFINED ENV{WindowsSdkVerBinPath})
    list(APPEND PZ_CONSOLE_PROBE_DXC_HINTS "$ENV{WindowsSdkVerBinPath}x64")
endif()
if(PZ_DXC_EXECUTABLE)
    get_filename_component(PZ_CONSOLE_PROBE_DXC_DIR "${PZ_DXC_EXECUTABLE}" DIRECTORY)
    list(APPEND PZ_CONSOLE_PROBE_DXC_HINTS "${PZ_CONSOLE_PROBE_DXC_DIR}")
endif()
find_program(PZ_CONSOLE_PROBE_DXC dxc HINTS ${PZ_CONSOLE_PROBE_DXC_HINTS})
set(PZ_CONSOLE_PROBE_SHADER_HEADERS "")
if(PZ_CONSOLE_PROBE_DXC)
    get_filename_component(PZ_CONSOLE_PROBE_DXC_DIR "${PZ_CONSOLE_PROBE_DXC}" DIRECTORY)
endif()
if(PZ_CONSOLE_PROBE_DXC AND EXISTS "${PZ_CONSOLE_PROBE_DXC_DIR}/dxil.dll")
    set(PZ_CONSOLE_PROBE_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated")
    foreach(shader IN ITEMS "vs_main|vs_6_0|kProbeVs|console_probe_vs.h"
                            "ps_colour|ps_6_0|kProbePsColour|console_probe_ps_colour.h"
                            "ps_texture|ps_6_0|kProbePsTexture|console_probe_ps_texture.h"
                            "ps_frame|ps_6_0|kFramePs|console_frame_ps.h"
                            "cs_fill|cs_6_0|kProbeCs|console_probe_cs.h"
                            "ps_uint|ps_6_0|kPipelinePsUint|console_pipeline_ps_uint.h")
        string(REPLACE "|" ";" parts "${shader}")
        list(GET parts 0 entry)
        list(GET parts 1 profile)
        list(GET parts 2 array)
        list(GET parts 3 header)
        add_custom_command(
            OUTPUT "${PZ_CONSOLE_PROBE_GENERATED}/${header}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${PZ_CONSOLE_PROBE_GENERATED}"
            COMMAND "${PZ_CONSOLE_PROBE_DXC}" -nologo -WX -O3 -T ${profile} -E ${entry}
                    -Fh "${PZ_CONSOLE_PROBE_GENERATED}/${header}" -Vn ${array}
                    "${CMAKE_CURRENT_SOURCE_DIR}/console_probe_shaders.hlsl"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/console_probe_shaders.hlsl"
            COMMENT "Compiling the console probe shader ${entry} (${profile}) to DXIL"
            VERBATIM
        )
        list(APPEND PZ_CONSOLE_PROBE_SHADER_HEADERS "${PZ_CONSOLE_PROBE_GENERATED}/${header}")
    endforeach()
    message(STATUS "console probe: draw steps built with ${PZ_CONSOLE_PROBE_DXC}")
else()
    message(STATUS "console probe: dxc.exe with dxil.dll not found; the probe's draw steps are not built (exit 0x600C)")
endif()

# Build settings both guests share: no C runtime, entry point `entry`, output in the payload directory,
# and the G1 authorization manifest next to the executable (so the gate runner can be pointed at it).
function(pz_console_guest target entry)
    add_dependencies(${target} console_probe_implibs)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${PZ_CONSOLE_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PZ_CONSOLE_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PZ_CONSOLE_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PZ_CONSOLE_PAYLOAD_OUT}"
        RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PZ_CONSOLE_PAYLOAD_OUT}"
    )
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN)
    target_link_libraries(${target} PRIVATE ${PZ_CONSOLE_IMPLIBS} kernel32)
    target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
    )
    target_link_options(${target} PRIVATE
        /NODEFAULTLIB /ENTRY:${entry} /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:WINDOWS
    )
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
                "-DEXE=$<TARGET_FILE:${target}>"
                "-DOUT=${PZ_CONSOLE_PAYLOAD_OUT}/${target}.manifest.json"
                -P "${PROJECT_SOURCE_DIR}/tests/exec/payloads/m11/windowed/gen_manifest.cmake"
        COMMENT "Writing the authorization manifest for ${target}"
        VERBATIM
    )
endfunction()

add_executable(console_probe_app console_probe_app.c console_guest_common.h ${PZ_CONSOLE_PROBE_SHADER_HEADERS})
if(PZ_CONSOLE_PROBE_SHADER_HEADERS)
    target_include_directories(console_probe_app PRIVATE "${PZ_CONSOLE_PROBE_GENERATED}")
    target_compile_definitions(console_probe_app PRIVATE PZ_CONSOLE_PROBE_SHADERS=1)
endif()
pz_console_guest(console_probe_app ConsoleProbeEntry)

# The copy guest (upload and readback heaps, committed and placed) uses the probe's shaders for its last
# step only (the title texture sampled; not run without them). The shader guest
# reads the compute shader container its test writes next to it (the test builds the container from
# console_probe_cs.h, so it is only used where the shaders were compiled).
add_executable(console_copy_app console_copy_app.c console_guest_common.h ${PZ_CONSOLE_PROBE_SHADER_HEADERS})
if(PZ_CONSOLE_PROBE_SHADER_HEADERS)
    # Step 6 samples the title texture with the probe's shaders (vs_main, ps_texture).
    target_include_directories(console_copy_app PRIVATE "${PZ_CONSOLE_PROBE_GENERATED}")
    target_compile_definitions(console_copy_app PRIVATE PZ_CONSOLE_PROBE_SHADERS=1)
endif()
pz_console_guest(console_copy_app ConsoleCopyEntry)
add_executable(console_shader_app console_shader_app.c console_guest_common.h)
pz_console_guest(console_shader_app ConsoleShaderEntry)
# The memory guest (xmem.dll) needs no device.
add_executable(console_memory_app console_memory_app.c)
pz_console_guest(console_memory_app ConsoleMemoryEntry)
# The layout guest asks the device for console resource layouts; no shaders.
add_executable(console_layout_app console_layout_app.c console_guest_common.h)
pz_console_guest(console_layout_app ConsoleLayoutEntry)
# The texture library guest: xg_xs.dll layouts and copies, no device.
add_executable(console_xg_app console_xg_app.c)
pz_console_guest(console_xg_app ConsoleXgEntry)
# The diagnostic swizzle guest: pipe / bank XOR layouts through xg_xs.dll and a title-address render target drawn
# with clears; no shaders.
add_executable(console_swizzle_app console_swizzle_app.c console_guest_common.h)
pz_console_guest(console_swizzle_app ConsoleSwizzleEntry)

# The frame guest draws in every frame: it is built only with its shaders (no target without dxc.exe).
if(PZ_CONSOLE_PROBE_SHADER_HEADERS)
    add_executable(console_frame_app console_frame_app.c console_guest_common.h ${PZ_CONSOLE_PROBE_SHADER_HEADERS})
    target_include_directories(console_frame_app PRIVATE "${PZ_CONSOLE_PROBE_GENERATED}")
    pz_console_guest(console_frame_app ConsoleFrameEntry)
    # The same guest on a device created as ID3D12Device11: PresentX and the rest on the newer queue layout.
    add_executable(console_frame_newer_app console_frame_app.c console_guest_common.h ${PZ_CONSOLE_PROBE_SHADER_HEADERS})
    target_include_directories(console_frame_newer_app PRIVATE "${PZ_CONSOLE_PROBE_GENERATED}")
    target_compile_definitions(console_frame_newer_app PRIVATE PZ_NEWER_LAYOUTS=1)
    pz_console_guest(console_frame_newer_app ConsoleFrameEntry)
    # The same guest presenting until it is ended from outside (closing the output window).
    add_executable(console_frame_long_app console_frame_app.c console_guest_common.h ${PZ_CONSOLE_PROBE_SHADER_HEADERS})
    target_include_directories(console_frame_long_app PRIVATE "${PZ_CONSOLE_PROBE_GENERATED}")
    target_compile_definitions(console_frame_long_app PRIVATE PZ_FRAME_COUNT=1000000u)
    pz_console_guest(console_frame_long_app ConsoleFrameEntry)
    # The pipeline guest: integer targets, compute pipelines X, queries, indirect execution.
    add_executable(console_pipeline_app console_pipeline_app.c console_guest_common.h ${PZ_CONSOLE_PROBE_SHADER_HEADERS})
    target_include_directories(console_pipeline_app PRIVATE "${PZ_CONSOLE_PROBE_GENERATED}")
    pz_console_guest(console_pipeline_app ConsolePipelineEntry)
    # The same guest on a device created as ID3D12Device11: the newer queue and list layouts.
    add_executable(console_pipeline_newer_app console_pipeline_app.c console_guest_common.h ${PZ_CONSOLE_PROBE_SHADER_HEADERS})
    target_include_directories(console_pipeline_newer_app PRIVATE "${PZ_CONSOLE_PROBE_GENERATED}")
    target_compile_definitions(console_pipeline_newer_app PRIVATE PZ_NEWER_LAYOUTS=1)
    pz_console_guest(console_pipeline_newer_app ConsolePipelineEntry)
endif()
