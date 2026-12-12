# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

# The loader runtime, everything the loader would otherwise take from libc or libgcc:
#   - string functions compilers emit calls to (memcpy, memset, ...) and the loader's C ABI entry points need
#     (strlen, strcmp, ...), from vendored FreeBSD libc sources (third_party/freebsd);
#   - integer compiler support routines (__popcountdi2, __udivdi3, __aeabi_uldivmod, ...), from vendored
#     compiler-rt builtins (third_party/llvm-project/compiler-rt).
# Both are compiled against the target's own C headers, which are a build requirement (nothing from the target's
# libc is linked); only FreeBSD-specific names come from third_party/freebsd/compat.
#
# Provides:
#   jplcz_microlinker_no_simd_flags(<var> <lang>)   compiler flags that keep code off vector and FP registers
#   jplcz_microlinker_loader_code_flags(<var> <lang>) the above plus -fno-stack-protector, for all loader code
#   jplcz_microlinker_string_sources(<var> <arch>)   vendored string sources for an architecture
#   jplcz_microlinker_builtins_sources(<var> <arch>) vendored compiler-rt builtins for an architecture
#   jplcz_microlinker_string_configure(<target>)     build settings for the string sources
#   jplcz_microlinker_builtins_configure(<target>)   build settings for the builtins
#   jplcz_microlinker_runtime                      STATIC library for the host architecture

include_guard(GLOBAL)


set(_jplcz_microlinker_freebsd "${PROJECT_SOURCE_DIR}/third_party/freebsd")
set(_jplcz_microlinker_compiler_rt "${PROJECT_SOURCE_DIR}/third_party/llvm-project/compiler-rt")

# Loader code must not touch vector or floating-point registers: lazy-binding trampolines then never have to save
# them (on x86-64 they carry FP arguments), and the loader stays usable where the FPU is disabled.
#
# Each candidate is accepted only if the target's standard headers still compile with it: Clang's x86
# -mgeneral-regs-only also removes x87, which breaks libstdc++'s long double overloads, so x86 falls back to
# -mno-sse -mno-mmx there.
function(jplcz_microlinker_no_simd_flags out_var lang)
    if(DEFINED JPLCZ_MICROLINKER_NO_SIMD_FLAGS_${lang})
        set(${out_var} "${JPLCZ_MICROLINKER_NO_SIMD_FLAGS_${lang}}" PARENT_SCOPE)
        return()
    endif()
    include(CheckSourceCompiles)
    if(lang STREQUAL "C")
        set(probe_source "#include <stdlib.h>\n#include <string.h>\nint main(void) { return abs(0); }\n")
    else()
        set(probe_source "#include <atomic>\n#include <bit>\n#include <cstdlib>\n#include <cstring>\n#include <type_traits>\nint main() { std::atomic<unsigned> a{0}; return std::abs(static_cast<int>(a.load())); }\n")
    endif()
    set(flags "")
    foreach(candidate "-mgeneral-regs-only" "-mno-sse -mno-mmx")
        string(MAKE_C_IDENTIFIER "JPLCZ_MICROLINKER_${lang}_NO_SIMD_${candidate}" probe)
        set(CMAKE_REQUIRED_FLAGS "${candidate}")
        check_source_compiles(${lang} "${probe_source}" ${probe})
        unset(CMAKE_REQUIRED_FLAGS)
        if(${probe})
            separate_arguments(flags UNIX_COMMAND "${candidate}")
            break()
        endif()
    endforeach()
    string(MAKE_C_IDENTIFIER "JPLCZ_MICROLINKER_${lang}_HAS_NO_IMPLICIT_FLOAT" probe)
    set(CMAKE_REQUIRED_FLAGS "-mno-implicit-float")
    check_source_compiles(${lang} "${probe_source}" ${probe})
    unset(CMAKE_REQUIRED_FLAGS)
    if(${probe})
        list(APPEND flags -mno-implicit-float)
    endif()
    if(flags STREQUAL "")
        message(WARNING "microlinker: no flag keeps ${lang} code off SIMD registers with this compiler")
    endif()
    set(JPLCZ_MICROLINKER_NO_SIMD_FLAGS_${lang} "${flags}" CACHE INTERNAL "")
    set(${out_var} "${flags}" PARENT_SCOPE)
