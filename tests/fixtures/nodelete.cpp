// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linked with -z nodelete (DF_1_NODELETE): never unloaded once loaded.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int nodelete_fn() { return 5; }

} // extern "C"
