// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Dependency fixture B: needs A (so the top object's tree is a diamond, and A must be loaded only once).

extern "C" {

int dep_a_twice(int x);

int fixture_dup() { return 2; }

int dep_b_call_a(int x) { return dep_a_twice(x) + 1; }

} // extern "C"
