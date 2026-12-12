// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The dependency of ldso_program (test_ldso): a function, a TLS variable reached through the dynamic TLS model,
// and an initializer that records itself in the order log the program checks.

extern "C" {

namespace {
char order_log[8];
// volatile: otherwise the compiler may run dep_init at compile time (clang's GlobalOpt does), leaving "d" in
// .data and no initializer for the loader to order.
volatile int order_length = 0;
} // namespace

void ldso_note(char what) {
  const int length = order_length;
  if (length < 7) {
    order_log[length] = what;
    order_length = length + 1;
  }
}

const char *ldso_order() { return order_log; }

__attribute__((constructor)) static void dep_init() { ldso_note('d'); }
__attribute__((destructor)) static void dep_fini() { ldso_note('D'); }

__thread int dep_counter = 5;

int ldso_dep_value() { return 42; }

int ldso_dep_bump() { return ++dep_counter; }

} // extern "C"
