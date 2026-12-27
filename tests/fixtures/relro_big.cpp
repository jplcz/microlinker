// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Shared RELRO (test_shared_relro.cpp): a table of pointers spanning several RELRO pages, and a build ID (set
// by the link) to key them.

#include "fixture.hpp"

extern "C" {

FIXTURE_SYMBOL int relro_value = 7;

struct relro_table_type {
  RELOCO_UNSAFE(
      "a C array on purpose: the symbol's size and relocations are what the test is about; relro_read stays within it")
  int *entries[4096];
};

static constexpr relro_table_type make_table() {
  relro_table_type table{};
  RELOCO_UNSAFE("relro_value lives as long as the table") {
    for (int *&entry : table.entries) {
      entry = &relro_value;
    }
  }
  return table;
}

extern const relro_table_type relro_table;
FIXTURE_SYMBOL const relro_table_type relro_table = make_table();

FIXTURE_SYMBOL int relro_read(int index) {
  RELOCO_UNSAFE("the test passes an index below 4096, whose entry points to relro_value") {
    return *relro_table.entries[index];
  }
}

} // extern "C"
