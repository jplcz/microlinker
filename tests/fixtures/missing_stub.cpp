// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Link-time stand-in for a library that is absent at run time: built into a directory no search path names, so
// objects linked against it have a DT_NEEDED the loader cannot satisfy.

#include "fixture.hpp"

extern "C" FIXTURE_SYMBOL int fixture_stub() { return 0; }
