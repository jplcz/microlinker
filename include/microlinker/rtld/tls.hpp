// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file tls.hpp
 * @brief The run-time half of thread-local storage: the DTV layout, `__tls_get_addr` and TLS descriptor resolvers.
 *
 * Every thread has a thread pointer (TP), and through it a *dynamic thread vector* (DTV): one slot per TLS module,
 * holding the address of that thread's block for the module. The DTV pointer sits at `arch_traits::tls_dtv_slot`
 * bytes from the TP, a location shared with libc (`rtld_abi.h`). The DTV itself is microlinker's:
 *
 *     dtv[-6]  the thread's `dlerror` state for the `ld.so`'s own `dl*` exports, 0 until it first needs one
 *     dtv[-5]  thread pointer of the previous thread the loader set up, 0 for the first
 *     dtv[-4]  thread pointer of the next one, 0 for the last
 *     dtv[-3]  start of the thread's TLS allocation (static blocks and TCB), for freeing it
 *     dtv[-2]  size of that allocation
 *     dtv[-1]  number of module slots
 *     dtv[0]   generation the vector was last brought up to date with
 *     dtv[m]   block of module m (1-based), or 0 if not allocated yet
 *
 * `__tls_get_addr` (`microlinker_tls_get_addr` here) answers from the DTV when it is current and the block exists,
 * and otherwise calls the *active loader*'s slow path, which updates the DTV under the loader lock.
 *
 * A process has at most one active loader (`active_loader_slot`): the one behind `__tls_get_addr`, the TLS
 * descriptors and the libc interface of `rtld_abi.h`, all of which are plain functions with no loader argument.
 */

#include <microlinker/arch/host.hpp>
#include <microlinker/config.hpp>
#include <microlinker/rtld/object_info.hpp>

#include <reloco/detail/assert.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace microlinker::rtld {

/** @brief The argument of `__tls_get_addr` (`tls_index` in the psABIs). */
struct tls_index {
  unsigned long module = 0;
  unsigned long offset = 0;
};

/** @brief DTV words before `dtv[0]`. */
inline constexpr std::size_t dtv_header_words = 6;

/**
 * @brief The active loader's entry points. Each takes the loader as its first argument; thread pointers and
 *        addresses are native words.
 */
