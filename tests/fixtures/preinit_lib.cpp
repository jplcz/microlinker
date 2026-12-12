// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// DT_PREINIT_ARRAY (test_preinit.cpp): records the order in which the program's and its own initializers run.

extern "C" {

char preinit_log[8];
int preinit_count;

void preinit_note(char what) {
  if (preinit_count < 7) {
    preinit_log[preinit_count] = what;
    ++preinit_count;
  }
}

__attribute__((constructor)) static void lib_init() { preinit_note('l'); }

} // extern "C"
