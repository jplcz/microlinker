// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Dependency fixture B: needs A (so the top object's tree is a diamond, and A must be loaded only once).

#include "fixture.hpp"

extern "C" {

int dep_a_twice(int x);

FIXTURE_SYMBOL int fixture_dup() { return 2; }

FIXTURE_SYMBOL int dep_b_call_a(int x) { return dep_a_twice(x) + 1; }

} // extern "C"
