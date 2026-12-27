// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Lazy binding (test_lazy.cpp): needs lazy_lib and calls it through the PLT, from an initializer too (the loader
// lock is held then); references scope_which, which it does not need, and lazy_nowhere, which nothing defines.

#include "fixture.hpp"

extern "C" {

int lazy_target();
long lazy_sum(long a, long b, long c, long d, long e, long f, long g, long h);
int scope_which();
int lazy_nowhere();

FIXTURE_SYMBOL int lazy_user_call() { return lazy_target() + 1; }

FIXTURE_SYMBOL long lazy_user_sum() { return lazy_sum(1, 2, 3, 4, 5, 6, 7, 8); }

FIXTURE_SYMBOL int lazy_user_scope() { return scope_which(); }

FIXTURE_SYMBOL int lazy_user_missing() { return lazy_nowhere(); }

} // extern "C"

namespace {
int initial = lazy_target(); // runs from DT_INIT_ARRAY, under the loader lock
} // namespace

extern "C" FIXTURE_SYMBOL int lazy_user_initial() {
  RELOCO_UNSAFE("set before the test calls anything") { return initial; }
}
