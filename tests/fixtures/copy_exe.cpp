// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// A position-independent executable that addresses copy_lib's data directly (GCC's x86-64 default for PIE code,
// -fdirect-access-external-data with Clang). The linker reserves copy_data in the executable's .bss and emits a
// COPY relocation for the library's initial values.

extern "C" {

extern int copy_data[4];
int copy_lib_read(int index);

int copy_exe_read(int index) { return copy_data[index]; }
void copy_exe_write(int index, int value) { copy_data[index] = value; }
int copy_exe_read_through_lib(int index) { return copy_lib_read(index); }

} // extern "C"
