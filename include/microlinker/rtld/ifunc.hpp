// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file ifunc.hpp
 * @brief Calling GNU indirect-function (IFUNC) resolvers.
 *
 * An `STT_GNU_IFUNC` symbol's value is the address of a *resolver*, which returns the address of the
 * implementation to use. References to such a symbol, and `IRELATIVE` relocations, bind to what the resolver
 * returns. Resolvers take the arguments glibc passes, which compilers and libcs written for glibc expect:
 *
 * | Architecture | Arguments |
 * |---|---|
 * | x86, x86-64 | none |
 * | Arm | `hwcap` |
 * | AArch64 | `hwcap \| _IFUNC_ARG_HWCAP`, `const __ifunc_arg_t *` (`{size, hwcap, hwcap2}`) |
 * | RISC-V | `hwcap`, `__riscv_hwprobe` (`cpu_features::riscv_hwprobe`, null without it), null |
 *
 * The capability bits come from the OS backend (`os::can_query_cpu_features`), zero without it.
 */

#include <microlinker/config.hpp>
#include <microlinker/os/backend.hpp>

namespace microlinker::rtld {

/** @brief Calls the IFUNC resolver at run-time address `resolver` and returns the implementation's address. */
[[nodiscard]] unsigned long call_ifunc_resolver(unsigned long resolver, const os::cpu_features &cpu) noexcept;

} // namespace microlinker::rtld
