include_guard(GLOBAL)

function(pz_set_compiler_warnings target_name)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
            target_compile_options(${target_name} PRIVATE
                /EHsc
                /clang:-Wall
                /clang:-Wextra
                /clang:-Wpedantic
            )
            if(PZ_WARNINGS_AS_ERRORS)
                target_compile_options(${target_name} PRIVATE /WX)
            endif()
        else()
            target_compile_options(${target_name} PRIVATE
                -Wall
                -Wextra
                -Wpedantic
            )
            if(PZ_WARNINGS_AS_ERRORS)
                target_compile_options(${target_name} PRIVATE -Werror)
            endif()
        endif()
    elseif(MSVC)
        target_compile_options(${target_name} PRIVATE
            /W4
            /permissive-
            /Zc:__cplusplus
            /Zc:preprocessor
            /EHsc
        )
        if(PZ_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE /WX)
        endif()
    endif()
endfunction()

function(pz_configure_sanitizers target_name)
    if(PZ_ENABLE_ASAN)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
            target_compile_options(${target_name} PRIVATE -fsanitize=address)
            target_link_options(${target_name} PRIVATE -fsanitize=address)
        elseif(MSVC)
            target_compile_options(${target_name} PRIVATE /fsanitize=address)
            target_link_options(${target_name} PRIVATE /INCREMENTAL:NO)
        endif()
    endif()
endfunction()
