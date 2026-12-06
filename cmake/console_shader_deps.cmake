# SPDX-License-Identifier: GPL-3.0-or-later
# Dependencies of the console shader path (src/graphics/console_shader.cpp): zlib, used to inflate
# the "XBCH" blobs (zlib-packed precompiled program tables) a console shader carries.
# zlib 1.3.1 (zlib licence), pinned release archive; a local copy under third_party/zlib is used
# when present, otherwise the release archive is fetched. Only the library sources are built
# (static, no tests / examples / minigzip, no project warning set): zlib's own CMakeLists.txt is
# deliberately not used. Included from the root CMakeLists.txt after pz_graphics is defined
# (include(cmake/console_shader_deps.cmake OPTIONAL)); without it console_shader.cpp builds without
# inflate (PZ_HAS_ZLIB undefined) and packed blobs are only counted.

include_guard(GLOBAL)

if(NOT WIN32 OR NOT TARGET pz_graphics)
    return()
endif()

if(NOT TARGET pz_zlib)
    if(EXISTS "${PROJECT_SOURCE_DIR}/third_party/zlib/inflate.c")
        set(PZ_ZLIB_DIR "${PROJECT_SOURCE_DIR}/third_party/zlib")
    else()
        include(FetchContent)
        FetchContent_Declare(
            zlib_src
            URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
            URL_HASH SHA256=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
            # No add_subdirectory: this directory has no CMakeLists.txt, the sources are listed below.
            SOURCE_SUBDIR pz_no_cmake_here
            SYSTEM
        )
        FetchContent_MakeAvailable(zlib_src)
        set(PZ_ZLIB_DIR "${zlib_src_SOURCE_DIR}")
    endif()

    add_library(pz_zlib STATIC
        ${PZ_ZLIB_DIR}/adler32.c
        ${PZ_ZLIB_DIR}/compress.c
        ${PZ_ZLIB_DIR}/crc32.c
        ${PZ_ZLIB_DIR}/deflate.c
        ${PZ_ZLIB_DIR}/inffast.c
        ${PZ_ZLIB_DIR}/inflate.c
        ${PZ_ZLIB_DIR}/inftrees.c
        ${PZ_ZLIB_DIR}/trees.c
        ${PZ_ZLIB_DIR}/zutil.c
    )
    target_include_directories(pz_zlib SYSTEM PUBLIC ${PZ_ZLIB_DIR})
    target_compile_definitions(pz_zlib PRIVATE _CRT_SECURE_NO_DEPRECATE _CRT_NONSTDC_NO_DEPRECATE)
    set_target_properties(pz_zlib PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

target_link_libraries(pz_graphics PRIVATE pz_zlib)
target_compile_definitions(pz_graphics PRIVATE PZ_HAS_ZLIB)

# The console shader tests build zlib-packed blobs with zlib's compressor.
if(TARGET pz_m9_tests)
    target_link_libraries(pz_m9_tests PRIVATE pz_zlib)
    target_compile_definitions(pz_m9_tests PRIVATE PZ_HAS_ZLIB)
endif()
