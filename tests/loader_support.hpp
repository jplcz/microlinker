// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// What the loader's tests share: the heap and the loader a fixture keeps beside what they borrow (Rust: a pinned,
// self-referential struct), and the debugger's list.

#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/search.hpp>

#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/unique_ptr.hpp>
#include <reloco/value_ref.hpp>

#include "test_heap.hpp"
#include "text.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace microlinker::test {

/// A loader heap over `context`, which it borrows without saying so.
template <typename Tag>
RELOCO_UNSAFE("callers keep context in place, unchanged, until the heap is gone")
reloco::unique_ptr<rtld::loader_heap<Tag>> pinned_heap(
    const typename os::os_backend_traits<Tag>::context_type &context) {
  RELOCO_UNSAFE("the caller keeps to the terms above") {
    return reloco::unique_ptr<rtld::loader_heap<Tag>>::try_allocate(test_heap(),
                                                                    reloco::unsafe_unbound(reloco::value_ref(context)))
        .value();
  }
}

/// A loader over `context` and `heap`, which it borrows without saying so, as it does what `options` refers to.
template <typename Tag>
RELOCO_UNSAFE("callers keep context, heap and what options refers to in place until the loader is gone")
reloco::unique_ptr<rtld::loader<Tag>> pinned_loader(const typename os::os_backend_traits<Tag>::context_type &context,
                                                    const rtld::loader_heap<Tag> &heap,
                                                    const rtld::loader_options &options = {}) {
  RELOCO_UNSAFE("the caller keeps to the terms above") {
    return reloco::unique_ptr<rtld::loader<Tag>>::try_allocate(
               test_heap(), reloco::unsafe_unbound(reloco::value_ref(context)), reloco::unsafe_unbound(heap.ref()),
               reloco::unsafe_unbound(options))
        .value();
  }
}

/// Starts the debugger's list over. The tests run one after the other, each with no loader running yet.
inline void reset_debugger(std::uintptr_t loader_base = 0) {
  RELOCO_UNSAFE("the test's own thread is the only one, and no loader is running") {
    rtld::debug_initialize(loader_base);
  }
}

/// What a debugger that stops now reads.
inline r_debug debugger() {
  RELOCO_UNSAFE("no thread is changing the list while a test looks at it") { return _r_debug; }
}

/// As `debugger`, with the chain of the other namespaces.
inline r_debug_extended debugger_extended() {
  RELOCO_UNSAFE("no thread is changing the list while a test looks at it") { return _r_debug_extended; }
}

/// The file names in `list`, in its order.
inline std::vector<std::string> names_in(const r_debug &list) {
  std::vector<std::string> names;
  RELOCO_UNSAFE("the list links live link maps, whose names end in NUL, and does not change meanwhile") {
    for (const link_map *map = list.r_map; map != nullptr; map = map->l_next) {
      names.push_back(str(rtld::file_name_of(map->l_name)));
    }
  }
  return names;
}

} // namespace microlinker::test
