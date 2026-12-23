// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// reloco's default allocator for all loader code (RELOCO_DEFAULT_ALLOCATOR_CUSTOM, set in reloco_port.hpp):
// the allocator installed through install_default_allocator, normally the loader heap. reloco's own default
// would be the process heap, i.e. libc's malloc, which a dynamic loader cannot have; before an install every
// request is refused, so a fallback to the default fails visibly instead of depending on libc.

#include <microlinker/rtld/default_allocator.hpp>

#include <reloco/allocator.hpp>
#include <reloco/default_allocator.hpp>
#include <reloco/error.hpp>

#include <atomic>
#include <cstddef>

namespace microlinker::detail {
struct refusing_allocator_tag {};
} // namespace microlinker::detail

template <> struct reloco::allocator_traits<microlinker::detail::refusing_allocator_tag> {
  using context_type = void;

  RELOCO_UNSAFE("callers free the block exactly once, through this allocator")
  [[nodiscard]] static reloco::result<reloco::mem_block> allocate(std::size_t /*bytes*/,
                                                                  std::size_t /*alignment*/) noexcept {
    return reloco::unexpected(reloco::error::allocation_failed);
  }

  RELOCO_UNSAFE("callers pass a block this allocator returned (it returns none)")
  static void deallocate(void * /*ptr*/, std::size_t /*size*/) noexcept {} // nothing was ever handed out

  [[nodiscard]] static reloco::result<reloco::mem_block> reallocate(void * /*ptr*/, std::size_t /*old_size*/,
                                                                    std::size_t /*new_size*/,
                                                                    std::size_t /*alignment*/) noexcept {
    return reloco::unexpected(reloco::error::allocation_failed);
  }
};

namespace {

// The installed allocator, which lives as long as the process (install_default_allocator's precondition).
RELOCO_UNSAFE("a raw pointer to the installed allocator, which install_default_allocator's precondition says lives "
              "as long as the process")
constinit std::atomic<const reloco::allocator_ref *> g_installed{nullptr};

} // namespace

void microlinker::rtld::install_default_allocator(const reloco::allocator_ref &alloc) noexcept {
  g_installed.store(&alloc, std::memory_order_release);
}

reloco::allocator_ref reloco::reloco_global_alloc::default_allocator() noexcept {
  RELOCO_UNSAFE("installed was stored by install_default_allocator, whose precondition is that the allocator lives "
                "as long as the process") {
    const reloco::allocator_ref *const installed = g_installed.load(std::memory_order_acquire);
    if (installed != nullptr) {
      return *installed; // lives as long as the process
    }
  }
  return reloco::allocator<microlinker::detail::refusing_allocator_tag>::ref();
}
