// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// Builds small synthetic ELF files for the parser tests: a header followed directly by the program header table.

#include <microlinker/elf/constants.hpp>
#include <microlinker/elf/elf_file.hpp>

#include <reloco/array.hpp>
#include <reloco/byte_cursor.hpp>
#include <reloco/endian.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::test {

inline constexpr std::size_t image_size = 1024;
using image_buffer = reloco::array<std::byte, image_size>;

struct test_image {
  elf::elf_class file_class = elf::elf_class::elf64;
  reloco::byte_order order = reloco::byte_order::little;
  std::uint16_t type = elf::et_dyn;
  std::uint16_t machine = elf::em_x86_64;
  std::uint64_t entry = 0;
  std::uint16_t phnum_override = 0; // Non-zero: written instead of the real segment count.
  std::uint64_t phoff_override = 0; // Non-zero: written instead of the real table offset.
};

class writer {
public:
  writer(reloco::span<std::byte> out RELOCO_LIFETIMEBOUND, reloco::byte_order order, elf::elf_class file_class) noexcept
      : out_(out), order_(order), class_(file_class) {}

  void u8(std::uint8_t value) noexcept {
    const bool written = out_.try_write_u8(value).has_value();
    check(written);
  }

  template <typename T> void put(T value) noexcept {
    const bool written = order_ == reloco::byte_order::little ? out_.try_write_le<T>(value).has_value()
                                                              : out_.try_write_be<T>(value).has_value();
    check(written);
  }

  void word(std::uint64_t value) noexcept {
    if (class_ == elf::elf_class::elf64) {
      put<std::uint64_t>(value);
    } else {
      put<std::uint32_t>(static_cast<std::uint32_t>(value));
    }
  }

  [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
  void check(bool written) noexcept { ok_ = ok_ && written; }

  reloco::byte_writer out_;
  reloco::byte_order order_;
  elf::elf_class class_;
  bool ok_ = true;
};

/// Writes `image` with `segments` into `buffer`; returns false if it did not fit.
inline bool build(image_buffer &buffer, const test_image &image,
                  reloco::span<const elf::program_header> segments) noexcept {
  const bool is64 = image.file_class == elf::elf_class::elf64;
  const std::size_t ehsize = is64 ? elf::elf64_ehdr_size : elf::elf32_ehdr_size;
  const std::size_t phentsize = is64 ? elf::elf64_phdr_size : elf::elf32_phdr_size;

  writer w(reloco::span<std::byte>(buffer), image.order, image.file_class);
  w.u8(elf::elfmag0);
  w.u8(elf::elfmag1);
  w.u8(elf::elfmag2);
  w.u8(elf::elfmag3);
  w.u8(is64 ? elf::elfclass64 : elf::elfclass32);
  w.u8(image.order == reloco::byte_order::little ? elf::elfdata2lsb : elf::elfdata2msb);
  w.u8(elf::ev_current);
  for (std::size_t i = elf::ei_osabi; i < elf::ei_nident; ++i) {
    w.u8(0);
  }
  w.put<std::uint16_t>(image.type);
  w.put<std::uint16_t>(image.machine);
  w.put<std::uint32_t>(elf::ev_current);
  w.word(image.entry);
  w.word(image.phoff_override != 0 ? image.phoff_override : ehsize);
  w.word(0); // e_shoff
  w.put<std::uint32_t>(0);
  w.put<std::uint16_t>(static_cast<std::uint16_t>(ehsize));
  w.put<std::uint16_t>(static_cast<std::uint16_t>(phentsize));
  w.put<std::uint16_t>(image.phnum_override != 0 ? image.phnum_override
                                                 : static_cast<std::uint16_t>(segments.size()));
  w.put<std::uint16_t>(0); // e_shentsize
  w.put<std::uint16_t>(0); // e_shnum
  w.put<std::uint16_t>(0); // e_shstrndx

  for (const auto &segment : segments) {
    w.put<std::uint32_t>(segment.type);
    if (is64) {
      w.put<std::uint32_t>(segment.flags);
    }
    w.word(segment.offset);
    w.word(segment.vaddr);
    w.word(segment.paddr);
    w.word(segment.filesz);
    w.word(segment.memsz);
    if (!is64) {
      w.put<std::uint32_t>(segment.flags);
    }
    w.word(segment.align);
  }
  return w.ok();
}

} // namespace microlinker::test
