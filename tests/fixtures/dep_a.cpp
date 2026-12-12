// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Dependency fixture A: needs nothing. Defines fixture_dup, which B also defines. Whichever of the two comes
// first in the global scope wins for every object, the other one included.

extern "C" {

int dep_a_value = 7;

int dep_a_twice(int x) { return 2 * x; }

int fixture_dup() { return 1; }

// Calls its own fixture_dup through the PLT, so another object's definition can interpose it.
int dep_a_dup() { return fixture_dup(); }

} // extern "C"
