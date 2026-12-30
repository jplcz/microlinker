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

#include "audit.hpp"

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/default_allocator.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/startup.hpp>
#include <microlinker/rtld/tls.hpp>
#include <microlinker/rtld_abi.h>

#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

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

using microlinker::ldso::audit_libraries;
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

/// The NUL-terminated string at `text`, bounded; empty for null. The string lives as long as the process.
RELOCO_UNSAFE("callers pass null or a NUL-terminated string that lives as long as the process")
RELOCO_UNBOUND_RESULT reloco::string_view c_string(const char *text) noexcept {
  if (text == nullptr) {
    return {};
  }
  RELOCO_UNSAFE("text is a NUL-terminated string (this function's contract): the loop stops at its NUL") {
    std::size_t length = 0;
    while (length < 65536U && text[length] != '\0') {
      ++length;
    }
    return reloco::string_view(reloco::span<const char>(text, length));
  }
}

/// The program's `PT_INTERP` string (the path the kernel found the loader by), from the program headers at
/// `phdr` (`AT_PHDR`, `phnum` of them); empty if there is none.
RELOCO_UNSAFE("callers pass AT_PHDR and AT_PHNUM of the program the kernel mapped, which stays mapped")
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
    std::uint32_t type = 0;
    unsigned long vaddr = 0;
    RELOCO_UNSAFE("entry is one of the phnum program headers at phdr (this function's contract)") {
      type = *std::bit_cast<const std::uint32_t *>(entry);
      vaddr = *std::bit_cast<const unsigned long *>(entry + vaddr_at);
    }
    if (type == pt_phdr) {
      bias = phdr - vaddr;
      has_bias = true;
    } else if (type == pt_interp) {
      interp = vaddr;
    }
  }
  if (!has_bias || interp == 0U) {
    return {};
  }
  RELOCO_UNSAFE("PT_INTERP names a NUL-terminated string in the mapped program, which stays mapped") {
    return c_string(std::bit_cast<const char *>(bias + interp));
  }
}

/// The initial stack the kernel built: argc, argv[], NULL, envp[], NULL, auxv pairs up to AT_NULL. It and the
/// strings it points to live as long as the process.
class initial_stack {
public:
  /** @brief The stack at `sp`. */
  RELOCO_UNSAFE("callers pass the stack pointer the kernel entered the process with")
  RELOCO_UNBOUND_RESULT static initial_stack read(unsigned long *sp) noexcept {
    RELOCO_UNSAFE("the kernel's initial stack layout: argc, argc pointers and a NULL, the environment pointers "
                  "and a NULL, then auxiliary vector pairs up to AT_NULL") {
      const auto argc = static_cast<std::size_t>(sp[0]);
      char **const argv = std::bit_cast<char **>(sp + 1);
      char **const envp = argv + argc + 1;
      std::size_t environment_count = 0;
      while (envp[environment_count] != nullptr) {
        ++environment_count;
      }
      unsigned long *const auxv = std::bit_cast<unsigned long *>(envp + environment_count + 1);
      std::size_t auxv_words = 0;
      while (auxv[auxv_words] != at_null) {
        auxv_words += 2U;
      }
      auxv_words += 2U;
      const std::size_t stack_words = static_cast<std::size_t>(auxv + auxv_words - sp);
      return initial_stack(reloco::span<unsigned long>(sp, stack_words), reloco::span<char *>(argv, argc),
                           reloco::span<char *>(envp, environment_count),
                           reloco::span<unsigned long>(auxv, auxv_words));
    }
  }

  [[nodiscard]] std::size_t argument_count() const noexcept { return arguments_.size(); }

  /** @brief `argv[index]`; `index` must be below argument_count() (checked). */
  [[nodiscard]] reloco::string_view argument(std::size_t index) const noexcept {
    const char *const text = arguments_[index];
    RELOCO_UNSAFE("argv's strings are the kernel's, on the initial stack, NUL-terminated") { return c_string(text); }
  }

  /** @brief The value of environment variable `name`, empty if unset. */
  [[nodiscard]] reloco::string_view environment(reloco::string_view name) const noexcept {
    for (const char *const entry : environment_) {
      reloco::string_view text;
      RELOCO_UNSAFE("envp's strings are the kernel's, on the initial stack, NUL-terminated") { text = c_string(entry); }
      if (text.size() > name.size() && text.substr(0, name.size()) == name && text[name.size()] == '=') {
        return text.substr(name.size() + 1U);
      }
    }
    return {};
  }

