# SPDX-License-Identifier: GPL-3.0-or-later
# SDL3 controller source for the console input area (DualSense / DualShock 4 / Xbox pads through SDL's
# gamepad API and its HID drivers). Included from the root CMakeLists.txt right after
# cmake/console_services.cmake; adds src/abi/console/console_input_sdl.cpp to pz_abi_console.
#
# SDL3 (https://github.com/libsdl-org/SDL, zlib license) is fetched at configure time from the official
# release archive, pinned by tag and SHA-256, and built static with every subsystem the controller source does
# not use switched off (no video, audio, GPU, rendering, camera, haptic, sensor, dialogs). The XInput source
# stays the default; the runtime selects SDL by configuration and falls back to XInput if SDL does not start.
# A build with -DPZ_ENABLE_SDL3_INPUT=OFF has no SDL3: ConsoleInputSource::create_sdl() then reports that.

include_guard(GLOBAL)

option(PZ_ENABLE_SDL3_INPUT "Build the SDL3 controller source (fetches SDL3 release-3.4.22)" ON)

if(NOT WIN32 OR NOT PZ_ENABLE_SDL3_INPUT OR NOT TARGET pz_abi_console OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/src/abi/console/console_input_sdl.cpp")
    return()
endif()

include(FetchContent)
FetchContent_Declare(
    SDL3
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-3.4.22.zip
    URL_HASH SHA256=a1835e60125cce9a84ebc6f8cc45895b548d6d4303ff6a35567440b21d3d0fe8
)

# Static library, nothing but the gamepad stack (joystick + HIDAPI drivers + events).
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_DISABLE_INSTALL_DOCS ON CACHE BOOL "" FORCE)
set(SDL_AUDIO OFF CACHE BOOL "" FORCE)
set(SDL_VIDEO OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)
set(SDL_RENDER OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
set(SDL_HAPTIC OFF CACHE BOOL "" FORCE)
set(SDL_SENSOR OFF CACHE BOOL "" FORCE)
set(SDL_DIALOG OFF CACHE BOOL "" FORCE)
set(SDL_POWER OFF CACHE BOOL "" FORCE)
set(SDL_JOYSTICK ON CACHE BOOL "" FORCE)
set(SDL_HIDAPI ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(SDL3)

target_sources(pz_abi_console PRIVATE ${PROJECT_SOURCE_DIR}/src/abi/console/console_input_sdl.cpp)
target_link_libraries(pz_abi_console PRIVATE SDL3::SDL3-static)
target_compile_definitions(pz_abi_console PRIVATE PZ_HAS_SDL3=1)
if(TARGET pz_console_input_tests)
    target_compile_definitions(pz_console_input_tests PRIVATE PZ_TEST_HAS_SDL3=1)
endif()
