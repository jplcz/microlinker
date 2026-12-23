// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file panic.hpp
 * @brief Fatal-error reporting through the OS backend.
 *
 * Every assertion failure in the loader, reloco and microfmt ends in `microlinker_panic`
 * (`<microlinker/detail/reloco_port.hpp>`). Until a backend is installed it traps; after
 * `install_panic_backend<Tag>(ctx)` it writes one line through `os_backend_traits<Tag>::debug_write` and calls
 * `os_backend_traits<Tag>::terminate`. Install the backend as early as the loader has a context.
 */

#include <microlinker/config.hpp>
#include <microlinker/detail/reloco_port.hpp>
#include <microlinker/log.hpp>
#include <microlinker/os/backend.hpp>

#include <microfmt/microfmt.hpp>

#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

namespace microlinker {

/** @brief What `microlinker_panic` reports. */
struct RELOCO_POINTER panic_report {
  reloco::string_view expression{};
  reloco::string_view file{};
  int line = 0;
  reloco::string_view message{};
};

namespace detail {

// Type-erased panic hook: `context` is the installed backend context. It crosses into the C-string
// RELOCO_KERNEL_PANIC boundary (src/rtld/panic.cpp) and is stored in atomics, so it is a plain function pointer
// plus an untyped context pointer, the same shape as microfmt::sink.
struct RELOCO_POINTER panic_hook {
  using report_fn = void (*)(const void *context, const panic_report &report) noexcept;

  report_fn report = nullptr;
  const void *context = nullptr;
};

/// Replaces the hook `microlinker_panic` uses (src/rtld/panic.cpp).
void set_panic_hook(panic_hook hook) noexcept;

template <typename Tag> struct backend_panic {
  using traits = os::os_backend_traits<Tag>;
  using context_type = typename traits::context_type;

  static void report(const void *context, const panic_report &report) noexcept {
    // The type-erasure boundary.
    RELOCO_UNSAFE(
        "the context was stored from a value_ref<const context_type> by install_panic_backend, so the pointer is "
        "non-null, correctly typed and outlives the hook (its documented precondition)")
    reloco::value_ref<const context_type> ctx(*static_cast<const context_type *>(context));
    microfmt::buffer_sink<log::line_capacity> line;
    const microfmt::sink out = line.as_sink();
    microfmt::format_to(out, "microlinker: fatal: {} ({}:{})", report.expression, report.file, report.line);
    if (!report.message.empty()) {
      microfmt::format_to(out, ": {}", report.message);
    }
    out.write("\n");
    traits::debug_write(ctx, line.view());
    traits::terminate(ctx, 127);
  }

  static panic_hook hook(reloco::value_ref<const context_type> ctx RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_UNSAFE("report reads the context back as a context_type, which is what ctx points at") {
      return panic_hook{&report, ctx.get()};
    }
  }
};

} // namespace detail

/**
 * @brief Sends fatal errors through backend `Tag`.
 *
 * Unsafe: the context is kept by a process-wide hook, which nothing ties to its lifetime (Rust would ask for a
 * `&'static`). It must have static storage duration, or outlive every later panic.
 */
template <typename Tag>
  requires os::os_backend<Tag>
RELOCO_UNSAFE("callers pass a context that outlives every later panic: one with static storage duration")
void install_panic_backend(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx) noexcept {
  detail::set_panic_hook(detail::backend_panic<Tag>::hook(ctx));
}

} // namespace microlinker
