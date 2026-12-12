// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file host.hpp
 * @brief The architecture this translation unit is compiled for.
 *
 * Only code that runs loaded images (relocation, TLS, entry) includes this header. ELF parsing and the
 * architecture traits stay usable on any host, for tools and cross-target tests.
 */

#include <microlinker/arch/arch.hpp>

namespace microlinker::arch {

#if defined(__x86_64__)
inline constexpr arch_id host_arch = arch_id::x86_64;
#elif defined(__i386__)
inline constexpr arch_id host_arch = arch_id::x86;
#elif defined(__aarch64__)
inline constexpr arch_id host_arch = arch_id::aarch64;
#elif defined(__arm__)
inline constexpr arch_id host_arch = arch_id::arm;
#elif defined(__riscv) && __riscv_xlen == 64
inline constexpr arch_id host_arch = arch_id::riscv64;
#elif defined(__riscv) && __riscv_xlen == 32
inline constexpr arch_id host_arch = arch_id::riscv32;
#else
#error "jplcz_microlinker: unsupported host architecture"
#endif

/** @brief `arch_traits` of the host architecture. */
using host_traits = arch_traits<host_arch>;

static_assert(host_traits::pointer_size == sizeof(void *), "arch_traits pointer size does not match the compiler");

} // namespace microlinker::arch
