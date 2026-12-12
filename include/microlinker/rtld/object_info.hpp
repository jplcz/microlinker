// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file object_info.hpp
 * @brief Object ids and what the loader reports about loaded objects (`dladdr`, `dl_iterate_phdr`), shared by
 *        `loader.hpp` and the libc interface, which must not depend on the backend.
 */

#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::rtld {

/** @brief Index of a loaded object in its loader. */
using object_id = std::uint32_t;

/** @brief An `object_id` naming no object. */
inline constexpr object_id no_object = ~object_id{0};

/** @brief A link-map namespace (`Lmid_t`): an independent set of objects with its own global scope. */
using namespace_id = std::uint32_t;

/** @brief The namespace programs start in (`LM_ID_BASE`). */
inline constexpr namespace_id base_namespace = 0;

/** @brief Asks `loader::try_open` for a fresh namespace (`LM_ID_NEWLM`). */
inline constexpr namespace_id new_namespace = ~namespace_id{0};

/** @brief What `loader::try_find_address` (`dladdr`) knows about an address. Views the object; borrowed. */
struct RELOCO_POINTER address_info {
  object_id object = no_object;
  reloco::string_view path{};       ///< The object's path (NUL-terminated).
  unsigned long base = 0;           ///< Lowest mapped address of the object.
  reloco::string_view symbol{};     ///< The symbol whose extent holds the address (NUL-terminated), or empty.
  unsigned long symbol_address = 0; ///< That symbol's run-time address, 0 if none.
};

/** @brief One object, as `loader::for_each_phdr` (`dl_iterate_phdr`) reports it. Views the object; borrowed. */
struct RELOCO_POINTER phdr_info {
  unsigned long load_bias = 0;
  reloco::string_view name{};  ///< The object's path (NUL-terminated).
  unsigned long phdr = 0;      ///< Run-time address of the program headers, 0 if they are not mapped.
  std::size_t phnum = 0;
  std::uint64_t adds = 0;      ///< Objects ever loaded: a changed count tells a cache to start over.
  std::uint64_t subs = 0;      ///< Objects ever unloaded.
  unsigned long tls_module = 0;
  /// The calling thread's block of `tls_module`, 0 if it has none yet. Reported only through the libc interface,
  /// whose threads have TLS this loader set up (`loader_hooks::iterate_phdr`).
  unsigned long tls_data = 0;
};

} // namespace microlinker::rtld
