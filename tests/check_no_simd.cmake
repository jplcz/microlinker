# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

# README design point 12, enforced: disassembles the loader's archives and fails on any vector or floating-point
# register. Compiler flags alone cannot promise this on every target (arm hard-float and riscv only get
# -mno-implicit-float), so the generated code itself is checked.
#
# Invoked by ctest as: cmake -DOBJDUMP=... -DARCH=... -DARCHIVES=a;b;c -P check_no_simd.cmake

# CMake regular expressions have no \\b: register names are delimited with explicit character classes, and
# mnemonics are anchored at the start of the instruction text.
set(before "(^|[^a-z0-9_.])")
set(after "([^a-z0-9_]|$)")
if(ARCH STREQUAL "x86_64" OR ARCH STREQUAL "x86")
    set(pattern "%[xyz]mm[0-9]|%mm[0-7]|%st[(]|^f(ld|st|add|sub|mul|div|ild|ist|xsave|xrstor)")
elseif(ARCH STREQUAL "aarch64")
    set(pattern "${before}(v[0-9]+[.]|[qdsh][0-9]+${after})")
elseif(ARCH STREQUAL "arm")
    set(pattern "${before}[qds][0-9]+${after}|^v[a-z]")
elseif(ARCH MATCHES "^riscv")
    set(pattern "${before}(f[tsa]?[0-9]+|v[0-9]+)${after}|^vset|^f(l|s)[whdq]${after}")
else()
    message(FATAL_ERROR "check_no_simd: unknown architecture '${ARCH}'")
endif()

set(failures "")
foreach(archive IN LISTS ARCHIVES)
    execute_process(COMMAND "${OBJDUMP}" -d --no-show-raw-insn "${archive}"
                    OUTPUT_VARIABLE listing RESULT_VARIABLE status ERROR_VARIABLE errors)
    if(NOT status EQUAL 0)
        message(FATAL_ERROR "check_no_simd: ${OBJDUMP} failed on ${archive}: ${errors}")
    endif()
    string(REPLACE "\n" ";" lines "${listing}")
    set(symbol "")
    foreach(line IN LISTS lines)
        if(line MATCHES "^[0-9a-f]+ <(.*)>:$")
            set(symbol "${CMAKE_MATCH_1}")
        elseif(line MATCHES "^ +[0-9a-f]+:[ \t]+(.*)$")
            string(REGEX REPLACE "[#;@].*$" "" instruction "${CMAKE_MATCH_1}") # drop comments
            if(instruction MATCHES "(^|[ \t])[.](word|short|byte|long|quad|inst)")
                continue() # literal-pool data in .text (arm), printed as raw bytes: not an instruction
            endif()
            if(instruction MATCHES "${pattern}")
                list(APPEND failures "${archive}: ${symbol}: ${instruction}")
            endif()
        endif()
    endforeach()
endforeach()

if(failures)
    list(LENGTH failures count)
    list(SUBLIST failures 0 20 shown)
    string(REPLACE ";" "\n  " shown "${shown}")
    message(FATAL_ERROR "check_no_simd: ${count} instruction(s) use vector/FP registers:\n  ${shown}")
endif()
message(STATUS "check_no_simd: no vector or FP registers in ${ARCHIVES}")
