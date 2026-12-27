// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Filters (test_filters.cpp): the filtee, which implements what the filters name.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int filter_answer() { return 2; }

} // extern "C"
