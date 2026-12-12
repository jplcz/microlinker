// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file relocate.hpp
 * @brief Applying an image's dynamic relocations.
 *
 * `try_relocate<Arch>` processes `DT_RELR`, `DT_REL`, `DT_RELA` and the PLT relocations (`DT_JMPREL`) of one
 * image through its `image_view`, so every target must lie in a writable segment. The relocation numbers come
 * from `arch_traits<Arch>`.
 *
 * Handled now: `NONE`, `RELATIVE` (B + A), the word relocation and `GLOB_DAT` (S + A), and `JUMP_SLOT` (S),
 * all bound immediately. Symbols are resolved by the caller's `Resolver`, which owns the lookup scope:
 *
 * @code
 * auto resolve = [&](std::uint32_t index, const elf::symbol &sym) noexcept -> reloco::result<std::uint64_t> {
 *   ...   // run-time address of the definition of `sym`, or 0 for an undefined weak symbol
 * };
 * auto stats = rtld::try_relocate<arch::host_arch>(view, dynamic, image.load_bias, resolve);
 * @endcode
 *
 * Not yet: lazy binding, `COPY`, `IRELATIVE`, TLS and TLS descriptor relocations, `DT_TEXTREL`; they fail with
 * `error::unsupported_operation`.
 */

#include <microlinker/arch/arch.hpp>
#include <microlinker/config.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/elf/symbols.hpp>

#include <reloco/convert.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>

