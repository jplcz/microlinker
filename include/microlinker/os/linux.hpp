// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file linux.hpp
 * @brief Linux OS backend (target `jplcz_microlinker::os_linux`).
 *
 * Every call is a raw system call (`syscall.hpp`): the backend links no libc. Address space comes from
 * `mmap`/`mprotect`/`munmap`, files from `openat`/`pread64`/`statx`, and file pages are
 * mapped with `MAP_FIXED` into a reservation. Linux has no image registration. The thread pointer is set with
 * `arch_prctl(ARCH_SET_FS)` on x86-64, the `set_tls` ARM private system call on 32-bit Arm, and a direct
 * register write on AArch64 (`tpidr_el0`) and RISC-V (`tp`), and on 32-bit x86 with a GDT TLS entry from
 * `set_thread_area` selected by `%gs`. Diagnostics go to standard error;
 * `terminate` calls `exit_group`.
 *
 * Kernel-mapped images come from the auxiliary vector: the executable (`AT_PHDR`, `AT_PHNUM`, `AT_ENTRY`,
 * `AT_EXECFN`), the loader itself when it ran as an interpreter (`AT_BASE`), and the vDSO
 * (`AT_SYSINFO_EHDR`).
 *
 * Shared RELRO (`can_share_relro`) is a directory of files, `/dev/shm` unless `context_type::relro_directory`
 * says otherwise, one per key, created read-only by the first process and published atomically with `link`.
 * Attaching maps the file over just the pages whose contents equal the caller's, and only from a regular file
 * of this user that nobody else may write. The files are a cache: nothing removes them.
 *
 * Symbol bindings (`can_cache_bindings`) are such files, too, one per key, in `context_type::bindings_directory`. None
 * are kept unless it is set; it should be a directory of this user.
 */

#include <microlinker/os/backend.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace microlinker::os {

/** @brief Names the Linux backend. */
struct linux_backend_tag {};

