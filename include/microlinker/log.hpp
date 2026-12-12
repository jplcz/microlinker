// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file log.hpp
 * @brief The loader's diagnostics logger: microfmt formatting, OS backend output.
 *
 * Each call formats one line into a fixed buffer with microfmt (no allocation, truncated when too long) and
 * hands it to `os_backend_traits<Tag>::debug_write`, which decides where it goes: standard error, a serial
 * port, a kernel log, or nowhere. Nothing here touches the OS, a clock or a lock, so it is safe in the loader's
 * earliest code. (microfmt's structured `log::logger` is deliberately not used: it timestamps every record
 * through reloco's host clock, which would bypass the backend.)
 *
 * @code
 * microlinker::log::logger<my_backend_tag> log{ctx, microlinker::log::level::info};
 * log.info("loaded {} at {:#x}", name, base);
 * @endcode
 */

#include <microlinker/config.hpp>
#include <microlinker/os/backend.hpp>

#include <microfmt/microfmt.hpp>

#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::log {

/** @brief Message severity, in increasing order. */
enum class level : std::uint8_t {
  trace,
  debug,
  info,
  warn,
  error,
  off, ///< As a threshold: log nothing.
};

/** @brief Longest line, prefix and newline included; longer messages are truncated. */
inline constexpr std::size_t line_capacity = 256;

/** @brief Short name printed in front of every message. */
[[nodiscard]] constexpr reloco::string_view level_name(level lvl) noexcept {
  switch (lvl) {
  case level::trace:
    return "trace";
  case level::debug:
    return "debug";
  case level::info:
    return "info";
  case level::warn:
    return "warning";
  case level::error:
    return "error";
  case level::off:
    return "off";
  }
  return "?";
}

/**
 * @brief Formats messages with microfmt and writes them through backend `Tag`.
 *
 * Borrows the backend context; it must outlive the logger.
 */
template <typename Tag>
  requires os::os_backend<Tag>
class RELOCO_POINTER logger {
public:
  using traits = os::os_backend_traits<Tag>;
  using context_type = typename traits::context_type;

  explicit logger(reloco::value_ref<context_type> ctx RELOCO_LIFETIMEBOUND, level threshold = level::info) noexcept
      : ctx_(ctx), threshold_(threshold) {}

  /** @brief Messages below `threshold` are dropped. */
  void set_threshold(level threshold) noexcept { threshold_ = threshold; }

  [[nodiscard]] level threshold() const noexcept { return threshold_; }

  [[nodiscard]] bool enabled(level lvl) const noexcept { return lvl != level::off && lvl >= threshold_; }

  /** @brief Formats `fmt` with `args` (microfmt syntax) and writes it as one line at `lvl`. */
  template <typename... Args>
  void write(level lvl, microfmt::string_view fmt RELOCO_COPIES, const Args &...args) const noexcept {
    if (!enabled(lvl)) {
      return;
    }
    microfmt::buffer_sink<line_capacity> line;
    const microfmt::sink out = line.as_sink();
    microfmt::format_to(out, "microlinker: {}: ", level_name(lvl));
    microfmt::format_to(out, fmt, args...);
    out.write("\n");
    traits::debug_write(ctx_, line.view());
  }

  template <typename... Args> void trace(microfmt::string_view fmt RELOCO_COPIES, const Args &...args) const noexcept {
    write(level::trace, fmt, args...);
  }
  template <typename... Args> void debug(microfmt::string_view fmt RELOCO_COPIES, const Args &...args) const noexcept {
    write(level::debug, fmt, args...);
  }
  template <typename... Args> void info(microfmt::string_view fmt RELOCO_COPIES, const Args &...args) const noexcept {
    write(level::info, fmt, args...);
  }
  template <typename... Args> void warn(microfmt::string_view fmt RELOCO_COPIES, const Args &...args) const noexcept {
    write(level::warn, fmt, args...);
  }
  template <typename... Args> void error(microfmt::string_view fmt RELOCO_COPIES, const Args &...args) const noexcept {
    write(level::error, fmt, args...);
  }

private:
  reloco::value_ref<context_type> ctx_;
  level threshold_ = level::info;
};

} // namespace microlinker::log
