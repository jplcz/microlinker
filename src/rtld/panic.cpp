// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/panic.hpp>

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <atomic>
#include <cstddef>

namespace microlinker {
namespace {

// The installed hook. Atomics rather than a lock: a panic can happen anywhere, including with a lock held.
// The context is published before the function (release) and read after it (acquire), so a reader that sees
// a function also sees its context. Installing is meant to happen once, early; two racing installs may
// briefly pair one backend's function with the other's context only if their tags differ, which the loader
// never does.
constinit std::atomic<detail::panic_hook::report_fn> g_report{nullptr};
constinit std::atomic<const void *> g_context{nullptr};

} // namespace

namespace detail {

void set_panic_hook(panic_hook hook) noexcept {
  g_context.store(hook.context, std::memory_order_relaxed);
  g_report.store(hook.report, std::memory_order_release);
}

} // namespace detail

} // namespace microlinker

// The C-string boundary of reloco's RELOCO_KERNEL_PANIC hook: the arguments are string literals or
// NUL-terminated messages from reloco/microfmt, measured once here and handled as string views afterwards.
namespace {

/// Longest C string the panic path reads; a missing terminator cannot make it run away.
constexpr std::size_t max_report_string = 1024;

// A bounded strlen written out by hand: the loader links no C library, and the compiler would turn
// std::char_traits::length into a call to strlen.
// Unsafe, as Rust's CStr::from_ptr: the result views memory the caller vouches for.
RELOCO_UNSAFE("callers pass null or a NUL-terminated string (or one of at least max_report_string chars) that "
              "outlives the result")
[[nodiscard]] RELOCO_UNBOUND_RESULT reloco::string_view from_c_string(const char *text) noexcept {
  if (text == nullptr) {
    return {};
  }
  std::size_t length = 0;
  RELOCO_UNSAFE("this function's contract: text is readable up to its terminator or max_report_string chars") {
    while (length < max_report_string && text[length] != '\0') {
      ++length;
    }
    return reloco::string_view(reloco::span<const char>(text, length));
  }
}

} // namespace

extern "C" RELOCO_UNSAFE_ATTR("the loader's panic hook, which reloco's assert calls by this name, defined once, here") void microlinker_panic(const char *expression, const char *file, int line, const char *message) noexcept {
  const auto report = microlinker::g_report.load(std::memory_order_acquire);
  if (report != nullptr) {
    microlinker::panic_report details{.line = line};
    RELOCO_UNSAFE("the assertion macros pass null or string literals (the expression, __FILE__, the message), which "
                  "live as long as the program") {
      details.expression = from_c_string(expression);
      details.file = from_c_string(file);
      details.message = from_c_string(message);
    }
    report(microlinker::g_context.load(std::memory_order_relaxed), details);
  }
  // No backend yet, or its terminate() returned: there is nothing left to report through.
  __builtin_trap();
}
