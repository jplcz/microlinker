// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// References a function no object defines: loading this must fail and name the symbol.

#include "fixture.hpp"

extern "C" {

int fixture_undefined_strong(int x);

FIXTURE_SYMBOL int fixture_calls_undefined(int x) { return fixture_undefined_strong(x); }

} // extern "C"
