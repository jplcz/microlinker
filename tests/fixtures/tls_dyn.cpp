// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// General-dynamic TLS only, so it can be loaded after threads exist: its block is allocated per thread on first use.
// Also built with TLS descriptors (tls_dyn_desc), where the 64-bit targets support them.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL __thread int tls_dyn_value = 11;
RELOCO_UNSAFE("a C array on purpose: the symbol's size and relocations are what the test is about; the functions below "
              "stay within it")
FIXTURE_SYMBOL __thread char tls_dyn_big[200];

FIXTURE_SYMBOL int tls_dyn_get() { return tls_dyn_value; }
FIXTURE_SYMBOL int tls_dyn_bump() { return ++tls_dyn_value; }
// Five values held in registers across TLS accesses: a descriptor resolver that clobbers a register it must keep
// changes the result from 72.
FIXTURE_SYMBOL int tls_dyn_live() {
  volatile int seed = 1;
  int a = seed + 1;
  int b = seed + 2;
  int c = seed + 3;
  int d = seed + 4;
  int e = seed + 5;
  RELOCO_UNSAFE("an empty instruction that only keeps the five values in registers") {
    __asm__ volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(e));
  }
  const int before = tls_dyn_value;
  tls_dyn_big[0] = static_cast<char>(a);
  RELOCO_UNSAFE("an empty instruction that only keeps the five values in registers") {
    __asm__ volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(e));
  }
  const int after = tls_dyn_value + tls_dyn_big[0];
  tls_dyn_big[0] = 0;
  RELOCO_UNSAFE("an empty instruction that only keeps the five values in registers") {
    __asm__ volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(e));
  }
  return a + (2 * b) + (3 * c) + (4 * d) + (5 * e) + after - before;
}

FIXTURE_SYMBOL int tls_dyn_big_sum() {
  int sum = 0;
  for (const char c : tls_dyn_big) {
    sum += c;
  }
  return sum;
}

} // extern "C"
