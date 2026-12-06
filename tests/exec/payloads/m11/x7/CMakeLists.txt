# SPDX-License-Identifier: GPL-3.0-or-later
# Fix worker X7 guest: the windowed D3D12 conformance program with selectable ends (see the source).
# Own directory scope like ../windowed: dynamic MSVC runtime, no /RTC1, no sanitizer.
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

set(PZ_M11_X7_OUT "${CMAKE_BINARY_DIR}/payloads/m11_x7")
set(PZ_M11_X7_WINDOWED_SRC "${PROJECT_SOURCE_DIR}/tests/exec/payloads/m11/windowed")

add_executable(m11_x7_windowed_app WIN32 m11_x7_windowed_app.cpp)
set_target_properties(m11_x7_windowed_app PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreadedDLL"
    RUNTIME_OUTPUT_DIRECTORY "${PZ_M11_X7_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PZ_M11_X7_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PZ_M11_X7_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PZ_M11_X7_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PZ_M11_X7_OUT}"
)
target_compile_definitions(m11_x7_windowed_app PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(m11_x7_windowed_app PRIVATE d3d12 dxgi d3dcompiler user32)
if(MSVC)
    target_compile_options(m11_x7_windowed_app PRIVATE /W4 /WX /permissive- /EHsc /Zc:__cplusplus)
endif()

# Same shaders as the windowed conformance program (same frame); G1 manifest generated like its own.
add_custom_command(TARGET m11_x7_windowed_app POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${PZ_M11_X7_WINDOWED_SRC}/shaders.hlsl" "${PZ_M11_X7_OUT}/shaders.hlsl"
    COMMAND "${CMAKE_COMMAND}"
            "-DEXE=$<TARGET_FILE:m11_x7_windowed_app>"
            "-DOUT=${PZ_M11_X7_OUT}/m11_x7_windowed_app.manifest.json"
            -P "${PZ_M11_X7_WINDOWED_SRC}/gen_manifest.cmake"
    COMMENT "Staging shaders.hlsl and authorization manifest for m11_x7_windowed_app"
    VERBATIM
)
