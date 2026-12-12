// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Links against ver_lib, so its reference to ver_func asks for the default at link time: ver_func@VER_2.

extern "C" {

int ver_func();

int ver_user_call() { return ver_func(); }

} // extern "C"
