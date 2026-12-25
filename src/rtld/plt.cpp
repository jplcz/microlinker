// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The lazy-binding trampoline (plt.hpp) and its C++ half, which forwards to the active loader (tls.hpp).

#include <microlinker/rtld/plt.hpp>
#include <microlinker/rtld/tls.hpp>

#include <reloco/detail/assert.hpp>

#include <atomic>

extern "C" RELOCO_UNSAFE_ATTR("the lazy-binding fixup the PLT trampoline calls, defined once and hidden in the loader") __attribute__((visibility("hidden"))) unsigned long microlinker_plt_fixup(unsigned long cookie,
                                                                                    unsigned long index) noexcept {
  RELOCO_UNSAFE("The registration the active loader published; it stays alive while active, and a lazy slot exists only in an object the active loader loaded.") {
    const microlinker::rtld::active_loader *const loader =
        microlinker::rtld::active_loader_slot().load(std::memory_order_acquire);
    RELOCO_ASSERT(loader != nullptr, "lazy binding without an active loader");
    return loader->hooks->plt_fixup(loader->loader, cookie, index);
  }
}

// Each trampoline saves what a C++ call may clobber among the registers that carry arguments (general registers
// only: the loader never touches SIMD or FP registers), calls microlinker_plt_fixup(cookie, index), restores them
// and jumps to the target with the stack as the caller left it.
#if defined(__x86_64__)
__asm__(".text\n"
        ".globl microlinker_plt_resolve\n"
        ".hidden microlinker_plt_resolve\n"
        ".type microlinker_plt_resolve, @function\n"
        "microlinker_plt_resolve:\n"
        "  endbr64\n"               // entered by an indirect jump from the PLT header
        "  pushq %rax\n"            // (%rsp) = cookie, 8(%rsp) = index, 16(%rsp) = return address on entry
        "  pushq %rdi\n"
        "  pushq %rsi\n"
        "  pushq %rdx\n"
        "  pushq %rcx\n"
        "  pushq %r8\n"
        "  pushq %r9\n"
        "  pushq %r10\n"
        "  subq $8, %rsp\n"         // entry %rsp is 8 mod 16; eight pushes keep it so, this realigns it
        "  movq 72(%rsp), %rdi\n"   // cookie
        "  movq 80(%rsp), %rsi\n"   // index
        "  call microlinker_plt_fixup\n"
        "  movq %rax, %r11\n"
        "  addq $8, %rsp\n"
        "  popq %r10\n"
        "  popq %r9\n"
        "  popq %r8\n"
        "  popq %rcx\n"
        "  popq %rdx\n"
        "  popq %rsi\n"
        "  popq %rdi\n"
        "  popq %rax\n"
        "  addq $16, %rsp\n"        // drop cookie and index
        "  jmpq *%r11\n"
        ".size microlinker_plt_resolve, . - microlinker_plt_resolve\n");
#elif defined(__i386__)
__asm__(".text\n"
        ".globl microlinker_plt_resolve\n"
        ".hidden microlinker_plt_resolve\n"
        ".type microlinker_plt_resolve, @function\n"
        "microlinker_plt_resolve:\n"
        "  pushl %eax\n"            // (%esp) = cookie, 4(%esp) = Elf32_Rel offset, 8(%esp) = return address on entry
        "  pushl %ecx\n"
        "  pushl %edx\n"
        "  movl 16(%esp), %eax\n"
        "  shrl $3, %eax\n"         // index: Elf32_Rel entries are 8 bytes
        "  pushl %eax\n"
        "  pushl 16(%esp)\n"        // cookie (the address is taken before the push moves %esp)
        "  call microlinker_plt_fixup\n"
        "  addl $8, %esp\n"
        "  popl %edx\n"
        "  popl %ecx\n"
        "  xchgl %eax, (%esp)\n"    // restore %eax; the target takes its place
        "  ret $8\n"                // jump to the target, dropping cookie and offset
        ".size microlinker_plt_resolve, . - microlinker_plt_resolve\n");
