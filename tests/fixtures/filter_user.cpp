// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Filters (test_filters.cpp): needs the standard filter; its reference binds to the filtee's definition.

#include "fixture.hpp"

extern "C" {

int filter_answer();

FIXTURE_SYMBOL int filter_user_call() { return filter_answer() * 100; }

} // extern "C"
