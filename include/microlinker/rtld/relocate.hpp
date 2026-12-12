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
 * Handled: `NONE`, `RELATIVE` (B + A), the word relocation and `GLOB_DAT` (S + A), `JUMP_SLOT` (S), the TLS
 * relocations and descriptors, `COPY` (the definition's initial data, found skipping the image itself) and
 * `IRELATIVE` (the IFUNC resolver at B + A, called). `IRELATIVE` runs in a second pass, after every other
 * relocation of the image, so a resolver may use its own image's GOT.
 *
 * With `relocation_context::lazy_plt`, the `JUMP_SLOT`s of `DT_JMPREL` are only moved by the load bias, so they
 * point into the image's PLT, and the PLT GOT header gets the trampoline and the cookie (`plt.hpp`); the first call
 * through a slot binds it with `try_bind_lazy_slot`. Everything else is bound immediately. Symbols are resolved by
 * the caller's `Resolver`, which owns the lookup scope:
 *
 * @code
 * auto resolve = [&](std::uint32_t index, const elf::symbol &sym, rtld::symbol_lookup lookup) noexcept
 *     -> reloco::result<symbol_binding> {
 *   ...   // what `sym` binds to: its definition's address (0 for an undefined weak symbol), TLS module, ...
 * };
 * auto stats = rtld::try_relocate<arch::host_arch>(view, dynamic, image.load_bias, resolve);
 * @endcode
 *
 * Targets must be writable through the view: for an image with text relocations (`DT_TEXTREL`), the caller opens
 * its read-only segments first (`try_set_text_writable`).
 */

#include <microlinker/arch/arch.hpp>
#include <microlinker/config.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/elf/symbols.hpp>
#include <microlinker/rtld/ifunc.hpp>
#include <microlinker/rtld/memory.hpp>
#include <microlinker/rtld/plt.hpp>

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
  unsigned long address = 0;  ///< Run-time address of the definition (an IFUNC's resolved implementation); 0 for
                              ///< an unresolved weak reference.
  unsigned long value = 0;    ///< The definition's `st_value`.
  unsigned long size = 0;     ///< The definition's `st_size` (what a `COPY` relocation copies).
  unsigned long tls_module = 0; ///< TLS module id of the defining object, 0 if it has none.
  unsigned long tls_offset = 0; ///< Static TLS offset of that module, valid when `tls_static` (see `static_tls_layout`).
  bool tls_static = false;
};

/** @brief Facts about the object being relocated and the process that relocations need beyond symbols. */
struct RELOCO_COPYABLE relocation_context {
  /// `tls_module` / `tls_offset` / `tls_static` of the object itself, for references to its own TLS block
  /// (symbol index 0).
  symbol_binding tls_self{};
  unsigned long tlsdesc_static = 0;  ///< Address of the static TLS descriptor resolver, 0 if there is none.
  unsigned long tlsdesc_dynamic = 0; ///< Address of the dynamic TLS descriptor resolver, 0 if there is none.
  os::cpu_features cpu{};            ///< Passed to `IRELATIVE` resolvers.
  bool lazy_plt = false;             ///< Leave `JUMP_SLOT`s for lazy binding (needs `plt_resolver` and a PLT GOT).
  unsigned long plt_resolver = 0;    ///< The trampoline, stored in the PLT GOT header.
  unsigned long plt_cookie = 0;      ///< What the trampoline passes back to identify the image.
};

/** @brief Which definitions a reference may bind to. */
enum class symbol_lookup : std::uint8_t {
  normal, ///< The usual rules (the global scope, or the image itself for local bindings).
  copy,   ///< A `COPY` relocation: the first definition in the scope other than the image itself.
};

/**
 * @brief The argument word of a TLS descriptor that uses the dynamic resolver: the module id in the top bits and
 *        the variable's offset in the module's block below them; 16 and 48 bits on 64-bit hosts, 8 and 24 on
 *        32-bit ones. Packing both into the descriptor saves a heap record per descriptor; a variable past the
 *        limits (module 256, or 16 MiB into its block, on 32-bit) cannot be reached through a descriptor.
 */
inline constexpr unsigned tlsdesc_module_shift = sizeof(unsigned long) == 8U ? 48U : 24U;
inline constexpr unsigned long tlsdesc_offset_mask = (1UL << tlsdesc_module_shift) - 1U;
inline constexpr unsigned long tlsdesc_max_module = ~0UL >> tlsdesc_module_shift;

