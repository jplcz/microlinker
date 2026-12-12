// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Calls ifunc_lib's exported IFUNC symbol: the reference binds to what its resolver returns.

extern "C" {

int ifunc_value();

int ifunc_user_call() { return ifunc_value() + 1; }

} // extern "C"
