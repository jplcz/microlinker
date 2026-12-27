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

std::atomic<const active_loader *> &active_loader_slot() noexcept {
  static std::atomic<const active_loader *> slot{nullptr};
  return slot;
}

reloco::optional<const active_loader &> active_registration() noexcept {
  const active_loader *const registration = active_loader_slot().load(std::memory_order_acquire);
  if (registration == nullptr) {
    return reloco::nullopt;
  }
  RELOCO_UNSAFE("a non-null slot names the registration of the active loader, which withdraws it before it goes") {
    return *registration;
  }
}

} // namespace microlinker::rtld

// __tls_get_addr works on raw machine addresses: the thread pointer, the DTV it points to and the blocks the DTV
// points to are an ABI shared with compiled code, not objects this program declared.

namespace {

/// The address of `offset` in `module`'s block for the thread `tp`: from the DTV when it is current and has the
/// block, otherwise from the active loader's slow path.
RELOCO_UNSAFE("tp is the calling thread's pointer, whose DTV the active loader installed")
unsigned long tls_address(unsigned long tp, unsigned long module, unsigned long offset) noexcept {
  RELOCO_UNSAFE("this function's contract: the thread pointer's DTV slot names this thread's DTV, whose word -1 "
                "is its size and word 0 its generation") {
    using traits = microlinker::arch::arch_traits<microlinker::arch::host_arch>;
    const unsigned long *const dtv =
        *std::bit_cast<unsigned long *const *>(tp + static_cast<unsigned long>(traits::tls_dtv_slot));
    if (dtv[0] == microlinker::rtld::tls_generation().load(std::memory_order_acquire) && module != 0U &&
        module <= dtv[-1] && dtv[module] != 0U) {
      return dtv[module] + offset;
    }
    // A thread with TLS exists, so a loader is active: it allocated that TLS and stays active while threads run.
    const auto active = microlinker::rtld::active_registration();
    return std::bit_cast<unsigned long>(active->table().tls_slow(active->loader, tp, module, offset));
  }
}

} // namespace

extern "C" RELOCO_UNSAFE_ATTR("the __tls_get_addr implementation the trampoline calls, defined once, here") void *microlinker_tls_get_addr(microlinker::rtld::tls_index *index) noexcept {
  using traits = microlinker::arch::arch_traits<microlinker::arch::host_arch>;
  constexpr auto dtv_offset = static_cast<unsigned long>(traits::tls_dtv_offset); // 0x800 at most
  RELOCO_UNSAFE("this function's contract: index is relocated, and the thread pointer is this thread's") {
    return std::bit_cast<void *>(
        tls_address(microlinker::rtld::read_thread_pointer(), index->module, index->offset + dtv_offset));
  }
}

extern "C" RELOCO_UNSAFE_ATTR("the TLS descriptor resolver the trampoline calls, defined once, here") unsigned long microlinker_tlsdesc_resolve(const unsigned long *descriptor) noexcept {
  RELOCO_UNSAFE("this function's contract: descriptor is a relocated two-word TLS descriptor, and the thread "
                "pointer is this thread's") {
    const unsigned long argument = descriptor[microlinker::rtld::tlsdesc_argument_word<microlinker::arch::host_arch>];
    const unsigned long tp = microlinker::rtld::read_thread_pointer();
    return tls_address(tp, argument >> microlinker::rtld::tlsdesc_module_shift,
                       argument & microlinker::rtld::tlsdesc_offset_mask) -
           tp;
  }
}


// TLS descriptor resolvers. The descriptor is two words, [resolver][argument] ([argument][resolver] on Arm); for
// a module in static TLS the argument is the variable's offset from the thread pointer, which the resolver returns.
#if defined(__i386__)
__asm__(".text\n"
        ".globl microlinker_tlsdesc_static\n"
        ".hidden microlinker_tlsdesc_static\n"
        ".type microlinker_tlsdesc_static, @function\n"
        "microlinker_tlsdesc_static:\n"
        "  movl 4(%eax), %eax\n" // %eax: descriptor address in, offset out
        "  ret\n"
        ".size microlinker_tlsdesc_static, . - microlinker_tlsdesc_static\n");
#elif defined(__arm__)
__asm__(".text\n"
        ".arm\n"
        ".globl microlinker_tlsdesc_static\n"
        ".hidden microlinker_tlsdesc_static\n"
        ".type microlinker_tlsdesc_static, %function\n"
        "microlinker_tlsdesc_static:\n"
        "  ldr r0, [r0]\n" // r0: descriptor address in, offset out
        "  bx lr\n"
        ".size microlinker_tlsdesc_static, . - microlinker_tlsdesc_static\n");
