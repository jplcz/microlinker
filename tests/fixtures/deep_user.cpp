// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Needs scope_b and calls scope_which: B's definition with RTLD_DEEPBIND, the global scope's otherwise.

#include "fixture.hpp"

extern "C" {

int scope_which();

FIXTURE_SYMBOL int deep_call() { return scope_which(); }

} // extern "C"
