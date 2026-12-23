// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// microlinker as the program's interpreter (`ld.so`) on Linux.
//
// The kernel maps the program and the loader, and enters the loader at `_start` with the initial stack:
// argc, argv[], NULL, envp[], NULL, auxv pairs up to AT_NULL. `_start` passes the stack to
// `microlinker_ldso_start`, which relocates the loader, links the program and returns its entry point; `_start`
// then restores the stack and jumps there, as if the kernel had started the program directly.
//
// Run directly (`microlinker-ld.so PROGRAM ARGS...`), the loader loads PROGRAM itself and shifts the arguments,
// so that the program sees ARGS as its own. binfmt_misc starts it the same way; with its `O` (open-binary) flag
// the kernel also passes the program already open (`AT_EXECFD`), which the loader maps instead of the path, so
// execute-only programs work.

#include "self_relocate.hpp"

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/default_allocator.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/startup.hpp>
#include <microlinker/rtld/tls.hpp>
#include <microlinker/rtld_abi.h>

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>

// The entry stubs: the initial stack pointer and a two-word slot to microlinker_ldso_start, which returns the
// entry point and fills the slot with the program's stack pointer (the kernel's, or past the loader's own argv[0]
// when run directly) and `rtld_fini`. Then on to the entry point, with that stack pointer and `rtld_fini` in the
// register the psABI names for it, for libc's `exit` to call.
#if defined(__x86_64__)
__asm__(".text\n"
        ".globl _start\n"
        ".hidden _start\n"
        ".type _start, @function\n"
        "_start:\n"
        "  xorl %ebp, %ebp\n"
        "  movq %rsp, %rdi\n"
        "  andq $-16, %rsp\n"
        "  subq $16, %rsp\n"
        "  movq %rsp, %rsi\n"
        "  call microlinker_ldso_start\n"
        "  movq 8(%rsp), %rdx\n"
        "  movq (%rsp), %rsp\n"
        "  jmp *%rax\n"
        ".size _start, . - _start\n");
#elif defined(__i386__)
__asm__(".text\n"
        ".globl _start\n"
        ".hidden _start\n"
        ".type _start, @function\n"
        "_start:\n"
        "  xorl %ebp, %ebp\n"
        "  movl %esp, %esi\n"
        "  andl $-16, %esp\n"
        "  subl $16, %esp\n"
        "  leal 8(%esp), %eax\n"
        "  movl %eax, 4(%esp)\n"
        "  movl %esi, (%esp)\n"
        "  call microlinker_ldso_start\n"
        "  movl 12(%esp), %edx\n"
        "  movl 8(%esp), %esp\n"
        "  jmp *%eax\n"
        ".size _start, . - _start\n");
#elif defined(__aarch64__)
__asm__(".text\n"
        ".globl _start\n"
        ".hidden _start\n"
        ".type _start, %function\n"
        "_start:\n"
        "  mov x29, #0\n"
        "  mov x30, #0\n"
        "  mov x0, sp\n"
        "  sub sp, sp, #16\n"
        "  mov x1, sp\n"
        "  bl microlinker_ldso_start\n"
        "  ldp x1, x2, [sp]\n"
        "  mov sp, x1\n"
        "  mov x16, x0\n"
        "  mov x0, x2\n"
        "  br x16\n"
        ".size _start, . - _start\n");
#elif defined(__arm__)
__asm__(".text\n"
        ".arm\n"
        ".globl _start\n"
        ".hidden _start\n"
        ".type _start, %function\n"
        "_start:\n"
        "  mov fp, #0\n"
        "  mov lr, #0\n"
        "  mov r0, sp\n"
        "  bic sp, sp, #7\n"
        "  sub sp, sp, #8\n"
        "  mov r1, sp\n"
        "  bl microlinker_ldso_start\n"
        "  ldr r1, [sp]\n"
        "  ldr r2, [sp, #4]\n"
        "  mov sp, r1\n"
        "  mov ip, r0\n"
        "  mov r0, r2\n"
        "  bx ip\n"
        ".size _start, . - _start\n");
