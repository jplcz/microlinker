// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file image_view.hpp
 * @brief Bounds-checked access to a mapped image, addressed by link-time virtual address.
 *
 * Everything the loader reads from or writes into a mapped image (dynamic section, symbol and string tables,
 * hash tables, relocation targets) goes through an `image_view`, so a hostile image can never make it touch
 * memory outside its own mapping. The view borrows the mapping and copies nothing out of it.
 *
 * `vaddr_base` is the link-time virtual address of the first byte of `memory`: a virtual address `v` lives at
 * `memory[v - vaddr_base]`.
 *
 * A view of a mapped image also carries the image's segments (`segment_access`): the reservation has
 * inaccessible gaps between segments and read-only segments, so reads must fall inside one loaded segment and
 * writes inside one writable segment. A view of a plain buffer has no segment list and allows the whole buffer.
 *
 * The class and byte order are those of the image, so the same code also works on a foreign image held in a
 * buffer (tools, cross-architecture tests).
 */

#include <microlinker/config.hpp>
#include <microlinker/elf/elf_file.hpp>

#include <reloco/endian.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {

/** @brief One loaded segment as the view enforces it: link-time range and whether it may be written. */
struct segment_access {
  unsigned long vaddr = 0;
  unsigned long size = 0;
  bool writable = false;
  std::uint8_t flags = 0; ///< The segment's `PF_*` bits; writable without `PF_W` = opened for text relocations.
};

/**
 * @brief A borrowed view of a mapped image's memory. What it reads (`try_bytes`, `try_string`) borrows the memory,
 *        not the view: Rust's `&'m [u8]`, so a copy of the view may go while the bytes stay borrowed.
 */
class RELOCO_POINTER image_view {
public:
  image_view(reloco::span<std::byte> memory RELOCO_LIFETIMEBOUND, unsigned long vaddr_base, elf_class file_class,
             reloco::byte_order order) noexcept
      : memory_(memory), vaddr_base_(vaddr_base), class_(file_class), order_(order) {}

  /** @brief A view restricted to `segments` (link-time ranges inside `memory`). */
  image_view(reloco::span<std::byte> memory RELOCO_LIFETIMEBOUND, unsigned long vaddr_base, elf_class file_class,
             reloco::byte_order order, reloco::span<const segment_access> segments RELOCO_LIFETIMEBOUND) noexcept
      : memory_(memory), segments_(segments), vaddr_base_(vaddr_base), class_(file_class), order_(order) {}

  [[nodiscard]] elf_class file_class() const noexcept { return class_; }
  [[nodiscard]] reloco::byte_order order() const noexcept { return order_; }
  [[nodiscard]] unsigned long vaddr_base() const noexcept { return vaddr_base_; }
  [[nodiscard]] std::size_t size() const noexcept { return memory_.size(); }

  /** @brief Bytes of an address-sized word: 4 for ELF32, 8 for ELF64. */
  [[nodiscard]] std::size_t word_size() const noexcept { return class_ == elf_class::elf64 ? 8U : 4U; }

  /**
   * @brief The `size` bytes at `vaddr`.
   * @return The bytes, or `error::out_of_bounds` if any lies outside the image (or outside every segment), or
   *         `error::permission_denied` if `writable` is requested outside a writable segment.
   */
  RELOCO_LT_RETURN(memory)
  [[nodiscard]] reloco::result<reloco::span<std::byte>> try_bytes(unsigned long vaddr, unsigned long size,
                                                                  bool writable = false) const noexcept;

  [[nodiscard]] reloco::result<std::uint8_t> try_read_u8(unsigned long vaddr) const noexcept;
  [[nodiscard]] reloco::result<std::uint16_t> try_read_u16(unsigned long vaddr) const noexcept;
  [[nodiscard]] reloco::result<std::uint32_t> try_read_u32(unsigned long vaddr) const noexcept;
  [[nodiscard]] reloco::result<std::uint64_t> try_read_u64(unsigned long vaddr) const noexcept;

  /** @brief An address-sized word, widened to 64 bits. */
  [[nodiscard]] reloco::result<unsigned long> try_read_word(unsigned long vaddr) const noexcept;

  /** @brief Stores an address-sized word; `value` must fit the class (`error::integer_overflow` otherwise). */
  [[nodiscard]] reloco::result<void> try_write_word(unsigned long vaddr, unsigned long value) const noexcept;

  /**
   * @brief The NUL-terminated string at `offset` in the string table [`table`, `table + table_size`).
   * @return The string without its terminator, or `error::out_of_bounds` if it is not terminated inside the
   *         table.
   */
  RELOCO_LT_RETURN(memory)
  [[nodiscard]] reloco::result<reloco::string_view> try_string(unsigned long table, unsigned long table_size,
                                                               unsigned long offset) const noexcept;

private:
  [[nodiscard]] reloco::result<void> try_check_segment(unsigned long vaddr, unsigned long size,
                                                       bool writable) const noexcept;

  reloco::span<std::byte> memory_ RELOCO_LT(memory){};
  reloco::span<const segment_access> segments_{};
  unsigned long vaddr_base_ = 0;
  elf_class class_ = elf_class::elf64;
  reloco::byte_order order_ = reloco::byte_order::little;
};

} // namespace microlinker::elf
