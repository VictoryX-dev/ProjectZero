# SPDX-License-Identifier: GPL-3.0-or-later
# Freestanding synthetic guest payloads (never instrumented with ASan or /RTC1)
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

function(pz_add_freestanding_payload target_name)
    add_library(${target_name} SHARED ${ARGN})
    set_target_properties(${target_name} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/payloads"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/payloads"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/payloads"
        PREFIX ""
    )
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
        )
        target_link_options(${target_name} PRIVATE
            /DLL /NODEFAULTLIB /NOENTRY /INCREMENTAL:NO /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO
        )
    endif()
endfunction()

pz_add_freestanding_payload(pz_guest_imports
    pz_guest_imports_stub.c
    pz_guest_imports.def
)

pz_add_freestanding_payload(payload_a_minimal
    payload_a_minimal.c
)
pz_add_freestanding_payload(payload_b_args_simd
    payload_b_args_simd.c
)
pz_add_freestanding_payload(payload_c_globals_bss
    payload_c_globals_bss.c
)
pz_add_freestanding_payload(payload_d_reloc
    payload_d_reloc.c
)
target_link_options(payload_d_reloc PRIVATE /BASE:0x180000000)

pz_add_freestanding_payload(payload_e_nested
    payload_e_nested.c
)
pz_add_freestanding_payload(payload_f_imports
    payload_f_imports.c
)
target_link_libraries(payload_f_imports PRIVATE pz_guest_imports)

pz_add_freestanding_payload(payload_g_multithread_tls
    payload_g_multithread_tls.c
)
target_link_libraries(payload_g_multithread_tls PRIVATE pz_guest_imports)

pz_add_freestanding_payload(payload_h_unwind_seh
    payload_h_unwind_seh.c
)

pz_add_freestanding_payload(payload_bad_abi
    payload_bad_abi.asm
)
set_target_properties(payload_bad_abi PROPERTIES LINKER_LANGUAGE C)
target_link_options(payload_bad_abi PRIVATE /EXPORT:pz_bad_abi_clobber)

pz_add_freestanding_payload(payload_tls_static_rejected
    payload_tls_static_rejected.c
)

pz_add_freestanding_payload(payload_m4_integrated
    payload_m4_integrated.c
)
target_link_libraries(payload_m4_integrated PRIVATE pz_guest_imports)

pz_add_freestanding_payload(payload_m5_graphics
    payload_m5_graphics.c
)
target_link_libraries(payload_m5_graphics PRIVATE pz_guest_imports)

pz_add_freestanding_payload(payload_m6_scene_app
    payload_m6_scene_app.c
)
target_link_libraries(payload_m6_scene_app PRIVATE pz_guest_imports)

pz_add_freestanding_payload(payload_m7_static_tls
    payload_m7_static_tls.c
)
if(MSVC)
    target_link_options(payload_m7_static_tls PRIVATE /INCREMENTAL)
endif()

pz_add_freestanding_payload(payload_m7_heavy_workload
    payload_m7_heavy_workload.c
)
target_link_libraries(payload_m7_heavy_workload PRIVATE pz_guest_imports)
if(MSVC)
    target_link_options(payload_m7_heavy_workload PRIVATE /INCREMENTAL)
endif()

# Milestone 8 payloads
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/payload_m8_illegal_insn.asm")
    pz_add_freestanding_payload(payload_m8_illegal_insn
        payload_m8_illegal_insn.asm
    )
    set_target_properties(payload_m8_illegal_insn PROPERTIES LINKER_LANGUAGE C)
    if(MSVC)
        target_link_options(payload_m8_illegal_insn PRIVATE /EXPORT:pz_m8_trigger_ud2)
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/payload_m8_engine_lib.c"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/payload_m8_engine_lib.def")
    pz_add_freestanding_payload(payload_m8_engine_lib
        payload_m8_engine_lib.c
        payload_m8_engine_lib.def
    )
    target_link_libraries(payload_m8_engine_lib PRIVATE pz_guest_imports)
    if(MSVC)
        target_link_options(payload_m8_engine_lib PRIVATE /INCREMENTAL)
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/payload_m8_complex_app.c"
   AND TARGET payload_m8_engine_lib)
    add_executable(payload_m8_complex_app
        payload_m8_complex_app.c
    )
    set_target_properties(payload_m8_complex_app PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/payloads"
        OUTPUT_NAME "payload_m8_complex_app"
    )
    target_link_libraries(payload_m8_complex_app PRIVATE
        pz_guest_imports
        payload_m8_engine_lib
    )
    if(MSVC)
        target_compile_options(payload_m8_complex_app PRIVATE
            $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
        )
        target_link_options(payload_m8_complex_app PRIVATE
            /NODEFAULTLIB /ENTRY:pz_guest_exe_entry /INCREMENTAL /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:CONSOLE
        )
    endif()
endif()

# Milestone 9 untailored external application (zero pz_* headers, /DELAYLOAD + forwarder + .tls)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external_app/external_render_bridge.c"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external_app/external_forwarder_api.c"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external_app/external_untailored_app.c")
    pz_add_freestanding_payload(external_render_bridge
        external_app/external_render_bridge.c
        external_app/external_render_bridge.def
    )
    pz_add_freestanding_payload(external_forwarder_api
        external_app/external_forwarder_api.c
        external_app/external_forwarder_api.def
    )
    target_link_libraries(external_forwarder_api PRIVATE external_render_bridge)

    pz_add_freestanding_payload(xinput1_4_stub
        external_app/xinput1_4_stub.c
        external_app/xinput1_4_stub.def
    )
    set_target_properties(xinput1_4_stub PROPERTIES OUTPUT_NAME "XInput1_4")

    add_executable(external_untailored_app
        external_app/external_untailored_app.c
    )
    set_target_properties(external_untailored_app PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/payloads"
        OUTPUT_NAME "external_untailored_app"
    )
    target_link_libraries(external_untailored_app PRIVATE
        kernel32
        xinput1_4_stub
        external_forwarder_api
    )
    if(MSVC)
        target_compile_options(external_untailored_app PRIVATE
            $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
        )
        target_link_options(external_untailored_app PRIVATE
            /NODEFAULTLIB /ENTRY:ext_app_exe_entry /INCREMENTAL /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:CONSOLE /DELAYLOAD:external_forwarder_api.dll
        )
    endif()
endif()

# Milestone 10 standalone unmodified Windows <d3d12.h>/<dxgi1_6.h> COM executable (zero pz_* headers)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/m10_standalone_d3d12/standalone_win32_d3d12_app.c")
    add_executable(standalone_win32_d3d12_app
        m10_standalone_d3d12/standalone_win32_d3d12_app.c
    )
    set_target_properties(standalone_win32_d3d12_app PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/payloads"
        OUTPUT_NAME "standalone_win32_d3d12_app"
    )
    target_link_libraries(standalone_win32_d3d12_app PRIVATE
        d3d12
        dxgi
        kernel32
    )
    if(MSVC)
        target_compile_options(standalone_win32_d3d12_app PRIVATE
            $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
        )
        target_link_options(standalone_win32_d3d12_app PRIVATE
            /NODEFAULTLIB /ENTRY:StandaloneEntry /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:CONSOLE
        )
    endif()
endif()