/** @brief Which word of a TLS descriptor is its argument: the second, but the first on Arm (`[argument][entry]`). */
template <arch::arch_id Arch> inline constexpr unsigned tlsdesc_argument_word = Arch == arch::arch_id::arm ? 0U : 1U;

template <typename Resolver>
concept symbol_resolver =
    requires(Resolver &resolve, std::uint32_t index, const elf::symbol &sym, symbol_lookup lookup) {
      { resolve(index, sym, lookup) } noexcept -> std::same_as<reloco::result<symbol_binding>>;
    };

/** @brief How many relocations of each kind were applied. */
struct RELOCO_COPYABLE relocation_stats {
  std::size_t relative = 0; ///< `RELATIVE` and `RELR` entries.
  std::size_t symbolic = 0; ///< Relocations that needed a symbol.
  std::size_t copied = 0;   ///< `COPY` relocations.
  std::size_t ifunc = 0;    ///< `IRELATIVE` relocations (resolvers called).
  std::size_t lazy = 0;     ///< `JUMP_SLOT`s left for lazy binding.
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
                                                 Resolver &resolve, const relocation_context &context,
                                                 relocation_stats &stats) noexcept {
  using traits = arch::arch_traits<Arch>;
  constexpr arch::dynamic_relocations types = traits::relocations;
  symbol_binding binding = context.tls_self;
  binding.value = 0;
  if (r.symbol != 0U) {
    const elf::symbol sym = RELOCO_TRY(elf::try_read_symbol(image, dynamic, r.symbol));
    binding = RELOCO_TRY(resolve(r.symbol, sym, symbol_lookup::normal));
  }
  stats.symbolic = RELOCO_TRY(reloco::checked_add(stats.symbolic, std::size_t{1}));
  if (r.type == types.tls_dtpmod) {
    return image.try_write_word(r.offset, binding.tls_module); // the slot's REL placeholder is not an addend
  }
  if (r.type == types.tls_dtpoff) {
    return image.try_write_word(r.offset, binding.value + addend - traits::tls_dtv_offset);
  }
  if (r.type == types.tls_tpoff || r.type == types.tls_tpoff_neg) {
    if (!binding.tls_static) {
      return reloco::unexpected(reloco::error::unsupported_operation); // the module has no static TLS block
    }
    const unsigned long offset = tp_offset<Arch>(binding, addend);
    return image.try_write_word(r.offset, r.type == types.tls_tpoff ? offset : 0UL - offset);
  }
  // TLSDESC: two words, the entry and its argument (in that order but on Arm). With REL the addend is in the
  // argument word; but on Arm only for a descriptor without a symbol: GNU ld leaves a lazy-binding marker there
  // in the others (glibc ignores the word likewise).
  const auto word = static_cast<unsigned long>(image.word_size());
  constexpr unsigned argument_word = tlsdesc_argument_word<Arch>;
  const unsigned long argument_at = RELOCO_TRY(reloco::checked_add(r.offset, argument_word * word));
  const unsigned long entry_at = RELOCO_TRY(reloco::checked_add(r.offset, (1U - argument_word) * word));
  unsigned long desc_addend = addend;
  if (!rela) {
    desc_addend = Arch == arch::arch_id::arm && r.symbol != 0U ? 0UL : RELOCO_TRY(image.try_read_word(argument_at));
  }
  if (binding.tls_static && context.tlsdesc_static != 0U) {
    RELOCO_RETURN_IF_ERROR(image.try_write_word(argument_at, tp_offset<Arch>(binding, desc_addend)));
    return image.try_write_word(entry_at, context.tlsdesc_static);
  }
  const unsigned long offset = binding.value + desc_addend;
  if (context.tlsdesc_dynamic != 0U && binding.tls_module != 0U && binding.tls_module <= tlsdesc_max_module &&
      offset <= tlsdesc_offset_mask) {
    RELOCO_RETURN_IF_ERROR(image.try_write_word(argument_at, (binding.tls_module << tlsdesc_module_shift) | offset));
    return image.try_write_word(entry_at, context.tlsdesc_dynamic);
  }
  return reloco::unexpected(reloco::error::unsupported_operation);
}

