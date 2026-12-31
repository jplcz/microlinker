# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

# jplcz_reloco, jplcz_microfmt and jplcz_structo.
#
# Each one is taken, in this order of preference, from:
#   1. a target the parent project already created (add_subdirectory/FetchContent before ours);
#   2. a local checkout: -DJPLCZ_MICROLINKER_<NAME>_SOURCE_DIR=... or the environment variable of the same name;
#   3. its GitHub repository at JPLCZ_MICROLINKER_<NAME>_GIT_TAG, by default the release named below; the
#      environment variable of the same name overrides it (CI follows the dependencies' master).
#
# reloco and microfmt are resolved before structo, so structo reuses them instead of fetching its own copies.
# The dependencies' own development targets (tests, examples, header checks, strict warnings) stay out of
# this build, and they install their packages exactly when this project installs its own. Their headers are
# SYSTEM includes, so this project's warning policy applies to its own code only; the dependencies are checked
# with their own policies in their own trees.

# The oldest releases that work (also in jplcz_microlinkerConfig.cmake).
set(JPLCZ_MICROLINKER_RELOCO_VERSION 0.15.0)
set(JPLCZ_MICROLINKER_MICROFMT_VERSION 0.11.0)
set(JPLCZ_MICROLINKER_STRUCTO_VERSION 0.12.0)

include(FetchContent)

function(_jplcz_microlinker_dependency name target repository)
    string(TOUPPER "${name}" upper)
    if(TARGET ${target})
        return()
    endif()

    set(JPLCZ_MICROLINKER_${upper}_SOURCE_DIR "" CACHE PATH
        "Path to a local jplcz_${name} checkout to use instead of fetching it")
    if(NOT JPLCZ_MICROLINKER_${upper}_SOURCE_DIR AND DEFINED ENV{JPLCZ_MICROLINKER_${upper}_SOURCE_DIR})
        set(JPLCZ_MICROLINKER_${upper}_SOURCE_DIR "$ENV{JPLCZ_MICROLINKER_${upper}_SOURCE_DIR}" CACHE PATH
            "Path to a local jplcz_${name} checkout to use instead of fetching it" FORCE)
    endif()
    set(JPLCZ_MICROLINKER_${upper}_GIT_REPOSITORY "${repository}" CACHE STRING
        "Git repository to fetch jplcz_${name} from when JPLCZ_MICROLINKER_${upper}_SOURCE_DIR is unset")
    set(tag "v${JPLCZ_MICROLINKER_${upper}_VERSION}")
    if(DEFINED ENV{JPLCZ_MICROLINKER_${upper}_GIT_TAG})
        set(tag "$ENV{JPLCZ_MICROLINKER_${upper}_GIT_TAG}")
    endif()
    set(JPLCZ_MICROLINKER_${upper}_GIT_TAG "${tag}" CACHE STRING
        "Git tag or commit to fetch jplcz_${name} from when JPLCZ_MICROLINKER_${upper}_SOURCE_DIR is unset")

    if(JPLCZ_MICROLINKER_${upper}_SOURCE_DIR)
        message(STATUS "jplcz_microlinker: using jplcz_${name} from ${JPLCZ_MICROLINKER_${upper}_SOURCE_DIR}")
        FetchContent_Declare(jplcz_${name} SOURCE_DIR "${JPLCZ_MICROLINKER_${upper}_SOURCE_DIR}" SYSTEM)
    else()
        FetchContent_Declare(jplcz_${name}
            GIT_REPOSITORY "${JPLCZ_MICROLINKER_${upper}_GIT_REPOSITORY}"
            GIT_TAG "${JPLCZ_MICROLINKER_${upper}_GIT_TAG}"
            GIT_SHALLOW TRUE
            SYSTEM
        )
    endif()

    foreach(opt BUILD_TESTS BUILD_EXAMPLES BUILD_DEMOS BUILD_BENCHMARKS BUILD_HEADER_CHECKS BUILD_MANPAGES
                BUILD_TIDY CHECK_NO_STD_TYPES ENABLE_STRICT_WARNINGS ENABLE_UNSAFE_BUFFER_USAGE ENABLE_WERROR)
        set(JPLCZ_${upper}_${opt} OFF CACHE BOOL "" FORCE)
    endforeach()
    set(JPLCZ_${upper}_INSTALL ${JPLCZ_MICROLINKER_INSTALL} CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(jplcz_${name})

    if(NOT TARGET ${target})
        message(FATAL_ERROR "jplcz_microlinker: jplcz_${name} did not define ${target}")
    endif()
endfunction()

_jplcz_microlinker_dependency(reloco jplcz_reloco::reloco "https://github.com/jplcz/reloco.git")
_jplcz_microlinker_dependency(microfmt jplcz_microfmt::microfmt "https://github.com/jplcz/microfmt.git")
_jplcz_microlinker_dependency(structo jplcz_structo::structo "https://github.com/jplcz/structo.git")
