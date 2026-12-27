// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Middle of the initializer-order fixtures: needs init_base.

#include "fixture.hpp"

extern "C" {

void init_log(char letter);

// Referenced by init_top so that the linker keeps init_mid in its DT_NEEDED (--as-needed would drop it otherwise).
FIXTURE_SYMBOL int init_mid_touch() { return 0; }

FIXTURE_SYMBOL __attribute__((constructor)) void init_mid_constructor() { init_log('m'); }
FIXTURE_SYMBOL __attribute__((destructor)) void init_mid_destructor() { init_log('M'); }

} // extern "C"
