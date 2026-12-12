// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file symbols.hpp
 * @brief Dynamic symbol table access and name lookup through the image's own hash tables.
 *
 * Lookups use `DT_GNU_HASH` when present, otherwise `DT_HASH`; no index is built and nothing is copied (README
 * design point 3). Chains are walked through `image_view`, so a malformed table fails with an error instead of
 * reading outside the image, and SysV chains are bounded so a cyclic chain cannot loop forever.
 *
 * Lookup is version-aware (`DT_VERSYM` / `DT_VERDEF`, see `version_request`), with glibc's matching rules.
 */

#include <microlinker/config.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/image_view.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {

inline constexpr std::uint16_t shn_undef = 0;
inline constexpr std::uint16_t shn_abs = 0xfff1;

inline constexpr std::uint8_t stb_local = 0;
inline constexpr std::uint8_t stb_global = 1;
inline constexpr std::uint8_t stb_weak = 2;
inline constexpr std::uint8_t stb_gnu_unique = 10;

inline constexpr std::uint8_t stt_notype = 0;
inline constexpr std::uint8_t stt_object = 1;
inline constexpr std::uint8_t stt_func = 2;
inline constexpr std::uint8_t stt_tls = 6;
inline constexpr std::uint8_t stt_gnu_ifunc = 10;

/** @brief A dynamic symbol table entry, widened to the ELF64 field sizes. */
struct RELOCO_COPYABLE symbol {
  std::uint32_t name = 0; ///< String table offset.
  std::uint8_t info = 0;
  std::uint8_t other = 0;
  std::uint16_t shndx = shn_undef;
  unsigned long value = 0;
  unsigned long size = 0;

  [[nodiscard]] std::uint8_t binding() const noexcept { return static_cast<std::uint8_t>(info >> 4U); }
  [[nodiscard]] std::uint8_t type() const noexcept { return static_cast<std::uint8_t>(info & 0xfU); }
  [[nodiscard]] bool defined() const noexcept { return shndx != shn_undef; }
};

/** @brief A symbol together with its index in the dynamic symbol table. */
struct RELOCO_COPYABLE symbol_match {
  std::uint32_t index = 0;
  symbol sym{};
};

/** @brief GNU hash of `name` (`DT_GNU_HASH`, the djb2 hash). */
[[nodiscard]] std::uint32_t gnu_hash(reloco::string_view name RELOCO_COPIES) noexcept;

/** @brief SysV ELF hash of `name` (`DT_HASH`). */
[[nodiscard]] std::uint32_t sysv_hash(reloco::string_view name RELOCO_COPIES) noexcept;

/** @brief Symbol `index` of the dynamic symbol table. */
[[nodiscard]] reloco::result<symbol> try_read_symbol(const image_view &image RELOCO_COPIES,
                                                     const dynamic_info &dynamic RELOCO_COPIES,
                                                     unsigned long index) noexcept;

/** @brief The name of `sym`. */
[[nodiscard]] reloco::result<reloco::string_view> try_symbol_name(const image_view &image RELOCO_COPIES,
                                                                  const dynamic_info &dynamic RELOCO_COPIES,
                                                                  const symbol &sym RELOCO_COPIES) noexcept;

/**
 * @brief The version a symbol reference asks for (GNU symbol versioning, see `versions.hpp`).
 *
 * An empty `name` is an unversioned reference: it accepts an unversioned, base or default (`@@`) definition, never a
 * hidden (`@`) one. A named request accepts the definition of exactly that version, or a definition in an object
 * that has no version table at all; unless the request or the definition is hidden, it also accepts a definition
 * whose version index names no version.
 */
struct RELOCO_POINTER version_request {
  reloco::string_view name{};
  std::uint32_t hash = 0; ///< SysV ELF hash of `name`, as `DT_VERDEF`/`DT_VERNEED` store it.
  bool hidden = false;
};

/**
 * @brief Number of entries in the dynamic symbol table, from its hash table: `nchain` of `DT_HASH`, or the end of
 *        the last `DT_GNU_HASH` chain. `error::unsupported_operation` if the image has no hash table.
 */
[[nodiscard]] reloco::result<unsigned long> try_symbol_count(const image_view &image RELOCO_COPIES,
                                                             const dynamic_info &dynamic RELOCO_COPIES) noexcept;

/**
 * @brief Finds the definition of `name` exported by the image, in the version `version` asks for.
 *
 * Only defined, non-local symbols match. `error::not_found` if there is none, `error::unsupported_operation` if
 * the image has no hash table, other errors if the table is malformed.
 */
[[nodiscard]] reloco::result<symbol_match> try_find_symbol(const image_view &image RELOCO_COPIES,
                                                           const dynamic_info &dynamic RELOCO_COPIES,
                                                           reloco::string_view name RELOCO_COPIES,
                                                           version_request version RELOCO_COPIES = {}) noexcept;

} // namespace microlinker::elf