struct loader_hooks {
  /// `__tls_get_addr`'s slow path: the address of `offset` in `module`'s block for thread `tp`.
  void *(*tls_slow)(const void *loader, unsigned long tp, unsigned long module,
                    unsigned long offset) noexcept = nullptr;
  /// `rtld_abi.h` `allocate_tls`: a new thread pointer, 0 on failure.
  unsigned long (*allocate_tls)(const void *loader, unsigned long copy_from, std::size_t tcb_size,
                                std::size_t tcb_align) noexcept = nullptr;
  /// `rtld_abi.h` `free_tls`.
  void (*free_tls)(const void *loader, unsigned long tp) noexcept = nullptr;
  /// `rtld_abi.h` `thread_exit`, for the calling thread `tp`.
  void (*thread_exit)(const void *loader, unsigned long tp) noexcept = nullptr;
  /// `rtld_abi.h` `fork_prepare` / `fork_parent` / `fork_child`.
  void (*fork_prepare)(const void *loader) noexcept = nullptr;
  void (*fork_parent)(const void *loader) noexcept = nullptr;
  void (*fork_child)(const void *loader) noexcept = nullptr;
  /// `rtld_abi.h` `open` / `open_from` (`mode` is `MICROLINKER_OPEN_*`; `caller` an address in the calling
  /// object, 0 if unknown): the handle, or 0 with the reason in `error`.
  unsigned long (*open)(const void *loader, long lmid, reloco::string_view name, unsigned mode, unsigned long caller,
                        reloco::span<char> error) noexcept = nullptr;
  /// `rtld_abi.h` `close`: 0, or -1 with the reason in `error`.
  int (*close)(const void *loader, unsigned long handle, reloco::span<char> error) noexcept = nullptr;
  /// `rtld_abi.h` `symbol`: the address, or 0 with the reason in `error`. `handle` 0 is the default scope, ~0 next.
  unsigned long (*symbol)(const void *loader, unsigned long handle, reloco::string_view name,
                          reloco::string_view version, unsigned long caller,
                          reloco::span<char> error) noexcept = nullptr;
  /// `rtld_abi.h` `address`: whether a loaded object holds `address`, described in `info`.
  bool (*address)(const void *loader, unsigned long address, address_info &info) noexcept = nullptr;
  /// `rtld_abi.h` `iterate_phdr`: `visit(info, data)` per object until it returns non-zero.
  int (*iterate_phdr)(const void *loader, int (*visit)(const phdr_info &info, void *data) noexcept,
                      void *data) noexcept = nullptr;
  /// The namespace of the object holding `address`, -1 if none (`is_initial_namespace`).
  long (*address_namespace)(const void *loader, unsigned long address) noexcept = nullptr;
  /// Lazy binding (`plt.hpp`): binds PLT slot `index` of the object `cookie` names and returns its target.
  unsigned long (*plt_fixup)(const void *loader, unsigned long cookie, unsigned long index) noexcept = nullptr;
  /// `rtld_abi.h` `handle_namespace`: the namespace of handle `handle`, -1 if it is not one.
  long (*handle_namespace)(const void *loader, unsigned long handle) noexcept = nullptr;
  /// `rtld_abi.h` `handle_phdr`: `visit(info, data)` for handle `handle`; -1 if it is not one.
  int (*handle_phdr)(const void *loader, unsigned long handle, int (*visit)(const phdr_info &info, void *data) noexcept,
                     void *data) noexcept = nullptr;
  /// `rtld_abi.h` `origin`: writes the directory to `out` (truncated, NUL-terminated); its length, -1 if no handle.
  long (*origin)(const void *loader, unsigned long handle, reloco::span<char> out) noexcept = nullptr;
  /// `dlerror` for the `ld.so`'s own `dl*` exports (dlfcn.cpp): records `message` as the calling thread's
  /// pending error (truncated to `MICROLINKER_RTLD_ERROR_SIZE - 1` bytes).
  void (*set_thread_error)(const void *loader, reloco::string_view message) noexcept = nullptr;
  /// Takes the calling thread's pending error: the message (valid until the thread's next error), or nullptr.
  const char *(*take_thread_error)(const void *loader) noexcept = nullptr;
  /// `rtld_abi.h` `search_path`: `visit(directory, source, data)` per directory; -1 if `handle` is not one.
  int (*search_path)(const void *loader, unsigned long handle,
                     int (*visit)(reloco::string_view directory, unsigned source, void *data) noexcept,
                     void *data) noexcept = nullptr;
};

/** @brief A loader's registration as the active loader: its hooks and itself, published as one pointer so a
 *         reader never pairs one loader's hooks with another loader. */
struct RELOCO_POINTER active_loader {
  const loader_hooks *hooks = nullptr;
  const void *loader = nullptr;

  /** @brief The hook table. Writing the fields is unsafe code (they are raw pointers), whose contract is that
   *         `hooks` names the static hook table of the loader `loader` names. */
  [[nodiscard]] const loader_hooks &table() const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_ASSERT(hooks != nullptr, "active_loader: an empty registration has no hooks");
    RELOCO_UNSAFE("hooks is non-null (asserted) and, by the fields' contract, the loader's static hook table") {
      return *hooks;
    }
  }
  const loader_hooks &table() const && = delete;
};

/** @brief The process's TLS generation, bumped whenever a TLS module is added. A DTV is current when its
 *         `dtv[0]` equals it. */
[[nodiscard]] std::atomic<unsigned long> &tls_generation() noexcept;

/** @brief The active loader's registration, or null. A loader claims it with a compare-and-exchange from null
 *         (`loader::try_activate`) and releases it the same way when destroyed. */
