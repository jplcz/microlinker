// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The end-to-end program for microlinker-ld.so (tests/CMakeLists.txt, "ldso" tests): a PIE without libc whose
// interpreter is the built loader. It is started with the arguments "one two", checks what a program started by
// the loader may rely on, and exits through the kernel with 0, or with the number of the first check that failed.
//
// Environment it reads: LDSO_EXPECT=99 when ldso_preload is preloaded (its ldso_dep_value interposes), and 77
// with the audit library ldso_audit (which binds ldso_dep_value to a function of its own).

#include "fixture.hpp"

#include <microlinker/rtld_abi.h>

#include <cstddef>

extern "C" {

void ldso_note(char what);
const char *ldso_order();
int ldso_dep_value();
int ldso_dep_bump();

// The ld.so's own dl* exports (MICROLINKER_1.1), with glibc's <dlfcn.h> values.
void *dlopen(const char *file, int mode);
void *dlsym(void *handle, const char *name);
int dlclose(void *handle);
char *dlerror();
int dladdr(const void *address, microlinker_symbol_info *info);
int dlinfo(void *handle, int request, void *arg);
int dl_iterate_phdr(int (*callback)(microlinker_phdr_info *info, std::size_t size, void *data), void *data);

// Linker-defined: this program's ELF header (its run-time address).
RELOCO_UNSAFE("only its address is used, and what the program headers say follows it")
extern const unsigned char __ehdr_start[] __attribute__((visibility("hidden")));
void _start();

[[noreturn]] void ldso_program_main(unsigned long *sp, void (*rtld_fini)());

} // extern "C"

// The entry: the stack pointer as the loader left it (argc, argv, envp, auxv) and rtld_fini (in the psABI's
// register) to ldso_program_main.
#if defined(__x86_64__)
__asm__(".text\n.globl _start\n.type _start,@function\n_start:\n"
        "  xorl %ebp, %ebp\n  movq %rdx, %rsi\n  movq %rsp, %rdi\n  andq $-16, %rsp\n  call ldso_program_main\n"
        "  hlt\n");
#elif defined(__i386__)
__asm__(".text\n.globl _start\n.type _start,@function\n_start:\n"
        "  xorl %ebp, %ebp\n  movl %esp, %eax\n  andl $-16, %esp\n  subl $8, %esp\n  pushl %edx\n  pushl %eax\n"
        "  call ldso_program_main\n  hlt\n");
#elif defined(__aarch64__)
__asm__(".text\n.globl _start\n.type _start,%function\n_start:\n"
        "  mov x29, #0\n  mov x30, #0\n  mov x1, x0\n  mov x0, sp\n  bl ldso_program_main\n  brk #0\n");
#elif defined(__arm__)
__asm__(".text\n.arm\n.globl _start\n.type _start,%function\n_start:\n"
        "  mov fp, #0\n  mov lr, #0\n  mov r1, r0\n  mov r0, sp\n  bic sp, sp, #7\n  bl ldso_program_main\n"
        "  udf #0\n");
#elif defined(__riscv)
__asm__(".text\n.globl _start\n.type _start,@function\n_start:\n"
        "  .option push\n  .option norelax\n  lla gp, __global_pointer$\n  .option pop\n"
        "  mv a1, a0\n  mv a0, sp\n  andi sp, sp, -16\n  call ldso_program_main\n  ebreak\n");
#else
#error "ldso_program: unsupported architecture"
#endif

