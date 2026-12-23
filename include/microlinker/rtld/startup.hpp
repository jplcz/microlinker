// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file startup.hpp
 * @brief What the loader received at process startup, for the libc interface's `getauxval` and `program_name`.
 *
 * A loader that starts the process (the `ld.so` entry point) records the auxiliary vector and the program's
 * name once, before any other thread exists; the interface reads them from then on.
 */

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

namespace microlinker::rtld {

/**
 * @brief Records the auxiliary vector `auxv` (pairs up to `AT_NULL`) and the program's name `program_name`,
 *        which must be NUL-terminated.
 *
 * Unsafe: process-wide state keeps both, which nothing ties to their lifetime. Both must live as long as the
 * process (they are on the initial stack), and the call must come before other threads exist.
 */
RELOCO_UNSAFE("callers pass views that live as long as the process, before other threads exist")
void set_startup_state(reloco::span<const unsigned long> auxv, reloco::string_view program_name) noexcept;

} // namespace microlinker::rtld
