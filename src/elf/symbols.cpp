// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/elf/symbols.hpp>
#include <microlinker/elf/versions.hpp>

#include <reloco/convert.hpp>
#include <reloco/int_ops.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {
namespace {

[[nodiscard]] std::uint32_t char_code(char c) noexcept { return std::uint32_t{static_cast<unsigned char>(c)}; }

/// Does definition `index` (with `DT_VERSYM` entry `raw`) satisfy `version`? glibc's `check_match` rules.
[[nodiscard]] reloco::result<bool> try_version_matches(const image_view &image, const dynamic_info &dynamic,
                                                       std::uint16_t raw, const version_request &version) noexcept {
  const auto index = static_cast<std::uint16_t>(raw & versym_index_mask);
  const bool hidden = (raw & versym_hidden) != 0U;
  if (version.name.empty()) {
    return index <= ver_ndx_global || !hidden; // unversioned reference: base or default version only
  }
  auto definition = try_find_version_definition(image, dynamic, index);
  if (definition.has_value()) {
    if (definition->hash == version.hash && definition->name == version.name) {
      return true;
    }
    return false; // a different named version
  }
  if (definition.error() != reloco::error::not_found) {
    return reloco::unexpected(definition.error());
  }
  return !version.hidden && !hidden; // the index names no version: as good as unversioned
}

/// A defined, exported symbol named `name`, in the version `version` asks for?
[[nodiscard]] reloco::result<bool> try_matches(const image_view &image, const dynamic_info &dynamic,
                                               std::uint32_t index, const symbol &sym, reloco::string_view name,
                                               const version_request &version) noexcept {
  if (!sym.defined() || sym.binding() == stb_local) {
    return false;
  }
  const reloco::string_view candidate = RELOCO_TRY(try_symbol_name(image, dynamic, sym));
  if (candidate != name) {
    return false;
  }
  auto raw = try_version_index(image, dynamic, index);
  if (!raw.has_value()) {
    if (raw.error() == reloco::error::not_found) {
      return true; // the object has no version table: any reference accepts its definitions
    }
    return reloco::unexpected(raw.error());
  }
  return try_version_matches(image, dynamic, *raw, version);
}

/// Address `base + index * scale`, checked.
RELOCO_SAFE_MATH [[nodiscard]] reloco::result<std::uint64_t> try_element(std::uint64_t base, std::uint64_t index,
                                                                        std::uint64_t scale) noexcept {
  const std::uint64_t offset = RELOCO_TRY(reloco::checked_mul(index, scale));
  return reloco::checked_add(base, offset);
}

/// 32-bit word `index` of the table at `base`.
[[nodiscard]] reloco::result<std::uint32_t> try_u32(const image_view &image, std::uint64_t base,
                                                    std::uint64_t index) noexcept {
  const std::uint64_t at = RELOCO_TRY(try_element(base, index, 4));
  return image.try_read_u32(at);
}

// Hash arithmetic below is modular by definition (bucket = hash % nbuckets, bloom bit selection), so these
// functions are not RELOCO_SAFE_MATH; every table address is still computed with checked operations.
[[nodiscard]] reloco::result<symbol_match> try_find_gnu(const image_view &image, const dynamic_info &dynamic,
                                                        reloco::string_view name,
                                                        const version_request &version) noexcept {
  const std::uint64_t table = dynamic.gnu_hash;
  const std::uint32_t nbuckets = RELOCO_TRY(try_u32(image, table, 0));
  const std::uint32_t symoffset = RELOCO_TRY(try_u32(image, table, 1));
  const std::uint32_t bloom_size = RELOCO_TRY(try_u32(image, table, 2));
  const std::uint32_t bloom_shift = RELOCO_TRY(try_u32(image, table, 3));
  if (nbuckets == 0U || bloom_size == 0U) {
    return reloco::unexpected(reloco::error::not_found);
  }

  const std::uint32_t hash = gnu_hash(name);
  const std::uint64_t word = image.word_size();
  const std::uint64_t word_bits = word * 8U;
  const std::uint64_t bloom = RELOCO_TRY(try_element(table, 4, 4));
  const std::uint64_t bloom_index = (std::uint64_t{hash} / word_bits) % std::uint64_t{bloom_size};
  const std::uint64_t bloom_at = RELOCO_TRY(try_element(bloom, bloom_index, word));
  const std::uint64_t bloom_word = RELOCO_TRY(image.try_read_word(bloom_at));
  const std::uint64_t bit_low = std::uint64_t{hash} % word_bits;
  const std::uint64_t bit_high = (std::uint64_t{hash} >> (bloom_shift & 31U)) % word_bits;
  const std::uint64_t mask = (std::uint64_t{1} << bit_low) | (std::uint64_t{1} << bit_high);
  if ((bloom_word & mask) != mask) {
    return reloco::unexpected(reloco::error::not_found);
  }

  const std::uint64_t buckets = RELOCO_TRY(try_element(bloom, bloom_size, word));
  const std::uint64_t chains = RELOCO_TRY(try_element(buckets, nbuckets, 4));
  std::uint32_t index = RELOCO_TRY(try_u32(image, buckets, hash % nbuckets));
  if (index < symoffset) {
    return reloco::unexpected(reloco::error::not_found);
  }
  // Each step reads the next chain word through the image view, so a chain without a terminator ends at the
  // image boundary with an error rather than running on.
  for (;;) {
    const std::uint32_t chain_hash = RELOCO_TRY(try_u32(image, chains, index - symoffset));
    if ((chain_hash | 1U) == (hash | 1U)) {
      const symbol sym = RELOCO_TRY(try_read_symbol(image, dynamic, index));
      if (RELOCO_TRY(try_matches(image, dynamic, index, sym, name, version))) {
        return symbol_match{.index = index, .sym = sym};
      }
    }
    if ((chain_hash & 1U) != 0U) {
      return reloco::unexpected(reloco::error::not_found);
    }
    index = RELOCO_TRY(reloco::checked_add(index, std::uint32_t{1}));
  }
}

[[nodiscard]] reloco::result<symbol_match> try_find_sysv(const image_view &image, const dynamic_info &dynamic,
                                                         reloco::string_view name,
                                                         const version_request &version) noexcept {
  const std::uint64_t table = dynamic.hash;
  const std::uint32_t nbucket = RELOCO_TRY(try_u32(image, table, 0));
  const std::uint32_t nchain = RELOCO_TRY(try_u32(image, table, 1));
  if (nbucket == 0U) {
    return reloco::unexpected(reloco::error::not_found);
  }
  const std::uint64_t buckets = RELOCO_TRY(try_element(table, 2, 4));
  const std::uint64_t chains = RELOCO_TRY(try_element(buckets, nbucket, 4));
  std::uint32_t index = RELOCO_TRY(try_u32(image, buckets, sysv_hash(name) % nbucket));
  // A chain visits each of the nchain symbols at most once; more steps than that means a cycle.
  for (std::uint32_t steps = 0; index != 0U; ++steps) {
    if (steps >= nchain || index >= nchain) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const symbol sym = RELOCO_TRY(try_read_symbol(image, dynamic, index));
    if (RELOCO_TRY(try_matches(image, dynamic, index, sym, name, version))) {
      return symbol_match{.index = index, .sym = sym};
    }
    index = RELOCO_TRY(try_u32(image, chains, index));
  }
  return reloco::unexpected(reloco::error::not_found);
}

} // namespace

