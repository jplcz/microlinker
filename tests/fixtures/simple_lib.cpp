// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// A self-contained shared object for the loader tests: no libc, no dependencies, no startup files. Built with
// -fPIC -fsemantic-interposition so that calls and data accesses between its own exported symbols go through
// the PLT and GOT, and every relocation kind the loader handles shows up:
//   RELATIVE / RELR   - pointers to internal data (message, table of internal pointers)
//   word (R_*_64/32)  - a data table holding the address of an exported function
//   GLOB_DAT          - access to the exported variable fixture_value
//   JUMP_SLOT         - calls to the exported function fixture_add

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int fixture_value = 40;

FIXTURE_SYMBOL int fixture_add(int a, int b) { return a + b; }

FIXTURE_SYMBOL int fixture_call_add(int a, int b) { return fixture_add(a, b) * 2; }

RELOCO_UNSAFE("a C array on purpose: the symbol's size and relocations are what the test is about; the functions below "
              "stay within it")
FIXTURE_SYMBOL int (*fixture_table[])(int, int) = {fixture_add};

FIXTURE_SYMBOL int fixture_call_through_table(int a, int b) {
  RELOCO_UNSAFE("the table holds fixture_add, and nothing changes it") { return fixture_table[0](a, b); }
}

static int counter = 0;

FIXTURE_SYMBOL int fixture_increment() {
  RELOCO_UNSAFE("one thread at a time uses the fixture") { return ++counter + fixture_value; }
}

RELOCO_UNSAFE("only its address is taken, below")
static const char message[] = "hello";
// Exported and writable on purpose: the compiler cannot fold it into a table of relative offsets (which needs no
// relocation), so it keeps two RELATIVE relocations pointing at the internal string.
RELOCO_UNSAFE("a C array on purpose: the symbol's size and relocations are what the test is about; fixture_message "
              "stays within it")
FIXTURE_SYMBOL const char *fixture_messages[] = {message, message + 1};

FIXTURE_SYMBOL const char *fixture_message(int index) {
  RELOCO_UNSAFE("the tests pass 0 or 1; nothing changes the table") { return fixture_messages[index]; }
}

} // extern "C"
