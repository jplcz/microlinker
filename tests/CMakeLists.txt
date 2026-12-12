# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

include(FetchContent)
FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SYSTEM
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
include(GoogleTest)

add_executable(jplcz_microlinker_tests
    test_arch.cpp
    test_elf_file.cpp
    test_loader_config.cpp
    test_log.cpp
    test_rtld_debug.cpp
    test_static_tls.cpp
)
target_link_libraries(jplcz_microlinker_tests PRIVATE
    jplcz_microlinker
    jplcz_microlinker_warnings
    GTest::gtest_main
)

if(TARGET jplcz_microlinker_os_linux)
    target_sources(jplcz_microlinker_tests PRIVATE test_os_linux.cpp)
    target_link_libraries(jplcz_microlinker_tests PRIVATE jplcz_microlinker_os_linux)
endif()

gtest_discover_tests(jplcz_microlinker_tests)
