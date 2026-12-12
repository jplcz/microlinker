// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/arch/arch.hpp>
#include <microlinker/arch/host.hpp>
#include <microlinker/rtld/tls.hpp>

#include <atomic>
#include <bit>
#include <cstdint>

namespace microlinker::rtld {

std::atomic<std::uintptr_t> &tls_generation() noexcept {
  static std::atomic<std::uintptr_t> generation{1};
  return generation;
}

std::atomic<tls_slow_path> &tls_slow_path_hook() noexcept {
  static std::atomic<tls_slow_path> hook{nullptr};
  return hook;
}

std::atomic<void *> &tls_slow_path_context() noexcept {
  static std::atomic<void *> context{nullptr};
  return context;
}

} // namespace microlinker::rtld

// __tls_get_addr works on raw machine addresses: the thread pointer, the DTV it points to and the blocks the DTV
// points to are an ABI shared with compiled code, not objects this program declared.
RELOCO_BEGIN_UNSAFE_CODE
RELOCO_BEGIN_UNSAFE_BUFFER_USAGE

extern "C" void *microlinker_tls_get_addr(microlinker::rtld::tls_index *index) noexcept {
  using traits = microlinker::arch::arch_traits<microlinker::arch::host_arch>;
  constexpr auto dtv_offset = static_cast<std::uintptr_t>(traits::tls_dtv_offset); // 0x800 at most
  const std::uintptr_t tp = microlinker::rtld::read_thread_pointer();
  const std::uintptr_t *const dtv =
      *std::bit_cast<std::uintptr_t *const *>(tp + static_cast<std::uintptr_t>(traits::tls_dtv_slot));
  const std::uintptr_t module = index->module;
  if (dtv[0] == microlinker::rtld::tls_generation().load(std::memory_order_acquire) && module != 0U && module <= dtv[-1] &&
      dtv[module] != 0U) {
    return std::bit_cast<void *>(dtv[module] + index->offset + dtv_offset);
  }
  const microlinker::rtld::tls_slow_path slow = microlinker::rtld::tls_slow_path_hook().load(std::memory_order_acquire);
  void *const context = microlinker::rtld::tls_slow_path_context().load(std::memory_order_acquire);
  return slow(context, tp, module, index->offset + dtv_offset);
}

RELOCO_END_UNSAFE_BUFFER_USAGE
RELOCO_END_UNSAFE_CODE

// TLS descriptor resolvers. The descriptor is two words, [resolver][argument]; for a module in static TLS the
// argument is the variable's offset from the thread pointer, which the resolver returns.
#if defined(__x86_64__)
__asm__(".text\n"
        ".globl microlinker_tlsdesc_static\n"
        ".hidden microlinker_tlsdesc_static\n"
        ".type microlinker_tlsdesc_static, @function\n"
        "microlinker_tlsdesc_static:\n"
        "  movq 8(%rax), %rax\n" // %rax: descriptor address in, offset out
        "  ret\n"
        ".size microlinker_tlsdesc_static, . - microlinker_tlsdesc_static\n");
#elif defined(__aarch64__)
__asm__(".text\n"
        ".globl microlinker_tlsdesc_static\n"
        ".hidden microlinker_tlsdesc_static\n"
        ".type microlinker_tlsdesc_static, %function\n"
        "microlinker_tlsdesc_static:\n"
        "  ldr x0, [x0, #8]\n" // x0: descriptor address in, offset out
        "  ret\n"
        ".size microlinker_tlsdesc_static, . - microlinker_tlsdesc_static\n");
#elif defined(__riscv)
#if __riscv_xlen == 64
#define MICROLINKER_TLSDESC_LOAD "  ld a0, 8(a0)\n"
#else
#define MICROLINKER_TLSDESC_LOAD "  lw a0, 4(a0)\n"
#endif
__asm__(".text\n"
        ".globl microlinker_tlsdesc_static\n"
        ".hidden microlinker_tlsdesc_static\n"
        ".type microlinker_tlsdesc_static, @function\n"
        "microlinker_tlsdesc_static:\n" MICROLINKER_TLSDESC_LOAD // a0: descriptor address in, offset out
        "  jr t0\n"                                              // the descriptor call returns through t0
        ".size microlinker_tlsdesc_static, . - microlinker_tlsdesc_static\n");
#undef MICROLINKER_TLSDESC_LOAD
#endif

#if defined(__i386__)
// A hidden alias, so the thunk below can call it directly even when microlinker_tls_get_addr is exported.
extern "C" void *microlinker_tls_get_addr_local(microlinker::rtld::tls_index *index) noexcept
    __attribute__((alias("microlinker_tls_get_addr"), visibility("hidden")));

// i386 general-dynamic code calls ___tls_get_addr with the tls_index pointer in %eax (GNU regparm(1)).
__asm__(".text\n"
        ".globl microlinker_i386_tls_get_addr\n"
        ".hidden microlinker_i386_tls_get_addr\n"
        ".type microlinker_i386_tls_get_addr, @function\n"
        "microlinker_i386_tls_get_addr:\n"
        "  subl $8, %esp\n"   // keep the stack 16-byte aligned at the call, as the i386 psABI wants
        "  pushl %eax\n"
        "  call microlinker_tls_get_addr_local\n"
        "  addl $12, %esp\n"
        "  ret\n"
        ".size microlinker_i386_tls_get_addr, . - microlinker_i386_tls_get_addr\n");
#endif

#if defined(__arm__)
__asm__(".text\n"
        ".globl microlinker_aeabi_read_tp\n"
        ".hidden microlinker_aeabi_read_tp\n"
        ".type microlinker_aeabi_read_tp, %function\n"
        "microlinker_aeabi_read_tp:\n"
        "  mrc p15, 0, r0, c13, c0, 3\n"
        "  bx lr\n"
        ".size microlinker_aeabi_read_tp, . - microlinker_aeabi_read_tp\n");
#endif
