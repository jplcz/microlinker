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

# The fixtures link nothing, but read reloco's annotation macros (fixtures/fixture.hpp), which leave no trace in them.
set(_reloco_includes "$<TARGET_PROPERTY:jplcz_reloco::reloco,INTERFACE_INCLUDE_DIRECTORIES>")
include_directories("${_reloco_includes}")

add_executable(jplcz_microlinker_tests
    test_arch.cpp
    test_elf_file.cpp
    test_loader_config.cpp
    test_log.cpp
    test_patch_site.cpp
    test_rtld_debug.cpp
    test_search.cpp
    test_static_tls.cpp
    test_symbols.cpp
)
target_link_libraries(jplcz_microlinker_tests PRIVATE
    jplcz_microlinker
    jplcz_microlinker_warnings
    GTest::gtest_main
)
# The capture backend's context is Sync (os_backend requires it): its output sits in a guarded_mutex, whose guard
# Clang's static lock analysis does not follow out of lock().
set_source_files_properties(test_log.cpp PROPERTIES COMPILE_OPTIONS
    "$<$<CXX_COMPILER_ID:Clang>:-Wno-thread-safety-analysis>")

if(TARGET jplcz_microlinker_os_linux)
    target_sources(jplcz_microlinker_tests PRIVATE test_live_patch.cpp test_os_linux.cpp test_load_fixture.cpp
        test_rtld_lock.cpp)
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
    # Dependency-tree fixtures for test_loader.cpp (all freestanding):
    #   top -> dep_b, dep_a (dep_b -> dep_a): a diamond, found through DT_RUNPATH $ORIGIN/deps
    #   undefined_strong: references a symbol nobody defines
    #   needs_missing -> dep_a, missing_stub, where missing_stub sits in a directory no search path names
    # Optional fourth argument: the library's base name, when it differs from `name` (a link-time stand-in).
    function(_microlinker_fixture name source output_dir)
        set(target jplcz_microlinker_fixture_${name})
        set(base ${name})
        if(ARGC GREATER 3)
            set(base ${ARGV3})
        endif()
        add_library(${target} SHARED fixtures/${source})
        set_target_properties(${target} PROPERTIES
            OUTPUT_NAME "microlinker_${base}" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${output_dir}"
            SKIP_BUILD_RPATH ON)
        target_compile_options(${target} PRIVATE
            -O1 -fPIC -fsemantic-interposition -fno-exceptions -fno-rtti -fno-stack-protector -fno-builtin)
        target_link_options(${target} PRIVATE -nostdlib "LINKER:-soname,libmicrolinker_${base}.so")
        add_dependencies(jplcz_microlinker_tests ${target})
    endfunction()
    _microlinker_fixture(dep_a dep_a.cpp deps)
    _microlinker_fixture(dep_b dep_b.cpp deps)
    _microlinker_fixture(top top.cpp .)
    _microlinker_fixture(undefined_strong undefined_strong.cpp .)
    _microlinker_fixture(missing_stub missing_stub.cpp stubs)
    _microlinker_fixture(needs_missing needs_missing.cpp .)
    _microlinker_fixture(init_hook init_hook.cpp .)
    target_link_libraries(jplcz_microlinker_fixture_dep_b PRIVATE jplcz_microlinker_fixture_dep_a)
    target_link_libraries(jplcz_microlinker_fixture_top PRIVATE
        jplcz_microlinker_fixture_dep_a jplcz_microlinker_fixture_dep_b)
    target_link_options(jplcz_microlinker_fixture_top PRIVATE "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN/deps")
    target_link_libraries(jplcz_microlinker_fixture_needs_missing PRIVATE
        jplcz_microlinker_fixture_dep_a jplcz_microlinker_fixture_missing_stub)
    target_link_options(jplcz_microlinker_fixture_needs_missing PRIVATE
        "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN/deps")
    # Live patches for patch_target, which has a build ID that they know. A bundle that cannot be applied has the
    # reason in its name.
    _microlinker_fixture(patch_target patch_target.cpp .)
    target_include_directories(jplcz_microlinker_fixture_patch_target PRIVATE "${PROJECT_SOURCE_DIR}/include")
    target_link_options(jplcz_microlinker_fixture_patch_target PRIVATE "LINKER:--build-id=0x00112233445566778899aabbccddeeff")
    foreach(bundle first second any static_function other_version no_function not_patchable twice no_object no_table)
        _microlinker_fixture(patch_${bundle} patch_bundle.cpp .)
        string(TOUPPER "PATCH_${bundle}" kind)
        target_compile_definitions(jplcz_microlinker_fixture_patch_${bundle} PRIVATE "${kind}=1")
        target_include_directories(jplcz_microlinker_fixture_patch_${bundle} PRIVATE "${PROJECT_SOURCE_DIR}/include")
    endforeach()
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_PATCH_TARGET="$<TARGET_FILE:jplcz_microlinker_fixture_patch_target>"
        MICROLINKER_FIXTURE_PATCH_DIR="$<TARGET_FILE_DIR:jplcz_microlinker_fixture_patch_first>/libmicrolinker_patch_")
    target_sources(jplcz_microlinker_tests PRIVATE test_patch_loader.cpp)

    # Symbol-versioning fixtures:
    #   ver_lib: ver_func@VER_1 and ver_func@@VER_2; ver_other: ver_func@@OTHER_1
    #   ver_user -> ver_lib, referencing ver_func@VER_2
    #   ver_needs_new -> ver_lib, requiring VER_3, which only the stand-in in stubs/ defines
    function(_microlinker_version_script target script)
        target_link_options(${target} PRIVATE
            "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/${script}")
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/${script}")
    endfunction()
    _microlinker_fixture(ver_lib ver_lib.cpp .)
    _microlinker_version_script(jplcz_microlinker_fixture_ver_lib ver_lib.map)
    _microlinker_fixture(ver_lib_v3 ver_lib.cpp stubs ver_lib)
    target_compile_definitions(jplcz_microlinker_fixture_ver_lib_v3 PRIVATE MICROLINKER_VER_LIB_V3=1)
    _microlinker_version_script(jplcz_microlinker_fixture_ver_lib_v3 ver_lib_v3.map)
    _microlinker_fixture(ver_other ver_other.cpp .)
    _microlinker_version_script(jplcz_microlinker_fixture_ver_other ver_other.map)
    _microlinker_fixture(ver_user ver_user.cpp .)
    target_link_libraries(jplcz_microlinker_fixture_ver_user PRIVATE jplcz_microlinker_fixture_ver_lib)
    _microlinker_fixture(ver_needs_new ver_needs_new.cpp .)
    target_link_libraries(jplcz_microlinker_fixture_ver_needs_new PRIVATE jplcz_microlinker_fixture_ver_lib_v3)
    foreach(versioned ver_user ver_needs_new)
        target_link_options(jplcz_microlinker_fixture_${versioned} PRIVATE
            "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    endforeach()
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_VER_LIB="$<TARGET_FILE:jplcz_microlinker_fixture_ver_lib>"
        MICROLINKER_FIXTURE_VER_OTHER="$<TARGET_FILE:jplcz_microlinker_fixture_ver_other>"
        MICROLINKER_FIXTURE_VER_USER="$<TARGET_FILE:jplcz_microlinker_fixture_ver_user>"
        MICROLINKER_FIXTURE_VER_NEEDS_NEW="$<TARGET_FILE:jplcz_microlinker_fixture_ver_needs_new>")
    target_sources(jplcz_microlinker_tests PRIVATE test_versions.cpp)

    # Initializer order: init_top -> init_mid, init_base; init_mid -> init_base. execstack asks for an executable
    # stack.
    _microlinker_fixture(init_base init_base.cpp .)
    _microlinker_fixture(init_mid init_mid.cpp .)
    _microlinker_fixture(init_top init_top.cpp .)
    target_link_libraries(jplcz_microlinker_fixture_init_mid PRIVATE jplcz_microlinker_fixture_init_base)
    target_link_libraries(jplcz_microlinker_fixture_init_top PRIVATE
        jplcz_microlinker_fixture_init_mid jplcz_microlinker_fixture_init_base)
    foreach(initialized init_mid init_top)
        target_link_options(jplcz_microlinker_fixture_${initialized} PRIVATE
            "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    endforeach()
    _microlinker_fixture(execstack execstack.cpp .)
    target_link_options(jplcz_microlinker_fixture_execstack PRIVATE "LINKER:-z,execstack")
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_INIT_TOP="$<TARGET_FILE:jplcz_microlinker_fixture_init_top>"
        MICROLINKER_FIXTURE_INIT_BASE="$<TARGET_FILE:jplcz_microlinker_fixture_init_base>"
        MICROLINKER_FIXTURE_EXECSTACK="$<TARGET_FILE:jplcz_microlinker_fixture_execstack>")
    target_sources(jplcz_microlinker_tests PRIVATE test_lifecycle.cpp)

    # Thread-local storage: tls_user -> tls_lib (every access model); tls_dyn (general dynamic only).
    _microlinker_fixture(tls_lib tls_lib.cpp .)
    _microlinker_fixture(tls_user tls_user.cpp .)
    _microlinker_fixture(tls_dyn tls_dyn.cpp .)
    target_link_libraries(jplcz_microlinker_fixture_tls_user PRIVATE jplcz_microlinker_fixture_tls_lib)
    target_link_options(jplcz_microlinker_fixture_tls_user PRIVATE
        "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_TLS_LIB="$<TARGET_FILE:jplcz_microlinker_fixture_tls_lib>"
        MICROLINKER_FIXTURE_TLS_USER="$<TARGET_FILE:jplcz_microlinker_fixture_tls_user>"
        MICROLINKER_FIXTURE_TLS_DYN="$<TARGET_FILE:jplcz_microlinker_fixture_tls_dyn>")
    # Object lifetime and scopes (test_lifetime.cpp): scope_a and scope_b both define scope_which; scope_user
    # references it without needing either; next_top -> scope_a, scope_b; deep_user -> scope_b; nodelete and
    # noopen carry DF_1_NODELETE and DF_1_NOOPEN.
    foreach(name scope_a scope_b scope_user next_top deep_user nodelete noopen)
        _microlinker_fixture(${name} ${name}.cpp .)
    endforeach()
    target_link_libraries(jplcz_microlinker_fixture_next_top PRIVATE
        jplcz_microlinker_fixture_scope_a jplcz_microlinker_fixture_scope_b)
    # It uses nothing from either: keep the DT_NEEDED entries the toolchain's default --as-needed would drop.
    target_link_options(jplcz_microlinker_fixture_next_top PRIVATE "LINKER:--no-as-needed")
    target_link_libraries(jplcz_microlinker_fixture_deep_user PRIVATE jplcz_microlinker_fixture_scope_b)
    foreach(name next_top deep_user)
        target_link_options(jplcz_microlinker_fixture_${name} PRIVATE
            "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    endforeach()
    # Saved symbol bindings (test_binding_cache.cpp) are of files with a build ID.
    foreach(name scope_a scope_b scope_user)
        target_link_options(jplcz_microlinker_fixture_${name} PRIVATE "LINKER:--build-id")
    endforeach()
    target_link_options(jplcz_microlinker_fixture_nodelete PRIVATE "LINKER:-z,nodelete")
    target_link_options(jplcz_microlinker_fixture_noopen PRIVATE "LINKER:-z,nodlopen")
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_SCOPE_A="$<TARGET_FILE:jplcz_microlinker_fixture_scope_a>"
        MICROLINKER_FIXTURE_SCOPE_B="$<TARGET_FILE:jplcz_microlinker_fixture_scope_b>"
        MICROLINKER_FIXTURE_SCOPE_USER="$<TARGET_FILE:jplcz_microlinker_fixture_scope_user>"
        MICROLINKER_FIXTURE_NEXT_TOP="$<TARGET_FILE:jplcz_microlinker_fixture_next_top>"
        MICROLINKER_FIXTURE_DEEP_USER="$<TARGET_FILE:jplcz_microlinker_fixture_deep_user>"
        MICROLINKER_FIXTURE_NODELETE="$<TARGET_FILE:jplcz_microlinker_fixture_nodelete>"
        MICROLINKER_FIXTURE_NOOPEN="$<TARGET_FILE:jplcz_microlinker_fixture_noopen>")
    target_sources(jplcz_microlinker_tests PRIVATE test_lifetime.cpp test_namespaces.cpp test_binding_cache.cpp
        test_audit.cpp test_image_signature.cpp)
    set_source_files_properties(test_lifetime.cpp PROPERTIES COMPILE_OPTIONS
        "$<$<CXX_COMPILER_ID:Clang>:-Wno-unsafe-buffer-usage>") # walks program headers through their raw address

    # Lazy binding (test_lazy.cpp): lazy_user -> lazy_lib, calls through its PLT, linked for lazy binding so the
    # PLT GOT stays outside RELRO; it also references scope_which and the undefined lazy_nowhere.
    foreach(name lazy_lib lazy_user)
        _microlinker_fixture(${name} ${name}.cpp .)
    endforeach()
    target_link_libraries(jplcz_microlinker_fixture_lazy_user PRIVATE jplcz_microlinker_fixture_lazy_lib)
    target_compile_options(jplcz_microlinker_fixture_lazy_user PRIVATE -fplt)
    target_link_options(jplcz_microlinker_fixture_lazy_user PRIVATE
        "LINKER:-z,lazy" "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_LAZY_USER="$<TARGET_FILE:jplcz_microlinker_fixture_lazy_user>")
    target_sources(jplcz_microlinker_tests PRIVATE test_lazy.cpp test_library_service.cpp test_image_registration.cpp test_dlinfo.cpp test_phdr_readers.cpp test_open_from.cpp test_secure.cpp test_filters.cpp test_preload.cpp)

    # Filters (test_filters.cpp): filter.cpp as a standard and an auxiliary filter of filtee, and of a filtee that
    # does not exist; filter_user -> filter_std.
    _microlinker_fixture(filtee filtee.cpp .)
    foreach(kind std aux std_missing aux_missing)
        _microlinker_fixture(filter_${kind} filter.cpp .)
        target_link_options(jplcz_microlinker_fixture_filter_${kind} PRIVATE
            "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    endforeach()
    target_link_options(jplcz_microlinker_fixture_filter_std PRIVATE "LINKER:--filter=libmicrolinker_filtee.so")
    target_link_options(jplcz_microlinker_fixture_filter_aux PRIVATE "LINKER:--auxiliary=libmicrolinker_filtee.so")
    target_link_options(jplcz_microlinker_fixture_filter_std_missing PRIVATE
        "LINKER:--filter=libmicrolinker_nowhere.so")
    target_link_options(jplcz_microlinker_fixture_filter_aux_missing PRIVATE
        "LINKER:--auxiliary=libmicrolinker_nowhere.so")
    foreach(kind std aux)
        add_dependencies(jplcz_microlinker_fixture_filter_${kind} jplcz_microlinker_fixture_filtee)
    endforeach()
    _microlinker_fixture(filter_user filter_user.cpp .)
    target_link_libraries(jplcz_microlinker_fixture_filter_user PRIVATE jplcz_microlinker_fixture_filter_std)
    target_link_options(jplcz_microlinker_fixture_filter_user PRIVATE
        "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_FILTER_STD="$<TARGET_FILE:jplcz_microlinker_fixture_filter_std>"
        MICROLINKER_FIXTURE_FILTER_AUX="$<TARGET_FILE:jplcz_microlinker_fixture_filter_aux>"
        MICROLINKER_FIXTURE_FILTER_STD_MISSING="$<TARGET_FILE:jplcz_microlinker_fixture_filter_std_missing>"
        MICROLINKER_FIXTURE_FILTER_AUX_MISSING="$<TARGET_FILE:jplcz_microlinker_fixture_filter_aux_missing>"
        MICROLINKER_FIXTURE_FILTER_USER="$<TARGET_FILE:jplcz_microlinker_fixture_filter_user>")
    set_source_files_properties(test_lazy.cpp PROPERTIES COMPILE_OPTIONS
        "$<$<CXX_COMPILER_ID:Clang>:-Wno-unsafe-buffer-usage-in-libc-call>") # EXPECT_EXIT expands to fprintf

    # Remaining relocations: IFUNC symbols and IRELATIVE (ifunc_user -> ifunc_lib); COPY (copy_exe -> copy_lib),
    # where copy_exe is a position-independent executable that reaches copy_lib's data directly.
    _microlinker_fixture(ifunc_lib ifunc_lib.cpp .)
    _microlinker_fixture(ifunc_user ifunc_user.cpp .)
    target_link_libraries(jplcz_microlinker_fixture_ifunc_user PRIVATE jplcz_microlinker_fixture_ifunc_lib)
    target_link_options(jplcz_microlinker_fixture_ifunc_user PRIVATE
        "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    # textrel stores a pointer in .text: DT_TEXTREL.
    _microlinker_fixture(textrel textrel.cpp .)
    target_link_options(jplcz_microlinker_fixture_textrel PRIVATE "LINKER:-z,notext")
    _microlinker_fixture(copy_lib copy_lib.cpp .)
    add_executable(jplcz_microlinker_fixture_copy_exe fixtures/copy_exe.cpp)
    set_target_properties(jplcz_microlinker_fixture_copy_exe PROPERTIES
        OUTPUT_NAME "microlinker_copy_exe" RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        POSITION_INDEPENDENT_CODE ON SKIP_BUILD_RPATH ON)
    target_compile_options(jplcz_microlinker_fixture_copy_exe PRIVATE
        -O1 -fno-exceptions -fno-rtti -fno-stack-protector -fno-builtin
        $<$<CXX_COMPILER_ID:Clang>:-fdirect-access-external-data>)
    target_link_options(jplcz_microlinker_fixture_copy_exe PRIVATE
        -pie -nostdlib "LINKER:-e,copy_exe_read" "LINKER:--export-dynamic" "LINKER:--enable-new-dtags"
        "LINKER:-rpath,\$ORIGIN")
    target_link_libraries(jplcz_microlinker_fixture_copy_exe PRIVATE jplcz_microlinker_fixture_copy_lib)
    add_dependencies(jplcz_microlinker_tests jplcz_microlinker_fixture_copy_exe)
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_IFUNC_LIB="$<TARGET_FILE:jplcz_microlinker_fixture_ifunc_lib>"
        MICROLINKER_FIXTURE_IFUNC_USER="$<TARGET_FILE:jplcz_microlinker_fixture_ifunc_user>"
        MICROLINKER_FIXTURE_COPY_EXE="$<TARGET_FILE:jplcz_microlinker_fixture_copy_exe>"
        MICROLINKER_FIXTURE_TEXTREL="$<TARGET_FILE:jplcz_microlinker_fixture_textrel>")
    # Shared RELRO: relro_big has RELRO pages to share and a build ID.
    _microlinker_fixture(relro_big relro_big.cpp .)
    target_link_options(jplcz_microlinker_fixture_relro_big PRIVATE "LINKER:--build-id")
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_RELRO_BIG="$<TARGET_FILE:jplcz_microlinker_fixture_relro_big>")
    target_sources(jplcz_microlinker_tests PRIVATE test_shared_relro.cpp)

    # DT_PREINIT_ARRAY: preinit_exe (a PIE with a preinit array) -> preinit_lib.
    _microlinker_fixture(preinit_lib preinit_lib.cpp .)
    add_executable(jplcz_microlinker_fixture_preinit_exe fixtures/preinit_exe.cpp)
    set_target_properties(jplcz_microlinker_fixture_preinit_exe PROPERTIES
        OUTPUT_NAME "microlinker_preinit_exe" RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        POSITION_INDEPENDENT_CODE ON SKIP_BUILD_RPATH ON)
    target_compile_options(jplcz_microlinker_fixture_preinit_exe PRIVATE
        -O1 -fno-exceptions -fno-rtti -fno-stack-protector -fno-builtin)
    target_link_options(jplcz_microlinker_fixture_preinit_exe PRIVATE
        -pie -nostdlib "LINKER:-e,preinit_exe_main" "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN")
    target_link_libraries(jplcz_microlinker_fixture_preinit_exe PRIVATE jplcz_microlinker_fixture_preinit_lib)
    add_dependencies(jplcz_microlinker_tests jplcz_microlinker_fixture_preinit_exe)
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_PREINIT_EXE="$<TARGET_FILE:jplcz_microlinker_fixture_preinit_exe>"
        MICROLINKER_FIXTURE_PREINIT_LIB="$<TARGET_FILE:jplcz_microlinker_fixture_preinit_lib>")
    target_sources(jplcz_microlinker_tests PRIVATE test_relocations.cpp test_preinit.cpp)
    set_source_files_properties(test_relocations.cpp PROPERTIES COMPILE_OPTIONS
        "$<$<CXX_COMPILER_ID:Clang>:-Wno-unsafe-buffer-usage>") # reads the copied data through its raw address

    # tls_dyn again, reaching TLS through descriptors: only AArch64 uses them by default.
    block()
        include(CheckCXXCompilerFlag)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i.86|x86|arm.*)$")
            set(_tls_desc_flag -mtls-dialect=gnu2)
        else()
            set(_tls_desc_flag -mtls-dialect=desc)
        endif()
        check_cxx_compiler_flag(${_tls_desc_flag} JPLCZ_MICROLINKER_HAVE_TLS_DESC_DIALECT)
        if(JPLCZ_MICROLINKER_HAVE_TLS_DESC_DIALECT)
            _microlinker_fixture(tls_dyn_desc tls_dyn.cpp .)
            target_compile_options(jplcz_microlinker_fixture_tls_dyn_desc PRIVATE ${_tls_desc_flag})
            target_compile_definitions(jplcz_microlinker_tests PRIVATE
                MICROLINKER_FIXTURE_TLS_DYN_DESC="$<TARGET_FILE:jplcz_microlinker_fixture_tls_dyn_desc>")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^arm")
            # Clang has no TLS descriptors on Arm (nor lld): GNU g++ and ld build this one fixture, if present.
            find_program(JPLCZ_MICROLINKER_ARM_GNU_CXX arm-linux-gnueabihf-g++)
            if(JPLCZ_MICROLINKER_ARM_GNU_CXX)
                set(_tls_desc_so "${CMAKE_CURRENT_BINARY_DIR}/libmicrolinker_tls_dyn_desc.so")
                add_custom_command(OUTPUT "${_tls_desc_so}"
                    COMMAND "${JPLCZ_MICROLINKER_ARM_GNU_CXX}" -shared -fPIC -O1 -mtls-dialect=gnu2 -nostdlib
                        -fno-exceptions -fno-rtti -fno-stack-protector -fno-builtin
                        "-I$<JOIN:${_reloco_includes},;-I>"
                        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_dyn.cpp" -o "${_tls_desc_so}"
                        "-Wl,-soname,libmicrolinker_tls_dyn_desc.so"
                    DEPENDS fixtures/tls_dyn.cpp fixtures/fixture.hpp COMMAND_EXPAND_LISTS VERBATIM)
                add_custom_target(jplcz_microlinker_fixture_tls_dyn_desc DEPENDS "${_tls_desc_so}")
                add_dependencies(jplcz_microlinker_tests jplcz_microlinker_fixture_tls_dyn_desc)
                target_compile_definitions(jplcz_microlinker_tests PRIVATE
                    MICROLINKER_FIXTURE_TLS_DYN_DESC="${_tls_desc_so}")
            endif()
        endif()
    endblock()
    target_sources(jplcz_microlinker_tests PRIVATE test_tls.cpp)
    set_source_files_properties(test_tls.cpp PROPERTIES COMPILE_OPTIONS
        "$<$<CXX_COMPILER_ID:Clang>:-Wno-unsafe-buffer-usage>") # a raw thread stack for clone()
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_TOP="$<TARGET_FILE:jplcz_microlinker_fixture_top>"
        MICROLINKER_FIXTURE_INIT_HOOK="$<TARGET_FILE:jplcz_microlinker_fixture_init_hook>"
        MICROLINKER_FIXTURE_DEPS_DIR="$<TARGET_FILE_DIR:jplcz_microlinker_fixture_dep_a>"
        MICROLINKER_FIXTURE_UNDEFINED_STRONG="$<TARGET_FILE:jplcz_microlinker_fixture_undefined_strong>"
        MICROLINKER_FIXTURE_NEEDS_MISSING="$<TARGET_FILE:jplcz_microlinker_fixture_needs_missing>")
    target_sources(jplcz_microlinker_tests PRIVATE test_loader.cpp)
    target_compile_definitions(jplcz_microlinker_tests PRIVATE
        MICROLINKER_FIXTURE_GNU="$<TARGET_FILE:jplcz_microlinker_fixture_gnu>"
        MICROLINKER_FIXTURE_SYSV="$<TARGET_FILE:jplcz_microlinker_fixture_sysv>")
