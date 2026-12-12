// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/elf/elf_file.hpp>

#include <reloco/byte_cursor.hpp>
#include <reloco/convert.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/int_ops.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {
namespace {

/// Largest address an ELF32 image may reach (exclusive end of a 32-bit address space).
inline constexpr std::uint64_t elf32_address_limit = std::uint64_t{1} << 32U;

/// Extended program header count marker (`PN_XNUM`): the real count lives in section header 0.
inline constexpr std::uint16_t pn_xnum = 0xffff;

template <typename T>
[[nodiscard]] reloco::result<T> try_read(reloco::byte_reader &reader, reloco::byte_order order) noexcept {
  if (order == reloco::byte_order::little) {
    return reader.try_read_le<T>();
  }
  return reader.try_read_be<T>();
}

/// Reads an address/offset/size field (4 bytes in ELF32, 8 in ELF64) as a native word. An ELF64 value that does
/// not fit a 32-bit host's word fails: such an image cannot run there anyway.
[[nodiscard]] reloco::result<unsigned long> try_read_word(reloco::byte_reader &reader, elf_class file_class,
                                                          reloco::byte_order order) noexcept {
  if (file_class == elf_class::elf64) {
    const std::uint64_t word = RELOCO_TRY(try_read<std::uint64_t>(reader, order));
    return reloco::try_from<unsigned long>(word);
  }
  const std::uint32_t word = RELOCO_TRY(try_read<std::uint32_t>(reader, order));
  return static_cast<unsigned long>(word);
}

[[nodiscard]] bool is_power_of_two_or_zero(unsigned long value) noexcept {
  return __builtin_popcountl(value) <= 1;
}

[[nodiscard]] reloco::result<file_header> try_read_identification(reloco::byte_reader &reader) noexcept {
  const std::uint8_t mag0 = RELOCO_TRY(reader.try_read_u8());
  const std::uint8_t mag1 = RELOCO_TRY(reader.try_read_u8());
  const std::uint8_t mag2 = RELOCO_TRY(reader.try_read_u8());
  const std::uint8_t mag3 = RELOCO_TRY(reader.try_read_u8());
  if (mag0 != elfmag0 || mag1 != elfmag1 || mag2 != elfmag2 || mag3 != elfmag3) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }

  file_header header{};
  const std::uint8_t file_class = RELOCO_TRY(reader.try_read_u8());
  if (file_class == elfclass32) {
    header.file_class = elf_class::elf32;
  } else if (file_class == elfclass64) {
    header.file_class = elf_class::elf64;
  } else {
    return reloco::unexpected(reloco::error::invalid_argument);
  }

  const std::uint8_t data = RELOCO_TRY(reader.try_read_u8());
  if (data == elfdata2lsb) {
    header.order = reloco::byte_order::little;
  } else if (data == elfdata2msb) {
    header.order = reloco::byte_order::big;
  } else {
    return reloco::unexpected(reloco::error::invalid_argument);
  }

  const std::uint8_t version = RELOCO_TRY(reader.try_read_u8());
  if (version != ev_current) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  header.os_abi = RELOCO_TRY(reader.try_read_u8());
  header.abi_version = RELOCO_TRY(reader.try_read_u8());
  RELOCO_RETURN_IF_ERROR(reader.try_seek(ei_nident));
  return header;
}

[[nodiscard]] reloco::result<file_header> try_read_file_header(reloco::span<const std::byte> image) noexcept {
  reloco::byte_reader reader(image);
  file_header header = RELOCO_TRY(try_read_identification(reader));
  const elf_class file_class = header.file_class;
  const reloco::byte_order order = header.order;

  header.type = RELOCO_TRY(try_read<std::uint16_t>(reader, order));
  header.machine = RELOCO_TRY(try_read<std::uint16_t>(reader, order));
  const std::uint32_t version = RELOCO_TRY(try_read<std::uint32_t>(reader, order));
  if (version != ev_current) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  header.entry = RELOCO_TRY(try_read_word(reader, file_class, order));
  header.phoff = RELOCO_TRY(try_read_word(reader, file_class, order));
  header.shoff = RELOCO_TRY(try_read_word(reader, file_class, order));
  header.flags = RELOCO_TRY(try_read<std::uint32_t>(reader, order));
  header.ehsize = RELOCO_TRY(try_read<std::uint16_t>(reader, order));
  header.phentsize = RELOCO_TRY(try_read<std::uint16_t>(reader, order));
  header.phnum = RELOCO_TRY(try_read<std::uint16_t>(reader, order));
  header.shentsize = RELOCO_TRY(try_read<std::uint16_t>(reader, order));
  header.shnum = RELOCO_TRY(try_read<std::uint16_t>(reader, order));
  header.shstrndx = RELOCO_TRY(try_read<std::uint16_t>(reader, order));

  const std::size_t expected_ehsize = file_class == elf_class::elf64 ? elf64_ehdr_size : elf32_ehdr_size;
  if (header.ehsize < expected_ehsize) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  if (header.phnum == pn_xnum) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  return header;
}

