// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The dependency of ldso_program (test_ldso): a function, a TLS variable reached through the dynamic TLS model,
// and an initializer that records itself in the order log the program checks.

#include "fixture.hpp"

extern "C" {

namespace {
FIXTURE_SYMBOL RELOCO_UNSAFE("the program and ldso_note stay within its 8 bytes") char order_log[8];
// volatile: otherwise the compiler may run dep_init at compile time (clang's GlobalOpt does), leaving "d" in
// .data and no initializer for the loader to order.
FIXTURE_SYMBOL volatile int order_length = 0;
} // namespace

FIXTURE_SYMBOL void ldso_note(char what) {
  RELOCO_UNSAFE("the program has one thread; length stays below 7") {
    const auto length = static_cast<unsigned>(order_length);
    if (length < 7) {
      order_log[length] = what;
      order_length = static_cast<int>(length + 1);
    }
  }
}

FIXTURE_SYMBOL const char *ldso_order() {
  RELOCO_UNSAFE("the program has one thread, and reads no further than the NUL") { return order_log; }
}

__attribute__((constructor)) static void dep_init() { ldso_note('d'); }
__attribute__((destructor)) static void dep_fini() { ldso_note('D'); }

FIXTURE_SYMBOL __thread int dep_counter = 5;

FIXTURE_SYMBOL int ldso_dep_value() { return 42; }

FIXTURE_SYMBOL int ldso_dep_bump() {
  RELOCO_UNSAFE("a thread-local, and no reference to it is kept") { return ++dep_counter; }
}

} // extern "C"
