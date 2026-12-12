// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Versioned library: ver_func exists as ver_func@VER_1 (old, hidden) and ver_func@@VER_2 (default), so its
// dynamic symbol table holds two entries named ver_func. Built a second time with MICROLINKER_VER_LIB_V3 (and a
// VER_3 node) as the link-time stand-in that ver_needs_new is linked against.

extern "C" {

int ver_func_v1() { return 1; }
int ver_func_v2() { return 2; }

int ver_only_v1() { return 10; }

#if defined(MICROLINKER_VER_LIB_V3)
int ver_new() { return 3; }
#endif

} // extern "C"

__asm__(".symver ver_func_v1, ver_func@VER_1");
__asm__(".symver ver_func_v2, ver_func@@VER_2");
