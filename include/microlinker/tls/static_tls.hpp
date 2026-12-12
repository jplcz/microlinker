// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file static_tls.hpp
 * @brief Placement of the TLS blocks of initially loaded modules in the static TLS area.
 *
 * Modules loaded at startup (the executable and its `DT_NEEDED` closure) get their TLS block at a fixed offset
 * from the thread pointer, so `TPOFF` relocations and the local-exec/initial-exec models can address it
 * directly. The offset depends on the architecture's TLS variant:
 *
 * - variant I (Arm, AArch64, RISC-V): blocks follow the TCB, upwards. The first block starts at
 *   `arch_traits::tls_tcb_size` rounded up to its alignment; the block lives at `tp + offset`.
 * - variant II (x86, x86-64): blocks precede the thread pointer, downwards; the block lives at `tp - offset`.
 *
 * The layout assumes each `PT_TLS` segment's `p_vaddr` is a multiple of its `p_align`, which linkers guarantee.
 *
 * @code
 * microlinker::tls::static_tls_layout<microlinker::arch::arch_id::aarch64> layout;
 * const auto exe_offset = layout.try_add(tls.memsz, tls.align);   // 16 for 16-byte-aligned TLS
 * @endcode
 */

#include <microlinker/arch/arch.hpp>
#include <microlinker/config.hpp>

#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>

namespace microlinker::tls {

/** @brief Assigns static TLS offsets in load order for architecture `Arch`. */
template <arch::arch_id Arch> class RELOCO_COPYABLE RELOCO_SAFE_MATH static_tls_layout {
public:
  using traits = arch::arch_traits<Arch>;

  /**
   * @brief Places a block of `size` bytes aligned to `alignment` (a power of two; 0 means 1).
   * @return Its offset from the thread pointer (added in variant I, subtracted in variant II), or
   *         `error::invalid_argument` for a bad alignment, or `error::integer_overflow`.
   */
  [[nodiscard]] reloco::result<std::size_t> try_add(std::size_t size, std::size_t alignment) noexcept {
    const std::size_t align = alignment == 0U ? std::size_t{1} : alignment;
    if (__builtin_popcountll(align) != 1) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    if constexpr (traits::tls == arch::tls_variant::variant_1) {
      const std::size_t offset = RELOCO_TRY(try_align_up(end_, align));
      end_ = RELOCO_TRY(reloco::checked_add(offset, size));
      return offset;
    } else {
      const std::size_t top = RELOCO_TRY(reloco::checked_add(end_, size));
      const std::size_t offset = RELOCO_TRY(try_align_up(top, align));
      end_ = offset;
      return offset;
    }
  }

  /**
   * @brief Extent of the area used so far: in variant I the bytes from the thread pointer to the end of the
   *        last block (TCB included); in variant II the bytes below the thread pointer.
   */
  [[nodiscard]] std::size_t extent() const noexcept { return end_; }

private:
  [[nodiscard]] static reloco::result<std::size_t> try_align_up(std::size_t value, std::size_t align) noexcept {
    const std::size_t mask = RELOCO_TRY(reloco::checked_sub(align, std::size_t{1}));
    const std::size_t bumped = RELOCO_TRY(reloco::checked_add(value, mask));
    return bumped & ~mask;
  }

  std::size_t end_ = traits::tls == arch::tls_variant::variant_1 ? traits::tls_tcb_size : 0U;
};

} // namespace microlinker::tls
