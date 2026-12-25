// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file allocator.hpp
 * @brief The loader's memory: reloco allocators fed by the OS backend, never by libc.
 *
 * - `page_allocator_tag<Tag>` hands out whole pages straight from the backend (`try_allocate`, readable and
 *   writable, named "microlinker heap"), and gives them back with `release`. Large or long-lived blocks (link maps of big images, TLS images, symbol
 *   scopes of large dependency trees) come from here.
 * - `loader_heap<Tag>` puts small size classes (16 to 512 bytes) in front of that as a `reloco::bucket_allocator`
 *   whose slabs are single pages. Small loader objects (link maps, per-image segment lists that outgrow their
 *   inline storage, dependency lists) share pages instead of each taking one (README design point 3); larger
 *   requests go to the page allocator.
 *
 * Containers in the loader take an explicit `reloco::allocator_ref` from here; nothing uses
 * `reloco::default_allocator()`, which would reach libc's heap (README design point 2).
 *
 * `loader_heap` is not internally synchronized: it is used only under the `loader_lock`.
 */

#include <microlinker/config.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/rtld/lock.hpp>
#include <microlinker/rtld/memory.hpp>

#include <reloco/allocator.hpp>
#include <reloco/bucket_allocator.hpp>
#include <reloco/convert.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/pool_allocator.hpp>
#include <reloco/send_sync.hpp>
#include <reloco/span.hpp>
#include <reloco/value_ref.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace microlinker::rtld {

/** @brief Allocator tag: whole pages from backend `Tag`. */
template <typename Tag> struct page_allocator_tag {};

/** @brief State of `page_allocator_tag<Tag>`: the backend context it allocates from. */
template <typename Tag>
  requires os::os_backend<Tag>
class RELOCO_POINTER page_allocator_context {
public:
  using traits = os::os_backend_traits<Tag>;

  explicit page_allocator_context(
      reloco::value_ref<const typename traits::context_type> ctx RELOCO_LIFETIMEBOUND) noexcept
      : ctx_(ctx) {}

  /** @brief `bytes` rounded up to whole pages. */
  [[nodiscard]] reloco::result<std::size_t> try_round(std::size_t bytes) const noexcept {
    const std::size_t page = page_size();
    const std::size_t mask = RELOCO_TRY(reloco::checked_sub(page, std::size_t{1}));
    const std::size_t bumped = RELOCO_TRY(reloco::checked_add(bytes, mask));
    return bumped & ~mask;
  }

  [[nodiscard]] std::size_t page_size() const noexcept {
    return traits::page_size(reloco::value_ref<const typename traits::context_type>(ctx_));
  }

  /** @brief Readable and writable pages covering at least `bytes`, aligned to at least `alignment`. */
  RELOCO_UNSAFE("callers free the block exactly once, through this allocator")
  [[nodiscard]] reloco::result<os::address_range> try_allocate(std::size_t bytes,
                                                               std::size_t alignment) const noexcept {
    if (bytes == 0U) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const std::size_t size = RELOCO_TRY(try_round(bytes));
    const std::size_t page = page_size();
    return traits::try_allocate(ctx_, size, alignment > page ? alignment : page,
                                os::memory_protection{.read = true, .write = true}, "microlinker heap");
  }

  /** @brief Whether a block of `old_size` bytes already has room for `new_size` (both round to the same pages). */
  RELOCO_UNSAFE("callers pass a live block this allocator returned")
  [[nodiscard]] reloco::result<std::size_t> try_expand_in_place(std::size_t old_size, std::size_t new_size) const noexcept {
    const std::size_t have = RELOCO_TRY(try_round(old_size));
    if (new_size > have) {
      return reloco::unexpected(reloco::error::allocation_failed);
    }
    return have;
  }

  /** @brief Moves a block to new pages of at least `new_size` bytes, copying what fits, and frees the old ones. */
  RELOCO_UNSAFE("callers pass a live block of old_size bytes this allocator returned, and use only the returned one "
                "afterwards")
  [[nodiscard]] reloco::result<os::address_range>
  try_reallocate(unsigned long base, std::size_t old_size, std::size_t new_size, std::size_t alignment) const noexcept {
    RELOCO_UNSAFE("callers pass a live block of old_size bytes this allocator returned, and use only the returned one "
                  "afterwards") {
      const os::address_range fresh = RELOCO_TRY(try_allocate(new_size, alignment));
      const std::size_t count = old_size < new_size ? old_size : new_size;
      RELOCO_UNSAFE("Both blocks are pages this allocator handed out and that are still mapped read-write.") {
        const reloco::span<const std::byte> from = unsafe_bytes(os::address_range{.base = base, .size = count});
        const reloco::span<std::byte> to = unsafe_bytes(os::address_range{.base = fresh.base, .size = count});
        to.copy_from(from);
      }
      deallocate(base, old_size);
      return fresh;
    }
  }

