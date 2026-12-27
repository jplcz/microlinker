// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// TLS in every access model a shared object uses: general dynamic (exported tls_counter), initial exec (tls_ie,
// which makes the linker set DF_STATIC_TLS), local dynamic (tls_local) and zero-initialized .tbss (tls_zeroed).

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL __thread int tls_counter = 5;
RELOCO_UNSAFE(
    "a C array on purpose: the symbol's size and relocations are what the test is about; tls_zero_sum stays within it")
FIXTURE_SYMBOL __thread char tls_zeroed[64];
FIXTURE_SYMBOL __attribute__((tls_model("initial-exec"))) __thread int tls_ie = 7;
static __thread int tls_local = 9;

FIXTURE_SYMBOL int tls_get_counter() { return tls_counter; }
FIXTURE_SYMBOL int tls_bump_counter() { return ++tls_counter; }
FIXTURE_SYMBOL int tls_get_ie() { return tls_ie; }
FIXTURE_SYMBOL int tls_bump_ie() { return ++tls_ie; }
FIXTURE_SYMBOL int tls_get_local() { return tls_local; }

FIXTURE_SYMBOL int tls_zero_sum() {
  int sum = 0;
  for (const char c : tls_zeroed) {
    sum += c;
  }
  tls_zeroed[0] = 1; // a later call in the same thread sees it, a fresh thread does not
  return sum;
}

} // extern "C"