[[nodiscard]] std::atomic<const active_loader *> &active_loader_slot() noexcept;

/** @brief The active loader's registration, if a loader is active. A loader withdraws it before it goes (its
 *         destructor), so it stays valid during any call into the loader, which the loader cannot outlast. */
[[nodiscard]] reloco::optional<const active_loader &> active_registration() noexcept;

/** @brief The calling thread's thread pointer. */
[[nodiscard]] inline unsigned long read_thread_pointer() noexcept {
  unsigned long tp = 0;
  RELOCO_UNSAFE("reads the thread pointer register (or the TCB word it names) into tp, and touches nothing else") {
#if defined(__x86_64__)
  __asm__("movq %%fs:0, %0" : "=r"(tp)); // the TCB's self pointer
#elif defined(__i386__)
  __asm__("movl %%gs:0, %0" : "=r"(tp));
#elif defined(__aarch64__)
  __asm__("mrs %0, tpidr_el0" : "=r"(tp));
#elif defined(__arm__)
  __asm__("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));
#elif defined(__riscv)
  __asm__("mv %0, tp" : "=r"(tp));
#else
#error "read_thread_pointer: unsupported architecture"
#endif
  }
  return tp;
}

/** @brief Whether this architecture has `microlinker_tlsdesc_static` (TLS descriptors for static TLS). */
#if defined(__x86_64__) || defined(__i386__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)
inline constexpr bool has_tlsdesc_static = true;
#else
inline constexpr bool has_tlsdesc_static = false;
#endif

/** @brief Whether this architecture has `microlinker_tlsdesc_dynamic` (TLS descriptors for blocks allocated on
 *         first use). It packs its argument into one word (`tlsdesc_module_shift`). */
inline constexpr bool has_tlsdesc_dynamic = has_tlsdesc_static;

} // namespace microlinker::rtld

extern "C" {

/** @brief `__tls_get_addr`. A loader built as `ld.so` exports it under that name. Unsafe, as Rust's
 *         `unsafe extern "C" fn`: it trusts `index` and the calling thread's DTV. */
RELOCO_UNSAFE("callers pass a tls_index the active loader relocated, from a thread whose TLS that loader set up")
MICROLINKER_RTLD_ABI void *microlinker_tls_get_addr(microlinker::rtld::tls_index *index) noexcept;

/**
 * @brief TLS descriptor resolver for a module in static TLS: returns the descriptor's argument, the variable's
 *        offset from the thread pointer. Written in assembly, with the psABI's descriptor calling convention (it
 *        preserves every register but the result). Only its address is used; never call it from C++.
 */
void microlinker_tlsdesc_static() noexcept;

/**
 * @brief TLS descriptor resolver for any module: the argument packs the module id and the offset in its block
 *        (`tlsdesc_module_shift`), and the result is the variable's address minus the thread pointer, allocating
 *        the block on first use. Assembly that saves the general registers the C++ code may clobber; the loader
 *        is built without SIMD or FP registers, so those survive untouched. Never call it from C++.
 */
void microlinker_tlsdesc_dynamic() noexcept;

/** @brief The C++ half of `microlinker_tlsdesc_dynamic`: takes the descriptor's address. */
RELOCO_UNSAFE("callers pass a TLS descriptor the active loader relocated, from a thread whose TLS that loader set "
              "up")
__attribute__((visibility("hidden"))) unsigned long microlinker_tlsdesc_resolve(const unsigned long *descriptor) noexcept;

#if defined(__i386__)
/** @brief `___tls_get_addr`: `__tls_get_addr` with its argument in `%eax`, as i386 code calls it. Assembly. */
void microlinker_i386_tls_get_addr() noexcept;
#endif

#if defined(__arm__)
/** @brief `__aeabi_read_tp`: the thread pointer in `r0`, every other register preserved. Assembly. */
void microlinker_aeabi_read_tp() noexcept;
#endif

} // extern "C"