template <> struct os_backend_traits<linux_backend_tag> {
  /// Most kernel-mapped images Linux reports: executable, loader, vDSO.
  static constexpr std::size_t max_preloaded_images = 3;

  /// Process facts read from the auxiliary vector by `try_create_context`.
  /// `AT_EXECFD`, taken over once from whichever thread asks first; copied by value with the context.
  class exec_file_slot {
  public:
    constexpr exec_file_slot() noexcept = default;
    explicit constexpr exec_file_slot(int fd) noexcept : fd_(fd) {}
    exec_file_slot(const exec_file_slot &other) noexcept : fd_(other.fd_.load(std::memory_order_relaxed)) {}
    exec_file_slot &operator=(const exec_file_slot &other) noexcept {
      fd_.store(other.fd_.load(std::memory_order_relaxed), std::memory_order_relaxed);
      return *this;
    }
    ~exec_file_slot() = default;

    /** @brief The descriptor, or -1 if there is none or it was taken; the slot is empty afterwards. */
    [[nodiscard]] int take() const noexcept { return fd_.exchange(-1, std::memory_order_acq_rel); }

  private:
    mutable std::atomic<int> fd_{-1};
  };

  struct context_type {
    std::size_t page_size = 0;
    reloco::array<preloaded_image, max_preloaded_images> preloaded{};
    std::size_t preloaded_count = 0;
    os::cpu_features cpu{}; ///< `AT_HWCAP` / `AT_HWCAP2`.
    bool secure = false;    ///< `AT_SECURE`.
    /// `AT_EXECFD`: the program, already open, when binfmt_misc started the loader with the `O` (open-binary)
    /// flag; -1 if none. Taken over once (`take_exec_file`).
    exec_file_slot exec_file{};
    /// Directory of shared RELRO copies, NUL-terminated; empty turns sharing off. Fixed size: the context is
    /// copied around and owns no memory.
    reloco::array<char, 64> relro_directory{'/', 'd', 'e', 'v', '/', 's', 'h', 'm', '\0'};
    /// Directory of saved symbol bindings, NUL-terminated; empty, the default, saves none.
    reloco::array<char, 64> bindings_directory{};
  };

  /// An open file descriptor.
  struct file_type {
    int fd = -1;
  };

  /// The kernel signal set (`rt_sigprocmask`, 64 signals) saved by `block_signals`.
  struct signal_mask_type {
    std::uint64_t bits = 0;
  };

  /** @brief A context for the running process, from its auxiliary vector in `/proc/self/auxv`. */
  [[nodiscard]] static reloco::result<context_type> try_create_context() noexcept;
  /** @brief A context from the auxiliary vector `auxv` (pairs up to `AT_NULL`), as a program's interpreter gets it
   *         on its initial stack. Unsafe: the context keeps the strings and headers its addresses name. */
  RELOCO_UNSAFE("callers pass this process's auxiliary vector, whose addresses name memory that lives as long as it")
  [[nodiscard]] RELOCO_UNBOUND_RESULT static reloco::result<context_type>
  try_create_context(reloco::span<const unsigned long> auxv) noexcept;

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

  RELOCO_UNSAFE("callers pass whole pages of a reservation they own, which nothing reaches through a reference")
  [[nodiscard]] static reloco::result<void> try_map_file(reloco::value_ref<const context_type> ctx, file_type file,
                                                         std::uint64_t offset, address_range range,
                                                         memory_protection protection,
                                                         reloco::string_view name) noexcept;
  /// `mprotect`.
  RELOCO_UNSAFE("callers pass whole pages they own, which nothing reaches through a reference")
  [[nodiscard]] static reloco::result<void> try_protect(reloco::value_ref<const context_type> ctx, address_range range,
                                                        memory_protection protection) noexcept;
  RELOCO_UNSAFE("callers pass a thread control block set up for this thread, which outlives it")
  [[nodiscard]] static reloco::result<void> try_set_thread_pointer(reloco::value_ref<const context_type> ctx,
                                                                   unsigned long address) noexcept;
  static void debug_write(reloco::value_ref<const context_type> ctx, reloco::string_view text) noexcept;
  [[noreturn]] static void terminate(reloco::value_ref<const context_type> ctx, int status) noexcept;

  /// Private futexes (`FUTEX_WAIT_PRIVATE` / `FUTEX_WAKE_PRIVATE`).
  static void wait(reloco::value_ref<const context_type> ctx, const wait_word &word, std::uint32_t expected) noexcept;
  static void wake_one(reloco::value_ref<const context_type> ctx, const wait_word &word) noexcept;
  static void wake_all(reloco::value_ref<const context_type> ctx, const wait_word &word) noexcept;
  /// The kernel thread id (`gettid`); it changes in a forked child.
  [[nodiscard]] static unsigned long current_thread(reloco::value_ref<const context_type> ctx) noexcept;

  /// Blocks every signal except the synchronous fault signals (SIGILL, SIGTRAP, SIGBUS, SIGFPE, SIGSEGV, SIGSYS).
  [[nodiscard]] static signal_mask_type block_signals(reloco::value_ref<const context_type> ctx) noexcept;
  static void restore_signals(reloco::value_ref<const context_type> ctx, signal_mask_type saved) noexcept;

  [[nodiscard]] static std::size_t preloaded_image_count(reloco::value_ref<const context_type> ctx) noexcept;
  [[nodiscard]] static cpu_features query_cpu_features(reloco::value_ref<const context_type> ctx) noexcept;
  [[nodiscard]] static bool is_secure(reloco::value_ref<const context_type> ctx) noexcept;
  /**
   * @brief The program file the kernel opened for the loader (`AT_EXECFD`, binfmt_misc's `O` flag), if any.
   *        The caller owns it from then on (`close`, or hand it to `loader::try_load_program_file`); later calls
   *        return `error::not_found`.
   */
  [[nodiscard]] static reloco::result<file_type> try_take_exec_file(reloco::value_ref<const context_type> ctx) noexcept;
  /// The device (`stx_dev_major:minor`) and inode of an open file (`statx`).
  [[nodiscard]] static reloco::result<file_identity> try_file_identity(reloco::value_ref<const context_type> ctx,
                                                                       file_type file) noexcept;

  /// Shared RELRO through files in `context_type::relro_directory` (see the file comment).
  RELOCO_UNSAFE("callers pass whole, mapped pages they own, which nothing else changes meanwhile")
  [[nodiscard]] static reloco::result<bool> try_attach_shared_relro(reloco::value_ref<const context_type> ctx,
                                                                    const relro_key &key, address_range range) noexcept;
  RELOCO_UNSAFE("callers pass whole, mapped pages they own, which nothing changes meanwhile")
  [[nodiscard]] static reloco::result<void> try_publish_shared_relro(reloco::value_ref<const context_type> ctx,
                                                                     const relro_key &key,
                                                                     address_range range) noexcept;

  /// Saved symbol bindings, in files (see the file comment).
  [[nodiscard]] static reloco::result<void> try_read_bindings(reloco::value_ref<const context_type> ctx,
                                                              const binding_key &key,
                                                              reloco::span<std::byte> out) noexcept;
  [[nodiscard]] static reloco::result<void> try_write_bindings(reloco::value_ref<const context_type> ctx,
                                                               const binding_key &key,
                                                               reloco::span<const std::byte> data) noexcept;

  /// Changing code: the pages are writable and executable meanwhile (`mprotect`, which a security policy may refuse).
  /// `membarrier` makes the threads of the process see it, `riscv_flush_icache` on RISC-V.
  RELOCO_UNSAFE("callers pass whole pages of code, and write there only what CPUs may execute at any moment")
  [[nodiscard]] static reloco::result<unsigned long> try_open_code(reloco::value_ref<const context_type> ctx,
                                                                   address_range range) noexcept;
  RELOCO_UNSAFE("callers pass what try_open_code was given and has returned, and do not write there afterwards")
  static void close_code(reloco::value_ref<const context_type> ctx, address_range range, unsigned long view) noexcept;
  [[nodiscard]] static reloco::result<void> synchronize_code(reloco::value_ref<const context_type> ctx,
                                                             address_range range) noexcept;

  /// Anonymous mapping names (`PR_SET_VMA_ANON_NAME`): `ANON_VMA_NAME_MAX_LEN` (80) less the terminator.
  static constexpr std::size_t region_name_length = 79;

  /// Link-map namespaces: as many as glibc allows (`DL_NNS`).
  static constexpr std::size_t namespace_limit = 16;
  /// The image's path is borrowed from what the context refers to.
  RELOCO_LT_RETURN(ctx)
  [[nodiscard]] static reloco::result<preloaded_image>
  try_preloaded_image(reloco::value_ref<const context_type> ctx RELOCO_LT_INNER(ctx), std::size_t index) noexcept;
};

static_assert(os_backend<linux_backend_tag>);
static_assert(can_map_file<linux_backend_tag>);
static_assert(can_change_protection<linux_backend_tag>);
static_assert(!can_register_images<linux_backend_tag>);
static_assert(can_query_preloaded_images<linux_backend_tag>);
static_assert(can_identify_files<linux_backend_tag>);
static_assert(can_share_relro<linux_backend_tag>);
static_assert(can_cache_bindings<linux_backend_tag>);
static_assert(can_mask_signals<linux_backend_tag>);
static_assert(can_query_security<linux_backend_tag>);
static_assert(!can_provide_libraries<linux_backend_tag>);
static_assert(can_patch_code<linux_backend_tag>);

} // namespace microlinker::os
