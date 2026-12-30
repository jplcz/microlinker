// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/os/linux.hpp>

#include "syscall.hpp"

#include <reloco/array.hpp>
#include <reloco/convert.hpp>
#include <reloco/error_errno.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>

// Kernel UAPI headers only: constants and structures, no libc.
#include <asm/unistd.h>
#include <linux/auxvec.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/futex.h>
#include <linux/limits.h>
#include <linux/mman.h>
#include <linux/prctl.h>
#include <linux/stat.h>

#if defined(__x86_64__)
#include <asm/prctl.h>
#endif
#if defined(__i386__)
#include <asm/ldt.h> // struct user_desc, for set_thread_area
#endif

// The system call entry for i386 and 32-bit Arm (syscall.hpp): arguments on the stack / in r0-r3 and the stack,
// moved into the kernel's registers around the trap.
#if defined(__i386__)
__asm__(".text\n"
        ".globl microlinker_linux_syscall6\n"
        ".hidden microlinker_linux_syscall6\n"
        ".type microlinker_linux_syscall6, @function\n"
        "microlinker_linux_syscall6:\n"
        "  pushl %ebp\n"
        "  pushl %edi\n"
        "  pushl %esi\n"
        "  pushl %ebx\n"
        "  movl 20(%esp), %ebx\n"
        "  movl 24(%esp), %ecx\n"
        "  movl 28(%esp), %edx\n"
        "  movl 32(%esp), %esi\n"
        "  movl 36(%esp), %edi\n"
        "  movl 40(%esp), %ebp\n"
        "  movl 44(%esp), %eax\n"
        "  int $0x80\n"
        "  popl %ebx\n"
        "  popl %esi\n"
        "  popl %edi\n"
        "  popl %ebp\n"
        "  ret\n"
        ".size microlinker_linux_syscall6, . - microlinker_linux_syscall6\n");
#elif defined(__arm__)
__asm__(".text\n"
        ".arm\n"
        ".globl microlinker_linux_syscall6\n"
        ".hidden microlinker_linux_syscall6\n"
        ".type microlinker_linux_syscall6, %function\n"
        "microlinker_linux_syscall6:\n"
        "  push {r4, r5, r7, lr}\n"
        "  ldr r4, [sp, #16]\n"
        "  ldr r5, [sp, #20]\n"
        "  ldr r7, [sp, #24]\n"
        "  svc 0\n"
        "  pop {r4, r5, r7, lr}\n"
        "  bx lr\n"
        ".size microlinker_linux_syscall6, . - microlinker_linux_syscall6\n");
#endif

namespace microlinker::os {
namespace {

using traits = os_backend_traits<linux_backend_tag>;
using linux_sys::checked;
using linux_sys::failed;
using linux_sys::linux_syscall;

/// Longest path `try_open` accepts, excluding the terminating NUL.
inline constexpr std::size_t max_path_length = PATH_MAX - 1;

// File modes and signal numbers, the same on every supported architecture (generic Linux values).
inline constexpr unsigned file_type_mask = 0170000U;
inline constexpr unsigned regular_file = 0100000U;
inline constexpr unsigned group_or_other_write = 0022U;
inline constexpr int signal_block = 0;   // SIG_BLOCK
inline constexpr int signal_setmask = 2; // SIG_SETMASK
inline constexpr int signal_ill = 4;
inline constexpr int signal_trap = 5;
inline constexpr int signal_bus = 7;
inline constexpr int signal_fpe = 8;
inline constexpr int signal_segv = 11;
inline constexpr int signal_sys = 31;

/// `O_LARGEFILE`: implied on 64-bit kernels, needed on 32-bit ones for files past 2 GiB.
inline constexpr long open_large = O_LARGEFILE;

/// A system call that may be interrupted, retried on `EINTR`.
template <typename Call> [[nodiscard]] long retrying(const Call &call) noexcept {
  for (;;) {
    const long result = call();
    if (result != -EINTR) {
      return result;
    }
  }
}

[[nodiscard]] int to_prot(memory_protection protection) noexcept {
  int prot = PROT_NONE;
  if (protection.read) {
    prot |= PROT_READ;
  }
  if (protection.write) {
    prot |= PROT_WRITE;
  }
  if (protection.execute) {
    prot |= PROT_EXEC;
  }
  return prot;
}

[[nodiscard]] bool is_power_of_two(std::size_t value) noexcept { return __builtin_popcountll(value) == 1; }

/// Rounds `value` up to `alignment`, a power of two.
[[nodiscard]] reloco::result<unsigned long> try_align_up(unsigned long value,
                                                                          unsigned long alignment) noexcept {
  const unsigned long mask = RELOCO_TRY(reloco::checked_sub(alignment, 1UL));
  const unsigned long bumped = RELOCO_TRY(reloco::checked_add(value, mask));
  return bumped & ~mask;
}

// The functions below are the boundary to the kernel, whose calls take raw addresses. Each one converts between
// integer addresses and pointers right at the call and does nothing else with the pointer.

/// `mmap`; `offset` is page-aligned. 32-bit kernels take it in 4096-byte units (`mmap2`).
RELOCO_UNSAFE("callers pass an address and flags that replace no mapping the program still uses (MAP_FIXED), and a "
              "valid fd for a file mapping")
[[nodiscard]] long sys_mmap(unsigned long address, std::size_t size, int prot, int flags, int fd,
                            std::uint64_t offset) noexcept {
  RELOCO_UNSAFE("this function's contract") {
#if defined(__NR_mmap2)
    return linux_syscall(__NR_mmap2, static_cast<long>(address), static_cast<long>(size), prot, flags, fd,
                         static_cast<long>(offset >> 12U));
#else
    return linux_syscall(__NR_mmap, static_cast<long>(address), static_cast<long>(size), prot, flags, fd,
                         static_cast<long>(offset));
#endif
  }
}

/// Anonymous memory anywhere; `PROT_NONE` with `MAP_NORESERVE` is a reservation.
[[nodiscard]] reloco::result<unsigned long> sys_mmap_anonymous(std::size_t size, int prot) noexcept {
  const int flags = MAP_PRIVATE | MAP_ANONYMOUS | (prot == PROT_NONE ? MAP_NORESERVE : 0);
  RELOCO_UNSAFE("address 0 without MAP_FIXED: the kernel picks fresh pages, replacing no mapping") {
    return checked(sys_mmap(0, size, prot, flags, -1, 0));
  }
}

/// Anonymous memory at exactly `range`, replacing what was there (the reservation's `PROT_NONE` pages).
RELOCO_UNSAFE("callers pass a range of their own reservation, which nothing else uses")
[[nodiscard]] reloco::result<void> sys_mmap_anonymous_fixed(address_range range, int prot) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    RELOCO_RETURN_IF_ERROR(
        checked(sys_mmap(range.base, range.size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)));
    return {};
  }
}

