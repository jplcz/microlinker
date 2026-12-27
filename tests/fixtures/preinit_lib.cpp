// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// DT_PREINIT_ARRAY (test_preinit.cpp): records the order in which the program's and its own initializers run.

#include "fixture.hpp"

extern "C" {

RELOCO_UNSAFE("preinit_note stays within it, and the test reads up to the NUL")
FIXTURE_SYMBOL char preinit_log[8];
FIXTURE_SYMBOL int preinit_count;

FIXTURE_SYMBOL void preinit_note(char what) {
  RELOCO_UNSAFE("the loader lock is held while initializers run; preinit_count stays below 7") {
    if (preinit_count < 7) {
      preinit_log[preinit_count] = what;
      ++preinit_count;
    }
  }
}

__attribute__((constructor)) static void lib_init() { preinit_note('l'); }

} // extern "C"
