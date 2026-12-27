// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linked with -z nodlopen (DF_1_NOOPEN): may be a dependency, never opened by name.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int noopen_fn() { return 6; }

} // extern "C"
