// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Bottom of the initializer-order fixtures. Its constructor receives (argc, argv, envp) like a glibc initializer:
// argv[1] is the test's log buffer, which every constructor and destructor of the fixtures then appends a letter
// to. The buffer belongs to the test, so the destructors' letters survive the unmapping.

#include "fixture.hpp"

namespace {

char *sink = nullptr;
unsigned length = 0;

} // namespace

extern "C" {

FIXTURE_SYMBOL void init_log(char letter) {
  RELOCO_UNSAFE("the loader lock is held; sink is the test's buffer of 32, which outlives the library") {
    if (sink != nullptr && length < 31U) {
      sink[length] = letter;
      ++length;
    }
  }
}

FIXTURE_SYMBOL __attribute__((constructor)) void init_base_constructor(int argc, char **argv RELOCO_REQUIRE_STATIC,
                                                                       char **) {
  RELOCO_UNSAFE("argv holds argc arguments; the loader lock is held") {
    if (argc >= 2) {
      sink = argv[1];
    }
  }
  init_log('b');
}

FIXTURE_SYMBOL __attribute__((destructor)) void init_base_destructor() { init_log('B'); }

} // extern "C"
