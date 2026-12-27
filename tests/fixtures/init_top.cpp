// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Top of the initializer-order fixtures: needs init_mid and init_base, and has two constructors and two
// destructors, which must run in DT_INIT_ARRAY order and reverse DT_FINI_ARRAY order.

#include "fixture.hpp"

extern "C" {

void init_log(char letter);
int init_mid_touch();

FIXTURE_SYMBOL __attribute__((constructor(101))) void init_top_first() {
  init_log(static_cast<char>('t' + init_mid_touch()));
}
FIXTURE_SYMBOL __attribute__((constructor(102))) void init_top_second() { init_log('u'); }
FIXTURE_SYMBOL __attribute__((destructor(101))) void init_top_destructor_last() { init_log('T'); }
FIXTURE_SYMBOL __attribute__((destructor(102))) void init_top_destructor_first() { init_log('U'); }

} // extern "C"