endfunction()

# Flags every part of the loader is built with: no SIMD or FP registers, and no stack protector, whose canary
# lives in the thread control block that does not exist until the loader has installed the thread pointer.
function(jplcz_microlinker_loader_code_flags out_var lang)
    jplcz_microlinker_no_simd_flags(flags ${lang})
    list(APPEND flags -fno-stack-protector)
    # AArch64 compilers call libgcc's out-of-line atomics (__aarch64_cas4_acq, ...) by default, which the loader
    # cannot link: atomics are emitted inline instead.
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)")
        list(APPEND flags -mno-outline-atomics)
    endif()
    set(${out_var} "${flags}" PARENT_SCOPE)
endfunction()

# Normalizes a processor name to microlinker's architecture names.
function(jplcz_microlinker_arch_name out_var processor)
    string(TOLOWER "${processor}" p)
    if(p MATCHES "^(x86_64|amd64)$")
        set(arch x86_64)
    elseif(p MATCHES "^(i[3-6]86|x86)$")
        set(arch x86)
    elseif(p MATCHES "^(aarch64|arm64)")
        set(arch aarch64)
    elseif(p MATCHES "^arm")
        set(arch arm)
    elseif(p MATCHES "^riscv64")
        set(arch riscv64)
    elseif(p MATCHES "^riscv32")
        set(arch riscv32)
    else()
        message(FATAL_ERROR "microlinker: unsupported processor '${processor}'")
    endif()
    set(${out_var} ${arch} PARENT_SCOPE)
endfunction()

function(jplcz_microlinker_string_sources out_var arch)
    set(generic memcpy memmove memset memcmp memchr strlen strnlen strcmp strncmp strchr strchrnul strrchr
        strlcpy strlcat strspn strcspn)
    # Scalar assembly that replaces the generic C version (see third_party/freebsd/README.md for what is left out).
    if(arch STREQUAL "x86_64")
        set(asm_dir amd64)
        set(asm memcpy memmove memset)
    elseif(arch STREQUAL "x86")
        set(asm_dir i386)
        set(asm memcpy memmove)
    elseif(arch STREQUAL "riscv64")
        set(asm_dir riscv)
        set(asm memcpy memset memchr strlen strchrnul strrchr)
    else()
        set(asm_dir "")
        set(asm "")
    endif()
    set(sources "")
    foreach(fn IN LISTS generic)
        if(fn IN_LIST asm)
            list(APPEND sources "${_jplcz_microlinker_freebsd}/lib/libc/${asm_dir}/string/${fn}.S")
        else()
            list(APPEND sources "${_jplcz_microlinker_freebsd}/lib/libc/string/${fn}.c")
        endif()
    endforeach()
    set(${out_var} "${sources}" PARENT_SCOPE)
endfunction()

# Integer compiler support routines (no floating point: the loader has none). The 128-bit ("ti") ones compile
# to nothing on 32-bit targets. ARM adds the EABI entry points that are not plain aliases of the generic ones.
function(jplcz_microlinker_builtins_sources out_var arch)
    set(generic popcountsi2 popcountdi2 popcountti2 clzsi2 clzdi2 clzti2 ctzsi2 ctzdi2 ctzti2 ffssi2 ffsdi2
        ffsti2 bswapsi2 bswapdi2 ashldi3 ashrdi3 lshrdi3 ashlti3 ashrti3 lshrti3 muldi3 multi3 mulosi4 mulodi4
        muloti4 divsi3 modsi3 udivsi3 umodsi3 divmodsi4 udivmodsi4 divdi3 moddi3 divmoddi4 udivdi3 umoddi3
        udivmoddi4 divti3 modti3 divmodti4 udivti3 umodti3 udivmodti4 cmpdi2 ucmpdi2 cmpti2 ucmpti2 negdi2
        negti2 int_util)
    set(sources "")
    foreach(fn IN LISTS generic)
        list(APPEND sources "${_jplcz_microlinker_compiler_rt}/lib/builtins/${fn}.c")
    endforeach()
    if(arch STREQUAL "arm")
        foreach(fn aeabi_idivmod aeabi_uidivmod aeabi_ldivmod aeabi_uldivmod aeabi_memcpy aeabi_memmove
                   aeabi_memset aeabi_memcmp)
            list(APPEND sources "${_jplcz_microlinker_compiler_rt}/lib/builtins/arm/${fn}.S")
        endforeach()
    endif()
    set(${out_var} "${sources}" PARENT_SCOPE)
