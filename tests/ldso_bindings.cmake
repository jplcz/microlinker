# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause

# Runs PROGRAM (through EMULATOR, if any) with MICROLINKER_BINDINGS_DIR=DIRECTORY: the first run saves its symbol
# bindings there, the second one starts with them, and one with the saved file cut short does without.

file(REMOVE_RECURSE "${DIRECTORY}")
file(MAKE_DIRECTORY "${DIRECTORY}")
if(EMULATOR)
    set(ENV{QEMU_SET_ENV} "MICROLINKER_BINDINGS_DIR=${DIRECTORY},LD_BIND_NOW=1")
else()
    set(ENV{MICROLINKER_BINDINGS_DIR} "${DIRECTORY}")
    set(ENV{LD_BIND_NOW} 1)
endif()
foreach(run saves reuses damaged)
    if(run STREQUAL "damaged")
        file(REMOVE "${saved}")
        file(WRITE "${saved}" "short")
    endif()
    execute_process(COMMAND ${EMULATOR} "${PROGRAM}" one two RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "the run that ${run}: ${result}")
    endif()
    file(GLOB saved "${DIRECTORY}/*")
    list(LENGTH saved count)
    if(NOT count EQUAL 1)
        message(FATAL_ERROR "the run that ${run} leaves ${count} files: ${saved}")
    endif()
endforeach()
file(REMOVE_RECURSE "${DIRECTORY}")
