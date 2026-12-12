// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Scope fixture B: defines scope_which (returning 2), which the other scope fixture also defines, and counts
// its finalizer runs into a counter the test owns (it outlives the unmapping).

namespace {
int *finalized = nullptr;
} // namespace

extern "C" {

int scope_which() { return 2; }

int scope_b_only() { return 20; }

void scope_b_watch(int *counter) { finalized = counter; }

__attribute__((destructor)) void scope_b_destructor() {
  if (finalized != nullptr) {
    ++*finalized;
  }
}

} // extern "C"