namespace {

[[noreturn]] void exit_with(long code) {
  RELOCO_UNSAFE("the exit_group system call, which does not return") {
#if defined(__x86_64__)
  __asm__ volatile("syscall" ::"a"(231L), "D"(code) : "rcx", "r11", "memory");
#elif defined(__i386__)
  __asm__ volatile("movl %0, %%ebx\n movl $252, %%eax\n int $0x80" ::"r"(code) : "eax", "ebx", "memory");
#elif defined(__aarch64__)
  register long x0 __asm__("x0") = code;
  register long x8 __asm__("x8") = 94;
  __asm__ volatile("svc #0" ::"r"(x0), "r"(x8) : "memory");
#elif defined(__arm__)
  register long r0 __asm__("r0") = code;
  __asm__ volatile("mov r7, #248\n svc #0" ::"r"(r0) : "r7", "memory");
#elif defined(__riscv)
  register long a0 __asm__("a0") = code;
  register long a7 __asm__("a7") = 94;
  __asm__ volatile("ecall" ::"r"(a0), "r"(a7) : "memory");
#endif
  __builtin_unreachable();
  }
}

bool contains(const char *text, const char *part) {
  RELOCO_UNSAFE("both strings end in NUL, and nothing is read past it") {
    for (; *text != '\0'; ++text) {
      std::size_t index = 0;
      while (part[index] != '\0' && text[index] == part[index]) {
        ++index;
      }
      if (part[index] == '\0') {
        return true;
      }
    }
    return false;
  }
}

bool same(const char *text, const char *expected) {
  RELOCO_UNSAFE("both strings end in NUL, and nothing is read past it") {
    if (text == nullptr) {
      return false;
    }
    while (*text != '\0' && *text == *expected) {
      ++text;
      ++expected;
    }
    return *text == *expected;
  }
}

bool ends_with(const char *text, const char *suffix) {
  RELOCO_UNSAFE("both strings end in NUL, and nothing is read past it") {
    std::size_t length = 0;
    std::size_t suffix_length = 0;
    while (text[length] != '\0') {
      ++length;
    }
    while (suffix[suffix_length] != '\0') {
      ++suffix_length;
    }
    return length >= suffix_length && same(text + (length - suffix_length), suffix);
  }
}

/// The value of `name` in `envp`, or NULL.
const char *environment(char **envp, const char *name) {
  RELOCO_UNSAFE("envp ends in a null pointer, and its strings in NUL") {
    for (char **entry = envp; *entry != nullptr; ++entry) {
      const char *text = *entry;
      const char *wanted = name;
      while (*wanted != '\0' && *text == *wanted) {
        ++text;
        ++wanted;
      }
      if (*wanted == '\0' && *text == '=') {
        return text + 1;
      }
    }
    return nullptr;
  }
}

/// This program's PT_INTERP string, through its own program headers (linked at 0: run-time = header + vaddr).
const char *interpreter() {
  RELOCO_UNSAFE(
      "the program is mapped from its ELF header on, with the program headers and PT_INTERP at the offsets it gives") {
    constexpr bool elf64 = sizeof(void *) == 8;
    const auto word = [](const unsigned char *at) { return *reinterpret_cast<const unsigned long *>(at); };
    const unsigned long phoff = word(__ehdr_start + (elf64 ? 32 : 28));
    const unsigned phnum = *reinterpret_cast<const unsigned short *>(__ehdr_start + (elf64 ? 56 : 44));
    for (unsigned index = 0; index < phnum; ++index) {
      const unsigned char *const entry = __ehdr_start + phoff + (index * (elf64 ? 56U : 32U));
      if (*reinterpret_cast<const unsigned *>(entry) == 3U) { // PT_INTERP
        return reinterpret_cast<const char *>(__ehdr_start + word(entry + (elf64 ? 16 : 8)));
      }
    }
    return nullptr;
  }
}

void program_preinit() { ldso_note('p'); }
RELOCO_UNSAFE_ATTR("an entry of the array the loader calls with (argc, argv, envp), which program_preinit ignores")
__attribute__((section(".preinit_array"), used)) void (*const preinit_entry)() = &program_preinit;

__attribute__((constructor)) void program_init() { ldso_note('i'); }
__attribute__((destructor)) void program_fini() { ldso_note('P'); }

__thread int program_tls = 7;

constexpr unsigned long at_phdr = 3;
constexpr unsigned long at_pagesz = 6;
constexpr unsigned long at_entry = 9;

} // namespace