/// `PR_SET_VMA_ANON_NAME` (Linux 5.17 with `CONFIG_ANON_VMA_NAME`); `name` is NUL-terminated.
RELOCO_UNSAFE("callers pass a range they mapped and a NUL-terminated name")
[[nodiscard]] reloco::result<void> sys_name_anonymous(address_range range, const char *name) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    RELOCO_RETURN_IF_ERROR(
        checked(linux_syscall(__NR_prctl, PR_SET_VMA, PR_SET_VMA_ANON_NAME, static_cast<long>(range.base),
                              static_cast<long>(range.size), std::bit_cast<long>(name))));
    return {};
  }
}

RELOCO_UNSAFE("callers pass a range they own, which nothing uses afterwards")
void sys_munmap(unsigned long base, std::size_t size) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    if (size != 0U) {
      // munmap fails only for arguments the callers already validated; nothing useful can be done about it.
      static_cast<void>(linux_syscall(__NR_munmap, static_cast<long>(base), static_cast<long>(size)));
    }
  }
}

RELOCO_UNSAFE("callers pass a range they own, and nothing relies on its old access")
[[nodiscard]] reloco::result<void> sys_mprotect(address_range range, int prot) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    RELOCO_RETURN_IF_ERROR(
        checked(linux_syscall(__NR_mprotect, static_cast<long>(range.base), static_cast<long>(range.size), prot)));
    return {};
  }
}

RELOCO_UNSAFE("callers pass a range of their own reservation, which nothing else uses, and an open fd")
[[nodiscard]] reloco::result<void> sys_mmap_file(int fd, std::uint64_t offset, address_range range,
                                                 int prot) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    RELOCO_RETURN_IF_ERROR(checked(sys_mmap(range.base, range.size, prot, MAP_PRIVATE | MAP_FIXED, fd, offset)));
    return {};
  }
}

#if defined(__riscv)
/// `__riscv_hwprobe` for IFUNC resolvers: the `riscv_hwprobe` system call; 0 or a negative errno, as glibc's.
RELOCO_UNSAFE("callers pass pair_count key-value pairs at pairs and a cpu set of cpu_count bits at cpus (or null), as "
              "__riscv_hwprobe's")
int riscv_hwprobe(void *pairs, std::size_t pair_count, std::size_t cpu_count, unsigned long *cpus,
                  unsigned flags) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    return static_cast<int>(linux_syscall(__NR_riscv_hwprobe, std::bit_cast<long>(pairs), static_cast<long>(pair_count),
                                          static_cast<long>(cpu_count), std::bit_cast<long>(cpus),
                                          static_cast<long>(flags)));
  }
}
#endif

/// `openat(AT_FDCWD, path, flags, mode)` (every architecture has `openat`; not all have `open`).
RELOCO_UNSAFE("callers pass a NUL-terminated path")
[[nodiscard]] long sys_openat(const char *path, long flags, long mode) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    return retrying([path, flags, mode]() noexcept {
      return linux_syscall(__NR_openat, AT_FDCWD, std::bit_cast<long>(path), flags | open_large, mode);
    });
  }
}

[[nodiscard]] reloco::result<int> sys_open(const reloco::array<char, PATH_MAX> &path) noexcept {
  long opened = 0;
  RELOCO_UNSAFE("the kernel reads a path of at most PATH_MAX bytes, the size of path") {
    opened = sys_openat(path.data(), O_RDONLY | O_CLOEXEC, 0);
  }
  const unsigned long fd = RELOCO_TRY(checked(opened));
  return static_cast<int>(fd);
}

void sys_close(int fd) noexcept {
  RELOCO_UNSAFE("close takes a descriptor, no address") { static_cast<void>(linux_syscall(__NR_close, fd)); }
}

[[nodiscard]] reloco::result<std::size_t> sys_pread(int fd, reloco::span<std::byte> out,
                                                    std::uint64_t offset) noexcept {
  long buffer = 0;
  RELOCO_UNSAFE("the kernel writes at most count bytes, the size of out, at its address") {
    buffer = std::bit_cast<long>(out.unsafe_data());
  }
  const auto count = static_cast<long>(out.size());
  const long result = retrying([fd, buffer, count, offset]() noexcept {
    RELOCO_UNSAFE("buffer is out's address and count its size") {
#if defined(__LP64__)
      return linux_syscall(__NR_pread64, fd, buffer, count, static_cast<long>(offset));
#else
      const auto low = static_cast<long>(offset & 0xffffffffU);
      const auto high = static_cast<long>(offset >> 32U);
#if defined(__arm__)
      return linux_syscall(__NR_pread64, fd, buffer, count, 0, low, high); // EABI: the pair starts at an even register
#else
      return linux_syscall(__NR_pread64, fd, buffer, count, low, high);
#endif
#endif
    }
  });
  return checked(result);
}

/// `statx` of an open file (every architecture has it; RISC-V has no `fstat`).
[[nodiscard]] reloco::result<struct statx> sys_statx(int fd) noexcept {
  struct statx info {};
  constexpr const char *empty = "";
  long done = 0;
  RELOCO_UNSAFE("the kernel reads the empty path and writes one statx into info") {
    done = linux_syscall(__NR_statx, fd, std::bit_cast<long>(empty), AT_EMPTY_PATH,
                         STATX_TYPE | STATX_MODE | STATX_UID | STATX_SIZE | STATX_INO, std::bit_cast<long>(&info));
  }
  RELOCO_RETURN_IF_ERROR(checked(done));
  return info;
}