namespace microlinker::rtld {

/** @brief Resolves symbol `index` (`sym`) of the image being relocated to a run-time address. */
/**
 * @brief What a symbol reference binds to.
 *
 * For an ordinary symbol only `address` matters. For a TLS symbol (`STT_TLS`), `address` is unused and the
 * relocation is computed from `value` (the variable's offset in its module's TLS block) and the defining module.
 */
struct RELOCO_COPYABLE symbol_binding {
  std::uint64_t address = 0;  ///< Run-time address of the definition; 0 for an unresolved weak reference.
  std::uint64_t value = 0;    ///< The definition's `st_value`.
  std::uint64_t tls_module = 0; ///< TLS module id of the defining object, 0 if it has none.
  std::uint64_t tls_offset = 0; ///< Static TLS offset of that module, valid when `tls_static` (see `static_tls_layout`).
  bool tls_static = false;
};

/** @brief TLS facts about the object being relocated, for references to its own TLS block (symbol index 0). */
struct RELOCO_COPYABLE tls_relocation_context {
  symbol_binding self{};          ///< `tls_module` / `tls_offset` / `tls_static` of the object itself.
  std::uint64_t tlsdesc_static = 0; ///< Address of the static TLS descriptor resolver, 0 if there is none.
};

template <typename Resolver>
concept symbol_resolver = requires(Resolver &resolve, std::uint32_t index, const elf::symbol &sym) {
  { resolve(index, sym) } noexcept -> std::same_as<reloco::result<symbol_binding>>;
};

/** @brief How many relocations of each kind were applied. */
struct RELOCO_COPYABLE relocation_stats {
  std::size_t relative = 0; ///< `RELATIVE` and `RELR` entries.
  std::size_t symbolic = 0; ///< Relocations that needed a symbol.
};

namespace detail {

struct RELOCO_COPYABLE relocation {
  std::uint64_t offset = 0;
  std::uint32_t type = 0;
  std::uint32_t symbol = 0;
  std::uint64_t addend = 0; ///< Two's complement; RELA only.
};

/// Address of record `index` in a table of `entry_size`-byte records.
RELOCO_SAFE_MATH [[nodiscard]] inline reloco::result<std::uint64_t>
try_record_address(const elf::table_range &table, std::uint64_t index, std::uint64_t entry_size) noexcept {
  const std::uint64_t offset = RELOCO_TRY(reloco::checked_mul(index, entry_size));
  return reloco::checked_add(table.vaddr, offset);
}

[[nodiscard]] inline reloco::result<relocation> try_read_relocation(const elf::image_view &image, std::uint64_t at,
                                                                    bool rela) noexcept {
  const std::uint64_t word = image.word_size();
  const std::uint64_t info_at = RELOCO_TRY(reloco::checked_add(at, word));
  relocation r{};
  r.offset = RELOCO_TRY(image.try_read_word(at));
  const std::uint64_t info = RELOCO_TRY(image.try_read_word(info_at));
  if (image.file_class() == elf::elf_class::elf64) {
    r.type = static_cast<std::uint32_t>(info & 0xffffffffU);
    r.symbol = static_cast<std::uint32_t>(info >> 32U);
  } else {
    r.type = static_cast<std::uint32_t>(info & 0xffU);
    r.symbol = static_cast<std::uint32_t>((info >> 8U) & 0xffffffU);
  }
  if (rela) {
    const std::uint64_t addend_at = RELOCO_TRY(reloco::checked_add(info_at, word));
    const std::uint64_t raw = RELOCO_TRY(image.try_read_word(addend_at));
    // ELF32 addends are 32-bit signed: sign-extend so that modular arithmetic below wraps correctly.
    r.addend = image.file_class() == elf::elf_class::elf64
                   ? raw
                   : std::bit_cast<std::uint64_t>(std::int64_t{std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(raw & 0xffffffffU))});
  }
  return r;
}

/// Truncates an address computed modulo 2^64 to the image's word size.
[[nodiscard]] inline std::uint64_t to_word(const elf::image_view &image, std::uint64_t value) noexcept {
  return image.file_class() == elf::elf_class::elf64 ? value : (value & 0xffffffffU);
}

/// Offset of a TLS variable from the thread pointer, for a module in static TLS (modular arithmetic).
template <arch::arch_id Arch>
[[nodiscard]] std::uint64_t tp_offset(const symbol_binding &binding, std::uint64_t addend) noexcept {
  if constexpr (arch::arch_traits<Arch>::tls == arch::tls_variant::variant_1) {
    return binding.tls_offset + binding.value + addend; // blocks above the thread pointer
  } else {
    return binding.value + addend - binding.tls_offset; // blocks below it: a negative offset
  }
}

template <arch::arch_id Arch, typename Resolver>
[[nodiscard]] reloco::result<void> try_apply_tls(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                                 const relocation &r, bool rela, std::uint64_t addend,
                                                 Resolver &resolve, const tls_relocation_context &tls,
                                                 relocation_stats &stats) noexcept {
  using traits = arch::arch_traits<Arch>;
  constexpr arch::dynamic_relocations types = traits::relocations;
  symbol_binding binding = tls.self;
  binding.value = 0;
  if (r.symbol != 0U) {
    const elf::symbol sym = RELOCO_TRY(elf::try_read_symbol(image, dynamic, r.symbol));
    binding = RELOCO_TRY(resolve(r.symbol, sym));
  }
  stats.symbolic = RELOCO_TRY(reloco::checked_add(stats.symbolic, std::size_t{1}));
  if (r.type == types.tls_dtpmod) {
    return image.try_write_word(r.offset, binding.tls_module); // the slot's REL placeholder is not an addend
  }
  if (r.type == types.tls_dtpoff) {
    return image.try_write_word(r.offset, to_word(image, binding.value + addend - traits::tls_dtv_offset));
  }
  if (!binding.tls_static) {
    return reloco::unexpected(reloco::error::unsupported_operation); // the module has no static TLS block
  }
  if (r.type == types.tls_tpoff) {
    return image.try_write_word(r.offset, to_word(image, tp_offset<Arch>(binding, addend)));
  }
  // TLSDESC: two words, [resolver][argument]. Only RELA, and only for modules in static TLS, so far.
  if (!rela || tls.tlsdesc_static == 0U) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  const std::uint64_t argument_at = RELOCO_TRY(reloco::checked_add(r.offset, std::uint64_t{image.word_size()}));
  RELOCO_RETURN_IF_ERROR(image.try_write_word(argument_at, to_word(image, tp_offset<Arch>(binding, addend))));
  return image.try_write_word(r.offset, to_word(image, tls.tlsdesc_static));
}

template <arch::arch_id Arch, typename Resolver>
[[nodiscard]] reloco::result<void> try_apply(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                             std::uint64_t load_bias, const relocation &r, bool rela,
                                             Resolver &resolve, const tls_relocation_context &tls,
                                             relocation_stats &stats) noexcept {
  constexpr arch::dynamic_relocations types = arch::arch_traits<Arch>::relocations;
  if (r.type == types.none) {
    return {};
  }
  // Address arithmetic is modular by definition (B + A, S + A wrap like the hardware does).
  const std::uint64_t addend = rela ? r.addend : RELOCO_TRY(image.try_read_word(r.offset));
  if (r.type == types.relative) {
    stats.relative = RELOCO_TRY(reloco::checked_add(stats.relative, std::size_t{1}));
    return image.try_write_word(r.offset, to_word(image, load_bias + addend));
  }
  if (r.type == types.word || r.type == types.glob_dat || r.type == types.jump_slot) {
    std::uint64_t value = 0;
    if (r.symbol != 0U) {
      const elf::symbol sym = RELOCO_TRY(elf::try_read_symbol(image, dynamic, r.symbol));
      value = RELOCO_TRY(resolve(r.symbol, sym)).address;
    }
    // With REL, GOT and PLT slots hold a placeholder (for PLT slots, the stub address), not an addend.
    if (rela || r.type == types.word) {
      value += addend;
    }
    stats.symbolic = RELOCO_TRY(reloco::checked_add(stats.symbolic, std::size_t{1}));
    return image.try_write_word(r.offset, to_word(image, value));
  }
  if (r.type == types.tls_dtpmod || r.type == types.tls_dtpoff || r.type == types.tls_tpoff ||
      r.type == types.tls_desc) {
    return try_apply_tls<Arch>(image, dynamic, r, rela, addend, resolve, tls, stats);
  }
  return reloco::unexpected(reloco::error::unsupported_operation);
}

template <arch::arch_id Arch, typename Resolver>
[[nodiscard]] reloco::result<void> try_apply_table(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                                   std::uint64_t load_bias, const elf::table_range &table, bool rela,
                                                   Resolver &resolve, const tls_relocation_context &tls,
                                                   relocation_stats &stats) noexcept {
  if (!table.present()) {
    return {};
  }
  const std::uint64_t entry_size = std::uint64_t{image.word_size()} * (rela ? 3U : 2U);
  const std::uint64_t count = table.size / entry_size;
  for (std::uint64_t index = 0; index < count; ++index) {
    const std::uint64_t at = RELOCO_TRY(try_record_address(table, index, entry_size));
    const relocation r = RELOCO_TRY(try_read_relocation(image, at, rela));
    RELOCO_RETURN_IF_ERROR(try_apply<Arch>(image, dynamic, load_bias, r, rela, resolve, tls, stats));
  }
  return {};
}

/// `DT_RELR`: an address entry relocates one word, then each bitmap entry relocates up to word-bits - 1 more.
[[nodiscard]] inline reloco::result<void> try_apply_relr(const elf::image_view &image, const elf::table_range &table,
                                                         std::uint64_t load_bias, relocation_stats &stats) noexcept {
  if (!table.present()) {
    return {};
  }
  const std::uint64_t word = image.word_size();
  const std::uint64_t word_bits = word * 8U;
  const std::uint64_t count = table.size / word;
  std::uint64_t next = 0;
  for (std::uint64_t index = 0; index < count; ++index) {
    const std::uint64_t at = RELOCO_TRY(try_record_address(table, index, word));
    const std::uint64_t entry = RELOCO_TRY(image.try_read_word(at));
    if ((entry & 1U) == 0U) {
      const std::uint64_t value = RELOCO_TRY(image.try_read_word(entry));
      RELOCO_RETURN_IF_ERROR(image.try_write_word(entry, to_word(image, value + load_bias)));
      stats.relative = RELOCO_TRY(reloco::checked_add(stats.relative, std::size_t{1}));
      next = RELOCO_TRY(reloco::checked_add(entry, word));
      continue;
    }
    for (std::uint64_t bit = 1; bit < word_bits; ++bit) {
      if (((entry >> bit) & 1U) != 0U) {
        const std::uint64_t target = RELOCO_TRY(try_record_address(elf::table_range{.vaddr = next}, bit - 1U, word));
        const std::uint64_t value = RELOCO_TRY(image.try_read_word(target));
        RELOCO_RETURN_IF_ERROR(image.try_write_word(target, to_word(image, value + load_bias)));
        stats.relative = RELOCO_TRY(reloco::checked_add(stats.relative, std::size_t{1}));
      }
    }
    next = RELOCO_TRY(try_record_address(elf::table_range{.vaddr = next}, word_bits - 1U, word));
  }
  return {};
}

} // namespace detail