endif()

gtest_discover_tests(jplcz_microlinker_tests)

# microlinker-ld.so end to end: ldso_program, a PIE without libc whose PT_INTERP is the built loader, needs
# ldso_dep and the loader itself (for microlinker_rtld_interface). It exits 0, or with the number of the check that
# failed (see the fixture). Run as the interpreter, run through the loader directly, with a preload, bind-now.
if(TARGET jplcz_microlinker_ldso)
    set(_ldso_dir "${CMAKE_CURRENT_BINARY_DIR}/ldso")
    set(_ldso_arm_flags "")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^arm")
        set(_ldso_arm_flags -marm) # the exit system call needs r7, Thumb's frame pointer
    endif()
    foreach(lib ldso_dep ldso_preload ldso_audit)
        add_library(jplcz_microlinker_fixture_${lib} SHARED fixtures/${lib}.cpp)
        set_target_properties(jplcz_microlinker_fixture_${lib} PROPERTIES
            OUTPUT_NAME "microlinker_${lib}" LIBRARY_OUTPUT_DIRECTORY "${_ldso_dir}" SKIP_BUILD_RPATH ON)
        target_compile_options(jplcz_microlinker_fixture_${lib} PRIVATE
            -O1 -fPIC -fno-exceptions -fno-rtti -fno-stack-protector -fno-builtin)
        target_link_options(jplcz_microlinker_fixture_${lib} PRIVATE -nostdlib
            "LINKER:--build-id" "LINKER:-soname,libmicrolinker_${lib}.so")
    endforeach()
    add_executable(jplcz_microlinker_fixture_ldso_program fixtures/ldso_program.cpp)
    set_target_properties(jplcz_microlinker_fixture_ldso_program PROPERTIES
        OUTPUT_NAME "microlinker_ldso_program" RUNTIME_OUTPUT_DIRECTORY "${_ldso_dir}"
        POSITION_INDEPENDENT_CODE ON SKIP_BUILD_RPATH ON)
    target_include_directories(jplcz_microlinker_fixture_ldso_program PRIVATE "${PROJECT_SOURCE_DIR}/include")
    target_compile_options(jplcz_microlinker_fixture_ldso_program PRIVATE
        -O1 -fno-exceptions -fno-rtti -fno-stack-protector -fno-builtin ${_ldso_arm_flags})
    target_link_options(jplcz_microlinker_fixture_ldso_program PRIVATE
        -pie -nostdlib "LINKER:--build-id" "LINKER:-e,_start" "LINKER:--enable-new-dtags" "LINKER:-rpath,\$ORIGIN"
        "LINKER:--dynamic-linker=$<TARGET_FILE:jplcz_microlinker_ldso>")
    target_link_libraries(jplcz_microlinker_fixture_ldso_program PRIVATE
        jplcz_microlinker_fixture_ldso_dep jplcz_microlinker_ldso)
    add_dependencies(jplcz_microlinker_tests jplcz_microlinker_fixture_ldso_program
        jplcz_microlinker_fixture_ldso_preload jplcz_microlinker_fixture_ldso_audit)
    target_include_directories(jplcz_microlinker_fixture_ldso_audit PRIVATE "${PROJECT_SOURCE_DIR}/include")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        # As distributions compile by default: its code reads the thread pointer before the program has its TLS.
        target_compile_options(jplcz_microlinker_fixture_ldso_audit PRIVATE -fstack-protector-all)
    endif()

    set(_ldso_program "$<TARGET_FILE:jplcz_microlinker_fixture_ldso_program>")
    set(_ldso_preload "$<TARGET_FILE:jplcz_microlinker_fixture_ldso_preload>")
    # The loader is a shared library to CMake, so the emulator (cross builds) is not added to it by itself.
    # The program is a path, not a target, so ctest does not put the emulator in front of it by itself: without
    # it a cross build would depend on the host's binfmt_misc. qemu-user loads PT_INTERP as the kernel does.
    add_test(NAME Ldso.AsTheInterpreter COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${_ldso_program} one two)
    add_test(NAME Ldso.RunDirectly
        COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:jplcz_microlinker_ldso> ${_ldso_program} one two)
    add_test(NAME Ldso.WithAPreload COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${_ldso_program} one two)
    add_test(NAME Ldso.BindNow COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${_ldso_program} one two)
    add_test(NAME Ldso.WithAnAuditLibrary COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${_ldso_program} one two)
    add_test(NAME Ldso.WithTwoAuditLibrariesBindNow COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${_ldso_program} one two)
    add_test(NAME Ldso.WithBadAuditLibraries COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${_ldso_program} one two)
    set(_ldso_audit "$<TARGET_FILE:jplcz_microlinker_fixture_ldso_audit>")
    add_test(NAME Ldso.SavesBindings COMMAND ${CMAKE_COMMAND} "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
        "-DPROGRAM=${_ldso_program}" "-DDIRECTORY=/tmp/microlinker-bindings-test-$<CONFIG>-${CMAKE_SYSTEM_PROCESSOR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/ldso_bindings.cmake")
    # Variables for the program, not for qemu-user's own host loader: qemu passes QEMU_SET_ENV on.
    if(CMAKE_CROSSCOMPILING_EMULATOR)
        set_tests_properties(Ldso.WithAPreload PROPERTIES ENVIRONMENT
            "QEMU_SET_ENV=LD_PRELOAD=${_ldso_preload},LDSO_EXPECT=99")
        set_tests_properties(Ldso.BindNow PROPERTIES ENVIRONMENT "QEMU_SET_ENV=LD_BIND_NOW=1")
        set_tests_properties(Ldso.WithAnAuditLibrary PROPERTIES ENVIRONMENT
            "QEMU_SET_ENV=LD_AUDIT=${_ldso_audit},LDSO_EXPECT=77")
        set_tests_properties(Ldso.WithTwoAuditLibrariesBindNow PROPERTIES ENVIRONMENT
            "QEMU_SET_ENV=LD_AUDIT=${_ldso_audit}:${_ldso_audit},LDSO_EXPECT=77,LD_BIND_NOW=1")
        set_tests_properties(Ldso.WithBadAuditLibraries PROPERTIES ENVIRONMENT
            "QEMU_SET_ENV=LD_AUDIT=/nowhere.so:${_ldso_preload}")
    else()
        set_tests_properties(Ldso.WithAPreload PROPERTIES ENVIRONMENT "LD_PRELOAD=${_ldso_preload};LDSO_EXPECT=99")
        set_tests_properties(Ldso.BindNow PROPERTIES ENVIRONMENT "LD_BIND_NOW=1")
        set_tests_properties(Ldso.WithAnAuditLibrary PROPERTIES ENVIRONMENT "LD_AUDIT=${_ldso_audit};LDSO_EXPECT=77")
        set_tests_properties(Ldso.WithTwoAuditLibrariesBindNow PROPERTIES ENVIRONMENT
            "LD_AUDIT=${_ldso_audit}:${_ldso_audit};LDSO_EXPECT=77;LD_BIND_NOW=1")
        set_tests_properties(Ldso.WithBadAuditLibraries PROPERTIES ENVIRONMENT
            "LD_AUDIT=/nowhere.so:${_ldso_preload}")
    endif()
