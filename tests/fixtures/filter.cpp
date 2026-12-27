// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Filters (test_filters.cpp): built four times, as a standard (DT_FILTER) and an auxiliary (DT_AUXILIARY) filter
// of filtee, and of a filtee that does not exist. filter_answer is also in the filtee; filter_own is not.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int filter_answer() { return 1; }

FIXTURE_SYMBOL int filter_own() { return 10; }

} // extern "C"
