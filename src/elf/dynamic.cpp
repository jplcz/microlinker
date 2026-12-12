// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/elf/dynamic.hpp>

#include <microlinker/elf/constants.hpp>

#include <reloco/convert.hpp>
#include <reloco/int_ops.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>

namespace microlinker::elf {
namespace {

struct dyn_entry {
  std::int64_t tag = dt_null;
  unsigned long value = 0;
};

/// Reads dynamic entry `index`: `d_tag` is signed (Elf32_Sword/Elf64_Sxword), `d_un` an address-sized word.
RELOCO_SAFE_MATH [[nodiscard]] reloco::result<dyn_entry> try_read_entry(const image_view &image, unsigned long vaddr,
                                                                       std::size_t index) noexcept {
  const unsigned long word = image.word_size();
  const unsigned long entry_size = RELOCO_TRY(reloco::checked_mul(word, 2UL));
  const unsigned long offset = RELOCO_TRY(reloco::checked_mul(static_cast<unsigned long>(index), entry_size));
  const unsigned long at = RELOCO_TRY(reloco::checked_add(vaddr, offset));
  const unsigned long value_at = RELOCO_TRY(reloco::checked_add(at, word));
  dyn_entry entry{};
  if (image.file_class() == elf_class::elf64) {
    entry.tag = std::bit_cast<std::int64_t>(RELOCO_TRY(image.try_read_u64(at)));
  } else {
    entry.tag = std::int64_t{std::bit_cast<std::int32_t>(RELOCO_TRY(image.try_read_u32(at)))};
  }
  entry.value = RELOCO_TRY(image.try_read_word(value_at));
  return entry;
}

[[nodiscard]] reloco::result<void> try_check_table(const image_view &image, const table_range &table) noexcept {
  if (table.present()) {
    static_cast<void>(RELOCO_TRY(image.try_bytes(table.vaddr, table.size)));
  }
  return {};
}

[[nodiscard]] reloco::result<void> try_check_entry_size(const table_range &table, unsigned long entry_size,
                                                        unsigned long expected) noexcept {
  if (table.present() && entry_size != expected) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  return {};
}

/// Entry sizes from the dynamic section, checked against the class once parsing is done.
struct entry_sizes {
  unsigned long relaent = 0;
  unsigned long relent = 0;
  unsigned long relrent = 0;
  unsigned long syment = 0;
  unsigned long pltrel = 0;
};

/// Records one entry; returns false for DT_NULL (end of the section).
[[nodiscard]] bool record(dynamic_info &info, entry_sizes &sizes, const dyn_entry &entry) noexcept {
  const unsigned long v = entry.value;
  switch (entry.tag) {
  case dt_null:
    return false;
  case dt_needed:
    ++info.needed_count;
    break;
  case dt_filter:
    info.standard_filter = true;
    ++info.filtee_count;
    break;
  case dt_auxiliary:
    ++info.filtee_count;
    break;
  case dt_pltrelsz:
    info.jmprel.size = v;
    break;
  case dt_pltgot:
    info.pltgot = v;
    break;
  case dt_hash:
    info.hash = v;
    break;
  case dt_strtab:
    info.strtab.vaddr = v;
    break;
  case dt_symtab:
    info.symtab = v;
    break;
  case dt_rela:
    info.rela.vaddr = v;
    break;
  case dt_relasz:
    info.rela.size = v;
    break;
  case dt_relaent:
    sizes.relaent = v;
    break;
  case dt_strsz:
    info.strtab.size = v;
    break;
  case dt_syment:
    sizes.syment = v;
    break;
  case dt_init:
    info.init = v;
    break;
  case dt_fini:
    info.fini = v;
    break;
  case dt_soname:
    info.soname = v;
    info.has_soname = true;
    break;
  case dt_rpath:
    info.rpath = v;
    info.has_rpath = true;
    break;
  case dt_runpath:
    info.runpath = v;
    info.has_runpath = true;
    break;
  case dt_rel:
    info.rel.vaddr = v;
    break;
  case dt_relsz:
    info.rel.size = v;
    break;
  case dt_relent:
    sizes.relent = v;
    break;
  case dt_pltrel:
    sizes.pltrel = v;
    break;
  case dt_textrel:
    info.textrel = true;
    break;
  case dt_jmprel:
    info.jmprel.vaddr = v;
    break;
  case dt_bind_now:
    info.flags |= df_bind_now;
    break;
  case dt_init_array:
    info.init_array.vaddr = v;
    break;
  case dt_fini_array:
    info.fini_array.vaddr = v;
    break;
  case dt_init_arraysz:
    info.init_array.size = v;
    break;
  case dt_fini_arraysz:
    info.fini_array.size = v;
    break;
  case dt_flags:
    info.flags |= v;
    break;
  case dt_preinit_array:
    info.preinit_array.vaddr = v;
    break;
  case dt_preinit_arraysz:
    info.preinit_array.size = v;
    break;
  case dt_relrsz:
    info.relr.size = v;
    break;
  case dt_relr:
    info.relr.vaddr = v;
    break;
  case dt_relrent:
    sizes.relrent = v;
    break;
  case dt_gnu_hash:
    info.gnu_hash = v;
    break;
  case dt_versym:
    info.versym = v;
    break;
  case dt_flags_1:
    info.flags_1 = v;
    break;
  case dt_verdef:
    info.verdef = v;
    break;
  case dt_verdefnum:
    info.verdefnum = v;
    break;
  case dt_verneed:
    info.verneed = v;
    break;
  case dt_verneednum:
    info.verneednum = v;
    break;
  default:
    break; // Tags the loader does not use (DT_DEBUG is written, not read; others are ignored).
  }
  return true;
}

RELOCO_SAFE_MATH [[nodiscard]] reloco::result<void> try_validate(const image_view &image, dynamic_info &info,
                                                                const entry_sizes &sizes) noexcept {
  const unsigned long word = image.word_size();
  const unsigned long rela_size = RELOCO_TRY(reloco::checked_mul(word, 3UL));
  const unsigned long rel_size = RELOCO_TRY(reloco::checked_mul(word, 2UL));
  RELOCO_RETURN_IF_ERROR(try_check_entry_size(info.rela, sizes.relaent, rela_size));
  RELOCO_RETURN_IF_ERROR(try_check_entry_size(info.rel, sizes.relent, rel_size));
  RELOCO_RETURN_IF_ERROR(try_check_entry_size(info.relr, sizes.relrent, word));
  if (info.symtab != 0U && sizes.syment != dynamic_info::symbol_size(image.file_class())) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  if (info.jmprel.present()) {
    if (sizes.pltrel == static_cast<unsigned long>(dt_rela)) {
      info.jmprel_is_rela = true;
    } else if (sizes.pltrel != static_cast<unsigned long>(dt_rel)) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
  }
  const bool needs_strings = info.symtab != 0U || info.needed_count != 0U || info.filtee_count != 0U ||
                             info.has_soname || info.has_runpath || info.has_rpath;
  if (needs_strings && !info.strtab.present()) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  RELOCO_RETURN_IF_ERROR(try_check_table(image, info.strtab));
  RELOCO_RETURN_IF_ERROR(try_check_table(image, info.rela));
  RELOCO_RETURN_IF_ERROR(try_check_table(image, info.rel));
  RELOCO_RETURN_IF_ERROR(try_check_table(image, info.relr));
  RELOCO_RETURN_IF_ERROR(try_check_table(image, info.jmprel));
  RELOCO_RETURN_IF_ERROR(try_check_table(image, info.init_array));
  RELOCO_RETURN_IF_ERROR(try_check_table(image, info.fini_array));
  RELOCO_RETURN_IF_ERROR(try_check_table(image, info.preinit_array));
  return {};
}

} // namespace

reloco::result<dynamic_info> dynamic_info::try_parse(const image_view &image, unsigned long vaddr,
                                                     unsigned long size) noexcept {
  dynamic_info info{};
  info.dynamic_vaddr = vaddr;
  info.dynamic_size = size;
  static_cast<void>(RELOCO_TRY(image.try_bytes(vaddr, size)));

  entry_sizes sizes{};
  const unsigned long entry_size = static_cast<unsigned long>(image.word_size()) * 2U;
  const unsigned long count = size / entry_size;
  for (unsigned long index = 0; index < count; ++index) {
    const std::size_t position = RELOCO_TRY(reloco::try_from<std::size_t>(index));
    const dyn_entry entry = RELOCO_TRY(try_read_entry(image, vaddr, position));
    if (!record(info, sizes, entry)) {
      break;
    }
  }
  RELOCO_RETURN_IF_ERROR(try_validate(image, info, sizes));
  return info;
}

bool dynamic_info::bind_now() const noexcept {
  return (flags & df_bind_now) != 0U || (flags_1 & df_1_now) != 0U;
}

bool dynamic_info::text_relocations() const noexcept { return textrel || (flags & df_textrel) != 0U; }

reloco::result<reloco::string_view> dynamic_info::try_needed(const image_view &image, std::size_t index) const noexcept {
  if (index >= needed_count) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  const unsigned long entry_size = static_cast<unsigned long>(image.word_size()) * 2U;
  const unsigned long count = dynamic_size / entry_size;
  std::size_t seen = 0;
  for (unsigned long position = 0; position < count; ++position) {
    const std::size_t slot = RELOCO_TRY(reloco::try_from<std::size_t>(position));
    const dyn_entry entry = RELOCO_TRY(try_read_entry(image, dynamic_vaddr, slot));
    if (entry.tag == dt_null) {
      break;
    }
    if (entry.tag == dt_needed) {
      if (seen == index) {
        return image.try_string(strtab.vaddr, strtab.size, entry.value);
      }
      ++seen;
    }
  }
  return reloco::unexpected(reloco::error::not_found);
}

reloco::result<dynamic_info::filtee> dynamic_info::try_filtee(const image_view &image, std::size_t index) const noexcept {
  if (index >= filtee_count) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  const unsigned long entry_size = static_cast<unsigned long>(image.word_size()) * 2U;
  const unsigned long count = dynamic_size / entry_size;
  std::size_t seen = 0;
  for (unsigned long position = 0; position < count; ++position) {
    const std::size_t slot = RELOCO_TRY(reloco::try_from<std::size_t>(position));
    const dyn_entry entry = RELOCO_TRY(try_read_entry(image, dynamic_vaddr, slot));
    if (entry.tag == dt_null) {
      break;
    }
    if (entry.tag == dt_filter || entry.tag == dt_auxiliary) {
      if (seen == index) {
        return filtee{.name = RELOCO_TRY(image.try_string(strtab.vaddr, strtab.size, entry.value)),
                      .auxiliary = entry.tag == dt_auxiliary};
      }
      ++seen;
    }
  }
  return reloco::unexpected(reloco::error::not_found);
}

reloco::result<reloco::string_view> dynamic_info::try_soname(const image_view &image) const noexcept {
  if (!has_soname) {
    return reloco::unexpected(reloco::error::not_found);
  }
  return image.try_string(strtab.vaddr, strtab.size, soname);
}

reloco::result<reloco::string_view> dynamic_info::try_rpath(const image_view &image) const noexcept {
  if (!has_rpath) {
    return reloco::unexpected(reloco::error::not_found);
  }
  return image.try_string(strtab.vaddr, strtab.size, rpath);
}

reloco::result<reloco::string_view> dynamic_info::try_runpath(const image_view &image) const noexcept {
  if (!has_runpath) {
    return reloco::unexpected(reloco::error::not_found);
  }
  return image.try_string(strtab.vaddr, strtab.size, runpath);
}

} // namespace microlinker::elf
