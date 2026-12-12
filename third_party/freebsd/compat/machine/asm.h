/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Stand-in for FreeBSD's <machine/asm.h>: just ENTRY/END/ALIGN_TEXT for the vendored string routines. Everything
 * else comes from the target's own headers. Symbols are hidden: the loader's string functions must never
 * interpose the ones of the libc it loads.
 */

#ifndef MICROLINKER_FREEBSD_COMPAT_MACHINE_ASM_H
#define MICROLINKER_FREEBSD_COMPAT_MACHINE_ASM_H

#if defined(__x86_64__) || defined(__i386__)
#define ALIGN_TEXT .p2align 4, 0x90
#elif defined(__riscv)
#define ALIGN_TEXT .p2align 2
#else
#error "no vendored FreeBSD assembly for this architecture"
#endif

#define ENTRY(sym)                                                                                                     \
  .text;                                                                                                               \
  ALIGN_TEXT;                                                                                                          \
  .globl sym;                                                                                                          \
  .hidden sym;                                                                                                         \
  .type sym, @function;                                                                                                \
  sym:

#define END(sym) .size sym, . - sym

/*
 * Some upstream files define a weak alias before ENTRY (riscv strchrnul.S: `.weak strchrnul`, strrchr.S:
 * `.weak rindex`), and that alias would be exported. The build names it per file in MICROLINKER_HIDDEN_ALIAS, so
 * it is hidden too without editing the upstream file. A visibility directive may precede the definition.
 */
#if defined(MICROLINKER_HIDDEN_ALIAS)
.hidden MICROLINKER_HIDDEN_ALIAS
#endif

/* No object file needs an executable stack. */
.pushsection .note.GNU-stack, "", %progbits
.popsection

#endif
