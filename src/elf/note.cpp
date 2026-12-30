// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/elf/note.hpp>

#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>

#include <bit>

namespace microlinker::elf {

namespace {

/// The 4-byte word at `at` (the image's byte order is the host's: only host images are loaded).
std::uint32_t word_at(reloco::span<const std::byte> bytes, std::size_t at) noexcept {
  reloco::array<std::byte, 4> word{};
  word.as_span().copy_from(bytes.subspan(at, word.size()));
  return std::bit_cast<std::uint32_t>(word);
}

} // namespace

table_range find_gnu_build_id(reloco::span<const std::byte> notes, unsigned long vaddr, unsigned long align) noexcept {
  const std::size_t pad = align == 8U ? 8U : 4U;
  const auto padded = [pad](std::size_t size) noexcept { return (size + pad - 1U) & ~(pad - 1U); };
  std::size_t at = 0;
  while (notes.size() - at >= 12U) {
    const std::size_t name_size = word_at(notes, at);
    const std::size_t desc_size = word_at(notes, at + 4U);
    const std::uint32_t type = word_at(notes, at + 8U);
    const std::size_t name_at = at + 12U;
    const std::size_t left = notes.size() - name_at;
    // Sizes are 32-bit, so the padded values cannot overflow a size_t of 32 bits or more by more than `pad`.
    if (name_size > left || padded(name_size) > left || desc_size > left - padded(name_size)) {
      return {};
    }
    const std::size_t desc_at = reloco::saturating_sum(name_at, padded(name_size));
    if (type == nt_gnu_build_id && name_size == 4U && notes[name_at] == std::byte{'G'} &&
        notes[name_at + 1U] == std::byte{'N'} && notes[name_at + 2U] == std::byte{'U'} &&
        notes[name_at + 3U] == std::byte{0} && desc_size != 0U) {
      return table_range{.vaddr = vaddr + desc_at, .size = desc_size};
    }
    if (padded(desc_size) > notes.size() - desc_at) {
      return {};
    }
    at = desc_at + padded(desc_size);
  }
  return {};
}

} // namespace microlinker::elf
