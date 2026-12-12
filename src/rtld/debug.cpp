// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/rtld/debug.hpp>

#include <reloco/detail/assert.hpp>

#include <bit>
#include <cstdint>

extern "C" {

// Constant-initialized: debuggers may read it before the loader runs any code.
// NOLINTNEXTLINE(reloco-mutable-global): ABI-mandated, debugger-visible rendezvous structure.
constinit r_debug _r_debug{
    .r_version = 0,
    .r_map = nullptr,
    .r_brk = 0,
    .r_state = RT_CONSISTENT,
    .r_ldbase = 0,
};

// noinline + the empty asm keep a real, callable function at a stable address for the debugger's breakpoint.
__attribute__((noinline, used)) void _dl_debug_state() noexcept { __asm__ volatile("" ::: "memory"); }

} // extern "C"

namespace microlinker::rtld {

void debug_initialize(std::uintptr_t loader_base) noexcept {
  _r_debug.r_version = 1;
  _r_debug.r_map = nullptr;
  _r_debug.r_brk = std::bit_cast<std::uintptr_t>(&_dl_debug_state);
  _r_debug.r_state = RT_CONSISTENT;
  _r_debug.r_ldbase = loader_base;
}

void debug_begin(r_debug_state state) noexcept {
  RELOCO_ASSERT(state != RT_CONSISTENT, "debug_begin: use debug_end to mark the list consistent");
  _r_debug.r_state = state;
  _dl_debug_state();
}

void debug_end() noexcept {
  _r_debug.r_state = RT_CONSISTENT;
  _dl_debug_state();
}

// The image list is the debugger ABI: an intrusive doubly linked list of raw pointers that debuggers walk.
RELOCO_BEGIN_UNSAFE_CODE

void debug_append(link_map &map) noexcept {
  map.l_next = nullptr;
  map.l_prev = nullptr;
  if (_r_debug.r_map == nullptr) {
    _r_debug.r_map = &map;
    return;
  }
  link_map *tail = _r_debug.r_map;
  while (tail->l_next != nullptr) {
    tail = tail->l_next;
  }
  tail->l_next = &map;
  map.l_prev = tail;
}

void debug_remove(link_map &map) noexcept {
  if (map.l_prev != nullptr) {
    map.l_prev->l_next = map.l_next;
  } else if (_r_debug.r_map == &map) {
    _r_debug.r_map = map.l_next;
  }
  if (map.l_next != nullptr) {
    map.l_next->l_prev = map.l_prev;
  }
  map.l_next = nullptr;
  map.l_prev = nullptr;
}

RELOCO_END_UNSAFE_CODE

} // namespace microlinker::rtld