#elif defined(__aarch64__)
__asm__(".text\n"
        ".globl microlinker_plt_resolve\n"
        ".hidden microlinker_plt_resolve\n"
        ".type microlinker_plt_resolve, %function\n"
        "microlinker_plt_resolve:\n"
        "  hint #34\n"              // bti c: entered by br x17 from the PLT header
        "  sub sp, sp, #80\n"
        "  stp x0, x1, [sp, #0]\n"
        "  stp x2, x3, [sp, #16]\n"
        "  stp x4, x5, [sp, #32]\n"
        "  stp x6, x7, [sp, #48]\n"
        "  stp x8, x29, [sp, #64]\n"
        "  ldr x0, [x16, #-8]\n"    // cookie: GOT[1], x16 = &GOT[2]
        "  ldr x1, [sp, #80]\n"     // the slot's address, pushed by the PLT header
        "  sub x1, x1, x16\n"
        "  sub x1, x1, #8\n"        // bytes past GOT[3], the first lazy slot
        "  lsr x1, x1, #3\n"
        "  bl microlinker_plt_fixup\n"
        "  mov x17, x0\n"
        "  ldp x0, x1, [sp, #0]\n"
        "  ldp x2, x3, [sp, #16]\n"
        "  ldp x4, x5, [sp, #32]\n"
        "  ldp x6, x7, [sp, #48]\n"
        "  ldp x8, x29, [sp, #64]\n"
        "  add sp, sp, #80\n"
        "  ldp x16, x30, [sp], #16\n" // the caller's x30, saved by the PLT header
        "  br x17\n"
        ".size microlinker_plt_resolve, . - microlinker_plt_resolve\n");
#elif defined(__arm__)
__asm__(".text\n"
        ".arm\n"
        ".globl microlinker_plt_resolve\n"
        ".hidden microlinker_plt_resolve\n"
        ".type microlinker_plt_resolve, %function\n"
        "microlinker_plt_resolve:\n"
        "  push {r0-r4}\n"          // r4 only keeps the stack 8-byte aligned
        "  ldr r0, [lr, #-4]\n"     // cookie: GOT[1], lr = &GOT[2]
        "  sub r1, ip, lr\n"        // ip = the slot's address
        "  sub r1, r1, #4\n"        // bytes past GOT[3], the first lazy slot
        "  lsr r1, r1, #2\n"
        "  bl microlinker_plt_fixup\n"
        "  mov ip, r0\n"
        "  pop {r0-r4, lr}\n"       // lr: the caller's, pushed by the PLT header
        "  bx ip\n"
        ".size microlinker_plt_resolve, . - microlinker_plt_resolve\n");
#elif defined(__riscv) && __riscv_xlen == 64
__asm__(".text\n"
        ".globl microlinker_plt_resolve\n"
        ".hidden microlinker_plt_resolve\n"
        ".type microlinker_plt_resolve, @function\n"
        "microlinker_plt_resolve:\n"
        "  addi sp, sp, -80\n"
        "  sd ra, 0(sp)\n"
        "  sd a0, 8(sp)\n"
        "  sd a1, 16(sp)\n"
        "  sd a2, 24(sp)\n"
        "  sd a3, 32(sp)\n"
        "  sd a4, 40(sp)\n"
        "  sd a5, 48(sp)\n"
        "  sd a6, 56(sp)\n"
        "  sd a7, 64(sp)\n"
        "  mv a0, t0\n"             // cookie
        "  srli a1, t1, 3\n"        // t1: the slot's byte offset from the first lazy slot
        "  call microlinker_plt_fixup\n"
        "  mv t1, a0\n"
        "  ld ra, 0(sp)\n"
        "  ld a0, 8(sp)\n"
        "  ld a1, 16(sp)\n"
        "  ld a2, 24(sp)\n"
        "  ld a3, 32(sp)\n"
        "  ld a4, 40(sp)\n"
        "  ld a5, 48(sp)\n"
        "  ld a6, 56(sp)\n"
        "  ld a7, 64(sp)\n"
        "  addi sp, sp, 80\n"
        "  jr t1\n"
        ".size microlinker_plt_resolve, . - microlinker_plt_resolve\n");
#endif
