// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// The test program's own heap: the library's default allocator refuses every request.

#include <reloco/allocator.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <cstddef>
#include <new>

namespace microlinker::test {

/// Allocator tag: operator new and delete.
struct heap_tag {};

} // namespace microlinker::test

template <> struct reloco::allocator_traits<microlinker::test::heap_tag> {
  using context_type = void;

  RELOCO_UNSAFE("callers free the block exactly once, through this allocator")
  [[nodiscard]] static reloco::result<reloco::mem_block> allocate(std::size_t bytes, std::size_t alignment) noexcept {
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    RELOCO_UNSAFE("the block goes to a caller that keeps to the terms above") {
      void *const block = ::operator new(bytes, std::nothrow);
      if (block == nullptr) {
        return reloco::unexpected(reloco::error::allocation_failed);
      }
      return reloco::mem_block{block, bytes};
    }
  }

  RELOCO_UNSAFE("callers pass a block this allocator returned")
  static void deallocate(void *ptr, std::size_t /*size*/) noexcept {
    RELOCO_UNSAFE("ptr came from allocate, which the caller vouches for") { ::operator delete(ptr); }
  }
};

namespace microlinker::test {

/// Any thread may use it.
inline reloco::allocator_ref test_heap() noexcept { return reloco::allocator<heap_tag>::ref(); }

} // namespace microlinker::test