/// Checks that the program header table lies inside the file and has the entry size of its class.
RELOCO_SAFE_MATH [[nodiscard]] reloco::result<void> try_validate_program_header_table(std::size_t image_size,
                                                                                     const file_header &header) noexcept {
  if (header.phnum == 0) {
    return {};
  }
  const std::size_t expected_phentsize = header.file_class == elf_class::elf64 ? elf64_phdr_size : elf32_phdr_size;
  if (header.phentsize != expected_phentsize) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  const unsigned long table_size = RELOCO_TRY(
      reloco::checked_mul(static_cast<unsigned long>(header.phnum), static_cast<unsigned long>(header.phentsize)));
  const unsigned long table_end = RELOCO_TRY(reloco::checked_add(header.phoff, table_size));
  if (table_end > image_size) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  return {};
}

[[nodiscard]] reloco::result<program_header> try_read_program_header(reloco::span<const std::byte> image,
                                                                     const file_header &header,
                                                                     std::size_t index) noexcept {
  if (index >= header.phnum) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  const unsigned long entry_offset = RELOCO_TRY(reloco::checked_mul(static_cast<unsigned long>(index),
                                                                    static_cast<unsigned long>(header.phentsize)));
  const unsigned long offset = RELOCO_TRY(reloco::checked_add(header.phoff, entry_offset));
  reloco::byte_reader reader(image);
  const std::size_t position = RELOCO_TRY(reloco::try_from<std::size_t>(offset));
  RELOCO_RETURN_IF_ERROR(reader.try_seek(position));

  const elf_class file_class = header.file_class;
  const reloco::byte_order order = header.order;
  program_header phdr{};
  phdr.type = RELOCO_TRY(try_read<std::uint32_t>(reader, order));
  if (file_class == elf_class::elf64) {
    phdr.flags = RELOCO_TRY(try_read<std::uint32_t>(reader, order));
  }
  phdr.offset = RELOCO_TRY(try_read_word(reader, file_class, order));
  phdr.vaddr = RELOCO_TRY(try_read_word(reader, file_class, order));
  phdr.paddr = RELOCO_TRY(try_read_word(reader, file_class, order));
  phdr.filesz = RELOCO_TRY(try_read_word(reader, file_class, order));
  phdr.memsz = RELOCO_TRY(try_read_word(reader, file_class, order));
  if (file_class == elf_class::elf32) {
    phdr.flags = RELOCO_TRY(try_read<std::uint32_t>(reader, order));
  }
  phdr.align = RELOCO_TRY(try_read_word(reader, file_class, order));
  return phdr;
}

/// Exclusive end of `segment`'s address range, after checking that it fits the address space of its class.
RELOCO_SAFE_MATH [[nodiscard]] reloco::result<unsigned long> try_address_end(const program_header &segment,
                                                                            elf_class file_class) noexcept {
  const unsigned long end = RELOCO_TRY(reloco::checked_add(segment.vaddr, segment.memsz));
  if constexpr (sizeof(unsigned long) > 4U) { // on a 32-bit host checked_add above already enforces the limit
    if (file_class == elf_class::elf32 && std::uint64_t{end} > elf32_address_limit) {
      return reloco::unexpected(reloco::error::integer_overflow);
    }
  }
  return end;
}

/// Checks one segment against the file; returns the exclusive end of its address range.
RELOCO_SAFE_MATH [[nodiscard]] reloco::result<unsigned long>
try_validate_segment(std::uint64_t file_size, const program_header &segment, elf_class file_class) noexcept {
  const unsigned long file_end = RELOCO_TRY(reloco::checked_add(segment.offset, segment.filesz));
  if (file_end > file_size) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  if (segment.filesz > segment.memsz) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  if (!is_power_of_two_or_zero(segment.align)) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  if (segment.type == pt_load && segment.align > 1U) {
    const unsigned long mask = RELOCO_TRY(reloco::checked_sub(segment.align, 1UL));
    if ((segment.vaddr & mask) != (segment.offset & mask)) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
  }
  return try_address_end(segment, file_class);
}

} // namespace

reloco::result<elf_file> elf_file::try_parse(reloco::span<const std::byte> image, std::uint64_t file_size) noexcept {
  if (file_size < image.size()) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  const file_header header = RELOCO_TRY(try_read_file_header(image));
  RELOCO_RETURN_IF_ERROR(try_validate_program_header_table(image.size(), header));

  unsigned long previous_load_end = 0;
  for (std::size_t index = 0; index < header.phnum; ++index) {
    const program_header segment = RELOCO_TRY(try_read_program_header(image, header, index));
    const unsigned long address_end = RELOCO_TRY(try_validate_segment(file_size, segment, header.file_class));
    if (segment.type == pt_load) {
      if (segment.vaddr < previous_load_end) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      previous_load_end = address_end;
    }
  }
  return elf_file(image, header);
}

program_header elf_file::program_header_at(std::size_t index) const noexcept {
  RELOCO_ASSERT(index < program_header_count(), "elf_file::program_header_at: index out of range");
  auto phdr = try_read_program_header(image_, header_, index);
  // try_parse already read and validated every entry of the table, so this read cannot fail.
  RELOCO_ASSERT(phdr.has_value(), "elf_file::program_header_at: validated program header became unreadable");
  return *phdr;
}

reloco::result<program_header> elf_file::try_program_header(std::size_t index) const noexcept {
  return try_read_program_header(image_, header_, index);
}

reloco::result<reloco::span<const std::byte>> elf_file::try_segment_bytes(const program_header &segment) const noexcept {
  const std::size_t offset = RELOCO_TRY(reloco::try_from<std::size_t>(segment.offset));
  const std::size_t size = RELOCO_TRY(reloco::try_from<std::size_t>(segment.filesz));
  return image_.try_subspan(offset, size);
}

} // namespace microlinker::elf
