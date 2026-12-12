// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file plt.hpp
 * @brief Lazy binding: the PLT resolver trampoline and its C++ half.
 *
 * A lazily bound `JUMP_SLOT` first points back into the object's PLT, whose header jumps to the address the loader
 * stored in the PLT GOT (`GOT[2]`, `GOT[0]` on RISC-V) with the cookie it stored next to it (`GOT[1]`) and the
 * slot's index. `microlinker_plt_resolve` saves the argument registers (general registers only, README design
 * point 12), calls `microlinker_plt_fixup(cookie, index)`, which binds the slot through the active loader and
 * returns its target, restores the registers and jumps there. Later calls go straight to the target.
 *
 * | Architecture | Trampoline receives |
 * |---|---|
 * | x86-64 | cookie and relocation index on the stack |
 * | i386 | cookie and byte offset of the `Elf32_Rel` entry on the stack |
 * | AArch64 | `x16` = `&GOT[2]`, `[sp]` = the slot's address |
 * | Arm | `lr` = `&GOT[2]`, `ip` = the slot's address, `[sp]` = the caller's `lr` |
 * | RISC-V | `t0` = cookie, `t1` = the slot's offset from the first lazy slot |
 */

#include <microlinker/arch/host.hpp>
#include <microlinker/config.hpp>

namespace microlinker::rtld {

/** @brief Whether this architecture has `microlinker_plt_resolve`; without it every object binds immediately. */
#if defined(__x86_64__) || defined(__i386__) || defined(__aarch64__) || defined(__arm__) ||                          \
    (defined(__riscv) && __riscv_xlen == 64)
inline constexpr bool has_lazy_binding = true;
#else
inline constexpr bool has_lazy_binding = false;
#endif

/** @brief Which PLT GOT words hold the resolver and the cookie. */
struct RELOCO_COPYABLE plt_header_slots {
  unsigned long resolver = 2;
  unsigned long cookie = 1;
  unsigned long words = 3; ///< Header size; the lazy slots follow it.
};

template <arch::arch_id Arch> inline constexpr plt_header_slots plt_header_of{};
template <> inline constexpr plt_header_slots plt_header_of<arch::arch_id::riscv64>{.resolver = 0, .cookie = 1, .words = 2};
template <> inline constexpr plt_header_slots plt_header_of<arch::arch_id::riscv32>{.resolver = 0, .cookie = 1,
                                                                                    .words = 2};

} // namespace microlinker::rtld

extern "C" {

/** @brief The lazy-binding trampoline. Not callable from C++: its convention is the PLT header's (see above). */
void microlinker_plt_resolve() noexcept;

/** @brief Binds PLT slot `index` of the object `cookie` names through the active loader; returns the target. */
unsigned long microlinker_plt_fixup(unsigned long cookie, unsigned long index) noexcept;

} // extern "C"
