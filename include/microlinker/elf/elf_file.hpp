// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file elf_file.hpp
 * @brief Validating, allocation-free parser for ELF32/ELF64 files in either byte order.
 *
 * The file is untrusted input. `elf_file::try_parse` checks every field the loader later relies on before it
 * returns a view, so the accessors of a parsed `elf_file` cannot run outside the file:
 *
 * - the identification bytes, class, data encoding and versions;
 * - the header and program header table lie inside the parsed bytes, and their entry sizes match the class;
 * - every segment's file range lies inside the file (`file_size`), `p_filesz <= p_memsz`, and its address
 *   range does not wrap;
 * - every alignment is zero or a power of two, and a `PT_LOAD` segment's `p_vaddr` is congruent to its
 *   `p_offset` modulo its alignment;
 * - `PT_LOAD` segments ascend by address and do not overlap.
 *
 * The parsed bytes may be only a prefix of the file: a loader reads the first page, parses it, and maps the
 * segments straight from the file. Pass the file's real size as `file_size` then; segment bytes outside the
 * prefix are simply not available through `try_segment_bytes`.
 *
 * Header fields are widened to the ELF64 layout (`file_header`, `program_header`), so callers do not branch on
 * the class. The parser does not check the machine or type against a policy: that is the loader's job.
 *
 * @code
 * auto file = microlinker::elf::elf_file::try_parse(bytes);
 * if (!file) {
 *   return reloco::unexpected(file.error());
 * }
 * for (std::size_t i = 0; i < file->program_header_count(); ++i) {
 *   const auto phdr = file->program_header_at(i);
 *   ...
 * }
 * @endcode
 */

#include <microlinker/config.hpp>
#include <microlinker/elf/constants.hpp>

#include <reloco/endian.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {

/** @brief ELF file class (`EI_CLASS`). */
enum class elf_class : std::uint8_t {
  elf32,
  elf64,
};

/** @brief ELF file header, widened to the ELF64 field sizes. */
struct RELOCO_COPYABLE file_header {
  elf_class file_class = elf_class::elf64;
  reloco::byte_order order = reloco::byte_order::little;
  std::uint8_t os_abi = 0;
  std::uint8_t abi_version = 0;
  std::uint16_t type = et_none;
  std::uint16_t machine = 0;
  std::uint32_t flags = 0;
  unsigned long entry = 0;
  unsigned long phoff = 0;
  unsigned long shoff = 0;
  std::uint16_t ehsize = 0;
  std::uint16_t phentsize = 0;
  std::uint16_t phnum = 0;
  std::uint16_t shentsize = 0;
  std::uint16_t shnum = 0;
  std::uint16_t shstrndx = 0;
};

/** @brief ELF program header, widened to the ELF64 field sizes. */
struct RELOCO_COPYABLE program_header {
  std::uint32_t type = pt_null;
  std::uint32_t flags = 0;
  unsigned long offset = 0;
  unsigned long vaddr = 0;
  unsigned long paddr = 0;
  unsigned long filesz = 0;
  unsigned long memsz = 0;
  unsigned long align = 0;
};

/**
 * @brief A validated, non-owning view of an ELF file.
 *
 * Borrows the file bytes passed to `try_parse`; they must outlive the view and every span it returns.
 */
class RELOCO_POINTER RELOCO_COPYABLE elf_file {
public:
  /**
   * @brief Parses and validates `image`, a prefix of a file of `file_size` bytes.
   * @return The view, or `error::invalid_argument` (not ELF, or inconsistent), `error::out_of_bounds` (a
   *         range outside the file), `error::integer_overflow` (an address range that wraps) or
   *         `error::unsupported_operation` (an ELF version or extension the parser does not handle, such as
   *         an extended program header count).
   */
  [[nodiscard]] static reloco::result<elf_file> try_parse(reloco::span<const std::byte> image RELOCO_LIFETIMEBOUND,
                                                          std::uint64_t file_size) noexcept;

  /** @brief Parses and validates `image`, which is the whole file. */
  [[nodiscard]] static reloco::result<elf_file>
  try_parse(reloco::span<const std::byte> image RELOCO_LIFETIMEBOUND) noexcept {
    return try_parse(image, image.size());
  }

  /** @brief The file header. */
  [[nodiscard]] file_header header() const noexcept { return header_; }

  /** @brief The class (`ELFCLASS32` or `ELFCLASS64`). */
  [[nodiscard]] elf_class file_class() const noexcept { return header_.file_class; }

  /** @brief True for an ELF64 file. */
  [[nodiscard]] bool is_64bit() const noexcept { return header_.file_class == elf_class::elf64; }

  /** @brief The data encoding (`ELFDATA2LSB` or `ELFDATA2MSB`). */
  [[nodiscard]] reloco::byte_order order() const noexcept { return header_.order; }

  /** @brief Number of program headers. */
  [[nodiscard]] std::size_t program_header_count() const noexcept { return header_.phnum; }

  /** @brief Program header `index`. Checked tier: an index past `program_header_count()` traps. */
  [[nodiscard]] program_header program_header_at(std::size_t index) const noexcept;

  /** @brief Program header `index`, or `error::out_of_bounds`. */
  [[nodiscard]] reloco::result<program_header> try_program_header(std::size_t index) const noexcept;

  /**
   * @brief The `p_filesz` bytes of `segment`, if they lie inside the parsed bytes.
   *
   * Fails with `error::out_of_bounds` when they do not: the segment lies past a parsed prefix, or `segment` did
   * not come from this file.
   */
  [[nodiscard]] reloco::result<reloco::span<const std::byte>>
  try_segment_bytes(const program_header &segment RELOCO_COPIES) const noexcept;

private:
  elf_file(reloco::span<const std::byte> image RELOCO_LIFETIMEBOUND, const file_header &header RELOCO_COPIES) noexcept
      : image_(image), header_(header) {}

  reloco::span<const std::byte> image_{};
  file_header header_{};
};

} // namespace microlinker::elf
