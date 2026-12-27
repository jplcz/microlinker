// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Reads tls_lib's tls_counter (a cross-module general-dynamic access) and has a TLS variable of its own.

#include "fixture.hpp"

extern "C" {

extern __thread int tls_counter;
FIXTURE_SYMBOL __thread int tls_user_own = 3;

FIXTURE_SYMBOL int tls_user_read() { return tls_counter; }
FIXTURE_SYMBOL int tls_user_own_get() { return tls_user_own; }

} // extern "C"
