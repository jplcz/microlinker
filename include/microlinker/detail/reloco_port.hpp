// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file reloco_port.hpp
 * @brief Routes reloco's and microfmt's assertion failures, and reloco's default allocator, into the loader
 *        instead of the C runtime.
 *
 * Force-included (`-include`) ahead of everything else in every translation unit that links
 * `jplcz_microlinker` (see CMakeLists.txt), together with `RELOCO_KERNEL` and
 * `MICROFMT_DISABLE_ASSERT_STDIO`: reloco's hosted default would `fprintf(stderr, ...)` and trap, which assumes
 * a C library. `microlinker_panic` (src/rtld/panic.cpp) instead reports through the installed OS backend
 * (`microlinker::install_panic_backend`) and terminates through it, or traps if no backend is installed yet.
 */

// The signature is fixed by reloco's RELOCO_KERNEL_PANIC hook, which passes C strings.
// reloco's default allocator would be the process heap (libc's malloc), which the loader cannot use. It is
// whatever microlinker::rtld::install_default_allocator installed (the ld.so installs its loader heap), and
// refuses every request before that: see microlinker/rtld/default_allocator.hpp.
#define RELOCO_DEFAULT_ALLOCATOR_CUSTOM 1

#include <reloco/lifetime.hpp>

extern "C" [[noreturn]] void microlinker_panic(const char *expression, const char *file, int line,
                                               const char *message) noexcept;

namespace microlinker::detail {
/// The assertion macros' failure path: what they pass are string literals (the condition, `__FILE__`, a message)
/// or a caller's NUL-terminated message, as with reloco's hosted assert handler.
[[noreturn]] inline void reloco_assert_failed(const char *expression, const char *file, int line,
                                              const char *message) noexcept {
  RELOCO_UNSAFE("the assertion macros pass NUL-terminated strings: literals, or the message a caller gave them") {
    ::microlinker_panic(expression, file, line, message);
  }
}
} // namespace microlinker::detail

#define RELOCO_KERNEL_PANIC(expression, file, line, message)                                                           \
  ::microlinker::detail::reloco_assert_failed((expression), (file), (line), (message))
