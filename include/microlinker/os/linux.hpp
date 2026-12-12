// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file linux.hpp
 * @brief Linux OS backend (target `jplcz_microlinker::os_linux`).
 *
 * Address space comes from `mmap`/`mprotect`/`munmap`, files from `open`/`pread`/`fstat`, and file pages are
 * mapped with `MAP_FIXED` into a reservation. Linux has no image registration. The thread pointer is set with
 * `arch_prctl(ARCH_SET_FS)` on x86-64, the `set_tls` ARM private system call on 32-bit Arm, and a direct
 * register write on AArch64 (`tpidr_el0`) and RISC-V (`tp`), and on 32-bit x86 with a GDT TLS entry from
 * `set_thread_area` selected by `%gs`. Diagnostics go to standard error;
 * `terminate` calls `exit_group`.
 *
 * Kernel-mapped images come from the auxiliary vector: the executable (`AT_PHDR`, `AT_PHNUM`, `AT_ENTRY`,
 * `AT_EXECFN`), the loader itself when it ran as an interpreter (`AT_BASE`), and the vDSO
 * (`AT_SYSINFO_EHDR`). Linux cannot share RELRO pages between unrelated processes without extra kernel
 * plumbing (Android uses a file the zygote prepares), so `can_share_relro` is not offered.
 */

#include <microlinker/os/backend.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::os {

/** @brief Names the Linux backend. */
struct linux_backend_tag {};

template <> struct os_backend_traits<linux_backend_tag> {
  /// Most kernel-mapped images Linux reports: executable, loader, vDSO.
  static constexpr std::size_t max_preloaded_images = 3;

  /// Process facts read from the auxiliary vector by `try_create_context`.
  struct context_type {
    std::size_t page_size = 0;
    reloco::array<preloaded_image, max_preloaded_images> preloaded{};
    std::size_t preloaded_count = 0;
    os::cpu_features cpu{}; ///< `AT_HWCAP` / `AT_HWCAP2`.
  };

  /// An open file descriptor.
  struct RELOCO_COPYABLE file_type {
    int fd = -1;
  };

  /// The kernel signal set (`rt_sigprocmask`, 64 signals) saved by `block_signals`.
  struct RELOCO_COPYABLE signal_mask_type {
    std::uint64_t bits = 0;
  };

  /** @brief A context for the running process. */
  [[nodiscard]] static reloco::result<context_type> try_create_context() noexcept;

  [[nodiscard]] static std::size_t page_size(reloco::value_ref<const context_type> ctx) noexcept;
  [[nodiscard]] static reloco::result<address_range> try_allocate(reloco::value_ref<context_type> ctx,
                                                                  std::size_t size, std::size_t alignment,
                                                                  memory_protection protection,
                                                                  reloco::string_view name RELOCO_COPIES) noexcept;
  static void release(reloco::value_ref<context_type> ctx, address_range range) noexcept;
  [[nodiscard]] static reloco::result<address_range> try_reserve(reloco::value_ref<context_type> ctx,
                                                                 std::size_t size, std::size_t alignment) noexcept;
  [[nodiscard]] static reloco::result<void> try_allocate_at(reloco::value_ref<context_type> ctx, address_range range,
                                                            memory_protection protection,
                                                            reloco::string_view name RELOCO_COPIES) noexcept;
  static void unreserve(reloco::value_ref<context_type> ctx, address_range range) noexcept;
  [[nodiscard]] static reloco::result<file_type> try_open(reloco::value_ref<context_type> ctx,
                                                          reloco::string_view path RELOCO_COPIES) noexcept;
  [[nodiscard]] static reloco::result<std::uint64_t> try_file_size(reloco::value_ref<context_type> ctx,
                                                                   file_type file) noexcept;
  [[nodiscard]] static reloco::result<std::size_t> try_read(reloco::value_ref<context_type> ctx, file_type file,
                                                            std::uint64_t offset,
                                                            reloco::span<std::byte> out RELOCO_COPIES) noexcept;
  static void close(reloco::value_ref<context_type> ctx, file_type file) noexcept;

  [[nodiscard]] static reloco::result<void> try_map_file(reloco::value_ref<context_type> ctx, file_type file,
                                                         std::uint64_t offset, address_range range,
                                                         memory_protection protection,
                                                         reloco::string_view name RELOCO_COPIES) noexcept;
  /// `mprotect`.
  [[nodiscard]] static reloco::result<void> try_protect(reloco::value_ref<context_type> ctx, address_range range,
                                                        memory_protection protection) noexcept;
  [[nodiscard]] static reloco::result<void> try_set_thread_pointer(reloco::value_ref<context_type> ctx,
                                                                   unsigned long address) noexcept;
  static void debug_write(reloco::value_ref<context_type> ctx, reloco::string_view text RELOCO_COPIES) noexcept;
  [[noreturn]] static void terminate(reloco::value_ref<context_type> ctx, int status) noexcept;

  /// Private futexes (`FUTEX_WAIT_PRIVATE` / `FUTEX_WAKE_PRIVATE`).
  static void wait(reloco::value_ref<context_type> ctx, const wait_word &word, std::uint32_t expected) noexcept;
  static void wake_one(reloco::value_ref<context_type> ctx, const wait_word &word) noexcept;
  static void wake_all(reloco::value_ref<context_type> ctx, const wait_word &word) noexcept;
  /// The kernel thread id (`gettid`); it changes in a forked child.
  [[nodiscard]] static unsigned long current_thread(reloco::value_ref<const context_type> ctx) noexcept;

  /// Blocks every signal except the synchronous fault signals (SIGILL, SIGTRAP, SIGBUS, SIGFPE, SIGSEGV, SIGSYS).
  [[nodiscard]] static signal_mask_type block_signals(reloco::value_ref<context_type> ctx) noexcept;
  static void restore_signals(reloco::value_ref<context_type> ctx, signal_mask_type saved) noexcept;

  [[nodiscard]] static std::size_t preloaded_image_count(reloco::value_ref<const context_type> ctx) noexcept;
  [[nodiscard]] static cpu_features query_cpu_features(reloco::value_ref<const context_type> ctx) noexcept;

  /// Anonymous mapping names (`PR_SET_VMA_ANON_NAME`): `ANON_VMA_NAME_MAX_LEN` (80) less the terminator.
  static constexpr std::size_t region_name_length = 79;

  /// Link-map namespaces: as many as glibc allows (`DL_NNS`).
  static constexpr std::size_t namespace_limit = 16;
  [[nodiscard]] static reloco::result<preloaded_image> try_preloaded_image(reloco::value_ref<const context_type> ctx,
                                                                           std::size_t index) noexcept;
};

static_assert(os_backend<linux_backend_tag>);
static_assert(can_map_file<linux_backend_tag>);
static_assert(can_change_protection<linux_backend_tag>);
static_assert(!can_register_images<linux_backend_tag>);
static_assert(can_query_preloaded_images<linux_backend_tag>);
static_assert(!can_share_relro<linux_backend_tag>);
static_assert(can_mask_signals<linux_backend_tag>);
static_assert(!can_provide_libraries<linux_backend_tag>);

} // namespace microlinker::os