[[nodiscard]] reloco::result<std::uint64_t> sys_file_size(int fd) noexcept {
  const struct statx info = RELOCO_TRY(sys_statx(fd));
  return std::uint64_t{info.stx_size};
}

RELOCO_UNSAFE("callers pass size readable bytes at bytes")
[[nodiscard]] long sys_write(int fd, const void *bytes, std::size_t size) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    return retrying([fd, bytes, size]() noexcept {
      return linux_syscall(__NR_write, fd, std::bit_cast<long>(bytes), static_cast<long>(size));
    });
  }
}

[[nodiscard]] reloco::result<std::size_t> sys_write_stderr(reloco::string_view text) noexcept {
  RELOCO_UNSAFE("the kernel reads at most text.size() bytes at the address of text") {
    return checked(sys_write(2, text.unsafe_data(), text.size()));
  }
}

RELOCO_UNSAFE(
    "callers pass the address of this thread's TLS block, laid out as the ABI requires, which outlives the thread")
[[nodiscard]] reloco::result<void> sys_set_thread_pointer(unsigned long address) noexcept {
  RELOCO_UNSAFE("this function's contract") {
#if defined(__x86_64__)
    RELOCO_RETURN_IF_ERROR(checked(linux_syscall(__NR_arch_prctl, ARCH_SET_FS, static_cast<long>(address))));
    return {};
#elif defined(__aarch64__)
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(address) : "memory");
    return {};
#elif defined(__riscv)
    __asm__ volatile("mv tp, %0" : : "r"(address) : "memory");
    return {};
#elif defined(__arm__)
    RELOCO_RETURN_IF_ERROR(checked(linux_syscall(__ARM_NR_set_tls, static_cast<long>(address))));
    return {};
#elif defined(__i386__)
    // A GDT TLS entry based at `address`, selected by %gs. The kernel keeps the TLS entries per thread, so reuse the
    // entry %gs already selects (glibc's, or one installed earlier); otherwise let the kernel pick a free one.
    unsigned int selector = 0;
    __asm__ volatile("movl %%gs, %0" : "=r"(selector));
    constexpr unsigned int pick_free = ~0U;
    const bool reuse = selector != 0U && (selector & 4U) == 0U; // a GDT selector, not an LDT one
    user_desc desc{};
    desc.entry_number = reuse ? selector >> 3U : pick_free;
    desc.base_addr = address;
    desc.limit = 0xfffffU; // the whole 4 GiB, in pages
    desc.seg_32bit = 1U;
    desc.limit_in_pages = 1U;
    desc.useable = 1U;
    const long first = linux_syscall(__NR_set_thread_area, std::bit_cast<long>(&desc));
    if (failed(first)) {
      if (!reuse) {
        return reloco::unexpected(linux_sys::error_of(first));
      }
      desc.entry_number = pick_free; // %gs held something set_thread_area does not manage
      RELOCO_RETURN_IF_ERROR(checked(linux_syscall(__NR_set_thread_area, std::bit_cast<long>(&desc))));
    }
    selector = (desc.entry_number << 3U) | 3U; // GDT, requested privilege level 3
    __asm__ volatile("movl %0, %%gs" : : "r"(selector) : "memory");
    return {};
#else
#error "sys_set_thread_pointer: unsupported architecture"
#endif
  }
}

/// Longest `AT_EXECFN` the backend reads; a missing terminator cannot make it run away.
constexpr std::size_t max_execfn_length = PATH_MAX;

// AT_EXECFN points at a NUL-terminated string the kernel placed on the initial stack, alive for the whole
// process; measured once here (bounded) and kept as a string view in the context.
RELOCO_UNSAFE("callers pass 0 or the AT_EXECFN of this process, a NUL-terminated string that lives as long as it")
[[nodiscard]] RELOCO_UNBOUND_RESULT reloco::string_view execfn_path(unsigned long address) noexcept {
  if (address == 0U) {
    return {};
  }
  RELOCO_UNSAFE("address is a NUL-terminated string (this function's contract): the loop stops at its NUL") {
    const char *const text = std::bit_cast<const char *>(address);
    std::size_t length = 0;
    while (length < max_execfn_length && text[length] != '\0') {
      ++length;
    }
    return reloco::string_view(reloco::span<const char>(text, length));
  }
}

void sys_futex(const wait_word &word, int operation, std::uint32_t value) noexcept {
  // Errors are not interesting: EAGAIN (the word already changed) and EINTR are both "re-check the word".
#if defined(__NR_futex)
  constexpr long futex_call = __NR_futex;
#else
  constexpr long futex_call = __NR_futex_time64; // 32-bit kernels without the old-time_t calls (riscv32)
#endif
  RELOCO_UNSAFE("the kernel reads the 32-bit word at the address of word, which outlives the call") {
    static_cast<void>(linux_syscall(futex_call, std::bit_cast<long>(&word), operation, static_cast<long>(value)));
  }
}

[[nodiscard]] std::uint64_t sys_sigprocmask(int how, std::uint64_t set) noexcept {
  std::uint64_t old = 0;
  // The kernel's sigset is 64 bits on every supported architecture; the call cannot fail with valid arguments.
  RELOCO_UNSAFE("the kernel reads set and writes old, both sizeof(set) bytes") {
    static_cast<void>(linux_syscall(__NR_rt_sigprocmask, how, std::bit_cast<long>(&set), std::bit_cast<long>(&old),
                                    static_cast<long>(sizeof(set))));
  }
  return old;
}

[[nodiscard]] unsigned long sys_gettid() noexcept {
  RELOCO_UNSAFE("gettid takes no arguments") { return static_cast<unsigned long>(linux_syscall(__NR_gettid)); }
}

[[noreturn]] void sys_exit_group(int status) noexcept {
  for (;;) {
    RELOCO_UNSAFE("exit_group takes a status, no address") {
      static_cast<void>(linux_syscall(__NR_exit_group, status));
    }
  }
}


} // namespace

