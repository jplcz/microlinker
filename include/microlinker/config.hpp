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
