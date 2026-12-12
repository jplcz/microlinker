// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file config.hpp
 * @brief Toolchain gate and version of jplcz_microlinker.
 *
 * The loader uses GNU attributes, `__builtin_*` intrinsics and GNU/LLVM assembler syntax, so only GCC and
 * Clang can build it. C++20 is the language floor.
 */

#if !defined(__GNUC__) && !defined(__clang__)
#error "jplcz_microlinker supports only GCC and Clang"
#endif

#if __cplusplus < 202002L
#error "jplcz_microlinker requires C++20"
#endif

#define MICROLINKER_VERSION_MAJOR 0
#define MICROLINKER_VERSION_MINOR 1
#define MICROLINKER_VERSION_PATCH 0

// Addresses, words and sizes of the loaded images are `unsigned long`: the native word of every ELF platform
// (LP64 and ILP32). An image is only ever loaded and relocated by a loader of its own class, so nothing is widened
// to 64 bits and masked back. A data model where `unsigned long` is narrower than a pointer (LLP64) is refused.
static_assert(sizeof(unsigned long) == sizeof(void *), "jplcz_microlinker needs unsigned long to be pointer-sized");

/**
 * @brief Marks one of the loader's exported symbols (`_r_debug`, `__tls_get_addr`, the `rtld_abi.h` entry points).
 *
 * Everything in the loader is built with hidden visibility; a symbol is exported only by this marker. It exports
 * only when building the dynamic loader itself (`MICROLINKER_BUILDING_RTLD`): a program or test that embeds the
 * loader keeps every symbol hidden, so it never interposes on the system's dynamic loader.
 */
#if defined(MICROLINKER_BUILDING_RTLD)
#define MICROLINKER_RTLD_ABI __attribute__((visibility("default")))
#else
#define MICROLINKER_RTLD_ABI __attribute__((visibility("hidden")))
#endif
