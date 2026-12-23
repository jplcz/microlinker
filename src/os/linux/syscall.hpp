// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file syscall.hpp
 * @brief Raw Linux system calls for the Linux backend: no libc.
 *
 * `linux_syscall` enters the kernel directly and returns its raw result: a value, or `-errno` in
 * `[-4095, -1]`. x86-64, AArch64 and RISC-V use inline assembly; i386 and 32-bit Arm call a small assembly
 * function (`microlinker_linux_syscall6`), because their system call registers include `%ebx` / `%ebp` and `r7`,
 * which the compiler may reserve for the PIC register or the frame pointer.
 */

#include <reloco/convert.hpp>
#include <reloco/error.hpp>
#include <reloco/error_errno.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>

#include <asm/unistd.h>

#include <bit>

namespace microlinker::os::linux_sys {

#if defined(__i386__) || defined(__arm__)
extern "C" RELOCO_UNSAFE("as linux_syscall: the kernel reads and writes what the arguments name")
    __attribute__((visibility("hidden"))) long microlinker_linux_syscall6(long a0, long a1, long a2, long a3, long a4,
                                                                          long a5, long number) noexcept;
#endif

/** @brief System call `number` with up to six arguments; the kernel's raw result. Unsafe, as Rust's
 *         `libc::syscall`: the kernel reads and writes what the arguments name. */
RELOCO_UNSAFE("callers pass a system call and arguments whose addresses name memory valid for it, and that "
              "changes no mapping or state the program still relies on")
inline long linux_syscall(long number, long a0 = 0, long a1 = 0, long a2 = 0, long a3 = 0, long a4 = 0,
                          long a5 = 0) noexcept {
#if defined(__x86_64__)
  long result = 0;
  register const long r10 __asm__("r10") = a3;
  register const long r8 __asm__("r8") = a4;
  register const long r9 __asm__("r9") = a5;
  RELOCO_UNSAFE("this function's contract: the kernel's system call convention, with the registers it "
                "clobbers declared") {
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(number), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
  }
  return result;
#elif defined(__aarch64__)
  register const long x8 __asm__("x8") = number;
  register long x0 __asm__("x0") = a0;
  register const long x1 __asm__("x1") = a1;
  register const long x2 __asm__("x2") = a2;
  register const long x3 __asm__("x3") = a3;
  register const long x4 __asm__("x4") = a4;
  register const long x5 __asm__("x5") = a5;
  RELOCO_UNSAFE("this function's contract: the kernel's system call convention, with the registers it "
                "clobbers declared") {
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
  }
  return x0;
#elif defined(__riscv)
  register const long a7_reg __asm__("a7") = number;
  register long a0_reg __asm__("a0") = a0;
  register const long a1_reg __asm__("a1") = a1;
  register const long a2_reg __asm__("a2") = a2;
  register const long a3_reg __asm__("a3") = a3;
  register const long a4_reg __asm__("a4") = a4;
  register const long a5_reg __asm__("a5") = a5;
  RELOCO_UNSAFE("this function's contract: the kernel's system call convention, with the registers it "
                "clobbers declared") {
    __asm__ volatile("ecall"
                     : "+r"(a0_reg)
                     : "r"(a7_reg), "r"(a1_reg), "r"(a2_reg), "r"(a3_reg), "r"(a4_reg), "r"(a5_reg)
                     : "memory");
  }
  return a0_reg;
#elif defined(__i386__) || defined(__arm__)
  RELOCO_UNSAFE("this function's contract; the assembly entry follows the kernel's system call convention") {
    return microlinker_linux_syscall6(a0, a1, a2, a3, a4, a5, number);
  }
#else
#error "linux_syscall: unsupported architecture"
#endif
}

/** @brief Whether a raw result is an error (`-4095` to `-1`). */
[[nodiscard]] inline bool failed(long result) noexcept { return result < 0 && result >= -4095; }

/** @brief The error of a failed raw result. */
[[nodiscard]] inline reloco::error error_of(long result) noexcept {
  return reloco::from_errno(reloco::try_from<int>(-result).value_or(0)); // within [1, 4095] when `failed`
}

/** @brief A raw result as a `reloco::result`: the value, or the error. */
[[nodiscard]] inline reloco::result<unsigned long> checked(long result) noexcept {
  if (failed(result)) {
    return reloco::unexpected(error_of(result));
  }
  return std::bit_cast<unsigned long>(result); // addresses past LONG_MAX come back negative
}

} // namespace microlinker::os::linux_sys
