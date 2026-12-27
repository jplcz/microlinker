// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// A position-independent executable that addresses copy_lib's data directly (GCC's x86-64 default for PIE code,
// -fdirect-access-external-data with Clang). The linker reserves copy_data in the executable's .bss and emits a
// COPY relocation for the library's initial values.

#include "fixture.hpp"

extern "C" {

RELOCO_UNSAFE("a C array on purpose: the symbol's size and relocations are what the test is about; copy_lib defines it "
              "with the same four elements")
extern int copy_data[4];
int copy_lib_read(int index);

FIXTURE_SYMBOL int copy_exe_read(int index) {
  RELOCO_UNSAFE("the tests pass an index below 4, one thread at a time") { return copy_data[index]; }
}
FIXTURE_SYMBOL void copy_exe_write(int index, int value) {
  RELOCO_UNSAFE("the tests pass an index below 4, one thread at a time") { copy_data[index] = value; }
}
FIXTURE_SYMBOL int copy_exe_read_through_lib(int index) { return copy_lib_read(index); }

} // extern "C"
