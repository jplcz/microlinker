// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/arch/arch.hpp>
#include <microlinker/arch/host.hpp>
#include <microlinker/rtld/relocate.hpp>
#include <microlinker/rtld/tls.hpp>

#include <atomic>
#include <climits>
#include <bit>
#include <cstdint>

namespace microlinker::rtld {

std::atomic<unsigned long> &tls_generation() noexcept {
  static std::atomic<unsigned long> generation{1};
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

namespace {

/// The address of `offset` in `module`'s block for the thread `tp`: from the DTV when it is current and has the
/// block, otherwise from the active loader's slow path.
unsigned long tls_address(unsigned long tp, unsigned long module, unsigned long offset) noexcept {
  using traits = microlinker::arch::arch_traits<microlinker::arch::host_arch>;
  const unsigned long *const dtv =
      *std::bit_cast<unsigned long *const *>(tp + static_cast<unsigned long>(traits::tls_dtv_slot));
  if (dtv[0] == microlinker::rtld::tls_generation().load(std::memory_order_acquire) && module != 0U && module <= dtv[-1] &&
      dtv[module] != 0U) {
    return dtv[module] + offset;
  }
  const microlinker::rtld::tls_slow_path slow = microlinker::rtld::tls_slow_path_hook().load(std::memory_order_acquire);
  void *const context = microlinker::rtld::tls_slow_path_context().load(std::memory_order_acquire);
  return std::bit_cast<unsigned long>(slow(context, tp, module, offset));
}

} // namespace

extern "C" void *microlinker_tls_get_addr(microlinker::rtld::tls_index *index) noexcept {
  using traits = microlinker::arch::arch_traits<microlinker::arch::host_arch>;
  constexpr auto dtv_offset = static_cast<unsigned long>(traits::tls_dtv_offset); // 0x800 at most
  return std::bit_cast<void *>(
      tls_address(microlinker::rtld::read_thread_pointer(), index->module, index->offset + dtv_offset));
}

#if ULONG_MAX > 0xffffffffU
extern "C" unsigned long microlinker_tlsdesc_resolve(const unsigned long *descriptor) noexcept {
  const unsigned long argument = descriptor[1];
  const unsigned long tp = microlinker::rtld::read_thread_pointer();
  return tls_address(tp, argument >> microlinker::rtld::tlsdesc_module_shift,
                     argument & microlinker::rtld::tlsdesc_offset_mask) -
         tp;
}
#endif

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

// The dynamic descriptor resolver: save what a C++ call may clobber (general registers only: the loader never
// touches SIMD or FP registers), call microlinker_tlsdesc_resolve with the descriptor, restore, return.
#if defined(__x86_64__)
__asm__(".text\n"
        ".globl microlinker_tlsdesc_dynamic\n"
        ".hidden microlinker_tlsdesc_dynamic\n"
        ".type microlinker_tlsdesc_dynamic, @function\n"
        "microlinker_tlsdesc_dynamic:\n"
        "  pushq %rdi\n"
        "  pushq %rsi\n"
        "  pushq %rdx\n"
        "  pushq %rcx\n"
        "  pushq %r8\n"
        "  pushq %r9\n"
        "  pushq %r10\n"
        "  pushq %r11\n"
        "  subq $8, %rsp\n" // entry %rsp is 8 mod 16; eight pushes keep it so, this realigns it for the call
        "  movq %rax, %rdi\n"
        "  call microlinker_tlsdesc_resolve\n"
        "  addq $8, %rsp\n"
        "  popq %r11\n"
        "  popq %r10\n"
        "  popq %r9\n"
        "  popq %r8\n"
        "  popq %rcx\n"
        "  popq %rdx\n"
        "  popq %rsi\n"
        "  popq %rdi\n"
        "  ret\n"
        ".size microlinker_tlsdesc_dynamic, . - microlinker_tlsdesc_dynamic\n");
#elif defined(__aarch64__)
__asm__(".text\n"
        ".globl microlinker_tlsdesc_dynamic\n"
        ".hidden microlinker_tlsdesc_dynamic\n"
        ".type microlinker_tlsdesc_dynamic, %function\n"
        "microlinker_tlsdesc_dynamic:\n"
        "  stp x29, x30, [sp, #-160]!\n"
        "  mov x29, sp\n"
        "  stp x1, x2, [sp, #16]\n"
        "  stp x3, x4, [sp, #32]\n"
        "  stp x5, x6, [sp, #48]\n"
        "  stp x7, x8, [sp, #64]\n"
        "  stp x9, x10, [sp, #80]\n"
        "  stp x11, x12, [sp, #96]\n"
        "  stp x13, x14, [sp, #112]\n"
        "  stp x15, x16, [sp, #128]\n"
        "  stp x17, x18, [sp, #144]\n"
        "  bl microlinker_tlsdesc_resolve\n" // x0: descriptor address in, offset out
        "  ldp x1, x2, [sp, #16]\n"
        "  ldp x3, x4, [sp, #32]\n"
        "  ldp x5, x6, [sp, #48]\n"
        "  ldp x7, x8, [sp, #64]\n"
        "  ldp x9, x10, [sp, #80]\n"
        "  ldp x11, x12, [sp, #96]\n"
        "  ldp x13, x14, [sp, #112]\n"
        "  ldp x15, x16, [sp, #128]\n"
        "  ldp x17, x18, [sp, #144]\n"
        "  ldp x29, x30, [sp], #160\n"
        "  ret\n"
        ".size microlinker_tlsdesc_dynamic, . - microlinker_tlsdesc_dynamic\n");
#elif defined(__riscv) && __riscv_xlen == 64
__asm__(".text\n"
        ".globl microlinker_tlsdesc_dynamic\n"
        ".hidden microlinker_tlsdesc_dynamic\n"
        ".type microlinker_tlsdesc_dynamic, @function\n"
        "microlinker_tlsdesc_dynamic:\n"
        "  addi sp, sp, -128\n"
        "  sd ra, 0(sp)\n"
        "  sd t0, 8(sp)\n" // the return address of the descriptor call
        "  sd t1, 16(sp)\n"
        "  sd t2, 24(sp)\n"
        "  sd t3, 32(sp)\n"
        "  sd t4, 40(sp)\n"
        "  sd t5, 48(sp)\n"
        "  sd t6, 56(sp)\n"
        "  sd a1, 64(sp)\n"
        "  sd a2, 72(sp)\n"
        "  sd a3, 80(sp)\n"
        "  sd a4, 88(sp)\n"
        "  sd a5, 96(sp)\n"
        "  sd a6, 104(sp)\n"
        "  sd a7, 112(sp)\n"
        "  call microlinker_tlsdesc_resolve\n" // a0: descriptor address in, offset out
        "  ld ra, 0(sp)\n"
        "  ld t0, 8(sp)\n"
        "  ld t1, 16(sp)\n"
        "  ld t2, 24(sp)\n"
        "  ld t3, 32(sp)\n"
        "  ld t4, 40(sp)\n"
        "  ld t5, 48(sp)\n"
        "  ld t6, 56(sp)\n"
        "  ld a1, 64(sp)\n"
        "  ld a2, 72(sp)\n"
        "  ld a3, 80(sp)\n"
        "  ld a4, 88(sp)\n"
        "  ld a5, 96(sp)\n"
        "  ld a6, 104(sp)\n"
        "  ld a7, 112(sp)\n"
        "  addi sp, sp, 128\n"
        "  jr t0\n"
        ".size microlinker_tlsdesc_dynamic, . - microlinker_tlsdesc_dynamic\n");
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