  /** @brief The auxiliary vector, up to and with its AT_NULL pair. */
  [[nodiscard]] reloco::span<unsigned long> auxv() const noexcept { return auxv_; }

  /** @brief Drops argv[0], as when the loader runs the program it was given: the program's stack then starts one
   *         word up, with argc one less in that word. */
  void drop_first_argument() noexcept {
    RELOCO_ASSERT(!arguments_.empty(), "initial_stack: no argument to drop");
    stack_[1] = arguments_.size() - 1U;
    stack_ = stack_.subspan(1);
    arguments_ = arguments_.subspan(1);
  }

  /** @brief The address the program's stack starts at. */
  [[nodiscard]] unsigned long stack_pointer() const noexcept { return std::bit_cast<unsigned long>(stack_.data()); }

  /** @brief What initializers receive. */
  [[nodiscard]] rtld::init_arguments init_arguments() const noexcept {
    RELOCO_UNSAFE("init_arguments borrows argv and envp, which live as long as the process; both stay "
                  "NULL-terminated on the stack") {
      return rtld::init_arguments{
          .argc = static_cast<int>(arguments_.size()), .argv = arguments_.data(), .envp = environment_.data()};
    }
  }

private:
  initial_stack(reloco::span<unsigned long> stack RELOCO_LIFETIMEBOUND,
                reloco::span<char *> arguments RELOCO_LIFETIMEBOUND,
                reloco::span<char *> environment RELOCO_LIFETIMEBOUND,
                reloco::span<unsigned long> auxv RELOCO_LIFETIMEBOUND) noexcept
      : stack_(stack), arguments_(arguments), environment_(environment), auxv_(auxv) {}

  reloco::span<unsigned long> stack_;
  reloco::span<char *> arguments_;
  reloco::span<char *> environment_;
  reloco::span<unsigned long> auxv_;
};

[[noreturn]] void die(const traits::context_type &context, reloco::string_view message, reloco::string_view detail) {
  traits::debug_write(reloco::value_ref(context), "microlinker: ");
  traits::debug_write(reloco::value_ref(context), message);
  traits::debug_write(reloco::value_ref(context), detail);
  traits::debug_write(reloco::value_ref(context), "\n");
  traits::terminate(reloco::value_ref(context), 127);
}

/// A `T` made from `args` at `address`, which is never reused or freed.
template <typename T, typename... Args>
RELOCO_UNSAFE("callers pass writable memory for a T at address, aligned for it, that nothing else uses and that is "
              "never freed")
T &place_at(unsigned long address, Args &&...args) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    return *new (std::bit_cast<void *>(address)) T(std::forward<Args>(args)...);
  }
}

/// The loader `rtld_fini` finalizes; set just before the program starts.
RELOCO_UNSAFE("points to the loader in the process state, which is never freed")
constinit std::atomic<loader_type *> g_exit_loader{nullptr};

/// Everything the loader keeps for the life of the process, in memory from the backend.
struct process_state {
  traits::context_type context;
  reloco::allocator_ref heap_ref{}; ///< reloco's default allocator (`install_default_allocator`)
  reloco::array<rtld::builtin_symbol, 4> builtins{};
};

/// Opens the libraries of `names` (`LD_AUDIT`, separated by colons), and reports those that cannot be used. They run
/// before the program and its thread-local storage exist: a zeroed block stands in for it, which code compiled with a
/// stack protector reads on some architectures.
void load_audit_libraries(const traits::context_type &context, const loader_type &ld, const audit_libraries &audit,
                          reloco::string_view names) noexcept {
  if (names.empty()) {
    return;
  }
  auto block = traits::try_allocate(reloco::value_ref(context), 2U * main_tcb_size, main_tcb_align,
                                    os::memory_protection{.read = true, .write = true}, "microlinker early TLS");
  if (block.has_value()) {
    RELOCO_UNSAFE("a fresh zeroed block around the thread pointer, never freed, on the process's only thread; the "
                  "main thread's TLS replaces it before the program runs") {
      const unsigned long pointer = block->base + main_tcb_size;
      *std::bit_cast<unsigned long *>(pointer) = pointer; // x86 code reads the thread pointer from here
      static_cast<void>(traits::try_set_thread_pointer(reloco::value_ref(context), pointer));
    }
  }
  reloco::string_view name;
  bool more = true;
  while (rtld::next_path_entry(names, name, more)) {
    if (!name.empty() && !audit.load(ld, name)) {
      traits::debug_write(reloco::value_ref(context), "microlinker: cannot use audit library ");
      traits::debug_write(reloco::value_ref(context), name);
      traits::debug_write(reloco::value_ref(context), "; ignored\n");
    }
  }
}