#elif defined(__riscv)
#if __riscv_xlen == 64
#define MICROLINKER_LOAD_WORD "ld"
#define MICROLINKER_SECOND_WORD "8"
#else
#define MICROLINKER_LOAD_WORD "lw"
#define MICROLINKER_SECOND_WORD "4"
#endif
__asm__(".text\n"
        ".globl _start\n"
        ".hidden _start\n"
        ".type _start, @function\n"
        "_start:\n"
        "  mv a0, sp\n"
        "  andi sp, sp, -16\n"
        "  addi sp, sp, -16\n"
        "  mv a1, sp\n"
        "  call microlinker_ldso_start\n"
        "  mv t0, a0\n"
        "  " MICROLINKER_LOAD_WORD " a0, " MICROLINKER_SECOND_WORD "(sp)\n"
        "  " MICROLINKER_LOAD_WORD " t1, 0(sp)\n"
        "  mv sp, t1\n"
        "  jr t0\n"
        ".size _start, . - _start\n");
#undef MICROLINKER_LOAD_WORD
#undef MICROLINKER_SECOND_WORD
#else
#error "microlinker ld.so: unsupported architecture"
#endif

extern "C" void _start() noexcept; // NOLINT(reloco-*): the entry stub above

namespace {

namespace rtld = microlinker::rtld;
namespace os = microlinker::os;
using tag = os::linux_backend_tag;
using traits = os::os_backend_traits<tag>;
using loader_type = rtld::loader<tag>;
using heap_type = rtld::loader_heap<tag>;

/// The loader's name for itself, when it cannot tell its path (as the interpreter, the kernel does not say).
constexpr reloco::string_view loader_name = "microlinker-ld.so";

#ifndef MICROLINKER_LDSO_SYSTEM_PATH
#define MICROLINKER_LDSO_SYSTEM_PATH "/lib:/usr/lib"
#endif

/// TCB bytes reserved for libc in the main thread (`loader::program_start::main_tcb_size`).
constexpr std::size_t main_tcb_size = 2048;
constexpr std::size_t main_tcb_align = 64;

// Auxiliary vector entries the start code reads or rewrites.
constexpr unsigned long at_null = 0;
constexpr unsigned long at_phdr = 3;
constexpr unsigned long at_phnum = 5;
constexpr unsigned long at_entry = 9;


/// The NUL-terminated string at `text`, bounded.
reloco::string_view c_string(const char *text) noexcept {
  if (text == nullptr) {
    return {};
  }
  std::size_t length = 0;
  while (length < 65536U && text[length] != '\0') {
    ++length;
  }
  return reloco::string_view(reloco::span<const char>(text, length));
}

/// The program's `PT_INTERP` string (the path the kernel found the loader by), from the program headers at
/// `phdr` (`AT_PHDR`, `phnum` of them); empty if there is none.
reloco::string_view interpreter_path(unsigned long phdr, unsigned long phnum) noexcept {
  constexpr bool elf64 = sizeof(unsigned long) == 8U;
  constexpr unsigned long entry_size = elf64 ? 56U : 32U;
  constexpr unsigned long vaddr_at = elf64 ? 16U : 8U;
  constexpr std::uint32_t pt_interp = 3;
  constexpr std::uint32_t pt_phdr = 6;
  unsigned long bias = 0;
  unsigned long interp = 0;
  bool has_bias = false;
  for (unsigned long index = 0; index < phnum; ++index) {
    const unsigned long entry = phdr + (index * entry_size);
    const std::uint32_t type = *std::bit_cast<const std::uint32_t *>(entry);
    const unsigned long vaddr = *std::bit_cast<const unsigned long *>(entry + vaddr_at);
    if (type == pt_phdr) {
      bias = phdr - vaddr;
      has_bias = true;
    } else if (type == pt_interp) {
      interp = vaddr;
    }
  }
  return has_bias && interp != 0U ? c_string(std::bit_cast<const char *>(bias + interp)) : reloco::string_view();
}

/// The value of environment variable `name` in `envp`, empty if unset.
reloco::string_view environment(char **envp, reloco::string_view name) noexcept {
  for (char **entry = envp; *entry != nullptr; ++entry) {
    const reloco::string_view text = c_string(*entry);
    if (text.size() > name.size() && text.substr(0, name.size()) == name && text[name.size()] == '=') {
      return text.substr(name.size() + 1U);
    }
  }
  return {};
}

[[noreturn]] void die(traits::context_type &context, reloco::string_view message, reloco::string_view detail) {
  traits::debug_write(reloco::value_ref(context), "microlinker: ");
  traits::debug_write(reloco::value_ref(context), message);
  traits::debug_write(reloco::value_ref(context), detail);
  traits::debug_write(reloco::value_ref(context), "\n");
  traits::terminate(reloco::value_ref(context), 127);
}

/// The loader `rtld_fini` finalizes; set just before the program starts.
constinit std::atomic<loader_type *> g_exit_loader{nullptr};

/// Everything the loader keeps for the life of the process, in memory from the backend.
struct process_state {
  traits::context_type context;
  heap_type *heap = nullptr;
  reloco::allocator_ref heap_ref{}; ///< reloco's default allocator (`install_default_allocator`)
  loader_type *loader = nullptr;
  reloco::array<rtld::builtin_symbol, 4> builtins{};
};

} // namespace

