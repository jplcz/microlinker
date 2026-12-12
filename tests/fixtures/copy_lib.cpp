// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Data an executable reaches directly, through a COPY relocation. The library's own accesses go through its GOT
// and so, once the executable has its copy, reach the copy.

extern "C" {

int copy_data[4] = {1, 2, 3, 4};

int copy_lib_read(int index) { return copy_data[index]; }

} // extern "C"
