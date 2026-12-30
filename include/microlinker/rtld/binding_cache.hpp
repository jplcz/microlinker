// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file binding_cache.hpp
 * @brief What the symbol references of an open were bound to, kept for the next time the same objects are opened.
 *
 * Relocating looks up every symbol in every object of the scope until one defines it: most of the time a large
 * program takes to start. The same files in the same order always give the same answers, so the loader saves them
 * through the backend (`os::can_cache_bindings`): for each symbol an object refers to, which object of the scope has
 * it, and at which index of its symbol table.
 *
 * What was saved is only a hint. The key is a digest of the build IDs of every object in the scope, in order; and
 * every binding is checked before it is used: the object must have a definition of that very name there. What does not
 * pass is looked up. Objects without a build ID, or with filters, are not cached.
 */

#include <reloco/allocator.hpp>
#include <reloco/bit_ops.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/vector.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace microlinker::rtld {

/** @brief Where a symbol was found: `symbol` in the symbol table of the object at place `object` of the scope. */
struct cached_binding {
  /// 0: not known. 1: no object defines it. From 2 on: a place in the scope, plus 2.
  std::uint32_t object = 0;
  std::uint32_t symbol = 0;
};
static_assert(sizeof(cached_binding) == 8U);

} // namespace microlinker::rtld

/// Two numbers without padding, checked before they are used.
template <> struct reloco::is_from_bytes<microlinker::rtld::cached_binding> : std::true_type {};

namespace microlinker::rtld {

inline constexpr std::uint32_t binding_unknown = 0;
inline constexpr std::uint32_t binding_nowhere = 1;
inline constexpr std::uint32_t binding_first_object = 2;

/** @brief A digest of what bindings depend on (FNV-1a, 64 bits). It tells files apart, and is no protection. */
class scope_digest {
public:
  constexpr void add(reloco::span<const std::byte> bytes) noexcept {
    for (const std::byte b : bytes) {
      value_ = reloco::wrapping_mul(value_ ^ static_cast<std::uint64_t>(b), std::uint64_t{0x100000001b3});
    }
  }
  constexpr void add(std::uint64_t number) noexcept {
    for (unsigned byte = 0; byte < 8U; ++byte) {
      value_ = reloco::wrapping_mul(value_ ^ ((number >> (8U * byte)) & 0xffU), std::uint64_t{0x100000001b3});
    }
  }
  [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }

private:
  std::uint64_t value_ = 0xcbf29ce484222325ULL;
};

/** @brief The bindings of one open, for each object it relocates: what is saved, after two entries of header. */
class RELOCO_OWNER binding_table {
public:
  static constexpr std::uint32_t magic = 0x31424c4dU; ///< "MLB1", also telling a file of the other byte order.
  static constexpr std::size_t header_entries = 2;
  /// More references than this (32 MiB) are not cached.
  static constexpr std::size_t max_entries = std::size_t{1} << 22U;

  explicit binding_table(reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept : entries_(alloc) {}

  /** @brief Room for @p references bindings, all unknown, under @p digest. */
  [[nodiscard]] reloco::result<void> try_reset(std::uint64_t digest, std::size_t references) noexcept {
    entries_.clear();
    if (references > max_entries) {
      return reloco::unexpected(reloco::error::capacity_exceeded);
    }
    RELOCO_RETURN_IF_ERROR(entries_.try_resize(header_entries + references));
    entries_[0] = {magic, static_cast<std::uint32_t>(references & 0xffffffffU)};
    entries_[1] = {static_cast<std::uint32_t>(digest & 0xffffffffU), static_cast<std::uint32_t>(digest >> 32U)};
    return {};
  }

  [[nodiscard]] std::size_t size() const noexcept {
    return entries_.size() > header_entries ? entries_.size() - header_entries : 0U;
  }
  [[nodiscard]] cached_binding get(std::size_t index) const noexcept {
    return index < size() ? entries_[header_entries + index] : cached_binding{};
  }
  void set(std::size_t index, cached_binding binding) noexcept {
    if (index < size()) {
      entries_[header_entries + index] = binding;
    }
  }

  /** @brief All of it, as it is saved. */
  [[nodiscard]] reloco::span<const std::byte> bytes() const & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::span<const cached_binding>(entries_).as_bytes();
  }
  /** @brief Room for what was saved; check it with `valid` before use. */
  [[nodiscard]] reloco::span<std::byte> writable_bytes() & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::span<cached_binding>(entries_).as_writable_bytes();
  }
  /** @brief Whether the header is that of a table of @p references bindings under @p digest. */
  [[nodiscard]] bool valid(std::uint64_t digest, std::size_t references) const noexcept {
    return size() == references && entries_.size() >= header_entries && entries_[0].object == magic &&
           entries_[0].symbol == references && entries_[1].object == (digest & 0xffffffffU) &&
           entries_[1].symbol == digest >> 32U;
  }

private:
  reloco::vector<cached_binding> entries_;
};

} // namespace microlinker::rtld
