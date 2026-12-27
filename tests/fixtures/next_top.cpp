// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Needs scope_a, then scope_b: its search list is next_top, scope_a, scope_b, the order RTLD_NEXT walks.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int next_top_fn() { return 0; }

} // extern "C"
