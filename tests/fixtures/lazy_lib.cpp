// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Lazy binding (test_lazy.cpp): functions lazy_user calls through its PLT, one taking every argument register.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int lazy_target() { return 7; }

FIXTURE_SYMBOL long lazy_sum(long a, long b, long c, long d, long e, long f, long g, long h) {
  return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h;
}

} // extern "C"
