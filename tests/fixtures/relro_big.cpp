// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Shared RELRO (test_shared_relro.cpp): a table of pointers spanning several RELRO pages, and a build ID (set
// by the link) to key them.

extern "C" {

int relro_value = 7;

struct relro_table_type {
  int *entries[4096];
};

static constexpr relro_table_type make_table() {
  relro_table_type table{};
  for (int *&entry : table.entries) {
    entry = &relro_value;
  }
  return table;
}

extern const relro_table_type relro_table;
const relro_table_type relro_table = make_table();

int relro_read(int index) { return *relro_table.entries[index]; }

} // extern "C"