namespace {

/// The value of auxiliary vector entry `type` in `auxv` (pairs, ending at `AT_NULL`), 0 if absent.
[[nodiscard]] unsigned long auxv_value(reloco::span<const unsigned long> auxv, unsigned long type) noexcept {
  for (std::size_t index = 0; index + 1U < auxv.size() && auxv[index] != AT_NULL; index += 2U) {
    if (auxv[index] == type) {
      return auxv[index + 1U];
    }
  }
  return 0;
}

/// Whether `auxv` has an entry `type` (for entries whose value may be 0, such as `AT_EXECFD`).
[[nodiscard]] bool auxv_has(reloco::span<const unsigned long> auxv, unsigned long type) noexcept {
  for (std::size_t index = 0; index + 1U < auxv.size() && auxv[index] != AT_NULL; index += 2U) {
    if (auxv[index] == type) {
      return true;
    }
  }
  return false;
}

} // namespace

reloco::result<traits::context_type> traits::try_create_context() noexcept {
  // The auxiliary vector from /proc (a loader that is the program's interpreter passes it in instead).
  reloco::array<unsigned long, 128> auxv{};
  reloco::array<char, PATH_MAX> path{};
  constexpr reloco::string_view proc_auxv = "/proc/self/auxv";
  path.as_span().first(proc_auxv.size()).copy_from(reloco::span<const char>(proc_auxv));
  const int fd = RELOCO_TRY(sys_open(path));
  reloco::array<std::byte, sizeof(unsigned long) * 128U> bytes{};
  std::size_t filled = 0;
  for (;;) {
    auto rest = reloco::span<std::byte>(bytes).try_subspan(filled);
    if (!rest.has_value() || rest->empty()) {
      break; // full: the entries the loader needs come first, AT_NULL is implied by the zeroed tail
    }
    auto count = sys_pread(fd, *rest, filled);
    if (!count.has_value() || *count == 0U) {
      break;
    }
    filled += *count;
  }
  sys_close(fd);
  for (std::size_t index = 0; index < auxv.size(); ++index) {
    reloco::array<std::byte, sizeof(unsigned long)> word{};
    for (std::size_t byte = 0; byte < word.size(); ++byte) {
      word[byte] = bytes[(index * word.size()) + byte];
    }
    auxv[index] = std::bit_cast<unsigned long>(word);
  }
  RELOCO_UNSAFE("the auxiliary vector of this process, as the kernel reports it") {
    return try_create_context(reloco::span<const unsigned long>(auxv));
  }
}

reloco::result<traits::context_type> traits::try_create_context(reloco::span<const unsigned long> auxv) noexcept {
  const auto getauxval = [auxv](unsigned long type) noexcept { return auxv_value(auxv, type); };
  const unsigned long page = getauxval(AT_PAGESZ);
  if (page == 0U) {
    return reloco::unexpected(reloco::error::not_found);
  }
  context_type context{};
  context.page_size = RELOCO_TRY(reloco::try_from<std::size_t>(page));
  context.cpu = cpu_features{.hwcap = getauxval(AT_HWCAP), .hwcap2 = getauxval(AT_HWCAP2)};
#if defined(__riscv)
  context.cpu.riscv_hwprobe = std::bit_cast<unsigned long>(&riscv_hwprobe);
#endif
  context.secure = getauxval(AT_SECURE) != 0U;
  if (auxv_has(auxv, AT_EXECFD)) {
    context.exec_file = exec_file_slot(RELOCO_TRY(reloco::try_from<int>(getauxval(AT_EXECFD))));
  }
  if (!is_power_of_two(context.page_size)) {
    return reloco::unexpected(reloco::error::invalid_state);
  }

  const unsigned long phdr = getauxval(AT_PHDR);
  reloco::string_view execfn;
  RELOCO_UNSAFE("auxv is this process's auxiliary vector (this function's contract), so AT_EXECFN is its own") {
    execfn = execfn_path(getauxval(AT_EXECFN));
  }
  if (phdr != 0U) {
    context.preloaded[context.preloaded_count] = preloaded_image{
        .role = image_role::main_executable,
        .phdr = phdr,
        .phnum = RELOCO_TRY(reloco::try_from<std::size_t>(getauxval(AT_PHNUM))),
        .entry = getauxval(AT_ENTRY),
        .path = execfn,
    };
    ++context.preloaded_count;
  }
  const unsigned long loader_base = getauxval(AT_BASE);
  if (loader_base != 0U) {
    context.preloaded[context.preloaded_count] = preloaded_image{.role = image_role::loader, .header = loader_base};
    ++context.preloaded_count;
  }
  const unsigned long vdso = getauxval(AT_SYSINFO_EHDR);
  if (vdso != 0U) {
    // The vDSO is linked to run where the kernel maps it; it has no relocations to apply.
    context.preloaded[context.preloaded_count] =
        preloaded_image{.role = image_role::vdso, .header = vdso, .relocated = true, .path = "linux-vdso.so.1"};
    ++context.preloaded_count;
  }
  return context;
}

cpu_features traits::query_cpu_features(reloco::value_ref<const context_type> ctx) noexcept { return ctx->cpu; }

bool traits::is_secure(reloco::value_ref<const context_type> ctx) noexcept { return ctx->secure; }

reloco::result<file_identity> traits::try_file_identity(reloco::value_ref<const context_type> /*ctx*/,
                                                        file_type file) noexcept {
  const struct statx info = RELOCO_TRY(sys_statx(file.fd));
  return file_identity{.device = (std::uint64_t{info.stx_dev_major} << 32U) | std::uint64_t{info.stx_dev_minor},
                       .object = std::uint64_t{info.stx_ino}};
}

reloco::result<traits::file_type> traits::try_take_exec_file(reloco::value_ref<const context_type> ctx) noexcept {
  const int fd = ctx->exec_file.take();
  if (fd < 0) {
    return reloco::unexpected(reloco::error::not_found);
  }
  return file_type{.fd = fd};
}

