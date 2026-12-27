// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Dependency fixture A: needs nothing. Defines fixture_dup, which B also defines. Whichever of the two comes
// first in the global scope wins for every object, the other one included.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int dep_a_value = 7;

FIXTURE_SYMBOL int dep_a_twice(int x) { return 2 * x; }

FIXTURE_SYMBOL int fixture_dup() { return 1; }

// Calls its own fixture_dup through the PLT, so another object's definition can interpose it.
FIXTURE_SYMBOL int dep_a_dup() { return fixture_dup(); }

} // extern "C"
