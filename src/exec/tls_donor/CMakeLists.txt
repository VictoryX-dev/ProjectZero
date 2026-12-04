# SPDX-License-Identifier: GPL-3.0-or-later
# Project Zero — 8 Host Static-TLS Donor DLLs (ADR-032)
# Minimal host support DLLs using MSVC's standard tlssup.obj IMAGE_TLS_DIRECTORY64
# (zero-ASan so no sanitizer TLS variables precede g_pz_tls_slot_storage).

if(MSVC)
    foreach(cfg_var
        CMAKE_C_FLAGS
        CMAKE_C_FLAGS_DEBUG
        CMAKE_C_FLAGS_RELEASE
        CMAKE_C_FLAGS_RELWITHDEBINFO
        CMAKE_C_FLAGS_MINSIZEREL
    )
        string(REPLACE "/fsanitize=address" "" ${cfg_var} "${${cfg_var}}")
    endforeach()
endif()

set(PZ_TLS_DONOR_TARGETS "")

foreach(_idx RANGE 0 7)
    set(_target "pz_tls_donor_${_idx}")
    add_library(${_target} SHARED pz_tls_donor.c)

    target_compile_options(${_target} PRIVATE
        /W4
        /WX
    )
    target_link_options(${_target} PRIVATE
        /NOIMPLIB
        /DYNAMICBASE
        /HIGHENTROPYVA
        /NXCOMPAT
    )

    set_target_properties(${_target} PROPERTIES
        PREFIX ""
        OUTPUT_NAME "${_target}"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    )

    list(APPEND PZ_TLS_DONOR_TARGETS ${_target})
endforeach()

add_custom_target(pz_tls_donors ALL DEPENDS ${PZ_TLS_DONOR_TARGETS})
