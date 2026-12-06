# SPDX-License-Identifier: GPL-3.0-or-later
# M11-A windowed D3D12 conformance guest: an ordinary program with the dynamic MSVC runtime in
# every configuration. This directory scope strips /RTC1 etc. from the flag variables (they
# are evaluated per directory), so the other targets of the project are unaffected.
if(MSVC)
    foreach(cfg_var
        CMAKE_CXX_FLAGS_DEBUG
        CMAKE_CXX_FLAGS_RELEASE
        CMAKE_CXX_FLAGS_RELWITHDEBINFO
        CMAKE_CXX_FLAGS_MINSIZEREL
    )
        string(REPLACE "/RTC1" "" ${cfg_var} "${${cfg_var}}")
        string(REPLACE "/RTCs" "" ${cfg_var} "${${cfg_var}}")
        string(REPLACE "/RTCu" "" ${cfg_var} "${${cfg_var}}")
    endforeach()
endif()

set(PZ_M11_WINDOWED_OUT "${CMAKE_BINARY_DIR}/payloads/m11_windowed")

add_executable(m11_md_windowed_d3d12_app WIN32 m11_md_windowed_d3d12_app.cpp)
set_target_properties(m11_md_windowed_d3d12_app PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreadedDLL"
    RUNTIME_OUTPUT_DIRECTORY "${PZ_M11_WINDOWED_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PZ_M11_WINDOWED_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PZ_M11_WINDOWED_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PZ_M11_WINDOWED_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PZ_M11_WINDOWED_OUT}"
)
target_compile_definitions(m11_md_windowed_d3d12_app PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(m11_md_windowed_d3d12_app PRIVATE d3d12 dxgi d3dcompiler user32)
if(MSVC)
    target_compile_options(m11_md_windowed_d3d12_app PRIVATE /W4 /WX /permissive- /EHsc /Zc:__cplusplus)
endif()

add_custom_command(TARGET m11_md_windowed_d3d12_app POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders.hlsl" "${PZ_M11_WINDOWED_OUT}/shaders.hlsl"
    COMMAND "${CMAKE_COMMAND}"
            "-DEXE=$<TARGET_FILE:m11_md_windowed_d3d12_app>"
            "-DOUT=${PZ_M11_WINDOWED_OUT}/m11_md_windowed_d3d12_app.manifest.json"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/gen_manifest.cmake"
    COMMENT "Staging shaders.hlsl and authorization manifest for m11_md_windowed_d3d12_app"
    VERBATIM
)
