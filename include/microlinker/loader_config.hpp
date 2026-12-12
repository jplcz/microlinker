// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file loader_config.hpp
 * @brief Run-time policy of the loader.
 *
 * The defaults come from the build (`JPLCZ_MICROLINKER_DEFAULT_RELRO`, which defines
 * `MICROLINKER_DEFAULT_RELRO_MODE`); a port may override them per process before loading starts.
 */

#include <microlinker/config.hpp>
#include <microlinker/os/backend.hpp>

#include <cstdint>

namespace microlinker {

/**
 * @brief What the loader does with `PT_GNU_RELRO` regions.
 *
 * - `off`: leave them writable (smallest startup cost; for kernels without page protection).
 * - `protect`: make them read-only once the image is relocated (the standard behaviour).
 * - `share`: as `protect`, and additionally reuse one relocated copy of the pages across processes through
 *   the backend's `can_share_relro` operations, saving memory and relocation time. A backend without them gets
 *   `protect`.
 */
enum class relro_mode : std::uint8_t {
  off,
  protect,
  share,
};

#if !defined(MICROLINKER_DEFAULT_RELRO_MODE)
#define MICROLINKER_DEFAULT_RELRO_MODE protect
#endif

/** @brief Run-time loader policy. */
struct RELOCO_COPYABLE loader_config {
  relro_mode relro = relro_mode::MICROLINKER_DEFAULT_RELRO_MODE;
};

/** @brief The RELRO mode the loader applies with backend `Tag`: `share` degrades to `protect` without support. */
template <typename Tag>
  requires os::os_backend<Tag>
[[nodiscard]] constexpr relro_mode effective_relro_mode(relro_mode requested) noexcept {
  if (requested == relro_mode::share && !os::can_share_relro<Tag>) {
    return relro_mode::protect;
  }
  return requested;
}

} // namespace microlinker
