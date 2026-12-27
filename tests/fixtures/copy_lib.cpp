// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Data an executable reaches directly, through a COPY relocation. The library's own accesses go through its GOT
// and so, once the executable has its copy, reach the copy.

#include "fixture.hpp"

extern "C" {

RELOCO_UNSAFE("a C array on purpose: the symbol's size and relocations are what the test is about; the functions below "
              "stay within it")
FIXTURE_SYMBOL int copy_data[4] = {1, 2, 3, 4};

FIXTURE_SYMBOL int copy_lib_read(int index) {
  RELOCO_UNSAFE("the tests pass an index below 4, one thread at a time") { return copy_data[index]; }
}

} // extern "C"