endfunction()

# Settings shared by all vendored runtime code: freestanding, hidden, PIC, no SIMD/FP, no stack protector.
function(_jplcz_microlinker_runtime_common target)
    jplcz_microlinker_loader_code_flags(loader_flags C)
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_EXTENSIONS ON POSITION_INDEPENDENT_CODE ON
                                               C_VISIBILITY_PRESET hidden)
    target_compile_options(${target} PRIVATE
        # Vendored code: built as upstream wrote it, not held to microlinker's warning set.
        -w
        # These functions are the implementation, so the compiler must not turn their loops back into calls to
        # themselves, nor fortify them.
        $<$<COMPILE_LANGUAGE:C>:-ffreestanding -fno-builtin -fno-strict-aliasing -U_FORTIFY_SOURCE>
        $<$<AND:$<COMPILE_LANGUAGE:C>,$<C_COMPILER_ID:GNU>>:-fno-tree-loop-distribute-patterns>
        $<$<COMPILE_LANGUAGE:C>:${loader_flags}>)
endfunction()

function(jplcz_microlinker_string_configure target)
    _jplcz_microlinker_runtime_common(${target})
    set(compat_header "${_jplcz_microlinker_freebsd}/compat/freebsd_compat.h")
    target_include_directories(${target} PRIVATE "${_jplcz_microlinker_freebsd}/compat")
    target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:C>:SHELL:-include ${compat_header}>")
    # Weak aliases the upstream assembly defines outside ENTRY; compat <machine/asm.h> hides the one named here.
    set(riscv "${_jplcz_microlinker_freebsd}/lib/libc/riscv/string")
    set_property(SOURCE "${riscv}/strchrnul.S" TARGET_DIRECTORY ${target}
                 APPEND PROPERTY COMPILE_DEFINITIONS MICROLINKER_HIDDEN_ALIAS=strchrnul)
    set_property(SOURCE "${riscv}/strrchr.S" TARGET_DIRECTORY ${target}
                 APPEND PROPERTY COMPILE_DEFINITIONS MICROLINKER_HIDDEN_ALIAS=rindex)
endfunction()

function(jplcz_microlinker_builtins_configure target)
    _jplcz_microlinker_runtime_common(${target})
    # compiler-rt's assembly marks its symbols hidden only when asked to.
    target_compile_definitions(${target} PRIVATE VISIBILITY_HIDDEN)
endfunction()

enable_language(C)
enable_language(ASM)

jplcz_microlinker_arch_name(JPLCZ_MICROLINKER_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
jplcz_microlinker_string_sources(_jplcz_microlinker_string_sources ${JPLCZ_MICROLINKER_ARCH})
jplcz_microlinker_builtins_sources(_jplcz_microlinker_builtins_sources ${JPLCZ_MICROLINKER_ARCH})

add_library(jplcz_microlinker_runtime_string OBJECT ${_jplcz_microlinker_string_sources})
jplcz_microlinker_string_configure(jplcz_microlinker_runtime_string)
add_library(jplcz_microlinker_runtime_builtins OBJECT ${_jplcz_microlinker_builtins_sources})
jplcz_microlinker_builtins_configure(jplcz_microlinker_runtime_builtins)

add_library(jplcz_microlinker_runtime STATIC $<TARGET_OBJECTS:jplcz_microlinker_runtime_string>
                                             $<TARGET_OBJECTS:jplcz_microlinker_runtime_builtins>)
add_library(jplcz_microlinker::runtime ALIAS jplcz_microlinker_runtime)
set_target_properties(jplcz_microlinker_runtime PROPERTIES LINKER_LANGUAGE C)