  /** @brief Gives back the pages of a block of `bytes` at `base` (as allocated: the size rounds the same way). */
  RELOCO_UNSAFE("callers pass a block of bytes this allocator returned, and do not use it afterwards")
  void deallocate(unsigned long base, std::size_t bytes) const noexcept {
    RELOCO_UNSAFE("callers pass a block of bytes this allocator returned, and do not use it afterwards") {
      const auto size = try_round(bytes);
      if (size.has_value()) {
        traits::release(ctx_, os::address_range{.base = base, .size = *size});
      }
    }
  }

private:
  reloco::value_ref<const typename traits::context_type> ctx_;
};

/**
 * @brief The loader's general-purpose heap: page-sized slabs of small size classes over the page allocator.
 *
 * Neither copyable nor movable: allocator references handed out by `ref()` point into it.
 */
template <typename Tag>
  requires os::os_backend<Tag>
class RELOCO_OWNER loader_heap {
public:
  explicit loader_heap(
      reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx RELOCO_LIFETIMEBOUND) noexcept
      : pages_(ctx), buckets_(min_alignment, reloco::allocator_ref(page_allocator_tag<Tag>{}, pages_),
                              pages_.page_size(), std::in_place, ctx) {}
  loader_heap(const loader_heap &) = delete;
  loader_heap(loader_heap &&) = delete;
  loader_heap &operator=(const loader_heap &) = delete;
  loader_heap &operator=(loader_heap &&) = delete;
  ~loader_heap() = default;

  /** @brief Small objects first, whole pages for anything larger than the biggest size class. */
  [[nodiscard]] reloco::allocator_ref ref() const & noexcept RELOCO_LIFETIMEBOUND { return buckets_.ref(); }
  reloco::allocator_ref ref() const && = delete;

  /** @brief Whole pages only. */
  [[nodiscard]] reloco::allocator_ref pages() const & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::allocator_ref(page_allocator_tag<Tag>{}, pages_);
  }
  reloco::allocator_ref pages() const && = delete;

private:
  static constexpr std::size_t min_alignment = 16;

  page_allocator_context<Tag> pages_;
  /// Each bucket under a loader lock of its own: the heap is reloco's default allocator, reachable from any thread
  /// (Rust's `GlobalAlloc` is Sync). The lock masks signals, so a handler that allocates (`__tls_get_addr`'s slow
  /// path) never interrupts a bucket half-way through a change.
  reloco::bucket_allocator<loader_lock<Tag>, 16, 32, 64, 128, 256, 512> buckets_;
};

} // namespace microlinker::rtld

/// The page allocator only calls the backend through `ctx_`, a reference to a context `os_backend` requires to be
/// Sync.
template <typename Tag>
  requires microlinker::os::os_backend<Tag>
struct RELOCO_UNSAFE("ctx_ only reaches a Sync backend context, through calls that change nothing in the allocator")
    reloco::is_sync<microlinker::rtld::page_allocator_context<Tag>> : std::true_type {};

/// reloco's allocator contract passes raw block pointers; they are converted to backend addresses right here.
template <typename Tag> struct reloco::allocator_traits<microlinker::rtld::page_allocator_tag<Tag>> {
  using context_type = microlinker::rtld::page_allocator_context<Tag>;

  RELOCO_UNSAFE("callers free the block exactly once, through this allocator")
  [[nodiscard]] static result<mem_block> allocate(value_ref<const context_type> ctx, std::size_t bytes,
                                                  std::size_t alignment) noexcept {
    const microlinker::os::address_range range = RELOCO_TRY(ctx->try_allocate(bytes, alignment));
    RELOCO_UNSAFE("reloco's allocator contract passes blocks as raw pointers: this one is the range just allocated") {
      return mem_block{.ptr = std::bit_cast<void *>(range.base), .size = range.size};
    }
  }

  RELOCO_UNSAFE("callers pass a block this allocator returned, with its size, and do not use it afterwards")
  static void deallocate(value_ref<const context_type> ctx, void *ptr, std::size_t bytes) noexcept {
    ctx->deallocate(std::bit_cast<unsigned long>(ptr), bytes);
  }

  RELOCO_UNSAFE("callers pass a live block this allocator returned")
  [[nodiscard]] static result<std::size_t> expand_in_place(value_ref<const context_type> ctx, void *ptr,
                                                           std::size_t old_size, std::size_t new_size) noexcept {
    static_cast<void>(ptr); // the answer depends only on the page rounding
    return ctx->try_expand_in_place(old_size, new_size);
  }

  RELOCO_UNSAFE("callers pass a live block this allocator returned, with its size, and use only the result "
                "afterwards")
  [[nodiscard]] static result<mem_block> reallocate(value_ref<const context_type> ctx, void *ptr, std::size_t old_size,
                                                    std::size_t new_size, std::size_t alignment) noexcept {
    const microlinker::os::address_range range =
        RELOCO_TRY(ctx->try_reallocate(std::bit_cast<unsigned long>(ptr), old_size, new_size, alignment));
    RELOCO_UNSAFE("reloco's allocator contract passes blocks as raw pointers: this one is the range just allocated") {
      return mem_block{.ptr = std::bit_cast<void *>(range.base), .size = range.size};
    }
  }
};

