// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file memory.hpp
 * @brief The one place where an address the backend handed out becomes memory the loader touches.
 */

#include <microlinker/config.hpp>
#include <microlinker/os/backend.hpp>

#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <bit>
#include <cstddef>

namespace microlinker::rtld {

/**
 * @brief The bytes of `range` in this address space.
 *
 * Unsafe: `range` must be mapped in the loader's own address space for as long as the span is used, and
 * accessible as the caller intends to access it.
 */
RELOCO_UNSAFE("range must be mapped in this address space while the span is used, and accessible as it is used")
[[nodiscard]] inline reloco::span<std::byte> unsafe_bytes(os::address_range range) noexcept {
  RELOCO_UNSAFE("range must be mapped in this address space while the span is used, and accessible as it is used") {
    return reloco::span<std::byte>(std::bit_cast<std::byte *>(range.base), range.size);
  }
}

} // namespace microlinker::rtld
