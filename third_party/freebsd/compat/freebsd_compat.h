/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Force-included into the vendored FreeBSD C files (-include): the <sys/cdefs.h> and <sys/limits.h> names they
 * use that other libcs do not define. Kept to what they actually need.
 */

#ifndef MICROLINKER_FREEBSD_COMPAT_H
#define MICROLINKER_FREEBSD_COMPAT_H

#include <limits.h>
#include <stdint.h> /* FreeBSD's <sys/types.h> provides intptr_t / uintptr_t; others need not */

#ifndef LONG_BIT
#define LONG_BIT (__SIZEOF_LONG__ * 8)
#endif

/* The target name is stringified after macro expansion, so renaming the symbol with -D renames the alias target. */
#define MICROLINKER_COMPAT_STRING_(x) #x
#define MICROLINKER_COMPAT_STRING(x) MICROLINKER_COMPAT_STRING_(x)

#ifndef __weak_reference
#define __weak_reference(sym, alias)                                                                                   \
  extern __typeof(sym) alias __attribute__((__weak__, __alias__(MICROLINKER_COMPAT_STRING(sym))))
#endif

#endif
