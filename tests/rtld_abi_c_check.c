/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/* <microlinker/rtld_abi.h> is consumed by C libraries: it must compile as strict C, with no C++ or reloco. */

#include <microlinker/rtld_abi.h>

_Static_assert(MICROLINKER_RTLD_ABI_VERSION == 1u, "update the tests when the table layout changes");

int microlinker_rtld_abi_c_check(const struct microlinker_rtld_ops *ops);

int microlinker_rtld_abi_c_check(const struct microlinker_rtld_ops *ops) {
  /* A table that ends before fork_child must not report it. */
  return MICROLINKER_RTLD_HAS(ops, fork_child) ? 1 : 0;
}
