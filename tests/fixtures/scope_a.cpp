// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Scope fixture A: defines scope_which (returning 1), which the other scope fixture also defines, and counts
// its finalizer runs into a counter the test owns (it outlives the unmapping).

namespace {
int *finalized = nullptr;
} // namespace

extern "C" {

int scope_which() { return 1; }

int scope_a_only() { return 10; }

void scope_a_watch(int *counter) { finalized = counter; }

__attribute__((destructor)) void scope_a_destructor() {
  if (finalized != nullptr) {
    ++*finalized;
  }
}

} // extern "C"
