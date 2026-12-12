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
 * Only an image of the host's own class is relocated (`Arch` must be `arch::host_arch`): relocated code runs in
 * this address space, so all arithmetic is in the native word, `unsigned long`, and wraps exactly as the image's
 * words do. There is no widening to 64 bits and masking back.
 *
 * Handled now: `NONE`, `RELATIVE` (B + A), the word relocation and `GLOB_DAT` (S + A), and `JUMP_SLOT` (S),
 * all bound immediately. Symbols are resolved by the caller's `Resolver`, which owns the lookup scope:
 *
 * @code
 * auto resolve = [&](std::uint32_t index, const elf::symbol &sym) noexcept -> reloco::result<symbol_binding> {
 *   ...   // what `sym` binds to: its definition's address (0 for an undefined weak symbol), TLS module, ...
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
  unsigned long address = 0;  ///< Run-time address of the definition; 0 for an unresolved weak reference.
  unsigned long value = 0;    ///< The definition's `st_value`.
  unsigned long tls_module = 0; ///< TLS module id of the defining object, 0 if it has none.
  unsigned long tls_offset = 0; ///< Static TLS offset of that module, valid when `tls_static` (see `static_tls_layout`).
  bool tls_static = false;
};

/** @brief TLS facts about the object being relocated, for references to its own TLS block (symbol index 0). */
struct RELOCO_COPYABLE tls_relocation_context {
  symbol_binding self{};          ///< `tls_module` / `tls_offset` / `tls_static` of the object itself.
  unsigned long tlsdesc_static = 0; ///< Address of the static TLS descriptor resolver, 0 if there is none.
  unsigned long tlsdesc_dynamic = 0; ///< Address of the dynamic TLS descriptor resolver, 0 if there is none.
};

/**
 * @brief The argument word of a TLS descriptor that uses the dynamic resolver: the module id in the top 16 bits
 *        and the variable's offset in the module's block in the low 48. Packing both into the descriptor saves a
 *        heap record per descriptor; it needs a 64-bit word, so 32-bit hosts have no dynamic descriptors.
 */
inline constexpr bool tlsdesc_packed = sizeof(unsigned long) == 8U;
inline constexpr unsigned tlsdesc_module_shift = 48;
inline constexpr unsigned long tlsdesc_offset_mask = ~0UL >> 16U; // the low 48 bits (when tlsdesc_packed)
inline constexpr unsigned long tlsdesc_max_module = 0xffffU;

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
  unsigned long offset = 0;
  std::uint32_t type = 0;
  std::uint32_t symbol = 0;
  unsigned long addend = 0; ///< Two's complement; RELA only.
};

/// Address of record `index` in a table of `entry_size`-byte records.
RELOCO_SAFE_MATH [[nodiscard]] inline reloco::result<unsigned long>
try_record_address(const elf::table_range &table, unsigned long index, unsigned long entry_size) noexcept {
  const unsigned long offset = RELOCO_TRY(reloco::checked_mul(index, entry_size));
  return reloco::checked_add(table.vaddr, offset);
}

[[nodiscard]] inline reloco::result<relocation> try_read_relocation(const elf::image_view &image, unsigned long at,
                                                                    bool rela) noexcept {
  const unsigned long word = image.word_size();
  const unsigned long info_at = RELOCO_TRY(reloco::checked_add(at, word));
  relocation r{};
  r.offset = RELOCO_TRY(image.try_read_word(at));
  const unsigned long info = RELOCO_TRY(image.try_read_word(info_at));
  if constexpr (sizeof(unsigned long) == 8U) { // ELF64_R_SYM / ELF64_R_TYPE (the image's class is the host's)
    r.type = static_cast<std::uint32_t>(info & 0xffffffffU);
    r.symbol = static_cast<std::uint32_t>(info >> 32U);
  } else { // ELF32_R_SYM / ELF32_R_TYPE
    r.type = static_cast<std::uint32_t>(info & 0xffU);
    r.symbol = static_cast<std::uint32_t>((info >> 8U) & 0xffffffU);
  }
  if (rela) {
    // Two's complement in the native word: adding it wraps exactly like the signed addend would.
    const unsigned long addend_at = RELOCO_TRY(reloco::checked_add(info_at, word));
    r.addend = RELOCO_TRY(image.try_read_word(addend_at));
  }
  return r;
}

/// Offset of a TLS variable from the thread pointer, for a module in static TLS (modular arithmetic).
template <arch::arch_id Arch>
[[nodiscard]] unsigned long tp_offset(const symbol_binding &binding, unsigned long addend) noexcept {
  if constexpr (arch::arch_traits<Arch>::tls == arch::tls_variant::variant_1) {
    return binding.tls_offset + binding.value + addend; // blocks above the thread pointer
  } else {
    return binding.value + addend - binding.tls_offset; // blocks below it: a negative offset
  }
}