extern "C" FIXTURE_SYMBOL [[noreturn]] void ldso_program_main(unsigned long *sp, void (*rtld_fini)()) {
  RELOCO_UNSAFE("sp is the stack the loader started the program with; the C interfaces get NUL-terminated names, "
                "handles they gave out and buffers that outlive each call; the program has one thread") {
    const auto argc = static_cast<long>(sp[0]);
    char **const argv = reinterpret_cast<char **>(sp + 1);
    char **const envp = argv + argc + 1;

    // 1: the arguments, the loader's own (when run directly) removed.
    if (argc != 3 || !same(argv[1], "one") || !same(argv[2], "two")) {
      exit_with(1);
    }
    // 2: initialization order: the program's preinit array, the dependency, the program.
    if (!same(ldso_order(), "pdi")) {
      exit_with(2);
    }
    // 3: the dependency, through the PLT (or the preloaded definition interposing on it).
    const char *const expect = environment(envp, "LDSO_EXPECT");
    const int expected = expect == nullptr ? 42 : same(expect, "99") ? 99 : same(expect, "77") ? 77 : 42;
    if (ldso_dep_value() != expected) {
      exit_with(3);
    }
    // 4: the program's own TLS (static, local-exec): the main thread's block exists and is initialized.
    if (program_tls != 7) {
      exit_with(4);
    }
    program_tls = 8;
    // 5: the dependency's TLS, through __tls_get_addr / descriptors.
    if (ldso_dep_bump() != 6 || ldso_dep_bump() != 7 || program_tls != 8) {
      exit_with(5);
    }
    // 6: the libc interface, with the startup members.
    const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
    if (!MICROLINKER_RTLD_HAS(ops, program_name)) {
      exit_with(6);
    }
    // 7: getauxval answers from the vector the program got.
    int found = 0;
    if (ops->getauxval(at_pagesz, &found) == 0 || found != 1) {
      exit_with(7);
    }
    // 8: AT_ENTRY and AT_PHDR describe the program, also when the loader was run directly.
    const auto phoff = *reinterpret_cast<const unsigned long *>(__ehdr_start + (sizeof(void *) == 8 ? 32 : 28));
    if (ops->getauxval(at_entry, nullptr) != reinterpret_cast<unsigned long>(&_start) ||
        ops->getauxval(at_phdr, nullptr) != reinterpret_cast<unsigned long>(__ehdr_start) + phoff) {
      exit_with(8);
    }
    // 9: the program's name.
    if (!ends_with(ops->program_name(), "microlinker_ldso_program")) {
      exit_with(9);
    }
    // 10: dlopen(NULL) and a lookup through it.
    char error[MICROLINKER_RTLD_ERROR_SIZE];
    void *const self = ops->open(MICROLINKER_NAMESPACE_BASE, nullptr, 0, error, sizeof error);
    if (self == nullptr ||
        ops->symbol(self, "ldso_dep_bump", nullptr, nullptr, error, sizeof error) !=
            reinterpret_cast<void *>(&ldso_dep_bump) ||
        ops->close(self, error, sizeof error) != 0) {
      exit_with(10);
    }
    // 11: the loader itself, under another spelling of the path the program names it by (PT_INTERP, with an extra
    // leading '/'): RTLD_NOLOAD finds it by file identity, and it is the object that holds the libc interface.
    char path[512];
    path[0] = '/';
    const char *const interp = interpreter();
    std::size_t length = 0;
    while (interp != nullptr && interp[length] != '\0' && length + 2U < sizeof path) {
      path[length + 1U] = interp[length];
      ++length;
    }
    path[length + 1U] = '\0';
    void *const loader = ops->open(MICROLINKER_NAMESPACE_BASE, path, MICROLINKER_OPEN_NOLOAD, error, sizeof error);
    microlinker_symbol_info info{};
    if (interp == nullptr || loader == nullptr ||
        ops->address(reinterpret_cast<const void *>(&microlinker_rtld_interface), &info) != 1 ||
        ops->symbol(loader, "microlinker_rtld_interface", nullptr, nullptr, error, sizeof error) !=
            reinterpret_cast<void *>(&microlinker_rtld_interface) ||
        ops->close(loader, error, sizeof error) != 0) {
      exit_with(11);
    }
    // 12: the ld.so's dl* exports. A bare name is found through the caller's DT_RUNPATH ($ORIGIN), which the
    // loader's own paths do not include; dlsym on that handle finds its own definition; dlerror reports a failure
    // once.
    constexpr int rtld_now = 2;
    constexpr int rtld_di_lmid = 1;
    if (dlerror() != nullptr) {
      exit_with(12);
    }
    void *const preload = dlopen("libmicrolinker_ldso_preload.so", rtld_now);
    long lmid = -1;
    if (preload == nullptr || dlinfo(preload, rtld_di_lmid, &lmid) != 0 || lmid != 0) {
      exit_with(12);
    }
    auto *const preloads_value = reinterpret_cast<int (*)()>(dlsym(preload, "ldso_dep_value"));
    if (preloads_value == nullptr || preloads_value() != 99 ||
        dlsym(nullptr, "ldso_dep_bump") != reinterpret_cast<void *>(&ldso_dep_bump) || dlclose(preload) != 0) {
      exit_with(12);
    }
    const char *message = nullptr;
    if (dlopen("libmicrolinker_no_such_library.so", rtld_now) != nullptr || (message = dlerror()) == nullptr ||
        !contains(message, "libmicrolinker_no_such_library.so") || dlerror() != nullptr) {
      exit_with(12);
    }
    if (dlopen("libmicrolinker_ldso_preload.so", 0) != nullptr || dlerror() == nullptr) { // no RTLD_NOW or RTLD_LAZY
      exit_with(12);
    }
    int objects = 0;
    if (dladdr(reinterpret_cast<const void *>(&microlinker_rtld_interface), &info) != 1 ||
        !ends_with(info.file, "microlinker-ld.so") ||
        dl_iterate_phdr(
            [](microlinker_phdr_info *, std::size_t, void *data) -> int {
              ++*static_cast<int *>(data);
              return 0;
            },
            &objects) != 0 ||
        objects < 3) {
      exit_with(12);
    }
    // 13: rtld_fini runs the finalizers, latest initialized first (the program's, then the dependency's), once.
    if (rtld_fini == nullptr) {
      exit_with(13);
    }
    rtld_fini();
    rtld_fini();
    if (!same(ldso_order(), "pdiPD")) {
      exit_with(13);
    }
    exit_with(0);
  }
}
