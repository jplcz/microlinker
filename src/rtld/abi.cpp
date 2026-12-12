// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The libc interface (rtld_abi.h): a constant table of plain C functions, each forwarding to the active loader
// (tls.hpp). With no active loader they fail softly: allocate_tls returns NULL, the rest do nothing.

#include <microlinker/rtld/tls.hpp>
#include <microlinker/rtld_abi.h>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

// The whole interface is the C ABI's raw pointers and function pointers: thread pointers travel as void *, the
// active loader as a pointer to its registration. Converted to native words at this boundary only.
RELOCO_BEGIN_UNSAFE_CODE

namespace {

using microlinker::rtld::active_loader;

const active_loader *active() noexcept {
  return microlinker::rtld::active_loader_slot().load(std::memory_order_acquire);
}

void *allocate_tls(void *copy_from, std::size_t tcb_size, std::size_t tcb_align) noexcept {
  const active_loader *const loader = active();
  if (loader == nullptr) {
    return nullptr;
  }
  const unsigned long tp =
      loader->hooks->allocate_tls(loader->loader, std::bit_cast<unsigned long>(copy_from), tcb_size, tcb_align);
  return std::bit_cast<void *>(tp);
}

void free_tls(void *thread_pointer, std::size_t tcb_size, std::size_t tcb_align) noexcept {
  static_cast<void>(tcb_size); // the loader recorded the allocation's size
  static_cast<void>(tcb_align);
  const active_loader *const loader = active();
  if (loader != nullptr && thread_pointer != nullptr) {
    loader->hooks->free_tls(loader->loader, std::bit_cast<unsigned long>(thread_pointer));
  }
}

void thread_exit() noexcept {
  const active_loader *const loader = active();
  if (loader != nullptr) {
    loader->hooks->thread_exit(loader->loader, microlinker::rtld::read_thread_pointer());
  }
}

void fork_prepare() noexcept {
  const active_loader *const loader = active();
  if (loader != nullptr) {
    loader->hooks->fork_prepare(loader->loader);
  }
}

void fork_parent() noexcept {
  const active_loader *const loader = active();
  if (loader != nullptr) {
    loader->hooks->fork_parent(loader->loader);
  }
}

void fork_child() noexcept {
  const active_loader *const loader = active();
  if (loader != nullptr) {
    loader->hooks->fork_child(loader->loader);
  }
}

int is_initial_namespace(const void *address) noexcept {
  static_cast<void>(address);
  return 1; // a single namespace so far
}

// getauxval and program_name need what the loader receives at startup, which it does not keep yet: `size` ends
// before them, so MICROLINKER_RTLD_HAS reports them absent.
constexpr microlinker_rtld_ops interface_table{
    .version = MICROLINKER_RTLD_ABI_VERSION,
    .size = static_cast<std::uint32_t>(offsetof(microlinker_rtld_ops, getauxval)),
    .allocate_tls = &allocate_tls,
    .free_tls = &free_tls,
    .thread_exit = &thread_exit,
    .fork_prepare = &fork_prepare,
    .fork_parent = &fork_parent,
    .fork_child = &fork_child,
    .is_initial_namespace = &is_initial_namespace,
    .getauxval = nullptr,
    .program_name = nullptr,
};

} // namespace

extern "C" MICROLINKER_RTLD_ABI const microlinker_rtld_ops *microlinker_rtld_interface(std::uint32_t version) {
  return version == MICROLINKER_RTLD_ABI_VERSION ? &interface_table : nullptr;
}

RELOCO_END_UNSAFE_CODE
