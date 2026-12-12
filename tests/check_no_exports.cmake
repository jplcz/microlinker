# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

# The loader exports only what is marked MICROLINKER_RTLD_ABI, and only when built as the dynamic loader itself
# (MICROLINKER_BUILDING_RTLD). In every other build nothing is exported: this fails on any symbol the loader's
# archives define with default visibility.
#
# One exemption: weak (inline, COMDAT) instantiations of namespace std, such as std::bit_cast<> when the compiler
# does not inline it. libstdc++ declares namespace std with explicit default visibility, which overrides
# -fvisibility=hidden; the dynamic loader's link drops them with its version script (local: *).
#
# Invoked by ctest as: cmake -DREADELF=... -DARCHIVES=a;b;c -P check_no_exports.cmake

set(failures "")
foreach(archive IN LISTS ARCHIVES)
    execute_process(COMMAND "${READELF}" -sW "${archive}"
                    OUTPUT_VARIABLE listing RESULT_VARIABLE status ERROR_VARIABLE errors)
    if(NOT status EQUAL 0)
        message(FATAL_ERROR "check_no_exports: ${READELF} failed on ${archive}: ${errors}")
    endif()
    string(REPLACE "\n" ";" lines "${listing}")
    set(member "")
    foreach(line IN LISTS lines)
        if(line MATCHES "^File: .*[(](.*)[)]$")
            set(member "${CMAKE_MATCH_1}")
        # Num: Value Size Type Bind Vis Ndx Name
        elseif(line MATCHES "^ *[0-9]+: +[0-9a-f]+ +[0-9]+ +[A-Z_]+ +(GLOBAL|WEAK|UNIQUE) +DEFAULT +([A-Z0-9]+) +(.+)$")
            set(bind "${CMAKE_MATCH_1}")
            set(section "${CMAKE_MATCH_2}")
            set(name "${CMAKE_MATCH_3}")
            if(bind STREQUAL "WEAK" AND name MATCHES "^_ZN?K?St")
                continue()
            endif()
            if(NOT section STREQUAL "UND")
                list(APPEND failures "${archive}(${member}): ${name}")
            endif()
        endif()
    endforeach()
endforeach()

if(failures)
    list(LENGTH failures count)
    list(SUBLIST failures 0 30 shown)
    string(REPLACE ";" "\n  " shown "${shown}")
    message(FATAL_ERROR "check_no_exports: ${count} symbol(s) have default visibility:\n  ${shown}")
endif()
message(STATUS "check_no_exports: every symbol in ${ARCHIVES} is hidden")
