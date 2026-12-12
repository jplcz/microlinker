# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

# jplcz_microlinker_warnings: the project's warning policy, linked PRIVATE (build interface only) into every
# target this project compiles. Every optional diagnostic is probed and added only when the compiler accepts
# it; a missing one warns at most and never fails the configure (reloco CODING_STANDARDS 2.4 and 2.8).

include(CheckCXXCompilerFlag)

add_library(jplcz_microlinker_warnings INTERFACE)

if(JPLCZ_MICROLINKER_ENABLE_STRICT_WARNINGS)
    target_compile_options(jplcz_microlinker_warnings INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wcast-align -Wnon-virtual-dtor
        -Wold-style-cast -Woverloaded-virtual -Wnull-dereference -Wdouble-promotion -Wformat=2
        -Wimplicit-fallthrough)

    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        foreach(flag -Wdangling -Wdangling-gsl -Wdangling-assignment-gsl -Wdangling-field -Wreturn-stack-address
                     -Wconsumed -Wlifetime-safety -Wthread-safety -Wsometimes-uninitialized
                     -Wconditional-uninitialized)
            string(MAKE_C_IDENTIFIER "JPLCZ_MICROLINKER_HAS${flag}" var)
            check_cxx_compiler_flag("${flag}" ${var})
            if(${var})
                target_compile_options(jplcz_microlinker_warnings INTERFACE ${flag})
            endif()
        endforeach()
    endif()
endif()

if(JPLCZ_MICROLINKER_ENABLE_UNSAFE_BUFFER_USAGE)
    check_cxx_compiler_flag("-Wunsafe-buffer-usage" JPLCZ_MICROLINKER_HAS_WUNSAFE_BUFFER_USAGE)
    if(JPLCZ_MICROLINKER_HAS_WUNSAFE_BUFFER_USAGE)
        target_compile_options(jplcz_microlinker_warnings INTERFACE -Wunsafe-buffer-usage)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(WARNING "jplcz_microlinker: ${CMAKE_CXX_COMPILER} lacks -Wunsafe-buffer-usage; skipping")
    endif()
endif()

if(JPLCZ_MICROLINKER_ENABLE_WERROR)
    target_compile_options(jplcz_microlinker_warnings INTERFACE -Werror)
endif()