std::uint32_t gnu_hash(reloco::string_view name) noexcept {
  std::uint32_t hash = 5381U;
  for (const char c : name) {
    hash = static_cast<std::uint32_t>((hash << 5U) + hash + char_code(c)); // hash * 33 + c, modulo 2^32
  }
  return hash;
}

std::uint32_t sysv_hash(reloco::string_view name) noexcept {
  std::uint32_t hash = 0;
  for (const char c : name) {
    hash = static_cast<std::uint32_t>((hash << 4U) + char_code(c));
    const std::uint32_t high = hash & 0xf0000000U;
    if (high != 0U) {
      hash ^= high >> 24U;
    }
    hash &= ~high;
  }
  return hash;
}

reloco::result<symbol> try_read_symbol(const image_view &image, const dynamic_info &dynamic,
                                       std::uint64_t index) noexcept {
  if (dynamic.symtab == 0U) {
    return reloco::unexpected(reloco::error::not_found);
  }
  const std::uint64_t at = RELOCO_TRY(try_element(dynamic.symtab, index, dynamic_info::symbol_size(image.file_class())));
  // Field offsets of Elf64_Sym / Elf32_Sym.
  const bool is64 = image.file_class() == elf_class::elf64;
  const std::uint64_t info_at = RELOCO_TRY(reloco::checked_add(at, std::uint64_t{is64 ? 4U : 12U}));
  const std::uint64_t other_at = RELOCO_TRY(reloco::checked_add(at, std::uint64_t{is64 ? 5U : 13U}));
  const std::uint64_t shndx_at = RELOCO_TRY(reloco::checked_add(at, std::uint64_t{is64 ? 6U : 14U}));
  const std::uint64_t value_at = RELOCO_TRY(reloco::checked_add(at, std::uint64_t{is64 ? 8U : 4U}));
  const std::uint64_t size_at = RELOCO_TRY(reloco::checked_add(at, std::uint64_t{is64 ? 16U : 8U}));
  symbol sym{};
  sym.name = RELOCO_TRY(image.try_read_u32(at));
  sym.info = RELOCO_TRY(image.try_read_u8(info_at));
  sym.other = RELOCO_TRY(image.try_read_u8(other_at));
  sym.shndx = RELOCO_TRY(image.try_read_u16(shndx_at));
  sym.value = RELOCO_TRY(image.try_read_word(value_at));
  sym.size = RELOCO_TRY(image.try_read_word(size_at));
  return sym;
}

reloco::result<reloco::string_view> try_symbol_name(const image_view &image, const dynamic_info &dynamic,
                                                    const symbol &sym) noexcept {
  return image.try_string(dynamic.strtab.vaddr, dynamic.strtab.size, sym.name);
}

reloco::result<symbol_match> try_find_symbol(const image_view &image, const dynamic_info &dynamic,
                                             reloco::string_view name, version_request version) noexcept {
  if (dynamic.gnu_hash != 0U) {
    return try_find_gnu(image, dynamic, name, version);
  }
  if (dynamic.hash != 0U) {
    return try_find_sysv(image, dynamic, name, version);
  }
  return reloco::unexpected(reloco::error::unsupported_operation);
}

} // namespace microlinker::elf
