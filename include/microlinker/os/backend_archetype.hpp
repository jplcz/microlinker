// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file backend_archetype.hpp
 * @brief Declarations-only archetype of a complete OS backend (every required and optional operation).
 *
 * Copy it as the starting point for a new port: rename the tag, fill in `context_type` and `file_type`, define
 * the operations, and delete the optional ones the OS does not need. Nothing here is defined, so the archetype
 * can be checked against the concepts but never called.
 */

#include <microlinker/os/backend.hpp>

#include <reloco/error.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::os {

/** @brief Names the archetype backend. */
struct archetype_backend_tag {};

template <> struct os_backend_traits<archetype_backend_tag> {
  /// Backend state, owned by the caller and borrowed by the loader.
  struct context_type {
    std::size_t page_size = 0;
  };

  /// An open file; trivially copyable so that it can be passed by value.
  struct file_type {
    std::uint64_t id = 0;
  };

  /// A kernel image registration (only with image registration).
  struct signal_mask_type {
    std::uint64_t bits = 0;
  };

  /// The kernel's handle on one registered image (only with `can_register_images`); copied freely.
  struct image_handle_type {
    std::uint64_t id = 0;
  };

  /// The library service's handle on one provided instance (only with a library service).
  struct library_handle_type {
    std::uint64_t id = 0;
  };

  // Required.
  [[nodiscard]] static std::size_t page_size(reloco::value_ref<const context_type> ctx) noexcept;
  [[nodiscard]] static reloco::result<address_range> try_allocate(reloco::value_ref<const context_type> ctx,
                                                                  std::size_t size, std::size_t alignment,
                                                                  memory_protection protection,
                                                                  reloco::string_view name) noexcept;
  RELOCO_UNSAFE("callers pass memory try_allocate returned, which nothing uses afterwards")
  static void release(reloco::value_ref<const context_type> ctx, address_range range) noexcept;
  [[nodiscard]] static reloco::result<address_range> try_reserve(reloco::value_ref<const context_type> ctx,
                                                                 std::size_t size, std::size_t alignment) noexcept;
  RELOCO_UNSAFE("callers pass whole pages of a reservation they own, which nothing reaches through a reference")
  [[nodiscard]] static reloco::result<void> try_allocate_at(reloco::value_ref<const context_type> ctx,
                                                            address_range range, memory_protection protection,
                                                            reloco::string_view name) noexcept;
  RELOCO_UNSAFE("callers pass a reservation they own, which nothing uses afterwards")
  static void unreserve(reloco::value_ref<const context_type> ctx, address_range range) noexcept;
  [[nodiscard]] static reloco::result<file_type> try_open(reloco::value_ref<const context_type> ctx,
                                                          reloco::string_view path) noexcept;
  [[nodiscard]] static reloco::result<std::uint64_t> try_file_size(reloco::value_ref<const context_type> ctx,
                                                                   file_type file) noexcept;
  [[nodiscard]] static reloco::result<std::size_t> try_read(reloco::value_ref<const context_type> ctx, file_type file,
                                                            std::uint64_t offset, reloco::span<std::byte> out) noexcept;
  static void close(reloco::value_ref<const context_type> ctx, file_type file) noexcept;
  RELOCO_UNSAFE("callers pass a thread control block set up for this thread, which outlives it")
  [[nodiscard]] static reloco::result<void> try_set_thread_pointer(reloco::value_ref<const context_type> ctx,
                                                                   unsigned long address) noexcept;
  static void debug_write(reloco::value_ref<const context_type> ctx, reloco::string_view text) noexcept;
  [[noreturn]] static void terminate(reloco::value_ref<const context_type> ctx, int status) noexcept;
  static void wait(reloco::value_ref<const context_type> ctx, const wait_word &word, std::uint32_t expected) noexcept;
  static void wake_one(reloco::value_ref<const context_type> ctx, const wait_word &word) noexcept;
  static void wake_all(reloco::value_ref<const context_type> ctx, const wait_word &word) noexcept;
  [[nodiscard]] static unsigned long current_thread(reloco::value_ref<const context_type> ctx) noexcept;

  // Optional.
  RELOCO_UNSAFE("callers pass whole pages they own, which nothing reaches through a reference")
  [[nodiscard]] static reloco::result<void> try_protect(reloco::value_ref<const context_type> ctx, address_range range,
                                                        memory_protection protection) noexcept;
  RELOCO_UNSAFE("callers pass whole pages of a reservation they own, which nothing reaches through a reference")
  [[nodiscard]] static reloco::result<void> try_map_file(reloco::value_ref<const context_type> ctx, file_type file,
                                                         std::uint64_t offset, address_range range,
                                                         memory_protection protection,
                                                         reloco::string_view name) noexcept;
  [[nodiscard]] static reloco::result<image_handle_type> try_register_image(reloco::value_ref<const context_type> ctx,
                                                                            const image_info &info) noexcept;
  [[nodiscard]] static signal_mask_type block_signals(reloco::value_ref<const context_type> ctx) noexcept;
  static void restore_signals(reloco::value_ref<const context_type> ctx, signal_mask_type saved) noexcept;
  static void unregister_image(reloco::value_ref<const context_type> ctx, image_handle_type handle) noexcept;
  [[nodiscard]] static std::size_t preloaded_image_count(reloco::value_ref<const context_type> ctx) noexcept;
  [[nodiscard]] static cpu_features query_cpu_features(reloco::value_ref<const context_type> ctx) noexcept;
  [[nodiscard]] static bool is_secure(reloco::value_ref<const context_type> ctx) noexcept;

  // can_provide_libraries
  [[nodiscard]] static reloco::result<provided_library<file_type, library_handle_type>>
  try_provide_library(reloco::value_ref<const context_type> ctx, reloco::string_view name) noexcept;
  static void release_library(reloco::value_ref<const context_type> ctx, library_handle_type handle) noexcept;
  static void library_service_forked(reloco::value_ref<const context_type> ctx,
                                     const loaded_libraries<library_handle_type> &libraries) noexcept;

  // can_patch_code
  RELOCO_UNSAFE("callers pass whole pages of code, and write there only what CPUs may execute at any moment")
  [[nodiscard]] static reloco::result<unsigned long> try_open_code(reloco::value_ref<const context_type> ctx,
                                                                   address_range range) noexcept;
  RELOCO_UNSAFE("callers pass what try_open_code was given and has returned, and do not write there afterwards")
  static void close_code(reloco::value_ref<const context_type> ctx, address_range range, unsigned long view) noexcept;
  [[nodiscard]] static reloco::result<void> synchronize_code(reloco::value_ref<const context_type> ctx,
                                                             address_range range) noexcept;

  /// Region names, as on Haiku: `B_OS_NAME_LENGTH` (32) less the terminator.
  static constexpr std::size_t region_name_length = 31;

  // can_isolate_namespaces
  static constexpr std::size_t namespace_limit = 16;
  [[nodiscard]] static reloco::result<file_identity> try_file_identity(reloco::value_ref<const context_type> ctx,
                                                                       file_type file) noexcept;
  /// The image's path is borrowed from what the context refers to.
  RELOCO_LT_RETURN(ctx)
  [[nodiscard]] static reloco::result<preloaded_image>
  try_preloaded_image(reloco::value_ref<const context_type> ctx RELOCO_LT_INNER(ctx), std::size_t index) noexcept;
  RELOCO_UNSAFE("callers pass whole, mapped pages they own, which nothing else changes meanwhile")
  [[nodiscard]] static reloco::result<bool> try_attach_shared_relro(reloco::value_ref<const context_type> ctx,
                                                                    const relro_key &key, address_range range) noexcept;
  RELOCO_UNSAFE("callers pass whole, mapped pages they own, which nothing changes meanwhile")
  [[nodiscard]] static reloco::result<void> try_publish_shared_relro(reloco::value_ref<const context_type> ctx,
                                                                     const relro_key &key,
                                                                     address_range range) noexcept;

  // can_cache_bindings
  [[nodiscard]] static reloco::result<void> try_read_bindings(reloco::value_ref<const context_type> ctx,
                                                              const binding_key &key,
                                                              reloco::span<std::byte> out) noexcept;
  [[nodiscard]] static reloco::result<void> try_write_bindings(reloco::value_ref<const context_type> ctx,
                                                               const binding_key &key,
                                                               reloco::span<const std::byte> data) noexcept;
};

static_assert(os_backend<archetype_backend_tag>);
static_assert(can_map_file<archetype_backend_tag>);
static_assert(can_change_protection<archetype_backend_tag>);
static_assert(can_register_images<archetype_backend_tag>);
static_assert(can_query_preloaded_images<archetype_backend_tag>);
static_assert(can_identify_files<archetype_backend_tag>);
static_assert(can_share_relro<archetype_backend_tag>);
static_assert(can_cache_bindings<archetype_backend_tag>);
static_assert(can_mask_signals<archetype_backend_tag>);
static_assert(can_query_security<archetype_backend_tag>);
static_assert(can_provide_libraries<archetype_backend_tag>);
static_assert(can_patch_code<archetype_backend_tag>);

} // namespace microlinker::os
