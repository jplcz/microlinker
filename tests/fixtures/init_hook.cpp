// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Its initializer calls microlinker_test_init_hook, which the test supplies as a builtin symbol: test code that
// runs while the loader lock is held.

extern "C" {

void microlinker_test_init_hook();

__attribute__((constructor)) static void run_init_hook() { microlinker_test_init_hook(); }

int init_hook_loaded() { return 1; }

} // extern "C"
