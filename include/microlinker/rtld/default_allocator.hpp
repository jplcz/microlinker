// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file default_allocator.hpp
 * @brief reloco's default allocator in the loader: whatever the process installs, never libc's malloc.
 *
 * reloco containers built without an explicit `allocator_ref` use `reloco::default_allocator()`. In loader code
 * (`RELOCO_DEFAULT_ALLOCATOR_CUSTOM`, set in reloco_port.hpp) that is the allocator installed here, normally
 * the loader heap of the process's dynamic loader (the `ld.so` installs it at startup). Until one is installed
 * the default refuses every request with `error::allocation_failed`.
 *
 * The loader itself still names its allocator everywhere, so several loaders, each with its own heap, can live
 * in one process (as in the tests); the default serves code that has no loader at hand.
 */

#include <reloco/allocator.hpp>
#include <reloco/lifetime.hpp>

namespace microlinker::rtld {

/**
 * @brief Makes `*alloc` reloco's default allocator. Installing again replaces it; reading the default is AS-safe.
 *
 * Unsafe: a process-wide pointer keeps `alloc`, which nothing ties to its lifetime (Rust would ask for a
 * `&'static`). `alloc` and the allocator it refers to must live as long as the process (the `ld.so` keeps both in
 * its process state).
 */
RELOCO_UNSAFE("callers pass a handle that, with its allocator, lives as long as the process")
void install_default_allocator(const reloco::allocator_ref &alloc) noexcept;

} // namespace microlinker::rtld
