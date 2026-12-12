// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Preloaded into ldso_program (test_ldso, LD_PRELOAD): interposes on ldso_dep's definition.

extern "C" int ldso_dep_value() { return 99; }
