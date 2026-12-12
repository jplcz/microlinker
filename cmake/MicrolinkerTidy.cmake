# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

# jplcz_microlinker_tidy: runs reloco-tidy over every source of the library targets with the repository's
# .clang-tidy (reloco's "strict" profile, with the header filter limited to this project so that the
# dependencies' own headers are not re-checked here). Kept as a separate target so normal builds stay fast.
#
#   cmake -B build -DJPLCZ_MICROLINKER_BUILD_TIDY=ON -DRELOCO_TIDY_PLUGIN=/path/to/libreloco-tidy.so
#   ninja -C build jplcz_microlinker_tidy
#
# The plugin must be built with Clang against the same LLVM major version as the clang-tidy that loads it
# (reloco CODING_STANDARDS 2.1, 2.2).

set(RELOCO_TIDY_PLUGIN "" CACHE FILEPATH "Path to libreloco-tidy.so")
set(RELOCO_TIDY_EXECUTABLE "" CACHE FILEPATH "clang-tidy matching the plugin's LLVM major version")

if(NOT RELOCO_TIDY_PLUGIN)
    message(WARNING "jplcz_microlinker: JPLCZ_MICROLINKER_BUILD_TIDY needs RELOCO_TIDY_PLUGIN; "
                    "jplcz_microlinker_tidy is not available")
    return()
endif()

if(NOT RELOCO_TIDY_EXECUTABLE)
    find_program(JPLCZ_MICROLINKER_CLANG_TIDY NAMES clang-tidy-24 clang-tidy)
    set(_jplcz_microlinker_tidy_bin "${JPLCZ_MICROLINKER_CLANG_TIDY}")
else()
    set(_jplcz_microlinker_tidy_bin "${RELOCO_TIDY_EXECUTABLE}")
endif()
if(NOT _jplcz_microlinker_tidy_bin)
    message(WARNING "jplcz_microlinker: clang-tidy not found; jplcz_microlinker_tidy is not available")
    return()
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(_jplcz_microlinker_tidy_files "")
foreach(target IN ITEMS jplcz_microlinker jplcz_microlinker_os_linux jplcz_microlinker_header_check)
    if(NOT TARGET ${target})
        continue()
    endif()
    get_target_property(_sources ${target} SOURCES)
    foreach(source IN LISTS _sources)
        cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE _abs)
        list(APPEND _jplcz_microlinker_tidy_files "${_abs}")
    endforeach()
endforeach()

# The ld.so's own sources (it compiles the core and the backend again; those are checked above).
if(TARGET jplcz_microlinker_ldso)
    list(APPEND _jplcz_microlinker_tidy_files
        "${PROJECT_SOURCE_DIR}/src/os/linux/ldso/start.cpp" "${PROJECT_SOURCE_DIR}/src/os/linux/ldso/self_relocate.cpp"
        "${PROJECT_SOURCE_DIR}/src/rtld/dlfcn.cpp")
endif()

add_custom_target(jplcz_microlinker_tidy
    COMMAND "${_jplcz_microlinker_tidy_bin}" "--load=${RELOCO_TIDY_PLUGIN}"
            "--config-file=${PROJECT_SOURCE_DIR}/.clang-tidy" --warnings-as-errors=*
            -p "${PROJECT_BINARY_DIR}" --quiet ${_jplcz_microlinker_tidy_files}
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    COMMENT "reloco-tidy (strict profile)"
    VERBATIM
)
