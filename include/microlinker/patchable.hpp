// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file patchable.hpp
 * @brief `MICROLINKER_PATCHABLE`: a function that `rtld::live_patcher` can replace while the program runs.
 *
 * @code
 * MICROLINKER_PATCHABLE int checksum(const unsigned char *data, unsigned size);
 * @endcode
 *
 * The compiler leaves room before the function and one instruction that does nothing at its beginning. To have that
 * for all functions of a file, compile it with `-fpatchable-function-entry=N,M` instead:
 *
 * | Architecture | N,M | Bytes for each function |
 * |---|---|---|
 * | x86-64 | 22,20 | 22 |
 * | x86 | 14,12 | 14 |
 * | AArch64 | 6,5 | 24 |
 * | Arm | 6,5 | 22 or 24 |
 * | RISC-V 64, with and without compressed instructions | 14,13 and 7,6 | 28 |
 * | RISC-V 32, with and without compressed instructions | 10,9 and 5,4 | 20 |
 *
 * Clang ignores the attribute for 32-bit Arm; `MICROLINKER_HAS_PATCHABLE` is 0 then. The function must be `noinline`
 * as far as its callers are in reach of the optimizer; the macro says so.
 */

#if defined(__arm__) && defined(__clang__)
#define MICROLINKER_HAS_PATCHABLE 0
#define MICROLINKER_PATCHABLE __attribute__((noinline))
#else
#define MICROLINKER_HAS_PATCHABLE 1
#if defined(__x86_64__)
#define MICROLINKER_PATCHABLE __attribute__((patchable_function_entry(22, 20), aligned(8), noinline))
#elif defined(__i386__)
#define MICROLINKER_PATCHABLE __attribute__((patchable_function_entry(14, 12), aligned(8), noinline))
#elif defined(__aarch64__) || defined(__arm__)
#define MICROLINKER_PATCHABLE __attribute__((patchable_function_entry(6, 5), noinline))
#elif defined(__riscv) && defined(__riscv_compressed) && __riscv_xlen == 64
#define MICROLINKER_PATCHABLE __attribute__((patchable_function_entry(14, 13), noinline))
#elif defined(__riscv) && __riscv_xlen == 64
#define MICROLINKER_PATCHABLE __attribute__((patchable_function_entry(7, 6), noinline))
#elif defined(__riscv) && defined(__riscv_compressed)
#define MICROLINKER_PATCHABLE __attribute__((patchable_function_entry(10, 9), noinline))
#elif defined(__riscv)
#define MICROLINKER_PATCHABLE __attribute__((patchable_function_entry(5, 4), noinline))
#else
#error "patchable.hpp: unsupported architecture"
#endif
#endif
