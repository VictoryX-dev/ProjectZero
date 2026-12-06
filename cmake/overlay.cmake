# SPDX-License-Identifier: GPL-3.0-or-later
# In-game overlay infrastructure: frame statistics, hardware telemetry sampler and a Dear ImGui
# (D3D12 backend) overlay renderer. Self-contained: depends only on pz_core, not on the console
# graphics pipeline. Included from the root CMakeLists.txt (include(cmake/overlay.cmake OPTIONAL)).

include_guard(GLOBAL)

option(PZ_BUILD_OVERLAY "Build the in-game overlay library (fetches Dear ImGui)" ON)

if(NOT WIN32 OR NOT PZ_BUILD_OVERLAY OR NOT TARGET pz_core)
    return()
endif()

# --- Dear ImGui (MIT), pinned release, core + D3D12 backend only ------------------------------
include(FetchContent)
FetchContent_Declare(
    imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.9.zip
    URL_HASH SHA256=bbdcee6a1d56e38ccddaa58383182b348cfb4f2fc59f47a9ed9ef31f8f966351
)
FetchContent_GetProperties(imgui)
if(NOT imgui_POPULATED)
    FetchContent_MakeAvailable(imgui)
endif()

# Third-party sources: deliberately without pz_set_compiler_warnings.
add_library(pz_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx12.cpp
)
target_include_directories(pz_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(pz_imgui PUBLIC IMGUI_DISABLE_DEMO_WINDOWS IMGUI_DISABLE_DEBUG_TOOLS)
target_compile_definitions(pz_imgui PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(pz_imgui PUBLIC d3d12 dxgi d3dcompiler)

if(NOT EXISTS "${PROJECT_SOURCE_DIR}/src/overlay/frame_stats.cpp" OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/src/overlay/system_metrics.cpp" OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/src/overlay/overlay.cpp" OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/src/overlay/quick_settings.cpp" OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/src/overlay/pad_navigation.cpp" OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/src/overlay/dialog.cpp" OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/src/overlay/overlay_present_hook.cpp")
    return()
endif()

add_library(pz_overlay STATIC
    ${PROJECT_SOURCE_DIR}/src/overlay/frame_stats.cpp
    ${PROJECT_SOURCE_DIR}/src/overlay/system_metrics.cpp
    ${PROJECT_SOURCE_DIR}/src/overlay/overlay.cpp
    ${PROJECT_SOURCE_DIR}/src/overlay/quick_settings.cpp
    ${PROJECT_SOURCE_DIR}/src/overlay/pad_navigation.cpp
    ${PROJECT_SOURCE_DIR}/src/overlay/dialog.cpp
    ${PROJECT_SOURCE_DIR}/src/overlay/overlay_present_hook.cpp
)
target_include_directories(pz_overlay PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(pz_overlay PUBLIC pz_core PRIVATE pz_imgui d3d12 dxgi pdh psapi)
target_compile_definitions(pz_overlay PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
pz_set_compiler_warnings(pz_overlay)
pz_configure_sanitizers(pz_overlay)

if(PZ_BUILD_TESTS AND TARGET pz_graphics AND TARGET GTest::gtest_main AND
   EXISTS "${PROJECT_SOURCE_DIR}/tests/overlay/overlay_tests.cpp")
    add_executable(pz_overlay_tests
        ${PROJECT_SOURCE_DIR}/tests/overlay/overlay_tests.cpp
    )
    target_link_libraries(pz_overlay_tests PRIVATE
        pz_overlay
        pz_graphics
        d3d12
        dxgi
        GTest::gtest_main
    )
    target_compile_definitions(pz_overlay_tests PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
        PZ_OVERLAY_TEST_OUTPUT_DIR="${CMAKE_BINARY_DIR}/overlay_test_output"
    )
    pz_set_compiler_warnings(pz_overlay_tests)
    pz_configure_sanitizers(pz_overlay_tests)
    include(GoogleTest)
    gtest_discover_tests(pz_overlay_tests DISCOVERY_TIMEOUT 60)
endif()
