// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file backend.hpp
 * @brief The contract between the loader and the operating system it runs on.
 *
 * The loader never calls the OS directly: every kernel abstraction it uses (address space, protections, files,
 * the thread pointer, diagnostics output, termination and the optional kernel hooks) goes through
 * `os_backend_traits<Tag>`. Code outside a backend must not issue system calls, use libc wrappers of them, or
 * write privileged/OS-owned registers. New kernel needs are added to this contract, not called directly.
 *
 * The contract follows following reloco's tag + `*_traits<Tag>` +
 * `context_type` provider pattern (reloco `docs/extending.md`, CODING_STANDARDS section 12):
 *
 * - an empty tag names the backend;
 * - `os_backend_traits<Tag>` declares `context_type` (the backend's state, held by value by its owner) and
 *   `file_type` (an open-file handle), and provides static operations;
 * - mutating operations take `reloco::value_ref<context_type>`, read-only ones
 *   `reloco::value_ref<const context_type>`.
 *
 * Addresses are integers (`address_range`), not pointers: the backend may manage memory the loader cannot touch
 * directly yet, and a homebrew kernel may load images into another address space.
 *
 * Required operations (checked by the `os_backend` concept):
 *
 * | Operation | Purpose |
 * |---|---|
 * | `page_size(cctx) -> std::size_t` | Mapping granularity |
 * | `try_reserve(ctx, size, alignment) -> result<address_range>` | Reserve inaccessible address space for an image |
 * | `try_protect(ctx, range, protection) -> result<void>` | Change access to (part of) a reservation |
 * | `release(ctx, range) -> void` | Return a reservation |
 * | `try_open(ctx, path) -> result<file_type>` | Open an image file by path |
 * | `try_file_size(ctx, file) -> result<std::uint64_t>` | Size of an open file |
 * | `try_read(ctx, file, offset, out) -> result<std::size_t>` | Read up to `out.size()` bytes at `offset` |
 * | `close(ctx, file) -> void` | Close an open file |
 * | `try_set_thread_pointer(ctx, address) -> result<void>` | Install the calling thread's TLS thread pointer (a register write, `arch_prctl`, `set_thread_area`, ...) |
 * | `debug_write(ctx, text) -> void` | Write diagnostics text (a console, serial port or kernel log); may drop it |
 * | `terminate(ctx, status) -> void` | End the process after a fatal error; `[[noreturn]]` |
 *
 * Optional operations are detected at compile time. Omit one entirely rather than stubbing it to fail, so that
 * "unsupported" and "failed this time" stay distinguishable (CODING_STANDARDS 7.7):
 *
 * | Operation | Concept | Purpose |
 * |---|---|---|
 * | `try_map_file(ctx, file, offset, range, protection) -> result<void>` | `can_map_file` | Map file pages into a reservation instead of copying |
 * | `try_register_image(ctx, info) -> result<image_handle_type>` and `unregister_image(ctx, handle) -> void` | `can_register_images` | Tell the kernel about a loaded image (as Haiku does) |
 * | `preloaded_image_count(cctx) -> std::size_t` and `try_preloaded_image(cctx, index) -> result<preloaded_image>` | `can_query_preloaded_images` | Images the kernel mapped before the loader ran: the application, the loader itself, preloaded libraries, a vDSO |
 * | `try_attach_shared_relro(ctx, key, range) -> result<bool>` and `try_publish_shared_relro(ctx, key, range) -> result<void>` | `can_share_relro` | Reuse one relocated copy of an image's RELRO pages across processes |
 * | `query_cpu_features(cctx) -> cpu_features` | `can_query_cpu_features` | The CPU's capability bits (Linux `AT_HWCAP` / `AT_HWCAP2`), passed to IFUNC resolvers |
 * | `static constexpr std::size_t namespace_limit` | `can_isolate_namespaces` | Link-map namespaces (`dlmopen`): how many may exist at once, the base one included. Without it, only the base namespace exists |
 *
 * A complete, declarations-only archetype is `microlinker::os::archetype_backend_tag`
 * (`<microlinker/os/backend_archetype.hpp>`); `<microlinker/os/linux.hpp>` is a working backend.
 */

#include <microlinker/config.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>

namespace microlinker::os {

/**
 * @brief The CPU capability bits IFUNC resolvers choose implementations by, in the kernel's encoding for the
 *        architecture (Linux and FreeBSD `AT_HWCAP` / `AT_HWCAP2`). Zero means "nothing beyond the baseline".
 */
struct RELOCO_COPYABLE cpu_features {
  unsigned long hwcap = 0;
  unsigned long hwcap2 = 0;
};

/** @brief A range of addresses in the address space images are loaded into. */
struct RELOCO_COPYABLE address_range {
  unsigned long base = 0;
  std::size_t size = 0;
};

/** @brief Access permissions of a memory range. */
struct RELOCO_COPYABLE memory_protection {
  bool read = false;
  bool write = false;
  bool execute = false;
};

/** @brief What the loader tells a kernel about an image it loaded (see `can_register_images`). */
struct RELOCO_POINTER RELOCO_COPYABLE image_info {
  reloco::string_view path{};      ///< Path the image was opened from; borrowed for the call only.
  reloco::string_view soname{};    ///< `DT_SONAME`, empty if absent; borrowed for the call only.
  address_range mapping{};         ///< The whole reservation.
  unsigned long load_bias = 0;    ///< Added to every `p_vaddr` of the image.
  unsigned long dynamic = 0;      ///< Run-time address of `PT_DYNAMIC`, 0 if absent.
  unsigned long entry = 0;        ///< Run-time entry point, 0 if none.
  std::uint16_t machine = 0;       ///< `e_machine`.
};

/** @brief What a kernel-mapped image is to the process. */
enum class image_role : std::uint8_t {
  main_executable, ///< The application. The loader links it instead of opening it.
  loader,          ///< The dynamic loader's own image.
  library,         ///< A shared object the kernel mapped ahead of time.
  vdso,            ///< A kernel-provided shared object (Linux vDSO and the like).
};

/**
 * @brief An image the kernel mapped into the address space before the loader ran.
 *
 * Addresses are in the loader's own address space and readable. The loader takes such images as already mapped
 * (it reads their headers from memory and never maps them again) but still relocates and links them, unless the
 * kernel has done that too.
 *
 * At least one of `header` and `phdr` is non-zero. With only `phdr`, the load bias comes from the image's
 * `PT_PHDR` entry (`phdr - PT_PHDR.p_vaddr`), as for a Linux executable described by `AT_PHDR`.
 */
struct RELOCO_POINTER RELOCO_COPYABLE preloaded_image {
  image_role role = image_role::library;
  unsigned long header = 0; ///< Address of the ELF header, 0 if the kernel did not say.
  unsigned long phdr = 0;   ///< Address of the program header table, 0 to read it through `header`.
  std::size_t phnum = 0;     ///< Program header count (with `phdr`).
  unsigned long entry = 0;  ///< Run-time entry point, 0 if none or unknown.
  bool relocated = false;    ///< The kernel already applied the image's relocations.
  reloco::string_view path{}; ///< Path or name, empty if unknown; borrowed from the backend context.
};

/**
 * @brief Identifies one relocated RELRO image for sharing (`can_share_relro`).
 *
 * Relocated RELRO contents are identical only for the same file at the same load address with the same
 * dependencies resolved to the same addresses, so the key covers all of them. `identity` is a content hash
 * (for example the GNU build ID) and `dependencies` a digest of the resolved dependency addresses; the loader
 * computes both.
 */
struct RELOCO_POINTER RELOCO_COPYABLE relro_key {
  reloco::string_view soname{};       ///< `DT_SONAME` or path; borrowed for the call only.
  reloco::span<const std::byte> identity{}; ///< Content identity, such as the GNU build ID; borrowed for the call.
  unsigned long load_bias = 0;
  std::uint64_t dependencies = 0;
};

/**
 * @brief Primary template, intentionally undefined: each backend specializes it.
 *
 * Instantiating it unspecialized is a compile error, which is the intended "you forgot to specialize
 * os_backend_traits" diagnostic.
 */
template <typename Tag> struct os_backend_traits;

/**
 * @brief The word the loader's locks block on (`wait` / `wake_one` / `wake_all`).
 *
 * The loader builds its own locks from atomics in its own memory and asks the backend only to block and wake
 * threads on such a word, the way a Linux futex, a FreeBSD `_umtx_op`, a Haiku semaphore pool or an RTOS event
 * group keyed by address can. A backend for a system without threads may implement `wait` as an immediate return
 * and the wakes as no-ops: callers always re-check the word.
 */
using wait_word = std::atomic<std::uint32_t>;

/**
 * @brief The mandatory part of the backend contract.
 *
 * `file_type` (and `signal_mask_type`, `image_handle_type` where present) are small handles passed by value: mark
 * them `RELOCO_COPYABLE`.
 */
template <typename Tag>
concept os_backend =
    requires {
      typename os_backend_traits<Tag>::context_type;
      typename os_backend_traits<Tag>::file_type;
    } &&
    requires(reloco::value_ref<typename os_backend_traits<Tag>::context_type> ctx,
             reloco::value_ref<const typename os_backend_traits<Tag>::context_type> cctx,
             typename os_backend_traits<Tag>::file_type file, std::size_t size, std::uint64_t offset,
             address_range range, memory_protection protection, reloco::string_view path,
             reloco::span<std::byte> out, unsigned long address, int status, const wait_word &word,
             std::uint32_t expected) {
      { os_backend_traits<Tag>::page_size(cctx) } noexcept -> std::same_as<std::size_t>;
      { os_backend_traits<Tag>::try_reserve(ctx, size, size) } noexcept -> std::same_as<reloco::result<address_range>>;
      { os_backend_traits<Tag>::try_protect(ctx, range, protection) } noexcept -> std::same_as<reloco::result<void>>;
      { os_backend_traits<Tag>::release(ctx, range) } noexcept -> std::same_as<void>;
      {
        os_backend_traits<Tag>::try_open(ctx, path)
      } noexcept -> std::same_as<reloco::result<typename os_backend_traits<Tag>::file_type>>;
      { os_backend_traits<Tag>::try_file_size(ctx, file) } noexcept -> std::same_as<reloco::result<std::uint64_t>>;
      { os_backend_traits<Tag>::try_read(ctx, file, offset, out) } noexcept -> std::same_as<reloco::result<std::size_t>>;
      { os_backend_traits<Tag>::close(ctx, file) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::try_set_thread_pointer(ctx, address) } noexcept -> std::same_as<reloco::result<void>>;
      { os_backend_traits<Tag>::debug_write(ctx, path) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::terminate(ctx, status) } noexcept -> std::same_as<void>;
      // Threads. `wait` blocks while `word == expected` and may return spuriously; `current_thread` is non-zero
      // and unique among the live threads of the process (it may change in a forked child).
      { os_backend_traits<Tag>::wait(ctx, word, expected) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::wake_one(ctx, word) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::wake_all(ctx, word) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::current_thread(cctx) } noexcept -> std::same_as<unsigned long>;
    };

/**
 * @brief The backend can defer asynchronous signals (or the system's equivalent) on the calling thread.
 *
 * The loader blocks them while it holds its lock, so a handler that calls into the loader (a lazily bound
 * function, `dlsym`, `dl_iterate_phdr`, a first TLS access) never runs on a thread that is in the middle of
 * changing the loader's state. Synchronous fault signals should stay unblocked: a fault inside the loader must
 * still be reported. Without this capability the loader relies on its lock being recursive and on lock-free
 * readers only.
 */
template <typename Tag>
concept can_mask_signals =
    os_backend<Tag> &&
    requires { typename os_backend_traits<Tag>::signal_mask_type; } &&
    requires(reloco::value_ref<typename os_backend_traits<Tag>::context_type> ctx,
             typename os_backend_traits<Tag>::signal_mask_type saved) {
      {
        os_backend_traits<Tag>::block_signals(ctx)
      } noexcept -> std::same_as<typename os_backend_traits<Tag>::signal_mask_type>;
      { os_backend_traits<Tag>::restore_signals(ctx, saved) } noexcept -> std::same_as<void>;
    };

/** @brief The backend can map file pages directly into a reservation. */
template <typename Tag>
concept can_map_file =
    os_backend<Tag> &&
    requires(reloco::value_ref<typename os_backend_traits<Tag>::context_type> ctx,
             typename os_backend_traits<Tag>::file_type file, std::uint64_t offset, address_range range,
             memory_protection protection) {
      {
        os_backend_traits<Tag>::try_map_file(ctx, file, offset, range, protection)
      } noexcept -> std::same_as<reloco::result<void>>;
    };

/** @brief The kernel wants to know about every image the loader maps (Haiku-style image registration). */
template <typename Tag>
concept can_register_images =
    os_backend<Tag> &&
    requires { typename os_backend_traits<Tag>::image_handle_type; } &&
    requires(reloco::value_ref<typename os_backend_traits<Tag>::context_type> ctx, const image_info &info,
             typename os_backend_traits<Tag>::image_handle_type handle) {
      {
        os_backend_traits<Tag>::try_register_image(ctx, info)
      } noexcept -> std::same_as<reloco::result<typename os_backend_traits<Tag>::image_handle_type>>;
      { os_backend_traits<Tag>::unregister_image(ctx, handle) } noexcept -> std::same_as<void>;
    };

/** @brief The backend knows the CPU's capability bits; without it IFUNC resolvers see only the baseline. */
template <typename Tag>
concept can_query_cpu_features =
    os_backend<Tag> && requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> cctx) {
      { os_backend_traits<Tag>::query_cpu_features(cctx) } noexcept -> std::same_as<cpu_features>;
    };

/**
 * @brief The process may hold several copies of one image, in separate link-map namespaces. A kernel that tracks
 *        images by name (as Haiku's registration does) may not allow that; such a backend leaves it out.
 */
template <typename Tag>
concept can_isolate_namespaces = os_backend<Tag> && requires {
  { os_backend_traits<Tag>::namespace_limit } -> std::convertible_to<std::size_t>;
} && (os_backend_traits<Tag>::namespace_limit >= 1U);

/** @brief How many link-map namespaces the backend allows at once: its `namespace_limit`, else 1. */
template <typename Tag> [[nodiscard]] constexpr std::size_t namespace_limit() noexcept {
  if constexpr (can_isolate_namespaces<Tag>) {
    return os_backend_traits<Tag>::namespace_limit;
  } else {
    return 1;
  }
}

/** @brief The kernel maps images before the loader runs, and the loader can ask which. */
template <typename Tag>
concept can_query_preloaded_images =
    os_backend<Tag> &&
    requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> cctx, std::size_t index) {
      { os_backend_traits<Tag>::preloaded_image_count(cctx) } noexcept -> std::same_as<std::size_t>;
      {
        os_backend_traits<Tag>::try_preloaded_image(cctx, index)
      } noexcept -> std::same_as<reloco::result<preloaded_image>>;
    };

/**
 * @brief Relocated RELRO pages can be shared between processes (`relro_mode::share`).
 *
 * `try_attach_shared_relro` replaces `range` (relocated by the caller just before) with a shared read-only copy
 * published under `key`, and returns false when no copy exists yet. `try_publish_shared_relro` publishes
 * `range`, which the caller has just relocated, under `key`. The backend must compare contents before attaching
 * (as Android's RELRO sharing does) so that a stale or forged copy can never replace correct data.
 */
template <typename Tag>
concept can_share_relro =
    os_backend<Tag> &&
    requires(reloco::value_ref<typename os_backend_traits<Tag>::context_type> ctx, const relro_key &key,
             address_range range) {
      { os_backend_traits<Tag>::try_attach_shared_relro(ctx, key, range) } noexcept -> std::same_as<reloco::result<bool>>;
      {
        os_backend_traits<Tag>::try_publish_shared_relro(ctx, key, range)
      } noexcept -> std::same_as<reloco::result<void>>;
    };

} // namespace microlinker::os