endif()

# README design point 2, enforced: the core, the Linux backend (raw system calls) and the loader runtime link with
# no libc, libstdc++ or libgcc.
add_library(jplcz_microlinker_freestanding_check SHARED freestanding_check.cpp)
target_link_libraries(jplcz_microlinker_freestanding_check PRIVATE
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,jplcz_microlinker>" "$<LINK_LIBRARY:WHOLE_ARCHIVE,jplcz_microlinker_os_linux>"
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,jplcz_microlinker_runtime>")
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

# README design point 12, enforced on the generated code for every target.
find_program(JPLCZ_MICROLINKER_OBJDUMP NAMES llvm-objdump-24 llvm-objdump ${CMAKE_OBJDUMP})
if(JPLCZ_MICROLINKER_OBJDUMP)
    set(_no_simd_archives "$<TARGET_FILE:jplcz_microlinker>" "$<TARGET_FILE:jplcz_microlinker_runtime>")
    if(TARGET jplcz_microlinker_os_linux)
        list(APPEND _no_simd_archives "$<TARGET_FILE:jplcz_microlinker_os_linux>")
    endif()
    add_test(NAME jplcz_microlinker_no_simd
             COMMAND "${CMAKE_COMMAND}" "-DOBJDUMP=${JPLCZ_MICROLINKER_OBJDUMP}" "-DARCH=${JPLCZ_MICROLINKER_ARCH}"
                     "-DARCHIVES=${_no_simd_archives}" -P "${CMAKE_CURRENT_SOURCE_DIR}/check_no_simd.cmake")
else()
    message(WARNING "microlinker: no objdump found; the no-SIMD check is skipped")
endif()

# Only MICROLINKER_RTLD_ABI symbols are exported, and only from the dynamic loader itself: in this build, none.
find_program(JPLCZ_MICROLINKER_READELF NAMES llvm-readelf-24 llvm-readelf ${CMAKE_READELF} readelf)
if(JPLCZ_MICROLINKER_READELF)
    set(_export_archives "$<TARGET_FILE:jplcz_microlinker>" "$<TARGET_FILE:jplcz_microlinker_runtime>")
    if(TARGET jplcz_microlinker_os_linux)
        list(APPEND _export_archives "$<TARGET_FILE:jplcz_microlinker_os_linux>")
    endif()
    add_test(NAME jplcz_microlinker_no_exports
             COMMAND "${CMAKE_COMMAND}" "-DREADELF=${JPLCZ_MICROLINKER_READELF}" "-DARCHIVES=${_export_archives}"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/check_no_exports.cmake")
else()
    message(WARNING "microlinker: no readelf found; the export check is skipped")
endif()

# The ELF fuzz target (fuzz/fuzz_elf.cpp) replayed over the fixtures and deterministic mutations of them: a
# regression test in every configuration with the Linux backend (which the fixtures need, and which it reports through). Fuzzing proper is the `fuzz` preset (JPLCZ_MICROLINKER_BUILD_FUZZERS).
if(TARGET jplcz_microlinker_fixture_gnu)
    add_executable(jplcz_microlinker_fuzz_elf_replay
        "${PROJECT_SOURCE_DIR}/fuzz/fuzz_elf.cpp" "${PROJECT_SOURCE_DIR}/fuzz/fuzz_replay.cpp")
    set_target_properties(jplcz_microlinker_fuzz_elf_replay PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(jplcz_microlinker_fuzz_elf_replay
        PRIVATE jplcz_microlinker jplcz_microlinker_os_linux jplcz_microlinker_warnings)
    set(_fuzz_seeds)
    foreach(_seed gnu sysv top tls_lib next_top filter_std textrel init_hook)
        list(APPEND _fuzz_seeds "$<TARGET_FILE:jplcz_microlinker_fixture_${_seed}>")
    endforeach()
    if(TARGET jplcz_microlinker_ldso)
        list(APPEND _fuzz_seeds "$<TARGET_FILE:jplcz_microlinker_ldso>"
                                "$<TARGET_FILE:jplcz_microlinker_fixture_ldso_program>")
    endif()
    set(_fuzz_mutations 300)
    if(CMAKE_CROSSCOMPILING)
        set(_fuzz_mutations 60) # under the emulator; the native configurations run the full set
    endif()
    add_test(NAME Fuzz.ElfReplay
             COMMAND jplcz_microlinker_fuzz_elf_replay --mutations ${_fuzz_mutations} ${_fuzz_seeds})

    # The same for search paths and signatures, which are small: more mutations of each.
    add_executable(jplcz_microlinker_fuzz_names_replay
        "${PROJECT_SOURCE_DIR}/fuzz/fuzz_names.cpp" "${PROJECT_SOURCE_DIR}/fuzz/fuzz_replay.cpp")
    set_target_properties(jplcz_microlinker_fuzz_names_replay PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(jplcz_microlinker_fuzz_names_replay
        PRIVATE jplcz_microlinker jplcz_microlinker_os_linux jplcz_microlinker_warnings)
    file(GLOB _fuzz_seeds CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/fuzz/corpus/names/*")
    add_test(NAME Fuzz.NamesReplay COMMAND jplcz_microlinker_fuzz_names_replay --mutations 5000 ${_fuzz_seeds})
endif()
