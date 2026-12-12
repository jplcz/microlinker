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
 *     dtv[-3]  start of the thread's TLS allocation (static blocks and TCB), for freeing it
 *     dtv[-2]  size of that allocation
 *     dtv[-1]  number of module slots
 *     dtv[0]   generation the vector was last brought up to date with
 *     dtv[m]   block of module m (1-based), or 0 if not allocated yet
 *
 * `__tls_get_addr` (`microlinker_tls_get_addr` here) answers from the DTV when it is current and the block exists,
 * and otherwise calls the slow path the active loader installed, which updates the DTV under the loader lock. A
 * process has one active loader: the one that installed the slow path.
 */

#include <microlinker/arch/host.hpp>
#include <microlinker/config.hpp>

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
inline constexpr std::size_t dtv_header_words = 3;

/** @brief Called by `__tls_get_addr` when the DTV cannot answer; returns the address of `offset` in `module`. */
using tls_slow_path = void *(*)(void *context, unsigned long thread_pointer, unsigned long module,
                                unsigned long offset) noexcept;

/** @brief The process's TLS generation, bumped whenever a TLS module is added. A DTV is current when its
 *         `dtv[0]` equals it. */
[[nodiscard]] std::atomic<unsigned long> &tls_generation() noexcept;

/** @brief The slow path `__tls_get_addr` calls, installed by the active loader. */
[[nodiscard]] std::atomic<tls_slow_path> &tls_slow_path_hook() noexcept;

/** @brief The context passed to the slow path. */
[[nodiscard]] std::atomic<void *> &tls_slow_path_context() noexcept;

/** @brief The calling thread's thread pointer. */
[[nodiscard]] inline unsigned long read_thread_pointer() noexcept {
  unsigned long tp = 0;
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
  return tp;
}

/** @brief Whether this architecture has `microlinker_tlsdesc_static` (TLS descriptors for static TLS). */
#if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv)
inline constexpr bool has_tlsdesc_static = true;
#else
inline constexpr bool has_tlsdesc_static = false;
#endif

/** @brief Whether this architecture has `microlinker_tlsdesc_dynamic` (TLS descriptors for blocks allocated on
 *         first use). It packs its argument into one word (`tlsdesc_module_shift`), so 64-bit only. */
#if defined(__x86_64__) || defined(__aarch64__) || (defined(__riscv) && __riscv_xlen == 64)
inline constexpr bool has_tlsdesc_dynamic = true;
#else
inline constexpr bool has_tlsdesc_dynamic = false;
#endif

} // namespace microlinker::rtld

extern "C" {

/** @brief `__tls_get_addr`. A loader built as `ld.so` exports it under that name. */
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
