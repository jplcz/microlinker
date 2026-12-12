// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/elf/image_view.hpp>

#include <reloco/byte_cursor.hpp>
#include <reloco/convert.hpp>
#include <reloco/int_ops.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {
namespace {

template <typename T>
[[nodiscard]] reloco::result<T> try_load(reloco::span<std::byte> bytes, reloco::byte_order order) noexcept {
  reloco::byte_reader reader{reloco::span<const std::byte>(bytes)};
  if (order == reloco::byte_order::little) {
    return reader.try_read_le<T>();
  }
  return reader.try_read_be<T>();
}

template <typename T>
[[nodiscard]] reloco::result<void> try_store(reloco::span<std::byte> bytes, reloco::byte_order order,
                                             T value) noexcept {
  reloco::byte_writer writer(bytes);
  if (order == reloco::byte_order::little) {
    return writer.try_write_le<T>(value);
  }
  return writer.try_write_be<T>(value);
}

} // namespace

RELOCO_SAFE_MATH reloco::result<void> image_view::try_check_segment(unsigned long vaddr, unsigned long size,
                                                                   bool writable) const noexcept {
  const unsigned long end = RELOCO_TRY(reloco::checked_add(vaddr, size));
  for (const segment_access &segment : segments_) {
    const unsigned long segment_end = RELOCO_TRY(reloco::checked_add(segment.vaddr, segment.size));
    if (vaddr >= segment.vaddr && end <= segment_end) {
      if (writable && !segment.writable) {
        return reloco::unexpected(reloco::error::permission_denied);
      }
      return {};
    }
  }
  return reloco::unexpected(reloco::error::out_of_bounds);
}

RELOCO_SAFE_MATH reloco::result<reloco::span<std::byte>>
image_view::try_bytes(unsigned long vaddr, unsigned long size, bool writable) const noexcept {
  if (!segments_.empty()) {
    RELOCO_RETURN_IF_ERROR(try_check_segment(vaddr, size, writable));
  }
  if (vaddr < vaddr_base_) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  const unsigned long offset = RELOCO_TRY(reloco::checked_sub(vaddr, vaddr_base_));
  const std::size_t start = RELOCO_TRY(reloco::try_from<std::size_t>(offset));
  const std::size_t count = RELOCO_TRY(reloco::try_from<std::size_t>(size));
  return memory_.try_subspan(start, count);
}

reloco::result<std::uint8_t> image_view::try_read_u8(unsigned long vaddr) const noexcept {
  return try_load<std::uint8_t>(RELOCO_TRY(try_bytes(vaddr, 1)), order_);
}

reloco::result<std::uint16_t> image_view::try_read_u16(unsigned long vaddr) const noexcept {
  return try_load<std::uint16_t>(RELOCO_TRY(try_bytes(vaddr, 2)), order_);
}

reloco::result<std::uint32_t> image_view::try_read_u32(unsigned long vaddr) const noexcept {
  return try_load<std::uint32_t>(RELOCO_TRY(try_bytes(vaddr, 4)), order_);
}

reloco::result<std::uint64_t> image_view::try_read_u64(unsigned long vaddr) const noexcept {
  return try_load<std::uint64_t>(RELOCO_TRY(try_bytes(vaddr, 8)), order_);
}

reloco::result<unsigned long> image_view::try_read_word(unsigned long vaddr) const noexcept {
  if (class_ == elf_class::elf64) {
    const std::uint64_t word = RELOCO_TRY(try_read_u64(vaddr));
    return reloco::try_from<unsigned long>(word);
  }
  const std::uint32_t word = RELOCO_TRY(try_read_u32(vaddr));
  return static_cast<unsigned long>(word);
}

reloco::result<void> image_view::try_write_word(unsigned long vaddr, unsigned long value) const noexcept {
  if (class_ == elf_class::elf64) {
    return try_store<std::uint64_t>(RELOCO_TRY(try_bytes(vaddr, 8, true)), order_, std::uint64_t{value});
  }
  const std::uint32_t word = RELOCO_TRY(reloco::try_from<std::uint32_t>(value));
  return try_store<std::uint32_t>(RELOCO_TRY(try_bytes(vaddr, 4, true)), order_, word);
}

// Not RELOCO_SAFE_MATH: the scan index is bounded by the span size; every address computation is checked.
reloco::result<reloco::string_view> image_view::try_string(unsigned long table, unsigned long table_size,
                                                           unsigned long offset) const noexcept {
  if (offset >= table_size) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  const reloco::span<std::byte> strings = RELOCO_TRY(try_bytes(table, table_size));
  const std::size_t start = RELOCO_TRY(reloco::try_from<std::size_t>(offset));
  const reloco::span<std::byte> tail = RELOCO_TRY(strings.try_subspan(start));
  for (std::size_t length = 0; length < tail.size(); ++length) {
    if (tail[length] == std::byte{0}) {
      const reloco::span<std::byte> text = RELOCO_TRY(tail.try_first(length));
      const reloco::span<const std::byte> bytes(text);
      const reloco::span<const char> chars = bytes.cast_to<const char>();
      return reloco::string_view(chars);
    }
  }
  return reloco::unexpected(reloco::error::out_of_bounds);
}

} // namespace microlinker::elf
