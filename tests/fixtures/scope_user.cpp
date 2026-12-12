// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// References scope_which without needing either scope fixture: it binds to whatever the scopes offer when it is
// loaded, and that object must then stay loaded for as long as this one is.

extern "C" {

int scope_which();

int scope_user_call() { return scope_which(); }

} // extern "C"
