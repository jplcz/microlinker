// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Needs dep A (found) and the missing stub (not found): the load must fail and leave nothing behind.

extern "C" {

int dep_a_twice(int x);
int fixture_stub();

int fixture_needs_missing(int x) { return dep_a_twice(x) + fixture_stub(); }

} // extern "C"