namespace {

/// The path of a file the loader keeps for later: the name keeps at most 48 characters of the object's (others than
/// letters, digits, `.`, `-`, `_` become `_`). The file being written (`temporary`) has `.<pid>` after it.
class kept_file_path {
public:
  /// Shared RELRO: `<directory>/microlinker-relro-<name>-<build ID>-<bias>-<deps>-<size>`, with 32 bytes of the ID.
  kept_file_path(const traits::context_type &context, const relro_key &key, std::size_t size, bool temporary) noexcept {
    if (directory(context.relro_directory)) {
      text("/microlinker-relro-");
      name(key.soname);
      put('-');
      for (std::size_t index = 0; index < key.identity.size() && index < 32U; ++index) {
        hex(static_cast<std::uint8_t>(key.identity[index]), 2);
      }
      put('-');
      hex(key.load_bias, 2 * sizeof(unsigned long));
      put('-');
      hex(key.dependencies, 16);
      put('-');
      hex(size, 2 * sizeof(std::size_t));
      finish(temporary);
    }
  }
  /// Symbol bindings: `<directory>/microlinker-bindings-<name>-<digest>`.
  kept_file_path(const traits::context_type &context, const binding_key &key, bool temporary) noexcept {
    if (directory(context.bindings_directory)) {
      text("/microlinker-bindings-");
      name(key.name);
      put('-');
      hex(key.digest, 16);
      finish(temporary);
    }
  }

  [[nodiscard]] bool ok() const noexcept { return ok_; }
  [[nodiscard]] const reloco::array<char, PATH_MAX> &path() const & noexcept RELOCO_LIFETIMEBOUND { return path_; }
  const reloco::array<char, PATH_MAX> &path() const && = delete;

private:
  /// False, and no path, when the directory is empty: that keeps no files.
  [[nodiscard]] bool directory(const reloco::array<char, 64> &path) noexcept {
    for (std::size_t index = 0; index < path.size() && path[index] != '\0'; ++index) {
      put(path[index]);
    }
    ok_ = length_ != 0U;
    return ok_;
  }
  void name(reloco::string_view of) noexcept {
    for (std::size_t index = 0; index < of.size() && index < 48U; ++index) {
      const char c = of[index];
      const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                         c == '-' || c == '_';
      put(plain ? c : '_');
    }
  }
  void finish(bool temporary) noexcept {
    if (temporary) {
      put('.');
      long pid = 0;
      RELOCO_UNSAFE("getpid takes no arguments") { pid = linux_syscall(__NR_getpid); }
      hex(std::uint64_t{std::bit_cast<unsigned long>(pid)}, 8);
    }
    put('\0');
  }
  void put(char c) noexcept {
    if (length_ + 1U >= path_.size()) {
      ok_ = false;
      return;
    }
    path_[length_] = c;
    ++length_;
  }
  void text(reloco::string_view part) noexcept {
    for (const char c : part) {
      put(c);
    }
  }
  void hex(std::uint64_t value, unsigned digits) noexcept {
    for (unsigned digit = digits; digit > 0U; --digit) {
      constexpr reloco::string_view hex_digits = "0123456789abcdef";
      put(hex_digits[(value >> ((digit - 1U) * 4U)) & 0xfU]);
    }
  }

  reloco::array<char, PATH_MAX> path_{};
  std::size_t length_ = 0;
  bool ok_ = true;
};

/// Maps the identical pages of shared RELRO file `fd` (`range.size` bytes) over `range`.
RELOCO_UNSAFE("callers pass a readable mapped range, whole pages, that nothing writes meanwhile")
void attach_identical_pages(int fd, address_range range, std::size_t page) noexcept {
  RELOCO_UNSAFE("callers pass a readable mapped range, whole pages, that nothing writes meanwhile") {
    const long copy = sys_mmap(0, range.size, PROT_READ, MAP_SHARED, fd, 0);
    if (failed(copy)) {
      return;
    }
    reloco::span<const unsigned char> shared;
    reloco::span<const unsigned char> own;
    RELOCO_UNSAFE(
        "copy is the file just mapped readable and range the caller's readable range, range.size bytes each") {
      shared = reloco::span<const unsigned char>(std::bit_cast<const unsigned char *>(copy), range.size);
      own = reloco::span<const unsigned char>(std::bit_cast<const unsigned char *>(range.base), range.size);
    }
    for (std::size_t offset = 0; offset < range.size; offset += page) {
      const auto theirs = shared.try_subspan(offset, page);
      const auto ours = own.try_subspan(offset, page);
      if (theirs.has_value() && ours.has_value() && theirs->equals(*ours)) {
        // Read-only and private: the page cache's page, which the file's owner (this user) alone could change.
        static_cast<void>(sys_mmap(range.base + offset, page, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, offset));
      }
    }
    sys_munmap(static_cast<unsigned long>(copy), range.size);
  }
}

[[nodiscard]] long sys_open_path(const reloco::array<char, PATH_MAX> &path, long flags, long mode) noexcept {
  RELOCO_UNSAFE("the kernel reads a path of at most PATH_MAX bytes, the size of path") {
    return sys_openat(path.data(), flags, mode);
  }
}

void sys_publish(const reloco::array<char, PATH_MAX> &temporary, const reloco::array<char, PATH_MAX> &path,
                 bool written) noexcept {
  RELOCO_UNSAFE("the kernel reads paths of at most PATH_MAX bytes, the size of temporary and path") {
    if (written) {
      static_cast<void>(linux_syscall(__NR_linkat, AT_FDCWD, std::bit_cast<long>(temporary.data()), AT_FDCWD,
                                      std::bit_cast<long>(path.data()), 0));
    }
    static_cast<void>(linux_syscall(__NR_unlinkat, AT_FDCWD, std::bit_cast<long>(temporary.data()), 0));
  }
}

/// Whether `fd` is a plain file of @p size bytes that this user wrote, and nobody else can.
[[nodiscard]] bool own_file(int fd, std::size_t size) noexcept {
  unsigned long user = 0;
  RELOCO_UNSAFE("geteuid takes no arguments") {
#if defined(__NR_geteuid32)
    user = std::bit_cast<unsigned long>(linux_syscall(__NR_geteuid32));
#else
    user = std::bit_cast<unsigned long>(linux_syscall(__NR_geteuid));
#endif
  }
  auto status = sys_statx(fd);
  return status.has_value() && (status->stx_mode & file_type_mask) == regular_file && status->stx_uid == user &&
         (status->stx_mode & group_or_other_write) == 0U && status->stx_size == size;
}

/// Writes `range` to the new file `fd`.
RELOCO_UNSAFE("callers pass a readable mapped range")
[[nodiscard]] bool write_all(int fd, address_range range) noexcept {
  RELOCO_UNSAFE("callers pass a readable mapped range") {
    std::size_t done = 0;
    while (done < range.size) {
      // The kernel reads the bytes past `done`, within the caller's range.
      const long written = sys_write(fd, std::bit_cast<const void *>(range.base + done), range.size - done);
      if (written <= 0) {
        return false;
      }
      done += static_cast<std::size_t>(written);
    }
    return true;
  }
}

} // namespace

