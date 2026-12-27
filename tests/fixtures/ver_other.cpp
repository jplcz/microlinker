// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Defines ver_func in an unrelated version, OTHER_1. Loaded ahead of ver_lib, it comes first in the global scope:
// unversioned lookups find it, references to ver_func@@VER_2 must skip it.

#include "fixture.hpp"

extern "C" FIXTURE_SYMBOL int ver_func() { return 99; }