template <arch::arch_id Arch, typename Resolver>
[[nodiscard]] reloco::result<void> try_apply_tls(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                                 const relocation &r, bool rela, unsigned long addend,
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
    return image.try_write_word(r.offset, binding.value + addend - traits::tls_dtv_offset);
  }
  if (r.type == types.tls_tpoff) {
    if (!binding.tls_static) {
      return reloco::unexpected(reloco::error::unsupported_operation); // the module has no static TLS block
    }
    return image.try_write_word(r.offset, tp_offset<Arch>(binding, addend));
  }
  // TLSDESC: two words, [resolver][argument]. Only RELA.
  if (!rela) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  const unsigned long argument_at = RELOCO_TRY(reloco::checked_add(r.offset, static_cast<unsigned long>(image.word_size())));
  if (binding.tls_static && tls.tlsdesc_static != 0U) {
    RELOCO_RETURN_IF_ERROR(image.try_write_word(argument_at, tp_offset<Arch>(binding, addend)));
    return image.try_write_word(r.offset, tls.tlsdesc_static);
  }
  if constexpr (tlsdesc_packed) {
    const unsigned long offset = binding.value + addend;
    if (tls.tlsdesc_dynamic != 0U && binding.tls_module != 0U && binding.tls_module <= tlsdesc_max_module &&
        offset <= tlsdesc_offset_mask) {
      RELOCO_RETURN_IF_ERROR(image.try_write_word(argument_at, (binding.tls_module << tlsdesc_module_shift) | offset));
      return image.try_write_word(r.offset, tls.tlsdesc_dynamic);
    }
  }
  return reloco::unexpected(reloco::error::unsupported_operation);
}

template <arch::arch_id Arch, typename Resolver>
[[nodiscard]] reloco::result<void> try_apply(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                             unsigned long load_bias, const relocation &r, bool rela,
                                             Resolver &resolve, const tls_relocation_context &tls,
                                             relocation_stats &stats) noexcept {
  constexpr arch::dynamic_relocations types = arch::arch_traits<Arch>::relocations;
  if (r.type == types.none) {
    return {};
  }
  // Address arithmetic is modular by definition (B + A, S + A wrap like the hardware does).
  const unsigned long addend = rela ? r.addend : RELOCO_TRY(image.try_read_word(r.offset));
  if (r.type == types.relative) {
    stats.relative = RELOCO_TRY(reloco::checked_add(stats.relative, std::size_t{1}));
    return image.try_write_word(r.offset, load_bias + addend);
  }
  if (r.type == types.word || r.type == types.glob_dat || r.type == types.jump_slot) {
    unsigned long value = 0;
    if (r.symbol != 0U) {
      const elf::symbol sym = RELOCO_TRY(elf::try_read_symbol(image, dynamic, r.symbol));
      value = RELOCO_TRY(resolve(r.symbol, sym)).address;
    }
    // With REL, GOT and PLT slots hold a placeholder (for PLT slots, the stub address), not an addend.
    if (rela || r.type == types.word) {
      value += addend;
    }
    stats.symbolic = RELOCO_TRY(reloco::checked_add(stats.symbolic, std::size_t{1}));
    return image.try_write_word(r.offset, value);
  }
  if (r.type == types.tls_dtpmod || r.type == types.tls_dtpoff || r.type == types.tls_tpoff ||
      r.type == types.tls_desc) {
    return try_apply_tls<Arch>(image, dynamic, r, rela, addend, resolve, tls, stats);
  }
  return reloco::unexpected(reloco::error::unsupported_operation);
}

template <arch::arch_id Arch, typename Resolver>
[[nodiscard]] reloco::result<void> try_apply_table(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                                   unsigned long load_bias, const elf::table_range &table, bool rela,
                                                   Resolver &resolve, const tls_relocation_context &tls,
                                                   relocation_stats &stats) noexcept {
  if (!table.present()) {
    return {};
  }
  const unsigned long entry_size = static_cast<unsigned long>(image.word_size()) * (rela ? 3U : 2U);
  const unsigned long count = table.size / entry_size;
  for (unsigned long index = 0; index < count; ++index) {
    const unsigned long at = RELOCO_TRY(try_record_address(table, index, entry_size));
    const relocation r = RELOCO_TRY(try_read_relocation(image, at, rela));
    RELOCO_RETURN_IF_ERROR(try_apply<Arch>(image, dynamic, load_bias, r, rela, resolve, tls, stats));
  }
  return {};
}

/// `DT_RELR`: an address entry relocates one word, then each bitmap entry relocates up to word-bits - 1 more.
[[nodiscard]] inline reloco::result<void> try_apply_relr(const elf::image_view &image, const elf::table_range &table,
                                                         unsigned long load_bias, relocation_stats &stats) noexcept {
  if (!table.present()) {
    return {};
  }
  const unsigned long word = image.word_size();
  const unsigned long word_bits = word * 8U;
  const unsigned long count = table.size / word;
  unsigned long next = 0;
  for (unsigned long index = 0; index < count; ++index) {
    const unsigned long at = RELOCO_TRY(try_record_address(table, index, word));
    const unsigned long entry = RELOCO_TRY(image.try_read_word(at));
    if ((entry & 1U) == 0U) {
      const unsigned long value = RELOCO_TRY(image.try_read_word(entry));
      RELOCO_RETURN_IF_ERROR(image.try_write_word(entry, value + load_bias));
      stats.relative = RELOCO_TRY(reloco::checked_add(stats.relative, std::size_t{1}));
      next = RELOCO_TRY(reloco::checked_add(entry, word));
      continue;
    }
    for (unsigned long bit = 1; bit < word_bits; ++bit) {
      if (((entry >> bit) & 1U) != 0U) {
        const unsigned long target = RELOCO_TRY(try_record_address(elf::table_range{.vaddr = next}, bit - 1U, word));
        const unsigned long value = RELOCO_TRY(image.try_read_word(target));
        RELOCO_RETURN_IF_ERROR(image.try_write_word(target, value + load_bias));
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
                                                            unsigned long load_bias, Resolver &resolve,
                                                            tls_relocation_context tls RELOCO_COPIES = {}) noexcept {
  static_assert(Arch == arch::host_arch, "only images of the host's own architecture and class are relocated");
  if (image.file_class() != arch::arch_traits<Arch>::file_class) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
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