/**
 * @brief Applies every dynamic relocation of the image behind `image` (loaded with bias `load_bias`).
 * @return Counts of applied relocations, or the first error: the resolver's, `error::unsupported_operation`
 *         for a relocation type not handled yet (or `DT_TEXTREL`), `error::permission_denied` for a target
 *         outside the writable segments, `error::out_of_bounds` for a table or target outside the image.
 */
template <arch::arch_id Arch, typename Resolver>
  requires symbol_resolver<Resolver>
[[nodiscard]] reloco::result<relocation_stats> try_relocate(const elf::image_view &image RELOCO_COPIES,
                                                            const elf::dynamic_info &dynamic RELOCO_COPIES,
                                                            std::uint64_t load_bias, Resolver &resolve,
                                                            tls_relocation_context tls RELOCO_COPIES = {}) noexcept {
  if (dynamic.textrel) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  relocation_stats stats{};
  RELOCO_RETURN_IF_ERROR(detail::try_apply_relr(image, dynamic.relr, load_bias, stats));
  RELOCO_RETURN_IF_ERROR(
      detail::try_apply_table<Arch>(image, dynamic, load_bias, dynamic.rel, false, resolve, tls, stats));
  RELOCO_RETURN_IF_ERROR(
      detail::try_apply_table<Arch>(image, dynamic, load_bias, dynamic.rela, true, resolve, tls, stats));
  RELOCO_RETURN_IF_ERROR(detail::try_apply_table<Arch>(image, dynamic, load_bias, dynamic.jmprel,
                                                       dynamic.jmprel_is_rela, resolve, tls, stats));
  return stats;
}

} // namespace microlinker::rtld
