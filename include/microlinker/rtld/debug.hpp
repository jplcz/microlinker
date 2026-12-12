// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file debug.hpp
 * @brief The System V debugger interface: `struct r_debug`, `struct link_map`, `_r_debug` and
 *        `_dl_debug_state`.
 *
 * Debuggers (GDB, LLDB) find the list of loaded images through `_r_debug`, either by the symbol in the loader
 * or through the executable's `DT_DEBUG` entry, which the loader points at it. They set a breakpoint on
 * `r_brk` (`_dl_debug_state`) and re-read the list whenever it is hit with `r_state == RT_CONSISTENT`.
 *
 * The structures are the C ABI shared with glibc, musl and the BSDs; their layout must not change.
 *
 * Symbol visibility: the ABI symbols are exported only when `MICROLINKER_BUILDING_RTLD` is defined, which the
 * final loader image does. Everywhere else (tests, tools, a loader linked into a larger kernel image) they stay
 * hidden, so they never interpose on the host's own loader.
 */

#include <microlinker/config.hpp>

#include <reloco/lifetime.hpp>

#include <cstdint>

#if defined(MICROLINKER_BUILDING_RTLD)
#define MICROLINKER_RTLD_ABI __attribute__((visibility("default")))
#else
#define MICROLINKER_RTLD_ABI __attribute__((visibility("hidden")))
#endif

// The debugger ABI is C: these structures are read by debuggers out of process, so their members are the raw
// pointers <link.h> defines (CODING_STANDARDS 6.8 allows raw pointers at an extern "C" boundary). The loader
// builds and walks them only through the functions declared below.
RELOCO_BEGIN_UNSAFE_CODE
extern "C" {

/** @brief One loaded image in the debugger's list (`<link.h>`). */
struct RELOCO_POINTER link_map {
  std::uintptr_t l_addr = 0;  ///< Load bias: difference between run-time and link-time addresses.
  char *l_name = nullptr;     ///< Absolute path of the image, or an empty string for the main executable.
  void *l_ld = nullptr;       ///< Run-time address of the image's `PT_DYNAMIC`.
  link_map *l_next = nullptr;
  link_map *l_prev = nullptr;
};

/** @brief `r_debug::r_state` values. */
enum r_debug_state : int {
  RT_CONSISTENT = 0, ///< The list is stable and may be read.
  RT_ADD = 1,        ///< An image is being added.
  RT_DELETE = 2,     ///< An image is being removed.
};

/** @brief The debugger rendezvous structure (`<link.h>`). */
struct RELOCO_POINTER r_debug {
  int r_version = 0;                 ///< Protocol version: 1, or 2 with several namespaces.
  link_map *r_map = nullptr;         ///< Head of the image list.
  std::uintptr_t r_brk = 0;          ///< Address of `_dl_debug_state`, where debuggers break.
  r_debug_state r_state = RT_CONSISTENT; ///< See `r_debug_state`.
  std::uintptr_t r_ldbase = 0;       ///< Load bias of the dynamic loader itself.
};

/**
 * @brief One link-map namespace in the debugger's view (glibc `r_debug_extended`, protocol version 2).
 *
 * With more than one namespace (dlmopen-style isolated scopes, for example two independent libc instances),
 * `_r_debug` is the `base` of the first one, `base.r_version` is 2, and `r_next` chains the others.
 */
struct RELOCO_POINTER r_debug_extended {
  r_debug base{};
  r_debug_extended *r_next = nullptr;
};

/** @brief The rendezvous structure debuggers look up by name. */
MICROLINKER_RTLD_ABI extern r_debug _r_debug; // NOLINT(reloco-mutable-global): ABI-mandated, debugger-visible.

/** @brief Called after every change of `_r_debug`; debuggers set a breakpoint on it. */
MICROLINKER_RTLD_ABI void _dl_debug_state() noexcept;

} // extern "C"
RELOCO_END_UNSAFE_CODE

namespace microlinker::rtld {

/** @brief Initializes `_r_debug` for a loader whose own load bias is `loader_base`. */
void debug_initialize(std::uintptr_t loader_base) noexcept;

/** @brief Announces that the image list is about to change (`state` is `RT_ADD` or `RT_DELETE`). */
void debug_begin(r_debug_state state) noexcept;

/** @brief Announces that the image list is consistent again. */
void debug_end() noexcept;

/**
 * @brief Appends `map` to the end of `_r_debug`'s image list. Call between `debug_begin(RT_ADD)` and `debug_end()`.
 *
 * `map` must stay at the same address until `debug_remove` takes it out again: debuggers follow the raw pointers.
 */
void debug_append(link_map &map RELOCO_LT(static)) noexcept;

/** @brief Unlinks `map` from `_r_debug`'s image list. Call between `debug_begin(RT_DELETE)` and `debug_end()`. */
void debug_remove(link_map &map) noexcept;

} // namespace microlinker::rtld
