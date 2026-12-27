// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Linked with -z execstack: its PT_GNU_STACK asks for an executable stack, which the loader refuses.

#include "fixture.hpp"

extern "C" FIXTURE_SYMBOL int execstack_value() { return 1; }