#elif defined(__x86_64__)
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
#elif defined(__i386__)
// The descriptor call may come with any stack alignment: realign it to 16 for the C++ call.
__asm__(".text\n"
        ".globl microlinker_tlsdesc_dynamic\n"
        ".hidden microlinker_tlsdesc_dynamic\n"
        ".type microlinker_tlsdesc_dynamic, @function\n"
        "microlinker_tlsdesc_dynamic:\n"
        "  pushl %ebp\n"
        "  movl %esp, %ebp\n"
        "  pushl %ecx\n"
        "  pushl %edx\n"
        "  andl $-16, %esp\n"
        "  subl $12, %esp\n"
        "  pushl %eax\n"
        "  call microlinker_tlsdesc_resolve\n" // descriptor address in, offset out (%eax)
        "  movl -8(%ebp), %edx\n"
        "  movl -4(%ebp), %ecx\n"
        "  movl %ebp, %esp\n"
        "  popl %ebp\n"
        "  ret\n"
        ".size microlinker_tlsdesc_dynamic, . - microlinker_tlsdesc_dynamic\n");
#elif defined(__arm__)
__asm__(".text\n"
        ".arm\n"
        ".globl microlinker_tlsdesc_dynamic\n"
        ".hidden microlinker_tlsdesc_dynamic\n"
        ".type microlinker_tlsdesc_dynamic, %function\n"
        "microlinker_tlsdesc_dynamic:\n"
        "  push {r1-r4, ip, lr}\n" // r4 only keeps the stack 8-byte aligned
        "  bl microlinker_tlsdesc_resolve\n" // r0: descriptor address in, offset out
        "  pop {r1-r4, ip, lr}\n"
        "  bx lr\n"
        ".size microlinker_tlsdesc_dynamic, . - microlinker_tlsdesc_dynamic\n");
#elif defined(__riscv)
#if __riscv_xlen == 64
#define MICROLINKER_S "sd"
#define MICROLINKER_L "ld"
#define MICROLINKER_W(n) #n "*8"
#else
#define MICROLINKER_S "sw"
#define MICROLINKER_L "lw"
#define MICROLINKER_W(n) #n "*4"
#endif
// 15 words, in a 16-byte aligned frame of 16 words.
#define MICROLINKER_SAVE(reg, n) "  " MICROLINKER_S " " #reg ", " MICROLINKER_W(n) "(sp)\n"
#define MICROLINKER_LOAD(reg, n) "  " MICROLINKER_L " " #reg ", " MICROLINKER_W(n) "(sp)\n"
__asm__(".text\n"
        ".globl microlinker_tlsdesc_dynamic\n"
        ".hidden microlinker_tlsdesc_dynamic\n"
        ".type microlinker_tlsdesc_dynamic, @function\n"
        "microlinker_tlsdesc_dynamic:\n"
        "  addi sp, sp, -" MICROLINKER_W(16) "\n"
        MICROLINKER_SAVE(ra, 0)
        MICROLINKER_SAVE(t0, 1) // the return address of the descriptor call
        MICROLINKER_SAVE(t1, 2)
        MICROLINKER_SAVE(t2, 3)
        MICROLINKER_SAVE(t3, 4)
        MICROLINKER_SAVE(t4, 5)
        MICROLINKER_SAVE(t5, 6)
        MICROLINKER_SAVE(t6, 7)
        MICROLINKER_SAVE(a1, 8)
        MICROLINKER_SAVE(a2, 9)
        MICROLINKER_SAVE(a3, 10)
        MICROLINKER_SAVE(a4, 11)
        MICROLINKER_SAVE(a5, 12)
        MICROLINKER_SAVE(a6, 13)
        MICROLINKER_SAVE(a7, 14)
        "  call microlinker_tlsdesc_resolve\n" // a0: descriptor address in, offset out
        MICROLINKER_LOAD(ra, 0)
        MICROLINKER_LOAD(t0, 1)
        MICROLINKER_LOAD(t1, 2)
        MICROLINKER_LOAD(t2, 3)
        MICROLINKER_LOAD(t3, 4)
        MICROLINKER_LOAD(t4, 5)
        MICROLINKER_LOAD(t5, 6)
        MICROLINKER_LOAD(t6, 7)
        MICROLINKER_LOAD(a1, 8)
        MICROLINKER_LOAD(a2, 9)
        MICROLINKER_LOAD(a3, 10)
        MICROLINKER_LOAD(a4, 11)
        MICROLINKER_LOAD(a5, 12)
        MICROLINKER_LOAD(a6, 13)
        MICROLINKER_LOAD(a7, 14)
        "  addi sp, sp, " MICROLINKER_W(16) "\n"
        "  jr t0\n"
        ".size microlinker_tlsdesc_dynamic, . - microlinker_tlsdesc_dynamic\n");
#undef MICROLINKER_SAVE
#undef MICROLINKER_LOAD
#undef MICROLINKER_S
#undef MICROLINKER_L
#undef MICROLINKER_W
#endif

#if defined(__i386__)
// A hidden alias, so the thunk below can call it directly even when microlinker_tls_get_addr is exported.
// Only the thunk calls it, so nothing in C++ meets its signature.
RELOCO_UNSAFE_ATTR("the library's own name, hidden: it can clash with no other definition")
extern "C" void *microlinker_tls_get_addr_local(microlinker::rtld::tls_index *index RELOCO_LIFETIMEBOUND) noexcept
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
