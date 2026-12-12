// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Top fixture: needs B and A (CMake lists B first, since B itself needs A), found through DT_RUNPATH
// $ORIGIN/deps.

extern "C" {

extern int dep_a_value;
int dep_b_call_a(int x);
int fixture_dup();

// Never defined anywhere: a weak undefined reference binds to 0.
extern int fixture_missing_weak __attribute__((weak));

int top_entry(int x) { return dep_b_call_a(x) + dep_a_value; }

int top_dup() { return fixture_dup(); }

int top_weak_is_null() { return &fixture_missing_weak == nullptr ? 1 : 0; }

} // extern "C"