/// `COPY`: the reference's bytes get the definition's initial data, `min(reference, definition)` bytes as glibc copies.
template <typename Resolver>
[[nodiscard]] reloco::result<void> try_apply_copy(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                                  const relocation &r, Resolver &resolve,
                                                  relocation_stats &stats) noexcept {
  if (r.symbol == 0U) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  const elf::symbol sym = RELOCO_TRY(elf::try_read_symbol(image, dynamic, r.symbol));
  const symbol_binding source = RELOCO_TRY(resolve(r.symbol, sym, symbol_lookup::copy));
  const unsigned long size = sym.size < source.size ? sym.size : source.size;
  const reloco::span<std::byte> target = RELOCO_TRY(image.try_bytes(r.offset, size, true));
  if (size != 0U && source.address == 0U) {
    return reloco::unexpected(reloco::error::not_found); // a weak definition that did not resolve
  }
  // The definition lies in an object that is mapped and (being a dependency) already relocated.
  RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
  const reloco::span<std::byte> from = unsafe_bytes(os::address_range{.base = source.address, .size = target.size()});
  RELOCO_END_UNSAFE_BUFFER_USAGE
  for (std::size_t index = 0; index < target.size(); ++index) {
    target[index] = from[index];
  }
  stats.copied = RELOCO_TRY(reloco::checked_add(stats.copied, std::size_t{1}));
  return {};
}

template <arch::arch_id Arch, typename Resolver>
[[nodiscard]] reloco::result<void> try_apply(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                             unsigned long load_bias, const relocation &r, bool rela,
                                             Resolver &resolve, const relocation_context &context,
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
      value = RELOCO_TRY(resolve(r.symbol, sym, symbol_lookup::normal)).address;
    }
    // With REL, GOT and PLT slots hold a placeholder (for PLT slots, the stub address), not an addend.
    if (rela || r.type == types.word) {
      value += addend;
    }
    stats.symbolic = RELOCO_TRY(reloco::checked_add(stats.symbolic, std::size_t{1}));
    return image.try_write_word(r.offset, value);
  }
  if (r.type == types.tls_dtpmod || r.type == types.tls_dtpoff || r.type == types.tls_tpoff ||
      r.type == types.tls_tpoff_neg || r.type == types.tls_desc) {
    return try_apply_tls<Arch>(image, dynamic, r, rela, addend, resolve, context, stats);
  }
  if (r.type == types.copy) {
    return try_apply_copy(image, dynamic, r, resolve, stats);
  }
  return reloco::unexpected(reloco::error::unsupported_operation);
}

/// `IRELATIVE`: the slot gets what the resolver at B + A returns. Run after every other relocation of the image.
[[nodiscard]] inline reloco::result<void> try_apply_irelative(const elf::image_view &image, unsigned long load_bias,
                                                              const relocation &r, bool rela,
                                                              const relocation_context &context,
                                                              relocation_stats &stats) noexcept {
  const unsigned long addend = rela ? r.addend : RELOCO_TRY(image.try_read_word(r.offset));
  stats.ifunc = RELOCO_TRY(reloco::checked_add(stats.ifunc, std::size_t{1}));
  return image.try_write_word(r.offset, call_ifunc_resolver(load_bias + addend, context.cpu));
}

/// The two passes over the relocation tables: `IRELATIVE` waits until everything else in the image is relocated.
enum class relocation_pass : std::uint8_t { main, ifunc };

/// A `JUMP_SLOT` left for lazy binding: its link-time PLT address, moved by the load bias (REL and RELA alike).
[[nodiscard]] inline reloco::result<void> try_apply_lazy_slot(const elf::image_view &image, unsigned long load_bias,
                                                              const relocation &r, relocation_stats &stats) noexcept {
  const unsigned long stub = RELOCO_TRY(image.try_read_word(r.offset));
  stats.lazy = RELOCO_TRY(reloco::checked_add(stats.lazy, std::size_t{1}));
  return image.try_write_word(r.offset, stub + load_bias);
}

