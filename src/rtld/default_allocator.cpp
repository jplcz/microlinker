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

  [[nodiscard]] static reloco::result<reloco::mem_block> allocate(std::size_t /*bytes*/,
                                                                  std::size_t /*alignment*/) noexcept {
    return reloco::unexpected(reloco::error::allocation_failed);
  }

  RELOCO_BEGIN_UNSAFE_CODE
  static void deallocate(void * /*ptr*/, std::size_t /*size*/) noexcept {} // nothing was ever handed out

  [[nodiscard]] static reloco::result<reloco::mem_block> reallocate(void * /*ptr*/, std::size_t /*old_size*/,
                                                                    std::size_t /*new_size*/,
                                                                    std::size_t /*alignment*/) noexcept {
    return reloco::unexpected(reloco::error::allocation_failed);
  }
  RELOCO_END_UNSAFE_CODE
};

namespace {

// Written once before `g_installed` is published (release); read after it is seen (acquire).
constinit reloco::allocator_ref g_default{};
constinit std::atomic<bool> g_installed{false};

} // namespace

void microlinker::rtld::install_default_allocator(reloco::allocator_ref alloc) noexcept {
  g_default = alloc;
  g_installed.store(true, std::memory_order_release);
}

reloco::allocator_ref reloco::reloco_global_alloc::default_allocator() noexcept {
  if (g_installed.load(std::memory_order_acquire)) {
    return g_default;
  }
  return reloco::allocator<microlinker::detail::refusing_allocator_tag>::ref();
}
