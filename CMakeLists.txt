# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

cmake_minimum_required(VERSION 3.25)
project(jplcz_microlinker VERSION 0.2.0 LANGUAGES CXX)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(JPLCZ_MICROLINKER_IS_TOP_LEVEL ON)
else()
    set(JPLCZ_MICROLINKER_IS_TOP_LEVEL OFF)
endif()

# The loader relies on GNU attributes, `__builtin_*`, statement expressions (RELOCO_TRY) and the GNU/LLVM
# assembler syntax of the per-architecture entry stubs. Nothing else can build it, so this is a hard error
# (unlike an unsupported optional warning flag, which only ever warns; see reloco CODING_STANDARDS 2.8).
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$")
    message(FATAL_ERROR
        "jplcz_microlinker: only GCC and Clang are supported (got '${CMAKE_CXX_COMPILER_ID}')")
endif()

set(JPLCZ_MICROLINKER_DEVELOPMENT_DEFAULT ${JPLCZ_MICROLINKER_IS_TOP_LEVEL})

option(JPLCZ_MICROLINKER_ENABLE_STRICT_WARNINGS
    "Enable comprehensive GCC and Clang warnings" ${JPLCZ_MICROLINKER_DEVELOPMENT_DEFAULT})
option(JPLCZ_MICROLINKER_ENABLE_WERROR
    "Treat warnings as errors" ${JPLCZ_MICROLINKER_DEVELOPMENT_DEFAULT})
option(JPLCZ_MICROLINKER_BUILD_TESTS
    "Build the host test suite (GoogleTest)" ${JPLCZ_MICROLINKER_DEVELOPMENT_DEFAULT})
option(JPLCZ_MICROLINKER_BUILD_TIDY
    "Add the jplcz_microlinker_tidy target that runs reloco-tidy (strict profile) over the sources" OFF)
option(JPLCZ_MICROLINKER_BUILD_FUZZERS
    "Build the libFuzzer targets (Clang; instruments jplcz_microlinker with the fuzzer and sanitizers)" OFF)
option(JPLCZ_MICROLINKER_INSTALL
    "Install headers, libraries and the CMake package" ${JPLCZ_MICROLINKER_IS_TOP_LEVEL})

# The OS backend the loader is built against. "none" builds only the OS-independent core (ELF parsing,
# architecture traits, the backend contract): a homebrew kernel links jplcz_microlinker and supplies its own
# os_backend_traits<> specialization. "linux" also builds jplcz_microlinker_os_linux.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_jplcz_microlinker_default_os "linux")
else()
    set(_jplcz_microlinker_default_os "none")
endif()
set(JPLCZ_MICROLINKER_OS "${_jplcz_microlinker_default_os}" CACHE STRING
    "Bundled OS backend to build: none or linux")
set_property(CACHE JPLCZ_MICROLINKER_OS PROPERTY STRINGS none linux)
if(NOT JPLCZ_MICROLINKER_OS MATCHES "^(none|linux)$")
    message(FATAL_ERROR "jplcz_microlinker: unknown JPLCZ_MICROLINKER_OS '${JPLCZ_MICROLINKER_OS}'")
endif()

# Default RELRO policy (microlinker::loader_config::relro); a port can still change it per process.
set(JPLCZ_MICROLINKER_DEFAULT_RELRO "protect" CACHE STRING
    "Default handling of PT_GNU_RELRO: off, protect or share (share needs backend support, else protect)")
set_property(CACHE JPLCZ_MICROLINKER_DEFAULT_RELRO PROPERTY STRINGS off protect share)
if(NOT JPLCZ_MICROLINKER_DEFAULT_RELRO MATCHES "^(off|protect|share)$")
    message(FATAL_ERROR "jplcz_microlinker: unknown JPLCZ_MICROLINKER_DEFAULT_RELRO '${JPLCZ_MICROLINKER_DEFAULT_RELRO}'")
endif()