template <arch::arch_id Arch, typename Resolver>
[[nodiscard]] reloco::result<void> try_apply_table(const elf::image_view &image, const elf::dynamic_info &dynamic,
                                                   unsigned long load_bias, const elf::table_range &table, bool rela,
                                                   bool plt, Resolver &resolve, const relocation_context &context,
                                                   relocation_pass pass, relocation_stats &stats) noexcept {
  if (!table.present()) {
    return {};
  }
  const unsigned long entry_size = static_cast<unsigned long>(image.word_size()) * (rela ? 3U : 2U);
  const unsigned long count = table.size / entry_size;
  for (unsigned long index = 0; index < count; ++index) {
    const unsigned long at = RELOCO_TRY(try_record_address(table, index, entry_size));
    const relocation r = RELOCO_TRY(try_read_relocation(image, at, rela));
    const bool irelative = r.type == arch::arch_traits<Arch>::relocations.irelative;
    if (irelative != (pass == relocation_pass::ifunc)) {
      continue;
    }
    if (irelative) {
      RELOCO_RETURN_IF_ERROR(try_apply_irelative(image, load_bias, r, rela, context, stats));
    } else if (plt && context.lazy_plt && r.type == arch::arch_traits<Arch>::relocations.jump_slot) {
      RELOCO_RETURN_IF_ERROR(try_apply_lazy_slot(image, load_bias, r, stats));
    } else {
      RELOCO_RETURN_IF_ERROR(try_apply<Arch>(image, dynamic, load_bias, r, rela, resolve, context, stats));
    }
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
 *         for a relocation type not handled yet, `error::permission_denied` for a target
 *         outside the writable segments, `error::out_of_bounds` for a table or target outside the image.
 */
template <arch::arch_id Arch, typename Resolver>
  requires symbol_resolver<Resolver>
[[nodiscard]] reloco::result<relocation_stats> try_relocate(const elf::image_view &image RELOCO_COPIES,
                                                            const elf::dynamic_info &dynamic RELOCO_COPIES,
                                                            unsigned long load_bias, Resolver &resolve,
                                                            relocation_context context RELOCO_COPIES = {}) noexcept {
  static_assert(Arch == arch::host_arch, "only images of the host's own architecture and class are relocated");
  if (image.file_class() != arch::arch_traits<Arch>::file_class) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  relocation_stats stats{};
  RELOCO_RETURN_IF_ERROR(detail::try_apply_relr(image, dynamic.relr, load_bias, stats));
  if (context.lazy_plt && (dynamic.pltgot == 0U || context.plt_resolver == 0U)) {
    return reloco::unexpected(reloco::error::invalid_argument); // nowhere to put the trampoline
  }
  for (const detail::relocation_pass pass : {detail::relocation_pass::main, detail::relocation_pass::ifunc}) {
    RELOCO_RETURN_IF_ERROR(detail::try_apply_table<Arch>(image, dynamic, load_bias, dynamic.rel, false, false, resolve,
                                                         context, pass, stats));
    RELOCO_RETURN_IF_ERROR(detail::try_apply_table<Arch>(image, dynamic, load_bias, dynamic.rela, true, false, resolve,
                                                         context, pass, stats));
    RELOCO_RETURN_IF_ERROR(detail::try_apply_table<Arch>(image, dynamic, load_bias, dynamic.jmprel,
                                                         dynamic.jmprel_is_rela, true, resolve, context, pass, stats));
  }
  if (stats.lazy != 0U) {
    constexpr plt_header_slots header = plt_header_of<Arch>;
    const unsigned long word = image.word_size();
    RELOCO_RETURN_IF_ERROR(image.try_write_word(dynamic.pltgot + header.resolver * word, context.plt_resolver));
    RELOCO_RETURN_IF_ERROR(image.try_write_word(dynamic.pltgot + header.cookie * word, context.plt_cookie));
  }
  return stats;
}

/**
 * @brief Binds `DT_JMPREL` entry `index`, a `JUMP_SLOT` that `try_relocate` left for lazy binding, as immediate
 *        binding would have, and returns the slot's new value: the call's target.
 * @return `error::out_of_bounds` for an index past the table, `error::invalid_argument` if the entry is not a
 *         `JUMP_SLOT`, or the resolver's error.
 */
template <arch::arch_id Arch, typename Resolver>
  requires symbol_resolver<Resolver>
[[nodiscard]] reloco::result<unsigned long> try_bind_lazy_slot(const elf::image_view &image RELOCO_COPIES,
                                                               const elf::dynamic_info &dynamic RELOCO_COPIES,
                                                               unsigned long load_bias, unsigned long index,
                                                               Resolver &resolve,
                                                               relocation_context context RELOCO_COPIES) noexcept {
  const bool rela = dynamic.jmprel_is_rela;
  const unsigned long entry_size = static_cast<unsigned long>(image.word_size()) * (rela ? 3U : 2U);
  if (index >= dynamic.jmprel.size / entry_size) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  const unsigned long at = RELOCO_TRY(detail::try_record_address(dynamic.jmprel, index, entry_size));
  const detail::relocation r = RELOCO_TRY(detail::try_read_relocation(image, at, rela));
  if (r.type != arch::arch_traits<Arch>::relocations.jump_slot) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  context.lazy_plt = false;
  relocation_stats stats{};
  RELOCO_RETURN_IF_ERROR(detail::try_apply<Arch>(image, dynamic, load_bias, r, rela, resolve, context, stats));
  return image.try_read_word(r.offset);
}

} // namespace microlinker::rtld
