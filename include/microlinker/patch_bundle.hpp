// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file patch_bundle.hpp
 * @brief What a library with replacements for functions has in it, for `rtld::patch_loader` to put them in place.
 *
 * @code
 * #include <microlinker/patch_bundle.hpp>
 *
 * static int (*checksum_before)(const unsigned char *, unsigned);      // to call the old one, if needed
 * static int fixed_checksum(const unsigned char *data, unsigned size) {
 *   return size == 0 ? 0 : checksum_before(data, size);
 * }
 *
 * static reloco::array functions{microlinker::replace_function("checksum", fixed_checksum, &checksum_before)};
 *
 * // It is for the library with this soname, and this build ID: what `readelf -n` shows.
 * MICROLINKER_PATCH_BUNDLE("checksum-of-nothing", "libnet.so.1", "8f3ac0d21be4…", functions);
 * @endcode
 *
 * Link it as any shared library, against what it calls. An empty name of the library means the program itself. An
 * empty build ID takes any version: only sensible if the functions' types and what they rely on never change.
 *
 * The struct layouts are what libraries and loaders agree on; both have only words.
 */

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>

namespace microlinker {

/** @brief One function of a bundle. Made by `replace_function` and `replace_function_at`. */
struct patched_function {
  const char *symbol = nullptr; ///< Its name in the dynamic symbol table; null: it is at `address`.
  unsigned long address = 0;    ///< Its link-time address, as `nm` shows it (plus 1 for Thumb).
  const void *replacement = nullptr;
  void *original = nullptr;   ///< The pointer that gets what was there before; null: none.
  unsigned long target = 0;   ///< The loader's: the function.
  unsigned long previous = 0; ///< The loader's: what replaced it before, 0 if nothing.
};

/** @brief The table that `MICROLINKER_PATCH_BUNDLE` exports. */
struct patch_bundle {
  static constexpr unsigned long expected_magic = 0x424C504DUL; // "MPLB"
  static constexpr unsigned long expected_version = 1;

  unsigned long magic = expected_magic;
  unsigned long version = expected_version;
  const char *name = nullptr;
  const char *object = nullptr;
  const char *build_id = nullptr; ///< Hexadecimal digits.
  patched_function *functions = nullptr;
  unsigned long count = 0;
  unsigned long applied = 0; ///< The loader's.
  unsigned long target = 0;  ///< The loader's: the object's id.
};

/** @brief `symbol` is to be replaced by `replacement`. `original` gets what callers got before: the function itself,
 * or the replacement by an earlier bundle. */
template <typename Function>
[[nodiscard]] patched_function replace_function(const char *symbol RELOCO_LIFETIMEBOUND, Function *replacement,
                                                Function **original RELOCO_LIFETIMEBOUND = nullptr) noexcept {
  RELOCO_UNSAFE("only addresses are kept; whoever applies the bundle vouches for their types") {
    return {symbol, 0, reinterpret_cast<const void *>(replacement), reinterpret_cast<void *>(original), 0, 0};
  }
}

/** @brief The same for a function without a dynamic symbol, by its link-time address. The bundle needs a build ID. */
template <typename Function>
[[nodiscard]] patched_function replace_function_at(unsigned long address, Function *replacement,
                                                   Function **original RELOCO_LIFETIMEBOUND = nullptr) noexcept {
  patched_function f = replace_function(nullptr, replacement, original);
  f.address = address;
  return f;
}

/** @brief What `MICROLINKER_PATCH_BUNDLE` exports. */
template <std::size_t N>
RELOCO_UNSAFE("callers pass strings that end in NUL, and an array that nothing but the loader uses; all stay")
[[nodiscard]] patch_bundle
    make_patch_bundle(const char *name RELOCO_LIFETIMEBOUND, const char *object RELOCO_LIFETIMEBOUND,
                      const char *build_id RELOCO_LIFETIMEBOUND,
                      reloco::array<patched_function, N> *functions RELOCO_LIFETIMEBOUND) noexcept {
  patch_bundle b;
  RELOCO_UNSAFE("this function's contract") {
    b.name = name;
    b.object = object;
    b.build_id = build_id;
    b.functions = functions->data();
  }
  b.count = N;
  return b;
}

} // namespace microlinker

/** @brief Exports the bundle; once in a library. `functions` is a `reloco::array` that is not const. */
#define MICROLINKER_PATCH_BUNDLE(name, object, build_id, functions)                                                    \
  extern "C" {                                                                                                         \
  RELOCO_UNSAFE_ATTR("the name is reserved for this")                                                                  \
  __attribute__((visibility("default"), used)) extern ::microlinker::patch_bundle microlinker_patch_bundle;            \
  RELOCO_UNSAFE("only the loader uses it and the functions, with its lock held")                                       \
  ::microlinker::patch_bundle microlinker_patch_bundle =                                                               \
      ::microlinker::make_patch_bundle(name, object, build_id, &functions);                                            \
  }                                                                                                                    \
  static_assert(true)
