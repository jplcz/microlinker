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

// The debugger ABI is C: these structures are read by debuggers out of process, so their members are the raw
// pointers <link.h> defines (CODING_STANDARDS 6.8 allows raw pointers at an extern "C" boundary). The loader
// builds and walks them only through the functions declared below.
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

/** @brief The rendezvous structure debuggers look up by name: the base namespace's `r_debug`. */
MICROLINKER_RTLD_ABI extern r_debug _r_debug; // NOLINT(reloco-mutable-global): ABI-mandated, debugger-visible.

/** @brief The same storage as `_r_debug`, with the `r_next` chain of the other namespaces after it (glibc's name). */
// NOLINTNEXTLINE(reloco-mutable-global): ABI-mandated, debugger-visible.
MICROLINKER_RTLD_ABI extern r_debug_extended _r_debug_extended;

/** @brief Called after every change of `_r_debug`; debuggers set a breakpoint on it. */
MICROLINKER_RTLD_ABI void _dl_debug_state() noexcept;

} // extern "C"

namespace microlinker::rtld {

/** @brief Initializes `_r_debug` for a loader whose own load bias is `loader_base`. Unsafe, as Rust's `static mut`:
 *         `_r_debug` is a process-wide global with no lock of its own. */
RELOCO_UNSAFE("nothing else reads or writes _r_debug meanwhile: the process is starting, or the caller holds the "
              "loader lock with no loader running")
void debug_initialize(std::uintptr_t loader_base) noexcept;

/**
 * @brief Announces that `list`'s image list is about to change (`state` is `RT_ADD` or `RT_DELETE`). `list` is
 *        `_r_debug` or a namespace's `base` (`debug_link_namespace`); the one-argument form means `_r_debug`.
 */
void debug_begin(r_debug &list, r_debug_state state) noexcept;
RELOCO_UNSAFE("nothing else writes _r_debug meanwhile: the caller holds the loader lock")
void debug_begin(r_debug_state state) noexcept;

/** @brief Announces that `list`'s image list is consistent again. */
void debug_end(r_debug &list) noexcept;
RELOCO_UNSAFE("nothing else writes _r_debug meanwhile: the caller holds the loader lock")
void debug_end() noexcept;

/**
 * @brief Appends `map` to the end of `list`'s image list. Call between `debug_begin(RT_ADD)` and `debug_end()`.
 *
 * Unsafe: the list keeps raw pointers to `map` (the debugger ABI fixes its shape, so it cannot be a pinned link that
 * unlinks itself). `map` must stay at the same address until `debug_remove` takes it out again, and `list` must not
 * be in it.
 */
RELOCO_UNSAFE("the caller keeps map in place, and in list, until debug_remove")
void debug_append(r_debug &list, link_map &map RELOCO_LIFETIME_CAPTURE_BY(list)) noexcept;
RELOCO_UNSAFE("the caller keeps map in place, and in _r_debug, until debug_remove")
void debug_append(link_map &map) noexcept;

/**
 * @brief Unlinks `map` from `list`'s image list. Call between `debug_begin(RT_DELETE)` and `debug_end()`. Unsafe:
 *        it follows the list's raw pointers, which `map` must be among.
 */
RELOCO_UNSAFE("the caller passes a map debug_append linked into list")
void debug_remove(r_debug &list, link_map &map) noexcept;
RELOCO_UNSAFE("the caller passes a map debug_append linked into _r_debug")
void debug_remove(link_map &map) noexcept;

/**
 * @brief Chains a new namespace's `ns` after the last one, starting it empty and consistent, and switches the
 *        protocol to version 2 (glibc's `r_debug_extended`). Unsafe, as `debug_append`: `ns` must stay put until
 *        `debug_unlink_namespace`.
 */
RELOCO_UNSAFE("the caller keeps ns in place, and chained, until debug_unlink_namespace")
void debug_link_namespace(r_debug_extended &ns) noexcept;

/** @brief Takes an empty namespace out of the chain again. Unsafe: `ns` must be one `debug_link_namespace` chained. */
RELOCO_UNSAFE("the caller passes a namespace debug_link_namespace chained")
void debug_unlink_namespace(r_debug_extended &ns) noexcept;

} // namespace microlinker::rtld
