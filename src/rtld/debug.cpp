// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/rtld/debug.hpp>

#include <reloco/detail/assert.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>

extern "C" {

// Constant-initialized: debuggers may read it before the loader runs any code. `_r_debug` names its first
// member, as in glibc, so a version-2 debugger finds `r_next` right after it.
// ABI-mandated, debugger-visible rendezvous structure.
constinit RELOCO_UNSAFE_ATTR("the debuggers' rendezvous structure under glibc's name, defined once, here") r_debug_extended _r_debug_extended{
    .base = {.r_version = 0, .r_map = nullptr, .r_brk = 0, .r_state = RT_CONSISTENT, .r_ldbase = 0},
    .r_next = nullptr,
};
static_assert(offsetof(r_debug_extended, base) == 0);
// The same storage under the name debuggers look up.
extern RELOCO_UNSAFE_ATTR("_r_debug names _r_debug_extended's storage, which starts with an r_debug (asserted above)") r_debug _r_debug __attribute__((alias("_r_debug_extended")));

// noinline + the empty asm keep a real, callable function at a stable address for the debugger's breakpoint.
RELOCO_UNSAFE_ATTR("the debuggers' breakpoint function under glibc's name, defined once, here") __attribute__((noinline, used)) void _dl_debug_state() noexcept {
  RELOCO_UNSAFE("an empty asm: it reads and writes nothing, its memory clobber only orders the list's stores") {
    __asm__ volatile("" ::: "memory");
  }
}

} // extern "C"

namespace microlinker::rtld {

void debug_initialize(std::uintptr_t loader_base) noexcept {
  RELOCO_UNSAFE("this function's contract: nothing else touches _r_debug meanwhile") {
    _r_debug.r_version = 1;
    _r_debug.r_map = nullptr;
    _r_debug.r_brk = std::bit_cast<std::uintptr_t>(&_dl_debug_state);
    _r_debug.r_state = RT_CONSISTENT;
    _r_debug.r_ldbase = loader_base;
    _r_debug_extended.r_next = nullptr;
  }
}

void debug_begin(r_debug &list, r_debug_state state) noexcept {
  RELOCO_ASSERT(state != RT_CONSISTENT, "debug_begin: use debug_end to mark the list consistent");
  list.r_state = state;
  _dl_debug_state();
}

void debug_begin(r_debug_state state) noexcept {
  // Through its address, not a reference to the mutable global (Rust 2024's `&mut *&raw mut _R_DEBUG`).
  r_debug *const list = &_r_debug;
  RELOCO_UNSAFE("this function's contract: nothing else writes _r_debug meanwhile") { debug_begin(*list, state); }
}

void debug_end(r_debug &list) noexcept {
  list.r_state = RT_CONSISTENT;
  _dl_debug_state();
}

void debug_end() noexcept {
  r_debug *const list = &_r_debug;
  RELOCO_UNSAFE("this function's contract: nothing else writes _r_debug meanwhile") { debug_end(*list); }
}

// The image list is the debugger ABI: an intrusive doubly linked list of raw pointers that debuggers walk.

void debug_append(r_debug &list, link_map &map) noexcept {
  RELOCO_UNSAFE("the caller keeps map in place, and in list, until debug_remove") {
    map.l_next = nullptr;
    map.l_prev = nullptr;
    if (list.r_map == nullptr) {
      list.r_map = &map;
      return;
    }
    link_map *tail = list.r_map;
    while (tail->l_next != nullptr) {
      tail = tail->l_next;
    }
    tail->l_next = &map;
    map.l_prev = tail;
  }
}

// _r_debug lives as long as the program, and keeps `map` for less: from here until debug_remove, as this function's
// contract says. No borrow can express that span (the debugger ABI fixes the list's shape), so the lifetime is
// detached by name, Rust's lifetime transmute.
void debug_append(link_map &map) noexcept {
  RELOCO_UNSAFE("this function's contract: the caller keeps map in place, and in _r_debug, until debug_remove") {
    r_debug *const list = &_r_debug;
    debug_append(*list, *reloco::unsafe_unbound(reloco::optional<link_map &>(map)));
  }
}

void debug_remove(r_debug &list, link_map &map) noexcept {
  RELOCO_UNSAFE("the caller passes a map debug_append linked into list") {
    if (map.l_prev != nullptr) {
      map.l_prev->l_next = map.l_next;
    } else if (list.r_map == &map) {
      list.r_map = map.l_next;
    }
    if (map.l_next != nullptr) {
      map.l_next->l_prev = map.l_prev;
    }
    map.l_next = nullptr;
    map.l_prev = nullptr;
  }
}

// What `map` links to stays in _r_debug's list as it did before (its neighbours): detached as debug_append's is.
void debug_remove(link_map &map) noexcept {
  RELOCO_UNSAFE("this function's contract: map is linked into _r_debug, whose images stay until removed") {
    r_debug *const list = &_r_debug;
    debug_remove(*list, *reloco::unsafe_unbound(reloco::optional<link_map &>(map)));
  }
}

void debug_link_namespace(r_debug_extended &ns) noexcept {
  RELOCO_UNSAFE("the caller keeps ns in place, and chained, until debug_unlink_namespace") {
    ns.base = r_debug{.r_version = 2,
                      .r_map = nullptr,
                      .r_brk = std::bit_cast<std::uintptr_t>(&_dl_debug_state),
                      .r_state = RT_CONSISTENT,
                      .r_ldbase = _r_debug.r_ldbase};
    ns.r_next = nullptr;
    r_debug_extended *tail = &_r_debug_extended;
    while (tail->r_next != nullptr) {
      tail = tail->r_next;
    }
    tail->r_next = &ns;
    _r_debug.r_version = 2; // never lowered again: a debugger may have cached it
    _dl_debug_state();
  }
}

void debug_unlink_namespace(r_debug_extended &ns) noexcept {
  RELOCO_UNSAFE("the caller passes a namespace debug_link_namespace chained") {
    for (r_debug_extended *previous = &_r_debug_extended; previous->r_next != nullptr; previous = previous->r_next) {
      if (previous->r_next == &ns) {
        previous->r_next = ns.r_next;
        break;
      }
    }
    ns.r_next = nullptr;
    _dl_debug_state();
  }
}

} // namespace microlinker::rtld
