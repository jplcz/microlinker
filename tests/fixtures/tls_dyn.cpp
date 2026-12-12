// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// General-dynamic TLS only, so it can be loaded after threads exist: its block is allocated per thread on first use.

extern "C" {

__thread int tls_dyn_value = 11;
__thread char tls_dyn_big[200];

int tls_dyn_get() { return tls_dyn_value; }
int tls_dyn_bump() { return ++tls_dyn_value; }
int tls_dyn_big_sum() {
  int sum = 0;
  for (const char c : tls_dyn_big) {
    sum += c;
  }
  return sum;
}

} // extern "C"
