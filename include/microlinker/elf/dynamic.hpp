// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file dynamic.hpp
 * @brief Validated summary of an image's `PT_DYNAMIC` section.
 *
 * `dynamic_info::try_parse` walks the dynamic section once and keeps only what the loader needs later, as
 * link-time virtual addresses and sizes (0 = absent). Every table it records is checked to lie inside the image,
 * and every entry size to match the class, so later stages index the tables without re-validating them.
 * Variable-length data (`DT_NEEDED`, strings) stays in the image and is read on demand through `image_view`;
 * nothing is copied.
 */

#include <microlinker/config.hpp>
#include <microlinker/elf/image_view.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {

/** @brief A table in the image: link-time address and size in bytes (`size == 0`: absent). */
struct table_range {
  unsigned long vaddr = 0;
  unsigned long size = 0;

  [[nodiscard]] bool present() const noexcept { return size != 0U; }
};

/** @brief What the loader needs from `PT_DYNAMIC`. */
struct dynamic_info {
  unsigned long dynamic_vaddr = 0; ///< Where the section itself is.
  unsigned long dynamic_size = 0;

  table_range strtab{};
  unsigned long symtab = 0;   ///< `DT_SYMTAB`; its length comes from the hash table.
  unsigned long hash = 0;     ///< `DT_HASH` (SysV), 0 if absent.
  unsigned long gnu_hash = 0; ///< `DT_GNU_HASH`, 0 if absent.

  table_range rela{};
  table_range rel{};
  table_range relr{};
  table_range jmprel{};       ///< PLT relocations; `jmprel_is_rela` says which format.
  bool jmprel_is_rela = false;
  unsigned long pltgot = 0;

  unsigned long init = 0;
  unsigned long fini = 0;
  table_range init_array{};
  table_range fini_array{};
  table_range preinit_array{};

  unsigned long versym = 0;
  unsigned long verdef = 0;
  unsigned long verdefnum = 0;
  unsigned long verneed = 0;
  unsigned long verneednum = 0;

  unsigned long flags = 0;   ///< `DT_FLAGS`.
  unsigned long flags_1 = 0; ///< `DT_FLAGS_1`.

  unsigned long soname = 0;   ///< String table offset; valid when `has_soname`.
  unsigned long rpath = 0;    ///< `DT_RPATH` string table offset; valid when `has_rpath`.
  unsigned long runpath = 0;  ///< `DT_RUNPATH` string table offset; valid when `has_runpath`.
  std::size_t needed_count = 0;
  std::size_t filtee_count = 0; ///< `DT_FILTER` and `DT_AUXILIARY` entries together.
  bool standard_filter = false; ///< Any `DT_FILTER`: the object's own definitions never stand in for its filtees'.
  bool has_soname = false;
  bool has_rpath = false;
  bool has_runpath = false;
  bool textrel = false; ///< `DT_TEXTREL` present (see `text_relocations`).

  /**
   * @brief Parses the `size` bytes of `PT_DYNAMIC` at `vaddr` in `image`.
   * @return The summary, or `error::out_of_bounds` (a table outside the image, no string table for names),
   *         `error::invalid_argument` (an entry size that does not match the class, a malformed `DT_PLTREL`).
   */
  [[nodiscard]] static reloco::result<dynamic_info> try_parse(const image_view &image,
                                                              unsigned long vaddr, unsigned long size) noexcept;

  /** @brief All relocations must be applied before the image runs (`DT_BIND_NOW`, `DF_BIND_NOW`, `DF_1_NOW`). */
  [[nodiscard]] bool bind_now() const noexcept;

  /** @brief `DT_TEXTREL` or `DF_TEXTREL`: relocations may write into segments without `PF_W`. */
  [[nodiscard]] bool text_relocations() const noexcept;

  /** @brief Bytes of one symbol table entry for `file_class`. */
  [[nodiscard]] static std::size_t symbol_size(elf_class file_class) noexcept {
    return file_class == elf_class::elf64 ? 24U : 16U;
  }

  /** @brief The `index`-th `DT_NEEDED` name, in dynamic-section order. */
  RELOCO_LT_RETURN(image)
  [[nodiscard]] reloco::result<reloco::string_view> try_needed(const image_view &image RELOCO_LT_INNER(image),
                                                               std::size_t index) const noexcept;

  /** @brief One filtee: a name from `DT_FILTER` or `DT_AUXILIARY`. */
  struct RELOCO_POINTER filtee {
    reloco::string_view name{};
    bool auxiliary = false; ///< `DT_AUXILIARY`: loading it may fail; the filter's own definition is the fallback.
  };

  /** @brief The `index`-th filtee, in dynamic-section order. */
  RELOCO_LT_RETURN(image)
  [[nodiscard]] reloco::result<filtee> try_filtee(const image_view &image RELOCO_LT_INNER(image),
                                                  std::size_t index) const noexcept;

  /** @brief `DT_SONAME`, or `error::not_found`. */
  RELOCO_LT_RETURN(image)
  [[nodiscard]] reloco::result<reloco::string_view>
  try_soname(const image_view &image RELOCO_LT_INNER(image)) const noexcept;

  /** @brief `DT_RPATH`, or `error::not_found`. */
  RELOCO_LT_RETURN(image)
  [[nodiscard]] reloco::result<reloco::string_view>
  try_rpath(const image_view &image RELOCO_LT_INNER(image)) const noexcept;

  /** @brief `DT_RUNPATH`, or `error::not_found`. */
  RELOCO_LT_RETURN(image)
  [[nodiscard]] reloco::result<reloco::string_view>
  try_runpath(const image_view &image RELOCO_LT_INNER(image)) const noexcept;
};

} // namespace microlinker::elf
