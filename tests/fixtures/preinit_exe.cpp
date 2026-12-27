// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// DT_PREINIT_ARRAY (test_preinit.cpp): a program whose preinit array must run before every initializer, its
// dependency's included; then the dependency's initializer, then the program's.

#include "fixture.hpp"

extern "C" {

void preinit_note(char what);

static void program_preinit() { preinit_note('p'); }
RELOCO_UNSAFE_ATTR("an entry of the array the loader calls with (argc, argv, envp), which program_preinit ignores")
__attribute__((section(".preinit_array"), used)) static void (*const preinit_entry)() = &program_preinit;

__attribute__((constructor)) static void program_init() { preinit_note('i'); }

FIXTURE_SYMBOL int preinit_exe_main() { return 0; }

} // extern "C"
