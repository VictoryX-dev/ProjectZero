# SPDX-License-Identifier: GPL-3.0-or-later
# ADR-064 console physical-page guest (console_physmem_app): a freestanding program (no C runtime, zero pz
# headers) that imports xmem.dll's physical-page calls. Its import library is generated from the console
# guests' xmem.def; no DLL exists. Built like the console guests (tests/exec/payloads/console), in its own
# directory scope so the flag stripping below stays local.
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

set(PZ_CONSOLE_PHYSMEM_OUT "${CMAKE_BINARY_DIR}/payloads/console_physmem")
set(PZ_CONSOLE_PHYSMEM_IMPLIB "${CMAKE_CURRENT_BINARY_DIR}/implib/xmem.lib")
set(PZ_CONSOLE_PHYSMEM_DEF "${PROJECT_SOURCE_DIR}/tests/exec/payloads/console/xmem.def")
add_custom_command(
    OUTPUT "${PZ_CONSOLE_PHYSMEM_IMPLIB}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/implib"
    COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${PZ_CONSOLE_PHYSMEM_DEF}" "/out:${PZ_CONSOLE_PHYSMEM_IMPLIB}"
    DEPENDS "${PZ_CONSOLE_PHYSMEM_DEF}"
    COMMENT "Generating import library xmem.lib for the console physical-page guest"
    VERBATIM
)
add_custom_target(console_physmem_implib DEPENDS "${PZ_CONSOLE_PHYSMEM_IMPLIB}")

add_executable(console_physmem_app console_physmem_app.c)
add_dependencies(console_physmem_app console_physmem_implib)
set_target_properties(console_physmem_app PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PZ_CONSOLE_PHYSMEM_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PZ_CONSOLE_PHYSMEM_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PZ_CONSOLE_PHYSMEM_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PZ_CONSOLE_PHYSMEM_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PZ_CONSOLE_PHYSMEM_OUT}"
)
target_compile_definitions(console_physmem_app PRIVATE WIN32_LEAN_AND_MEAN)
target_link_libraries(console_physmem_app PRIVATE "${PZ_CONSOLE_PHYSMEM_IMPLIB}" kernel32)
target_compile_options(console_physmem_app PRIVATE
    $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
)
target_link_options(console_physmem_app PRIVATE
    /NODEFAULTLIB /ENTRY:ConsolePhysmemEntry /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:WINDOWS
)

# The guest memory observer guest (console_memobs_app): the same freestanding build, importing pzmemobs.dll, whose
# exports the test provider of tests/console/console_guest_memory_observer_tests.cpp serves (no console provider).
set(PZ_CONSOLE_MEMOBS_IMPLIB "${CMAKE_CURRENT_BINARY_DIR}/implib/pzmemobs.lib")
set(PZ_CONSOLE_MEMOBS_DEF "${CMAKE_CURRENT_SOURCE_DIR}/pzmemobs.def")
add_custom_command(
    OUTPUT "${PZ_CONSOLE_MEMOBS_IMPLIB}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/implib"
    COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${PZ_CONSOLE_MEMOBS_DEF}" "/out:${PZ_CONSOLE_MEMOBS_IMPLIB}"
    DEPENDS "${PZ_CONSOLE_MEMOBS_DEF}"
    COMMENT "Generating import library pzmemobs.lib for the guest memory observer guest"
    VERBATIM
)
add_custom_target(console_memobs_implib DEPENDS "${PZ_CONSOLE_MEMOBS_IMPLIB}")

add_executable(console_memobs_app console_memobs_app.c)
add_dependencies(console_memobs_app console_memobs_implib)
set_target_properties(console_memobs_app PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PZ_CONSOLE_PHYSMEM_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PZ_CONSOLE_PHYSMEM_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PZ_CONSOLE_PHYSMEM_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PZ_CONSOLE_PHYSMEM_OUT}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PZ_CONSOLE_PHYSMEM_OUT}"
)
target_compile_definitions(console_memobs_app PRIVATE WIN32_LEAN_AND_MEAN)
target_link_libraries(console_memobs_app PRIVATE "${PZ_CONSOLE_MEMOBS_IMPLIB}" kernel32)
target_compile_options(console_memobs_app PRIVATE
    $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /WX /GS- /Zl /Gy /Oi /O2 /Gd>
)
target_link_options(console_memobs_app PRIVATE
    /NODEFAULTLIB /ENTRY:ConsoleMemobsEntry /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO /SUBSYSTEM:WINDOWS
)
