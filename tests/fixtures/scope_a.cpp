// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Scope fixture A: defines scope_which (returning 1), which the other scope fixture also defines, and counts
// its finalizer runs into a counter the test owns (it outlives the unmapping).

#include "fixture.hpp"

namespace {
int *finalized = nullptr;
} // namespace

extern "C" {

FIXTURE_SYMBOL int scope_which() { return 1; }

FIXTURE_SYMBOL int scope_a_only() { return 10; }

FIXTURE_SYMBOL void scope_a_watch(int *counter RELOCO_REQUIRE_STATIC) {
  RELOCO_UNSAFE("the test's counter outlives the library; one thread at a time uses the fixture") {
    finalized = counter;
  }
}

FIXTURE_SYMBOL __attribute__((destructor)) void scope_a_destructor() {
  RELOCO_UNSAFE("the test's counter outlives the library, and the loader lock is held") {
    if (finalized != nullptr) {
      ++*finalized;
    }
  }
}

} // extern "C"