reloco::result<bool> traits::try_attach_shared_relro(reloco::value_ref<const context_type> ctx, const relro_key &key,
                                                     address_range range) noexcept {
  RELOCO_UNSAFE("callers pass whole, mapped pages they own, which nothing else changes meanwhile") {
    const std::size_t page = ctx->page_size;
    if ((range.base & (page - 1U)) != 0U || (range.size & (page - 1U)) != 0U || range.size == 0U) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const kept_file_path path(*ctx, key, range.size, false);
    if (!path.ok()) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    const long opened = sys_open_path(path.path(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0);
    if (opened == -ENOENT) {
      return false;
    }
    const int fd = RELOCO_TRY(reloco::try_from<int>(RELOCO_TRY(checked(opened))));
    if (own_file(fd, range.size)) {
      attach_identical_pages(fd, range, page);
    }
  sys_close(fd);
  return true; // a copy exists, whether or not it was usable: it is not published again
  }
}

reloco::result<void> traits::try_publish_shared_relro(reloco::value_ref<const context_type> ctx, const relro_key &key,
                                                      address_range range) noexcept {
  RELOCO_UNSAFE("callers pass whole, mapped pages they own, which nothing changes meanwhile") {
    const kept_file_path path(*ctx, key, range.size, false);
    const kept_file_path temporary(*ctx, key, range.size, true);
    if (!path.ok() || !temporary.ok()) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    const int fd = RELOCO_TRY(reloco::try_from<int>(RELOCO_TRY(
        checked(sys_open_path(temporary.path(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0444)))));
    const bool written = write_all(fd, range);
    sys_close(fd);
    // Published whole or not at all: link fails if another process published first, which is as good.
    sys_publish(temporary.path(), path.path(), written);
    return written ? reloco::result<void>() : reloco::unexpected(reloco::error::io_error);
  }
}

reloco::result<void> traits::try_read_bindings(reloco::value_ref<const context_type> ctx, const binding_key &key,
                                               reloco::span<std::byte> out) noexcept {
  const kept_file_path path(*ctx, key, false);
  if (!path.ok()) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  const long opened = sys_open_path(path.path(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0);
  if (opened == -ENOENT) {
    return reloco::unexpected(reloco::error::not_found);
  }
  const file_type file{.fd = RELOCO_TRY(reloco::try_from<int>(RELOCO_TRY(checked(opened))))};
  auto read = own_file(file.fd, out.size())
                  ? try_read(ctx, file, 0, out)
                  : reloco::result<std::size_t>(reloco::unexpected(reloco::error::security_violation));
  sys_close(file.fd);
  return RELOCO_TRY(read) == out.size() ? reloco::result<void>() : reloco::unexpected(reloco::error::io_error);
}

reloco::result<void> traits::try_write_bindings(reloco::value_ref<const context_type> ctx, const binding_key &key,
                                                reloco::span<const std::byte> data) noexcept {
  const kept_file_path path(*ctx, key, false);
  const kept_file_path temporary(*ctx, key, true);
  if (!path.ok() || !temporary.ok()) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  const int fd = RELOCO_TRY(reloco::try_from<int>(RELOCO_TRY(
      checked(sys_open_path(temporary.path(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0444)))));
  bool written = false;
  RELOCO_UNSAFE("data is a span of readable bytes, borrowed for the call") {
    written = write_all(fd, {.base = std::bit_cast<unsigned long>(data.data()), .size = data.size()});
  }
  sys_close(fd);
  sys_publish(temporary.path(), path.path(), written); // whole or not at all, and the first one stays
  return written ? reloco::result<void>() : reloco::unexpected(reloco::error::io_error);
}

std::size_t traits::preloaded_image_count(reloco::value_ref<const context_type> ctx) noexcept {
  return ctx->preloaded_count;
}

reloco::result<preloaded_image> traits::try_preloaded_image(reloco::value_ref<const context_type> ctx,
                                                            std::size_t index) noexcept {
  if (index >= ctx->preloaded_count) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  return ctx->preloaded[index];
}

std::size_t traits::page_size(reloco::value_ref<const context_type> ctx) noexcept { return ctx->page_size; }

namespace {

/// Labels an anonymous range `[anon:name]` in /proc/PID/maps. Best effort: a name is only a label, and kernels
/// without `CONFIG_ANON_VMA_NAME` refuse it. Characters the kernel rejects become '_'.
void name_anonymous(address_range range, reloco::string_view name) noexcept {
  if (name.empty()) {
    return;
  }
  constexpr std::size_t limit = traits::region_name_length;
  reloco::array<char, limit + 1U> terminated{};
  const std::size_t length = name.size() < limit ? name.size() : limit;
  for (std::size_t index = 0; index < length; ++index) {
    const char c = name[index];
    const bool printable = c >= ' ' && c <= '~';
    terminated[index] = printable && c != '\\' && c != '`' && c != '$' && c != '[' && c != ']' ? c : '_';
  }
  RELOCO_UNSAFE("terminated is a NUL-terminated buffer that outlives the call, and the kernel only reads it") {
    static_cast<void>(sys_name_anonymous(range, terminated.data()));
  }
}

} // namespace

namespace {

/// `size` bytes of anonymous memory with access `prot`, starting at a multiple of `alignment`.
reloco::result<address_range> try_map_aligned(std::size_t page, std::size_t size,
                                                               std::size_t alignment, int prot) noexcept {
  if (size == 0U || !is_power_of_two(alignment)) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  const std::size_t effective_alignment = alignment < page ? page : alignment;
  const std::size_t length = RELOCO_TRY(try_align_up(size, page));
  // Over-map by the alignment slack, then trim both ends so the kept range starts aligned.
  const std::size_t slack = RELOCO_TRY(reloco::checked_sub(effective_alignment, page));
  const std::size_t mapped = RELOCO_TRY(reloco::checked_add(length, slack));
  const unsigned long raw = RELOCO_TRY(sys_mmap_anonymous(mapped, prot));

  const unsigned long base = RELOCO_TRY(try_align_up(raw, effective_alignment));
  const std::size_t head = RELOCO_TRY(reloco::checked_sub(base, raw));
  const std::size_t tail = RELOCO_TRY(reloco::checked_sub(slack, head));
  const unsigned long end = RELOCO_TRY(reloco::checked_add(base, static_cast<unsigned long>(length)));
  RELOCO_UNSAFE("the head and tail of the over-map just made, which nothing else holds; the kept range lies between") {
    sys_munmap(raw, head);
    sys_munmap(end, tail);
  }
  return address_range{.base = base, .size = length};
}

} // namespace

reloco::result<address_range> traits::try_allocate(reloco::value_ref<const context_type> ctx, std::size_t size,
                                                   std::size_t alignment, memory_protection protection,
                                                   reloco::string_view name) noexcept {
  const address_range range = RELOCO_TRY(try_map_aligned(ctx->page_size, size, alignment, to_prot(protection)));
  name_anonymous(range, name);
  return range;
}

void traits::release(reloco::value_ref<const context_type> ctx, address_range range) noexcept {
  RELOCO_UNSAFE("callers pass memory try_allocate returned, which nothing uses afterwards") {
    static_cast<void>(ctx); // Unmapping needs no backend state.
    sys_munmap(range.base, range.size);
  }
}

reloco::result<address_range> traits::try_reserve(reloco::value_ref<const context_type> ctx, std::size_t size,
                                                  std::size_t alignment) noexcept {
  return try_map_aligned(ctx->page_size, size, alignment, PROT_NONE);
}

reloco::result<void> traits::try_allocate_at(reloco::value_ref<const context_type> ctx, address_range range,
                                             memory_protection protection, reloco::string_view name) noexcept {
  RELOCO_UNSAFE("callers pass whole pages of a reservation they own, which nothing reaches through a reference") {
    const std::size_t mask = ctx->page_size - 1U;
    if (range.size == 0U || (range.base & mask) != 0U || (range.size & mask) != 0U) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    RELOCO_RETURN_IF_ERROR(sys_mmap_anonymous_fixed(range, to_prot(protection)));
    name_anonymous(range, name);
    return {};
  }
}

void traits::unreserve(reloco::value_ref<const context_type> ctx, address_range range) noexcept {
  RELOCO_UNSAFE("callers pass a reservation they own, which nothing uses afterwards") {
    static_cast<void>(ctx); // One munmap drops the reservation and everything mapped in it.
    sys_munmap(range.base, range.size);
  }
}

reloco::result<void> traits::try_protect(reloco::value_ref<const context_type> ctx, address_range range,
                                         memory_protection protection) noexcept {
  RELOCO_UNSAFE("callers pass whole pages they own, which nothing reaches through a reference") {
    static_cast<void>(ctx); // The protection change needs no backend state.
    return sys_mprotect(range, to_prot(protection));
  }
}

#if !defined(__riscv)
namespace {

/** @brief `membarrier` with one of the commands of <linux/membarrier.h>. */
[[nodiscard]] reloco::result<void> sys_membarrier(long command) noexcept {
  RELOCO_UNSAFE("membarrier reads and writes no memory of the program") {
    const long result = linux_sys::linux_syscall(__NR_membarrier, command, 0, 0);
    return linux_sys::failed(result) ? reloco::result<void>(reloco::unexpected(linux_sys::error_of(result)))
                                     : reloco::result<void>();
  }
}
constexpr long membarrier_sync_core = 1L << 5U;          // MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE
constexpr long membarrier_register_sync_core = 1L << 6U; // ..._REGISTER_PRIVATE_EXPEDITED_SYNC_CORE

} // namespace
#endif

reloco::result<unsigned long> traits::try_open_code(reloco::value_ref<const context_type> ctx,
                                                    address_range range) noexcept {
#if !defined(__riscv)
  // Before anything changes: without it the other threads could not be told.
  RELOCO_TRY(sys_membarrier(membarrier_register_sync_core));
#endif
  RELOCO_UNSAFE("this function's contract: the pages are code, and stay readable and executable") {
    RELOCO_TRY(try_protect(ctx, range, {.read = true, .write = true, .execute = true}));
  }
  return range.base;
}

void traits::close_code(reloco::value_ref<const context_type> ctx, address_range range, unsigned long view) noexcept {
  static_cast<void>(view); // the pages themselves
  RELOCO_UNSAFE("this function's contract: the pages are code that nobody writes anymore") {
    // Lifting the write permission of mapped pages does not fail; if it did, the code would still be right.
    static_cast<void>(try_protect(ctx, range, {.read = true, .write = false, .execute = true}));
  }
}

reloco::result<void> traits::synchronize_code(reloco::value_ref<const context_type> ctx, address_range range) noexcept {
  static_cast<void>(ctx); // The process is the one that runs this.
  RELOCO_UNSAFE("cache maintenance of mapped code changes nothing that the program can see but the code") {
#if defined(__riscv)
    // Without the flag for only this thread, all of them run fence.i before they go on.
    const long result = linux_sys::linux_syscall(__NR_riscv_flush_icache, std::bit_cast<long>(range.base),
                                                 std::bit_cast<long>(range.base + range.size), 0);
    if (linux_sys::failed(result)) {
      return reloco::unexpected(linux_sys::error_of(result));
    }
    return {};
#else
#if defined(__aarch64__)
    unsigned long types = 0;
    __asm__("mrs %0, ctr_el0" : "=r"(types));
    const unsigned long data_line = 4UL << (types >> 16U & 0xFU);
    const unsigned long code_line = 4UL << (types & 0xFU);
    for (unsigned long at = range.base / data_line * data_line; at < range.base + range.size; at += data_line) {
      __asm__ volatile("dc cvau, %0" : : "r"(at) : "memory");
    }
    __asm__ volatile("dsb ish" : : : "memory");
    for (unsigned long at = range.base / code_line * code_line; at < range.base + range.size; at += code_line) {
      __asm__ volatile("ic ivau, %0" : : "r"(at) : "memory");
    }
    __asm__ volatile("dsb ish\n\tisb" : : : "memory");
#elif defined(__arm__)
    const long result = linux_sys::linux_syscall(0x0F0002 /* __ARM_NR_cacheflush */, std::bit_cast<long>(range.base),
                                                 std::bit_cast<long>(range.base + range.size), 0);
    if (linux_sys::failed(result)) {
      return reloco::unexpected(linux_sys::error_of(result));
    }
#else
    static_cast<void>(range); // x86 keeps its instruction caches up to date.
#endif
    return sys_membarrier(membarrier_sync_core);
#endif
  }
}

reloco::result<traits::file_type> traits::try_open(reloco::value_ref<const context_type> ctx,
                                                   reloco::string_view path) noexcept {
  static_cast<void>(ctx); // Opening a file needs no backend state.
  if (path.empty() || path.size() > max_path_length) {
    return reloco::unexpected(reloco::error::name_too_long);
  }
  reloco::array<char, PATH_MAX> terminated{};
  for (std::size_t index = 0; index < path.size(); ++index) {
    const char c = path[index];
    if (c == '\0') {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    terminated[index] = c;
  }
  const int fd = RELOCO_TRY(sys_open(terminated));
  return file_type{.fd = fd};
}

reloco::result<std::uint64_t> traits::try_file_size(reloco::value_ref<const context_type> ctx,
                                                    file_type file) noexcept {
  static_cast<void>(ctx); // fstat needs no backend state.
  return sys_file_size(file.fd);
}

reloco::result<std::size_t> traits::try_read(reloco::value_ref<const context_type> ctx, file_type file,
                                             std::uint64_t offset, reloco::span<std::byte> out) noexcept {
  static_cast<void>(ctx); // pread needs no backend state.
  if (out.empty()) {
    return std::size_t{0};
  }
  return sys_pread(file.fd, out, offset);
}

void traits::close(reloco::value_ref<const context_type> ctx, file_type file) noexcept {
  static_cast<void>(ctx); // close needs no backend state.
  // A read-only descriptor has no buffered data to lose, so a failed close needs no handling.
  sys_close(file.fd);
}

reloco::result<void> traits::try_map_file(reloco::value_ref<const context_type> ctx, file_type file,
                                          std::uint64_t offset, address_range range, memory_protection protection,
                                          reloco::string_view name) noexcept {
  RELOCO_UNSAFE("callers pass whole pages of a reservation they own, which nothing reaches through a reference") {
    static_cast<void>(name); // Linux lists file mappings by their file; only anonymous memory takes a name.
    const std::size_t page = ctx->page_size;
    const std::size_t mask = page - 1U;
    if ((offset & mask) != 0U || (range.base & mask) != 0U) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    return sys_mmap_file(file.fd, offset, range, to_prot(protection));
  }
}

reloco::result<void> traits::try_set_thread_pointer(reloco::value_ref<const context_type> ctx,
                                                    unsigned long address) noexcept {
  RELOCO_UNSAFE("callers pass a thread control block set up for this thread, which outlives it") {
    static_cast<void>(ctx); // Installing the thread pointer needs no backend state.
    return sys_set_thread_pointer(address);
  }
}

void traits::debug_write(reloco::value_ref<const context_type> ctx, reloco::string_view text) noexcept {
  static_cast<void>(ctx); // Writing to standard error needs no backend state.
  reloco::string_view rest = text;
  while (!rest.empty()) {
    const auto written = sys_write_stderr(rest);
    if (!written.has_value() || *written == 0U) {
      return; // Diagnostics are best effort: drop the rest rather than fail the caller.
    }
    auto tail = rest.try_substr(*written);
    if (!tail.has_value()) {
      return;
    }
    rest = *tail;
  }
}

void traits::terminate(reloco::value_ref<const context_type> ctx, int status) noexcept {
  static_cast<void>(ctx); // exit_group needs no backend state.
  sys_exit_group(status);
}

namespace {

/// Bit of `signal` (1 to 64) in the kernel's signal set; only called with the standard signal constants.
[[nodiscard]] constexpr std::uint64_t signal_bit(int signal) noexcept {
  const auto index = reloco::try_from<std::uint8_t>(signal - 1);
  return index.has_value() && *index < 64U ? std::uint64_t{1} << *index : 0U;
}

/// Every signal except those raised synchronously by the faulting instruction, which must stay deliverable.
constexpr std::uint64_t asynchronous_signals =
    ~(signal_bit(signal_ill) | signal_bit(signal_trap) | signal_bit(signal_bus) | signal_bit(signal_fpe) |
      signal_bit(signal_segv) | signal_bit(signal_sys));

} // namespace

void traits::wait(reloco::value_ref<const context_type> ctx, const wait_word &word, std::uint32_t expected) noexcept {
  static_cast<void>(ctx); // Futexes need no backend state.
  sys_futex(word, FUTEX_WAIT_PRIVATE, expected);
}

void traits::wake_one(reloco::value_ref<const context_type> ctx, const wait_word &word) noexcept {
  static_cast<void>(ctx);
  sys_futex(word, FUTEX_WAKE_PRIVATE, 1U);
}

void traits::wake_all(reloco::value_ref<const context_type> ctx, const wait_word &word) noexcept {
  static_cast<void>(ctx);
  sys_futex(word, FUTEX_WAKE_PRIVATE, 0x7fffffffU); // INT_MAX: every waiter
}

unsigned long traits::current_thread(reloco::value_ref<const context_type> ctx) noexcept {
  static_cast<void>(ctx);
  return sys_gettid();
}

traits::signal_mask_type traits::block_signals(reloco::value_ref<const context_type> ctx) noexcept {
  static_cast<void>(ctx);
  return signal_mask_type{.bits = sys_sigprocmask(signal_block, asynchronous_signals)};
}

void traits::restore_signals(reloco::value_ref<const context_type> ctx, signal_mask_type saved) noexcept {
  static_cast<void>(ctx);
  static_cast<void>(sys_sigprocmask(signal_setmask, saved.bits));
}

} // namespace microlinker::os