include(GNUInstallDirs)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(MicrolinkerDependencies)
include(MicrolinkerWarnings)
include(MicrolinkerRuntime)
jplcz_microlinker_loader_code_flags(_jplcz_microlinker_no_simd CXX)
# Loader code has no global constructors or destructors: it runs before anything could call them (the ld.so
# traps on its own DT_INIT_ARRAY / DT_FINI_ARRAY). Clang enforces it at compile time; not for the tests, whose
# gtest registrations are constructors.
set(_jplcz_microlinker_no_static_init
    "$<$<CXX_COMPILER_ID:Clang>:-Wglobal-constructors;-Wexit-time-destructors>")

# --- core library ---------------------------------------------------------------------------------------------
#
# OS-independent: no libc calls, no global constructors. Builds freestanding for a custom kernel/userland.
set(_jplcz_microlinker_core_sources
    src/elf/dynamic.cpp
    src/elf/elf_file.cpp
    src/elf/note.cpp
    src/elf/image_view.cpp
    src/elf/symbols.cpp
    src/elf/versions.cpp
    src/rtld/abi.cpp
    src/rtld/debug.cpp
    src/rtld/default_allocator.cpp
    src/rtld/ifunc.cpp
    src/rtld/plt.cpp
    src/rtld/panic.cpp
    src/rtld/search.cpp
    src/rtld/tls.cpp
)
add_library(jplcz_microlinker STATIC ${_jplcz_microlinker_core_sources})
add_library(jplcz_microlinker::microlinker ALIAS jplcz_microlinker)
set_target_properties(jplcz_microlinker PROPERTIES
    EXPORT_NAME microlinker
    # The dynamic loader is itself a position-independent image that relocates itself before running C++ code.
    POSITION_INDEPENDENT_CODE ON
    CXX_EXTENSIONS OFF
    # Nothing is exported unless marked MICROLINKER_RTLD_ABI (config.hpp); the no_exports test checks it.
    CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_features(jplcz_microlinker PUBLIC cxx_std_20)
target_include_directories(jplcz_microlinker PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(jplcz_microlinker
    PUBLIC jplcz_reloco::reloco jplcz_microfmt::microfmt jplcz_structo::structo
    PRIVATE $<BUILD_INTERFACE:jplcz_microlinker_warnings>
)
# No exceptions or RTTI anywhere in the loader (reloco CODING_STANDARDS 7.1).
target_compile_options(jplcz_microlinker PRIVATE -fno-exceptions -fno-rtti ${_jplcz_microlinker_no_simd}
    ${_jplcz_microlinker_no_static_init})
# The loader cannot link libstdc++/libc (it is what loads them), so libstdc++'s debug-mode assertions, which call
# into the library, are off in the core; reloco's checks (routed to microlinker_panic) cover the same ground.
target_compile_definitions(jplcz_microlinker PRIVATE _GLIBCXX_NO_ASSERTIONS)

# reloco and microfmt in freestanding mode: assertion failures go to microlinker_panic (and from there through the
# installed OS backend) instead of the C library's stdio and abort(). These are PUBLIC and the port header is
# force-included, because every translation unit that sees reloco's inline code must agree on them (ODR).
target_compile_definitions(jplcz_microlinker PUBLIC RELOCO_KERNEL=1 MICROFMT_DISABLE_ASSERT_STDIO=1
    MICROLINKER_DEFAULT_RELRO_MODE=${JPLCZ_MICROLINKER_DEFAULT_RELRO})
target_compile_options(jplcz_microlinker PUBLIC
    "$<BUILD_INTERFACE:SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/include/microlinker/detail/reloco_port.hpp>"
    "$<INSTALL_INTERFACE:SHELL:-include $<INSTALL_PREFIX>/${CMAKE_INSTALL_INCLUDEDIR}/microlinker/detail/reloco_port.hpp>"
)

# --- bundled OS backends --------------------------------------------------------------------------------------
if(JPLCZ_MICROLINKER_OS STREQUAL "linux")
    add_library(jplcz_microlinker_os_linux STATIC
        src/os/linux/linux_backend.cpp
    )
    add_library(jplcz_microlinker::os_linux ALIAS jplcz_microlinker_os_linux)
    set_target_properties(jplcz_microlinker_os_linux PROPERTIES
        EXPORT_NAME os_linux
        POSITION_INDEPENDENT_CODE ON
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_link_libraries(jplcz_microlinker_os_linux
        PUBLIC jplcz_microlinker
        PRIVATE $<BUILD_INTERFACE:jplcz_microlinker_warnings>
    )
    target_compile_options(jplcz_microlinker_os_linux PRIVATE -fno-exceptions -fno-rtti ${_jplcz_microlinker_no_simd}
    ${_jplcz_microlinker_no_static_init})
    # Linked into the ld.so, which cannot link libstdc++: no debug-mode assertions, as in the core.
    target_compile_definitions(jplcz_microlinker_os_linux PRIVATE _GLIBCXX_NO_ASSERTIONS)

    # The program interpreter (PT_INTERP): microlinker-ld.so. It relocates itself before running any other code,
    # so it must hold relative relocations only: -Bsymbolic binds its own definitions, -z now leaves no PLT, and
    # the runtime archive's functions stay unexported. Only MICROLINKER_RTLD_ABI symbols are exported.
    set(JPLCZ_MICROLINKER_LDSO_SYSTEM_PATH "/lib:/usr/lib" CACHE STRING
        "Colon-separated directories microlinker-ld.so searches last")
    # The core and the backend are compiled again, with MICROLINKER_BUILDING_RTLD: the MICROLINKER_RTLD_ABI
    # symbols are exported from here only (the static libraries keep them hidden for embedders and tests).
    add_library(jplcz_microlinker_ldso SHARED
        src/os/linux/ldso/start.cpp
        src/os/linux/ldso/self_relocate.cpp
        src/rtld/dlfcn.cpp # the dl* exports: in the ld.so only, never in the core library
        src/os/linux/linux_backend.cpp
        ${_jplcz_microlinker_core_sources}
    )
    add_library(jplcz_microlinker::ldso ALIAS jplcz_microlinker_ldso)
    set_target_properties(jplcz_microlinker_ldso PROPERTIES
        EXPORT_NAME ldso
        PREFIX ""
        OUTPUT_NAME "microlinker-ld"
        SUFFIX ".so"
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_include_directories(jplcz_microlinker_ldso PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    get_target_property(_jplcz_microlinker_public_definitions jplcz_microlinker INTERFACE_COMPILE_DEFINITIONS)
    get_target_property(_jplcz_microlinker_public_options jplcz_microlinker INTERFACE_COMPILE_OPTIONS)
    target_compile_definitions(jplcz_microlinker_ldso PRIVATE ${_jplcz_microlinker_public_definitions}
        MICROLINKER_BUILDING_RTLD=1)
    target_compile_options(jplcz_microlinker_ldso PRIVATE ${_jplcz_microlinker_public_options})
    target_compile_features(jplcz_microlinker_ldso PRIVATE cxx_std_20)
    target_link_libraries(jplcz_microlinker_ldso PRIVATE
        jplcz_reloco::reloco jplcz_microfmt::microfmt jplcz_structo::structo jplcz_microlinker_runtime
        $<BUILD_INTERFACE:jplcz_microlinker_warnings>)
    target_compile_options(jplcz_microlinker_ldso PRIVATE -fno-exceptions -fno-rtti ${_jplcz_microlinker_no_simd}
    ${_jplcz_microlinker_no_static_init})
    target_compile_definitions(jplcz_microlinker_ldso PRIVATE _GLIBCXX_NO_ASSERTIONS
        "MICROLINKER_LDSO_SYSTEM_PATH=\"${JPLCZ_MICROLINKER_LDSO_SYSTEM_PATH}\"")
    # Runs before its own relocations: no jump tables (absolute addresses in data).
    set_source_files_properties(src/os/linux/ldso/self_relocate.cpp PROPERTIES COMPILE_OPTIONS "-fno-jump-tables")
    target_link_options(jplcz_microlinker_ldso PRIVATE
        -nostdlib "LINKER:-Bsymbolic" "LINKER:-z,now" "LINKER:--no-undefined" "LINKER:-e,_start"
        "LINKER:-soname,microlinker-ld.so" "LINKER:--exclude-libs,libjplcz_microlinker_runtime.a" "LINKER:--hash-style=both"
        "LINKER:--version-script=${CMAKE_CURRENT_BINARY_DIR}/microlinker-ld.map")
    # Tells one build of the loader from another, which saved symbol bindings depend on.
    target_link_options(jplcz_microlinker_ldso PRIVATE "LINKER:--build-id")
    # The psABI names of the TLS entry point, which every dynamic loader exports: aliases of the loader's own.
    target_link_options(jplcz_microlinker_ldso PRIVATE "LINKER:--defsym=__tls_get_addr=microlinker_tls_get_addr")
    set(JPLCZ_MICROLINKER_LDSO_ARCH_EXPORTS "")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(i.86|x86)$")
        target_link_options(jplcz_microlinker_ldso PRIVATE
            "LINKER:--defsym=___tls_get_addr=microlinker_i386_tls_get_addr")
        set(JPLCZ_MICROLINKER_LDSO_ARCH_EXPORTS "    ___tls_get_addr;\n")
    endif()
    # lld refuses to export a name that is not defined, so the list is made for the architecture.
    configure_file(src/os/linux/ldso/exports.map.in "${CMAKE_CURRENT_BINARY_DIR}/microlinker-ld.map" @ONLY)
    set_property(TARGET jplcz_microlinker_ldso APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_BINARY_DIR}/microlinker-ld.map")
endif()

# --- header check ---------------------------------------------------------------------------------------------
#
# Compiles every public header and instantiates the header-only templates under the project's warnings (and gives
# reloco-tidy a translation unit that covers them). An object library: it is compiled, never linked.
if(JPLCZ_MICROLINKER_BUILD_TESTS OR JPLCZ_MICROLINKER_BUILD_TIDY)
    add_library(jplcz_microlinker_header_check OBJECT tools/header_check.cpp)
    set_target_properties(jplcz_microlinker_header_check PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(jplcz_microlinker_header_check PRIVATE jplcz_microlinker jplcz_microlinker_warnings)
    target_compile_options(jplcz_microlinker_header_check PRIVATE -fno-exceptions -fno-rtti)
endif()

# --- tests ----------------------------------------------------------------------------------------------------
if(JPLCZ_MICROLINKER_BUILD_TESTS)
    enable_testing()
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_FOUND)
        add_test(NAME jplcz_microlinker_no_floats
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-no-floats.py"
                --include-dir "${CMAKE_CURRENT_SOURCE_DIR}/include")
    endif()
    add_subdirectory(tests)
endif()

# --- fuzzers --------------------------------------------------------------------------------------------------
#
# libFuzzer targets over the parsers and the relocation engine (fuzz/). The core library is instrumented for
# coverage, AddressSanitizer and UndefinedBehaviorSanitizer; the ld.so, built from its own copy of the sources,
# is not. Run, for example: build-fuzz/jplcz_microlinker_fuzz_elf -max_total_time=600 corpus-dir seed-files...
if(JPLCZ_MICROLINKER_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "microlinker: JPLCZ_MICROLINKER_BUILD_FUZZERS needs Clang (libFuzzer)")
    endif()
    set(_fuzz_sanitizers -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    target_compile_options(jplcz_microlinker PRIVATE -fsanitize=fuzzer-no-link ${_fuzz_sanitizers})
    foreach(_fuzz elf names)
        add_executable(jplcz_microlinker_fuzz_${_fuzz} fuzz/fuzz_${_fuzz}.cpp)
        set_target_properties(jplcz_microlinker_fuzz_${_fuzz} PROPERTIES CXX_EXTENSIONS OFF)
        target_link_libraries(jplcz_microlinker_fuzz_${_fuzz} PRIVATE jplcz_microlinker)
        target_compile_options(jplcz_microlinker_fuzz_${_fuzz} PRIVATE -fsanitize=fuzzer ${_fuzz_sanitizers})
        target_link_options(jplcz_microlinker_fuzz_${_fuzz} PRIVATE -fsanitize=fuzzer ${_fuzz_sanitizers})
    endforeach()
endif()

# --- reloco-tidy ----------------------------------------------------------------------------------------------
if(JPLCZ_MICROLINKER_BUILD_TIDY)
    include(MicrolinkerTidy)
endif()

# --- install --------------------------------------------------------------------------------------------------
if(JPLCZ_MICROLINKER_INSTALL)
    include(MicrolinkerInstall)
endif()
