# SPDX-License-Identifier: GPL-3.0-or-later
include_guard(GLOBAL)

function(pz_set_compiler_warnings target_name)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
            target_compile_options(${target_name} PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
                $<$<COMPILE_LANGUAGE:CXX>:/clang:-Wall>
                $<$<COMPILE_LANGUAGE:CXX>:/clang:-Wextra>
                $<$<COMPILE_LANGUAGE:CXX>:/clang:-Wpedantic>
                $<$<COMPILE_LANGUAGE:C>:/W4>
            )
            if(PZ_WARNINGS_AS_ERRORS)
                target_compile_options(${target_name} PRIVATE
                    $<$<COMPILE_LANGUAGE:C,CXX>:/WX>
                )
            endif()
        else()
            target_compile_options(${target_name} PRIVATE
                $<$<COMPILE_LANGUAGE:C,CXX>:-Wall>
                $<$<COMPILE_LANGUAGE:C,CXX>:-Wextra>
                $<$<COMPILE_LANGUAGE:C,CXX>:-Wpedantic>
            )
            if(PZ_WARNINGS_AS_ERRORS)
                target_compile_options(${target_name} PRIVATE
                    $<$<COMPILE_LANGUAGE:C,CXX>:-Werror>
                )
            endif()
        endif()
    elseif(MSVC)
        target_compile_options(${target_name} PRIVATE
            $<$<COMPILE_LANGUAGE:C,CXX>:/W4>
            $<$<COMPILE_LANGUAGE:CXX>:/permissive->
            $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
            $<$<COMPILE_LANGUAGE:CXX>:/Zc:preprocessor>
            $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
        )
        if(PZ_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE
                $<$<COMPILE_LANGUAGE:C,CXX>:/WX>
            )
        endif()
    endif()
endfunction()

function(pz_configure_sanitizers target_name)
    if(PZ_ENABLE_ASAN)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
            target_compile_options(${target_name} PRIVATE
                $<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=address>
            )
            target_link_options(${target_name} PRIVATE -fsanitize=address)
        elseif(MSVC)
            target_compile_options(${target_name} PRIVATE
                $<$<COMPILE_LANGUAGE:C,CXX>:/fsanitize=address>
            )
            target_link_options(${target_name} PRIVATE /INCREMENTAL:NO)
        endif()
    endif()
endfunction()
