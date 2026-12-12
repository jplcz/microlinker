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
    target_sources(jplcz_microlinker_tests PRIVATE test_os_linux.cpp test_load_fixture.cpp test_rtld_lock.cpp)
    # The lock tests exercise recursion and fork handoff on purpose, which Clang's static lock analysis does not
    # model, and call the raw allocator interface directly.
    set_source_files_properties(test_rtld_lock.cpp PROPERTIES COMPILE_OPTIONS
        "$<$<CXX_COMPILER_ID:Clang>:-Wno-thread-safety-analysis;-Wno-unsafe-buffer-usage>")
    find_package(Threads REQUIRED)
    target_link_libraries(jplcz_microlinker_tests PRIVATE jplcz_microlinker_os_linux Threads::Threads)

    # Fixture shared objects loaded by test_load_fixture.cpp: freestanding (no libc, no startup files), in a
    # GNU-hash + packed-relative-relocation variant and a SysV-hash variant.
    include(CheckLinkerFlag)
    check_linker_flag(CXX "-Wl,-z,pack-relative-relocs" JPLCZ_MICROLINKER_HAS_PACK_RELATIVE_RELOCS)
    foreach(variant gnu sysv)
        set(fixture jplcz_microlinker_fixture_${variant})
        add_library(${fixture} SHARED fixtures/simple_lib.cpp)
        set_target_properties(${fixture} PROPERTIES OUTPUT_NAME "microlinker_fixture_${variant}")
        target_compile_options(${fixture} PRIVATE
            -O1 -fPIC -fsemantic-interposition -fno-exceptions -fno-rtti -fno-stack-protector -fno-builtin)
        target_link_options(${fixture} PRIVATE -nostdlib -Wl,-soname,libmicrolinker_fixture_${variant}.so)
        add_dependencies(jplcz_microlinker_tests ${fixture})
    endforeach()
    target_link_options(jplcz_microlinker_fixture_gnu PRIVATE -Wl,--hash-style=gnu)
    if(JPLCZ_MICROLINKER_HAS_PACK_RELATIVE_RELOCS)
        target_link_options(jplcz_microlinker_fixture_gnu PRIVATE -Wl,-z,pack-relative-relocs)
        target_compile_definitions(jplcz_microlinker_tests PRIVATE MICROLINKER_FIXTURE_HAS_RELR=1)
    endif()
    target_link_options(jplcz_microlinker_fixture_sysv PRIVATE -Wl,--hash-style=sysv)
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_GNU="$<TARGET_FILE:jplcz_microlinker_fixture_gnu>"
        MICROLINKER_FIXTURE_SYSV="$<TARGET_FILE:jplcz_microlinker_fixture_sysv>")
endif()

gtest_discover_tests(jplcz_microlinker_tests)

# README design point 2, enforced: the core plus the loader runtime link with no libc, libstdc++ or libgcc.
add_library(jplcz_microlinker_freestanding_check SHARED freestanding_check.cpp)
target_link_libraries(jplcz_microlinker_freestanding_check PRIVATE
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,jplcz_microlinker>" jplcz_microlinker_runtime)
target_link_options(jplcz_microlinker_freestanding_check PRIVATE -nostdlib -Wl,--no-undefined)
add_dependencies(jplcz_microlinker_tests jplcz_microlinker_freestanding_check)

# The vendored runtime under prefixed names (microlinker_rt_memcpy, ...), so that the test executable keeps its
# own libc and the tests call exactly the objects the loader ships, assembly included. Renaming happens on a copy
# of the archive with objcopy: preprocessor renames would be undone by the sources' own #undef lines.
set(_runtime_names memcpy memmove memset memcmp memchr strlen strnlen strcmp strncmp strchr strchrnul __strchrnul
    strrchr strlcpy strlcat strspn strcspn index rindex
    __popcountdi2 __clzdi2 __ctzdi2 __udivdi3 __umoddi3 __divdi3 __moddi3 __udivmoddi4)
set(_runtime_map "")
foreach(name IN LISTS _runtime_names)
    string(REGEX REPLACE "^_+" "" bare "${name}")
    if(name STREQUAL "__strchrnul")
        set(bare strchrnul_impl) # strchrnul itself is a weak alias of __strchrnul
    endif()
    string(APPEND _runtime_map "${name} microlinker_rt_${bare}\n")
endforeach()
set(_runtime_map_file "${CMAKE_CURRENT_BINARY_DIR}/runtime_renames.txt")
file(WRITE "${_runtime_map_file}" "${_runtime_map}")
if(NOT CMAKE_OBJCOPY)
    message(FATAL_ERROR "microlinker tests: objcopy is needed to test the loader runtime")
endif()
set(_renamed_runtime "${CMAKE_CURRENT_BINARY_DIR}/libmicrolinker_test_runtime.a")
add_custom_command(OUTPUT "${_renamed_runtime}"
    COMMAND "${CMAKE_OBJCOPY}" "--redefine-syms=${_runtime_map_file}" "$<TARGET_FILE:jplcz_microlinker_runtime>"
            "${_renamed_runtime}"
    DEPENDS jplcz_microlinker_runtime "${_runtime_map_file}"
    COMMENT "Renaming the loader runtime's symbols for the tests")
add_custom_target(jplcz_microlinker_test_runtime_renamed DEPENDS "${_renamed_runtime}")
add_dependencies(jplcz_microlinker_tests jplcz_microlinker_test_runtime_renamed)
target_sources(jplcz_microlinker_tests PRIVATE test_runtime.cpp)
target_link_libraries(jplcz_microlinker_tests PRIVATE "${_renamed_runtime}")
set_source_files_properties(test_runtime.cpp PROPERTIES COMPILE_OPTIONS
    "$<$<CXX_COMPILER_ID:Clang>:-Wno-unsafe-buffer-usage>") # raw buffers are what these functions take

# The libc contract header must compile as strict C.
add_library(jplcz_microlinker_rtld_abi_c_check OBJECT rtld_abi_c_check.c)
target_include_directories(jplcz_microlinker_rtld_abi_c_check PRIVATE "${PROJECT_SOURCE_DIR}/include")
set_target_properties(jplcz_microlinker_rtld_abi_c_check PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
target_compile_options(jplcz_microlinker_rtld_abi_c_check PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_sources(jplcz_microlinker_tests PRIVATE $<TARGET_OBJECTS:jplcz_microlinker_rtld_abi_c_check>)
