// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linked against the VER_3 stand-in, so it requires VER_3 of libmicrolinker_ver_lib.so; the real library found at
// run time only defines VER_1 and VER_2, so the load must fail.

#include "fixture.hpp"

extern "C" {

int ver_new();

FIXTURE_SYMBOL int ver_needs_new_call() { return ver_new(); }

} // extern "C"