// `rtld_fini`: libc's `exit` calls it after its own `atexit` handlers, to run the loaded objects' finalizers.
extern "C" __attribute__((visibility("hidden"))) void microlinker_ldso_fini() noexcept {
  loader_type *const ld = g_exit_loader.load(std::memory_order_acquire);
  if (ld != nullptr) {
    ld->run_exit_finalizers();
  }
}

extern "C" __attribute__((visibility("hidden"))) unsigned long microlinker_ldso_start(unsigned long *sp, unsigned long *start_out) noexcept {
  const unsigned long base = microlinker::ldso::self_relocate();

  // The initial stack.
  auto argc = static_cast<long>(sp[0]);
  char **argv = std::bit_cast<char **>(sp + 1);
  char **envp = argv + argc + 1;
  char **after_env = envp;
  while (*after_env != nullptr) {
    ++after_env;
  }
  unsigned long *const auxv = std::bit_cast<unsigned long *>(after_env + 1);
  std::size_t auxv_words = 0;
  while (auxv[auxv_words] != at_null) {
    auxv_words += 2U;
  }
  auxv_words += 2U;
  const reloco::span<unsigned long> vector(auxv, auxv_words);

  traits::context_type bootstrap{};
  auto created = traits::try_create_context(reloco::span<const unsigned long>(vector));
  if (!created.has_value()) {
    die(bootstrap, "cannot read the auxiliary vector", "");
  }
  auto memory = traits::try_allocate(reloco::value_ref(*created), sizeof(process_state) + sizeof(heap_type) +
                                                                      sizeof(loader_type) + 64U,
                                     alignof(std::max_align_t), os::memory_protection{.read = true, .write = true},
                                     "microlinker state");
  if (!memory.has_value()) {
    die(*created, "out of memory", "");
  }
  auto *const state = new (std::bit_cast<void *>(memory->base)) process_state{.context = *created};
  auto &context = state->context;
  const unsigned long heap_at = (memory->base + sizeof(process_state) + 15U) & ~15UL;
  state->heap = new (std::bit_cast<void *>(heap_at)) heap_type(reloco::value_ref(context));
  state->heap_ref = state->heap->ref();
  RELOCO_UNSAFE("the heap and its handle live in the process state, which is never freed") {
    rtld::install_default_allocator(state->heap_ref);
  }

  // Run directly: the program is argv[1], and the program must see the arguments after it.
  bool direct = false;
  for (std::size_t index = 0; index + 1U < auxv_words; index += 2U) {
    if (auxv[index] == at_entry && auxv[index + 1U] == std::bit_cast<unsigned long>(&_start)) {
      direct = true;
    }
  }
  reloco::string_view program_path;
  reloco::string_view loader_path = loader_name;
  if (!direct) {
    unsigned long phdr = 0;
    unsigned long phnum = 0;
    for (std::size_t index = 0; index + 1U < auxv_words; index += 2U) {
      phdr = auxv[index] == at_phdr ? auxv[index + 1U] : phdr;
      phnum = auxv[index] == at_phnum ? auxv[index + 1U] : phnum;
    }
    const reloco::string_view interpreter = interpreter_path(phdr, phnum);
    loader_path = interpreter.empty() ? loader_name : interpreter;
  }
  if (direct) {
    loader_path = c_string(argv[0]);
    if (argc < 2) {
      die(context, "usage: microlinker-ld.so PROGRAM [ARGUMENTS...]", "");
    }
    program_path = c_string(argv[1]);
    sp[1] = static_cast<unsigned long>(argc - 1); // over the loader's argv[0]: the program's stack starts there
    sp += 1;
    argc -= 1;
    argv += 1;
  }

  const bool secure = traits::is_secure(reloco::value_ref<const traits::context_type>(context));
  std::size_t builtin_count = 0;
  state->builtins[builtin_count++] =
      rtld::builtin_symbol{"__tls_get_addr", std::bit_cast<unsigned long>(&microlinker_tls_get_addr)};
#if defined(__i386__)
  state->builtins[builtin_count++] =
      rtld::builtin_symbol{"___tls_get_addr", std::bit_cast<unsigned long>(&microlinker_i386_tls_get_addr)};
#endif
#if defined(__arm__)
  state->builtins[builtin_count++] =
      rtld::builtin_symbol{"__aeabi_read_tp", std::bit_cast<unsigned long>(&microlinker_aeabi_read_tp)};
#endif
  state->builtins[builtin_count++] =
      rtld::builtin_symbol{"microlinker_rtld_interface", std::bit_cast<unsigned long>(&microlinker_rtld_interface)};
  const rtld::loader_options options{
      .library_path = secure ? reloco::string_view() : environment(envp, "LD_LIBRARY_PATH"),
      .system_path = MICROLINKER_LDSO_SYSTEM_PATH,
      .arguments = rtld::init_arguments{.argc = static_cast<int>(argc), .argv = argv, .envp = envp},
      .builtins = reloco::span<const rtld::builtin_symbol>(state->builtins).subspan(0, builtin_count),
      .allow_lazy = environment(envp, "LD_BIND_NOW").empty(),
      .secure = secure,
  };
  const unsigned long loader_at = (heap_at + sizeof(heap_type) + 15U) & ~15UL;
  state->loader = new (std::bit_cast<void *>(loader_at)) loader_type(reloco::value_ref(context), state->heap->ref(),
                                                                     options);
  loader_type &ld = *state->loader;
  rtld::debug_initialize(base);
  if (!ld.try_activate().has_value()) {
    die(context, "cannot activate the loader", "");
  }
  const os::preloaded_image self{.role = os::image_role::loader, .header = base, .relocated = true};
  if (!ld.try_adopt_loader(self, loader_path).has_value()) {
    die(context, "cannot adopt the loader's own image: ", ld.state()->last_error());
  }

  const loader_type::program_start start{.lazy = true, // allow_lazy decides
                                         .main_tcb_size = main_tcb_size,
                                         .main_tcb_align = main_tcb_align,
                                         .preload = environment(envp, "LD_PRELOAD")};
  reloco::result<rtld::object_id> program = reloco::unexpected(reloco::error::not_found);
  if (direct) {
    // binfmt_misc's `O` flag: the kernel opened the program (it may be execute-only, unreadable by path).
    auto exec_file = traits::try_take_exec_file(reloco::value_ref(context));
    program = exec_file.has_value() ? ld.try_load_program_file(*exec_file, program_path, start)
                                    : ld.try_load_program(program_path, start);
  } else {
    for (std::size_t index = 0; index < traits::preloaded_image_count(reloco::value_ref<const traits::context_type>(context));
         ++index) {
      auto image = traits::try_preloaded_image(reloco::value_ref<const traits::context_type>(context), index);
      if (image.has_value() && image->role == os::image_role::main_executable) {
        program_path = image->path.empty() ? c_string(argv[0]) : image->path;
        program = ld.try_adopt_program(*image, program_path, start);
      }
    }
  }
  if (!program.has_value()) {
    die(context, "cannot start the program: ", ld.state()->last_error());
  }
  const auto loaded = ld.state();
  const rtld::loaded_object &object = loaded->object(*program);
  const unsigned long entry = object.image.runtime(object.image.entry);
  if (direct) {
    // What libc reads about the program describes the program, not the loader.
    for (std::size_t index = 0; index + 1U < auxv_words; index += 2U) {
      if (auxv[index] == at_phdr) {
        auxv[index + 1U] = object.image.runtime(object.image.phdr);
      } else if (auxv[index] == at_phnum) {
        auxv[index + 1U] = object.image.phnum;
      } else if (auxv[index] == at_entry) {
        auxv[index + 1U] = entry;
      }
    }
  }
  RELOCO_UNSAFE("the auxiliary vector and argv[0] are on the initial stack, which lives as long as the process; "
                "no other thread exists yet") {
    rtld::set_startup_state(reloco::span<const unsigned long>(vector), c_string(argv[0]));
  }
  start_out[0] = std::bit_cast<unsigned long>(sp); // the program's stack pointer
  start_out[1] = std::bit_cast<unsigned long>(&microlinker_ldso_fini); // its rtld_fini
  g_exit_loader.store(&ld, std::memory_order_release);
  return entry;
}