/// The address of function `fn`, as a builtin symbol's value.
template <typename Fn> unsigned long address_of(Fn *fn) noexcept { return std::bit_cast<unsigned long>(fn); }

} // namespace

// `rtld_fini`: libc's `exit` calls it after its own `atexit` handlers, to run the loaded objects' finalizers.
extern "C" RELOCO_UNSAFE_ATTR("the rtld_fini callback the loader hands libc, defined once and hidden in the loader") __attribute__((visibility("hidden"))) void microlinker_ldso_fini() noexcept {
  RELOCO_UNSAFE("g_exit_loader is null or the loader in the process state, which is never freed") {
    loader_type *const ld = g_exit_loader.load(std::memory_order_acquire);
    if (ld != nullptr) {
      ld->run_exit_finalizers();
    }
  }
}

extern "C" RELOCO_UNSAFE_ATTR("the entry the loader's assembly start calls, defined once and hidden in the loader") __attribute__((visibility("hidden"))) unsigned long microlinker_ldso_start(unsigned long *sp, unsigned long *start_out) noexcept {
  unsigned long base = 0;
  RELOCO_UNSAFE("the loader's entry, before anything reads a pointer from its data: it relocates itself once") {
    base = microlinker::ldso::self_relocate();
  }

  initial_stack stack = [&] {
    RELOCO_UNSAFE("_start passes the stack pointer the kernel entered the process with") {
      return initial_stack::read(sp);
    }
  }();
  const reloco::span<unsigned long> vector = stack.auxv();

  traits::context_type bootstrap{};
  auto created = [&vector] {
    RELOCO_UNSAFE("vector is the auxiliary vector the kernel put on this process's initial stack") {
      return traits::try_create_context(reloco::span<const unsigned long>(vector));
    }
  }();
  if (!created.has_value()) {
    die(bootstrap, "cannot read the auxiliary vector", "");
  }
  if (!traits::is_secure(reloco::value_ref(std::as_const(*created)))) {
    const reloco::string_view directory = stack.environment("MICROLINKER_BINDINGS_DIR");
    if (directory.size() < created->bindings_directory.size()) { // else none are kept; the rest stays zero
      for (std::size_t index = 0; index < directory.size(); ++index) {
        created->bindings_directory[index] = directory[index];
      }
    }
  }
  auto memory = traits::try_allocate(
      reloco::value_ref(*created),
      sizeof(process_state) + sizeof(heap_type) + sizeof(loader_type) + sizeof(audit_libraries) + 80U,
      alignof(std::max_align_t), os::memory_protection{.read = true, .write = true}, "microlinker state");
  if (!memory.has_value()) {
    die(*created, "out of memory", "");
  }
  const unsigned long heap_at = reloco::next_multiple_of(memory->base + sizeof(process_state), 16UL);
  const unsigned long loader_at = reloco::next_multiple_of(heap_at + sizeof(heap_type), 16UL);
  const unsigned long audit_at = reloco::next_multiple_of(loader_at + sizeof(loader_type), 16UL);
  // The memory is a fresh read-write mapping, never freed, with room for the process state, the heap, the loader and
  // its auditor, each at an aligned offset of its own.
  reloco::optional<process_state &> placed_state;
  RELOCO_UNSAFE("the process state's room at the start of the memory") {
    placed_state = place_at<process_state>(memory->base, process_state{.context = *created});
  }
  process_state &state = placed_state.take().value();
  const traits::context_type &context = state.context;
  reloco::optional<heap_type &> placed_heap;
  RELOCO_UNSAFE("the heap's room, after the process state") {
    placed_heap = place_at<heap_type>(heap_at, reloco::value_ref(context));
  }
  heap_type &heap = placed_heap.take().value();
  state.heap_ref = heap.ref();
  RELOCO_UNSAFE("the heap and its handle live in the process state, which is never freed") {
    rtld::install_default_allocator(state.heap_ref);
  }

  // Run directly: the program is argv[1], and the program must see the arguments after it.
  bool direct = false;
  unsigned long phdr = 0;
  unsigned long phnum = 0;
  for (std::size_t index = 0; index + 1U < vector.size(); index += 2U) {
    direct = direct || (vector[index] == at_entry && vector[index + 1U] == address_of(&_start));
    phdr = vector[index] == at_phdr ? vector[index + 1U] : phdr;
    phnum = vector[index] == at_phnum ? vector[index + 1U] : phnum;
  }
  reloco::string_view program_path;
  reloco::string_view loader_path = loader_name;
  if (!direct) {
    reloco::string_view interpreter;
    RELOCO_UNSAFE("AT_PHDR and AT_PHNUM describe the program the kernel mapped") {
      interpreter = interpreter_path(phdr, phnum);
    }
    loader_path = interpreter.empty() ? loader_name : interpreter;
  }
  if (direct) {
    loader_path = stack.argument(0);
    if (stack.argument_count() < 2U) {
      die(context, "usage: microlinker-ld.so PROGRAM [ARGUMENTS...]", "");
    }
    program_path = stack.argument(1);
    stack.drop_first_argument(); // over the loader's argv[0]: the program's stack starts there
  }

  const bool secure = traits::is_secure(reloco::value_ref<const traits::context_type>(context));
  std::size_t builtin_count = 0;
  state.builtins[builtin_count++] = rtld::builtin_symbol{"__tls_get_addr", address_of(&microlinker_tls_get_addr)};
#if defined(__i386__)
  state.builtins[builtin_count++] = rtld::builtin_symbol{"___tls_get_addr", address_of(&microlinker_i386_tls_get_addr)};
#endif
#if defined(__arm__)
  state.builtins[builtin_count++] = rtld::builtin_symbol{"__aeabi_read_tp", address_of(&microlinker_aeabi_read_tp)};
#endif
  state.builtins[builtin_count++] =
      rtld::builtin_symbol{"microlinker_rtld_interface", address_of(&microlinker_rtld_interface)};
  rtld::loader_options options{
      .library_path = secure ? reloco::string_view() : stack.environment("LD_LIBRARY_PATH"),
      .system_path = MICROLINKER_LDSO_SYSTEM_PATH,
      .builtins = reloco::span<const rtld::builtin_symbol>(state.builtins).subspan(0, builtin_count),
      .allow_lazy = stack.environment("LD_BIND_NOW").empty(),
      .secure = secure,
  };
  RELOCO_UNSAFE("argv and envp are the initial stack's, which lives as long as the process (init_arguments' "
                "contract)") {
    options.arguments = stack.init_arguments();
  }
  const reloco::string_view audit_names = secure ? reloco::string_view() : stack.environment("LD_AUDIT");
  reloco::optional<audit_libraries &> placed_audit;
  RELOCO_UNSAFE("the auditor's room, after the loader") {
    placed_audit = place_at<audit_libraries>(audit_at, heap.ref());
  }
  const audit_libraries &audit = placed_audit.take().value();
  if (!audit_names.empty()) {
    options.audit = reloco::optional<const rtld::auditor &>(audit);
  }
  reloco::optional<loader_type &> placed_loader;
  RELOCO_UNSAFE("the loader's room, after the heap") {
    placed_loader = place_at<loader_type>(loader_at, reloco::value_ref(context), heap.ref(), options);
  }
  loader_type &ld = placed_loader.take().value();
  RELOCO_UNSAFE("the process is starting on its only thread: nothing else touches _r_debug") {
    rtld::debug_initialize(base);
  }
  if (!ld.try_activate().has_value()) {
    die(context, "cannot activate the loader", "");
  }
  const os::preloaded_image self{.role = os::image_role::loader, .header = base, .relocated = true};
  if (!ld.try_adopt_loader(self, loader_path).has_value()) {
    die(context, "cannot adopt the loader's own image: ", ld.state()->last_error());
  }

  load_audit_libraries(context, ld, audit, audit_names);

  const loader_type::program_start start{.lazy = true, // allow_lazy decides
                                         .main_tcb_size = main_tcb_size,
                                         .main_tcb_align = main_tcb_align,
                                         .preload = stack.environment("LD_PRELOAD")};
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
        program_path = image->path.empty() ? stack.argument(0) : image->path;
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
    for (std::size_t index = 0; index + 1U < vector.size(); index += 2U) {
      if (vector[index] == at_phdr) {
        vector[index + 1U] = object.image.runtime(object.image.phdr);
      } else if (vector[index] == at_phnum) {
        vector[index + 1U] = object.image.phnum;
      } else if (vector[index] == at_entry) {
        vector[index + 1U] = entry;
      }
    }
  }
  RELOCO_UNSAFE("the auxiliary vector and argv[0] are on the initial stack, which lives as long as the process; "
                "no other thread exists yet") {
    rtld::set_startup_state(reloco::span<const unsigned long>(vector), stack.argument(0));
    g_exit_loader.store(&ld, std::memory_order_release);
    start_out[0] = stack.stack_pointer();              // the program's stack pointer
    start_out[1] = address_of(&microlinker_ldso_fini); // its rtld_fini
  }
  return entry;
}
