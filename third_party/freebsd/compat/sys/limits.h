/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/* Stand-in for FreeBSD's <sys/limits.h> where the target has none: the target's <limits.h> plus LONG_BIT. */

#ifndef MICROLINKER_FREEBSD_COMPAT_SYS_LIMITS_H
#define MICROLINKER_FREEBSD_COMPAT_SYS_LIMITS_H

#if __has_include_next(<sys/limits.h>)
#include_next <sys/limits.h>
#else
#include <limits.h>
#endif

#ifndef LONG_BIT
#define LONG_BIT (__SIZEOF_LONG__ * 8)
#endif

#endif
