// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file versions.hpp
 * @brief GNU symbol versioning: `DT_VERSYM`, `DT_VERDEF` and `DT_VERNEED`, read in place.
 *
 * - `DT_VERSYM` holds one 16-bit entry per dynamic symbol: a version index (0 local, 1 global/base, 2 and up
 *   named versions), plus `versym_hidden` for a non-default definition (`foo@V` rather than `foo@@V`).
 * - `DT_VERDEF` lists the versions an object defines, each with its index and name.
 * - `DT_VERNEED` lists, per needed file, the versions the object requires from it, each with the index its own
 *   `DT_VERSYM` uses for references to that version.
 *
 * Nothing is copied: callers walk the tables through the image view when they need an entry. The chains are
 * short (tens of entries even for a C library), and the loader keeps no per-object version table.
 */

#include <microlinker/config.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/image_view.hpp>

#include <reloco/error.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <cstdint>

namespace microlinker::elf {

inline constexpr std::uint16_t ver_ndx_local = 0;      ///< `VER_NDX_LOCAL`: not visible outside the object.
inline constexpr std::uint16_t ver_ndx_global = 1;     ///< `VER_NDX_GLOBAL`: the base (unversioned) definition.
inline constexpr std::uint16_t versym_hidden = 0x8000; ///< `VERSYM_HIDDEN`: a non-default version.
inline constexpr std::uint16_t versym_index_mask = 0x7fff;

inline constexpr std::uint16_t ver_flg_base = 1; ///< `VER_FLG_BASE`: the entry naming the object itself.
inline constexpr std::uint16_t ver_flg_weak = 2; ///< `VER_FLG_WEAK`: a missing version is not an error.

/** @brief One `DT_VERDEF` entry, with the name from its first `Verdaux`. The name views the string table. */
struct RELOCO_POINTER version_definition {
  reloco::string_view name{};
  std::uint32_t hash = 0; ///< SysV ELF hash of `name`.
  std::uint16_t index = 0;
  std::uint16_t flags = 0;
};

/** @brief One `DT_VERNEED` auxiliary entry, with the file it is needed from. Names view the string table. */
struct RELOCO_POINTER version_requirement {
  reloco::string_view file{}; ///< The needed object, as in `DT_NEEDED`.
  reloco::string_view name{};
  std::uint32_t hash = 0;  ///< SysV ELF hash of `name`.
  std::uint16_t index = 0; ///< The `DT_VERSYM` index of references to this version (hidden bit removed).
  std::uint16_t flags = 0;
  bool hidden = false;     ///< The requirement's own `versym_hidden` bit.
};

/** @brief Raw `DT_VERSYM` entry of dynamic symbol `symbol_index`; `error::not_found` if the object has none. */
[[nodiscard]] reloco::result<std::uint16_t> try_version_index(const image_view &image RELOCO_COPIES,
                                                              const dynamic_info &dynamic RELOCO_COPIES,
                                                              unsigned long symbol_index) noexcept;

/** @brief Visitor over version entries: return true to continue, false to stop. */
template <typename Entry> using version_visitor = reloco::function_ref<reloco::result<bool>(const Entry &)>;

/** @brief Calls `visit` on each `DT_VERDEF` entry in order. An object without the table has none. */
[[nodiscard]] reloco::result<void> try_for_each_version_definition(const image_view &image RELOCO_COPIES,
                                                                   const dynamic_info &dynamic RELOCO_COPIES,
                                                                   version_visitor<version_definition> visit) noexcept;

/** @brief Calls `visit` on each `DT_VERNEED` auxiliary entry in order. An object without the table has none. */
[[nodiscard]] reloco::result<void> try_for_each_version_requirement(
    const image_view &image RELOCO_COPIES, const dynamic_info &dynamic RELOCO_COPIES,
    version_visitor<version_requirement> visit) noexcept;

/** @brief The `DT_VERDEF` entry with index `index`, or `error::not_found`. */
[[nodiscard]] reloco::result<version_definition> try_find_version_definition(const image_view &image RELOCO_COPIES,
                                                                             const dynamic_info &dynamic RELOCO_COPIES,
                                                                             std::uint16_t index) noexcept;

/** @brief The `DT_VERDEF` entry named `name` (with SysV hash `hash`), or `error::not_found`. */
[[nodiscard]] reloco::result<version_definition> try_find_version_definition(const image_view &image RELOCO_COPIES,
                                                                             const dynamic_info &dynamic RELOCO_COPIES,
                                                                             reloco::string_view name RELOCO_COPIES,
                                                                             std::uint32_t hash) noexcept;

/** @brief The `DT_VERNEED` auxiliary entry whose `DT_VERSYM` index is `index`, or `error::not_found`. */
[[nodiscard]] reloco::result<version_requirement> try_find_version_requirement(
    const image_view &image RELOCO_COPIES, const dynamic_info &dynamic RELOCO_COPIES, std::uint16_t index) noexcept;

} // namespace microlinker::elf
