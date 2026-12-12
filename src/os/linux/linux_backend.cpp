// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/os/linux.hpp>

#include <reloco/array.hpp>
#include <reloco/convert.hpp>
#include <reloco/error_errno.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <bit>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>

#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__x86_64__)
#include <asm/prctl.h>
#elif defined(__arm__)
#include <asm/unistd.h>
#endif
#if defined(__i386__)
#include <asm/ldt.h> // struct user_desc, for set_thread_area
#endif

namespace microlinker::os {
namespace {

using traits = os_backend_traits<linux_backend_tag>;

/// Longest path `try_open` accepts, excluding the terminating NUL.
inline constexpr std::size_t max_path_length = PATH_MAX - 1;

[[nodiscard]] reloco::error last_error() noexcept { return reloco::from_errno(errno); }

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
RELOCO_SAFE_MATH [[nodiscard]] reloco::result<unsigned long> try_align_up(unsigned long value,
                                                                          unsigned long alignment) noexcept {
  const unsigned long mask = RELOCO_TRY(reloco::checked_sub(alignment, 1UL));
  const unsigned long bumped = RELOCO_TRY(reloco::checked_add(value, mask));
  return bumped & ~mask;
}

// The functions below are the boundary to the C system call wrappers, which take and return raw pointers
// (CODING_STANDARDS 6.8 allows raw pointers at an extern "C" boundary). Each one converts between integer
// addresses and pointers right at the call and does nothing else with the pointer.
RELOCO_BEGIN_UNSAFE_CODE

/// Anonymous memory anywhere; `PROT_NONE` with `MAP_NORESERVE` is a reservation.
[[nodiscard]] reloco::result<unsigned long> sys_mmap_anonymous(std::size_t size, int prot) noexcept {
  const int flags = MAP_PRIVATE | MAP_ANONYMOUS | (prot == PROT_NONE ? MAP_NORESERVE : 0);
  void *const address = ::mmap(nullptr, size, prot, flags, -1, 0);
  if (address == MAP_FAILED) {
    return reloco::unexpected(last_error());
  }
  return std::bit_cast<unsigned long>(address);
}

/// Anonymous memory at exactly `range`, replacing what was there (the reservation's `PROT_NONE` pages).
[[nodiscard]] reloco::result<void> sys_mmap_anonymous_fixed(address_range range, int prot) noexcept {
  void *const address =
      ::mmap(std::bit_cast<void *>(range.base), range.size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (address == MAP_FAILED) {
    return reloco::unexpected(last_error());
  }
  return {};
}

/// `PR_SET_VMA_ANON_NAME` (Linux 5.17 with `CONFIG_ANON_VMA_NAME`); `name` is NUL-terminated.
[[nodiscard]] reloco::result<void> sys_name_anonymous(address_range range, const char *name) noexcept {
  if (::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, range.base, range.size, name) != 0) {
    return reloco::unexpected(last_error());
  }
  return {};
}

void sys_munmap(unsigned long base, std::size_t size) noexcept {
  if (size != 0U) {
    // munmap fails only for arguments the callers already validated; nothing useful can be done about it.
    static_cast<void>(::munmap(std::bit_cast<void *>(base), size));
  }
}

[[nodiscard]] reloco::result<void> sys_mprotect(address_range range, int prot) noexcept {
  if (::mprotect(std::bit_cast<void *>(range.base), range.size, prot) != 0) {
    return reloco::unexpected(last_error());
  }
  return {};
}

[[nodiscard]] reloco::result<void> sys_mmap_file(int fd, off_t offset, address_range range, int prot) noexcept {
  void *const address =
      ::mmap(std::bit_cast<void *>(range.base), range.size, prot, MAP_PRIVATE | MAP_FIXED, fd, offset);
  if (address == MAP_FAILED) {
    return reloco::unexpected(last_error());
  }
  return {};
}

[[nodiscard]] reloco::result<int> sys_open(const reloco::array<char, PATH_MAX> &path) noexcept {
  for (;;) {
    const int fd = ::open(path.data(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      return fd;
    }
    if (errno != EINTR) {
      return reloco::unexpected(last_error());
    }
  }
}

[[nodiscard]] reloco::result<std::size_t> sys_pread(int fd, reloco::span<std::byte> out, off_t offset) noexcept {
  for (;;) {
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    const ssize_t count = ::pread(fd, out.unsafe_data(), out.size(), offset);
    RELOCO_END_UNSAFE_BUFFER_USAGE
    if (count >= 0) {
      return reloco::try_from<std::size_t>(count);
    }
    if (errno != EINTR) {
      return reloco::unexpected(last_error());
    }
  }
}

[[nodiscard]] reloco::result<std::uint64_t> sys_file_size(int fd) noexcept {
  struct stat info {};
  if (::fstat(fd, &info) != 0) {
    return reloco::unexpected(last_error());
  }
  return reloco::try_from<std::uint64_t>(info.st_size);
}

[[nodiscard]] reloco::result<std::size_t> sys_write_stderr(reloco::string_view text) noexcept {
  for (;;) {
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    const ssize_t count = ::write(STDERR_FILENO, text.unsafe_data(), text.size());
    RELOCO_END_UNSAFE_BUFFER_USAGE
    if (count >= 0) {
      return reloco::try_from<std::size_t>(count);
    }
    if (errno != EINTR) {
      return reloco::unexpected(last_error());
    }
  }
}

[[nodiscard]] reloco::result<void> sys_set_thread_pointer(unsigned long address) noexcept {
#if defined(__x86_64__)
  if (::syscall(SYS_arch_prctl, ARCH_SET_FS, address) != 0) {
    return reloco::unexpected(last_error());
  }
  return {};
#elif defined(__aarch64__)
  __asm__ volatile("msr tpidr_el0, %0" : : "r"(address) : "memory");
  return {};
#elif defined(__riscv)
  __asm__ volatile("mv tp, %0" : : "r"(address) : "memory");
  return {};
#elif defined(__arm__)
  if (::syscall(__ARM_NR_set_tls, address) != 0) {
    return reloco::unexpected(last_error());
  }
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
  if (::syscall(SYS_set_thread_area, &desc) != 0) {
    if (!reuse) {
      return reloco::unexpected(last_error());
    }
    desc.entry_number = pick_free; // %gs held something set_thread_area does not manage
    if (::syscall(SYS_set_thread_area, &desc) != 0) {
      return reloco::unexpected(last_error());
    }
  }
  selector = (desc.entry_number << 3U) | 3U; // GDT, requested privilege level 3
  __asm__ volatile("movl %0, %%gs" : : "r"(selector) : "memory");
  return {};
#else
#error "sys_set_thread_pointer: unsupported architecture"
#endif
}

/// Longest `AT_EXECFN` the backend reads; a missing terminator cannot make it run away.
constexpr std::size_t max_execfn_length = PATH_MAX;

// AT_EXECFN points at a NUL-terminated string the kernel placed on the initial stack, alive for the whole
// process; measured once here (bounded) and kept as a string view in the context.
[[nodiscard]] reloco::string_view execfn_path() noexcept {
  const unsigned long address = ::getauxval(AT_EXECFN);
  if (address == 0U) {
    return {};
  }
  const char *const text = std::bit_cast<const char *>(static_cast<unsigned long>(address));
  std::size_t length = 0;
  RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
  while (length < max_execfn_length && text[length] != '\0') {
    ++length;
  }
  return reloco::string_view(reloco::span<const char>(text, length));
  RELOCO_END_UNSAFE_BUFFER_USAGE
}

void sys_futex(const wait_word &word, int operation, std::uint32_t value) noexcept {
  // Errors are not interesting: EAGAIN (the word already changed) and EINTR are both "re-check the word".
  static_cast<void>(::syscall(SYS_futex, &word, operation, value, nullptr, nullptr, 0));
}

[[nodiscard]] std::uint64_t sys_sigprocmask(int how, std::uint64_t set) noexcept {
  std::uint64_t old = 0;
  // The kernel's sigset is 64 bits on every supported architecture; the call cannot fail with valid arguments.
  static_cast<void>(::syscall(SYS_rt_sigprocmask, how, &set, &old, sizeof(set)));
  return old;
}

[[nodiscard]] unsigned long sys_gettid() noexcept {
  return static_cast<unsigned long>(::syscall(SYS_gettid));
}

[[noreturn]] void sys_exit_group(int status) noexcept {
  for (;;) {
    static_cast<void>(::syscall(SYS_exit_group, status));
  }
}

RELOCO_END_UNSAFE_CODE

} // namespace

reloco::result<traits::context_type> traits::try_create_context() noexcept {
  const unsigned long page = ::getauxval(AT_PAGESZ);
  if (page == 0U) {
    return reloco::unexpected(reloco::error::not_found);
  }
  context_type context{};
  context.page_size = RELOCO_TRY(reloco::try_from<std::size_t>(page));
  context.cpu = cpu_features{.hwcap = ::getauxval(AT_HWCAP), .hwcap2 = ::getauxval(AT_HWCAP2)};
  if (!is_power_of_two(context.page_size)) {
    return reloco::unexpected(reloco::error::invalid_state);
  }

  const unsigned long phdr = ::getauxval(AT_PHDR);
  if (phdr != 0U) {
    context.preloaded[context.preloaded_count] = preloaded_image{
        .role = image_role::main_executable,
        .phdr = phdr,
        .phnum = RELOCO_TRY(reloco::try_from<std::size_t>(::getauxval(AT_PHNUM))),
        .entry = ::getauxval(AT_ENTRY),
        .path = execfn_path(),
    };
    ++context.preloaded_count;
  }
  const unsigned long loader_base = ::getauxval(AT_BASE);
  if (loader_base != 0U) {
    context.preloaded[context.preloaded_count] = preloaded_image{.role = image_role::loader, .header = loader_base};
    ++context.preloaded_count;
  }
  const unsigned long vdso = ::getauxval(AT_SYSINFO_EHDR);
  if (vdso != 0U) {
    // The vDSO is linked to run where the kernel maps it; it has no relocations to apply.
    context.preloaded[context.preloaded_count] =
        preloaded_image{.role = image_role::vdso, .header = vdso, .relocated = true, .path = "linux-vdso.so.1"};
    ++context.preloaded_count;
  }
  return context;
}

cpu_features traits::query_cpu_features(reloco::value_ref<const context_type> ctx) noexcept { return ctx->cpu; }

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
  RELOCO_BEGIN_UNSAFE_CODE
  static_cast<void>(sys_name_anonymous(range, terminated.data()));
  RELOCO_END_UNSAFE_CODE
}

} // namespace

namespace {

/// `size` bytes of anonymous memory with access `prot`, starting at a multiple of `alignment`.
RELOCO_SAFE_MATH reloco::result<address_range> try_map_aligned(std::size_t page, std::size_t size,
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
  sys_munmap(raw, head);
  sys_munmap(RELOCO_TRY(reloco::checked_add(base, static_cast<unsigned long>(length))), tail);
  return address_range{.base = base, .size = length};
}

} // namespace

reloco::result<address_range> traits::try_allocate(reloco::value_ref<context_type> ctx, std::size_t size,
                                                   std::size_t alignment, memory_protection protection,
                                                   reloco::string_view name) noexcept {
  const address_range range = RELOCO_TRY(try_map_aligned(ctx->page_size, size, alignment, to_prot(protection)));
  name_anonymous(range, name);
  return range;
}

void traits::release(reloco::value_ref<context_type> ctx, address_range range) noexcept {
  static_cast<void>(ctx); // Unmapping needs no backend state.
  sys_munmap(range.base, range.size);
}

reloco::result<address_range> traits::try_reserve(reloco::value_ref<context_type> ctx, std::size_t size,
                                                  std::size_t alignment) noexcept {
  return try_map_aligned(ctx->page_size, size, alignment, PROT_NONE);
}

reloco::result<void> traits::try_allocate_at(reloco::value_ref<context_type> ctx, address_range range,
                                             memory_protection protection, reloco::string_view name) noexcept {
  const std::size_t mask = ctx->page_size - 1U;
  if (range.size == 0U || (range.base & mask) != 0U || (range.size & mask) != 0U) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  RELOCO_RETURN_IF_ERROR(sys_mmap_anonymous_fixed(range, to_prot(protection)));
  name_anonymous(range, name);
  return {};
}

void traits::unreserve(reloco::value_ref<context_type> ctx, address_range range) noexcept {
  static_cast<void>(ctx); // One munmap drops the reservation and everything mapped in it.
  sys_munmap(range.base, range.size);
}

reloco::result<void> traits::try_protect(reloco::value_ref<context_type> ctx, address_range range,
                                         memory_protection protection) noexcept {
  static_cast<void>(ctx); // The protection change needs no backend state.
  return sys_mprotect(range, to_prot(protection));
}

reloco::result<traits::file_type> traits::try_open(reloco::value_ref<context_type> ctx,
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

reloco::result<std::uint64_t> traits::try_file_size(reloco::value_ref<context_type> ctx, file_type file) noexcept {
  static_cast<void>(ctx); // fstat needs no backend state.
  return sys_file_size(file.fd);
}

reloco::result<std::size_t> traits::try_read(reloco::value_ref<context_type> ctx, file_type file,
                                             std::uint64_t offset, reloco::span<std::byte> out) noexcept {
  static_cast<void>(ctx); // pread needs no backend state.
  if (out.empty()) {
    return std::size_t{0};
  }
  const off_t file_offset = RELOCO_TRY(reloco::try_from<off_t>(offset));
  return sys_pread(file.fd, out, file_offset);
}

void traits::close(reloco::value_ref<context_type> ctx, file_type file) noexcept {
  static_cast<void>(ctx); // close needs no backend state.
  // A read-only descriptor has no buffered data to lose, so a failed close needs no handling.
  static_cast<void>(::close(file.fd));
}

reloco::result<void> traits::try_map_file(reloco::value_ref<context_type> ctx, file_type file, std::uint64_t offset,
                                          address_range range, memory_protection protection,
                                          reloco::string_view name) noexcept {
  static_cast<void>(name); // Linux lists file mappings by their file; only anonymous memory takes a name.
  const std::size_t page = ctx->page_size;
  const std::size_t mask = page - 1U;
  if ((offset & mask) != 0U || (range.base & mask) != 0U) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  const off_t file_offset = RELOCO_TRY(reloco::try_from<off_t>(offset));
  return sys_mmap_file(file.fd, file_offset, range, to_prot(protection));
}

reloco::result<void> traits::try_set_thread_pointer(reloco::value_ref<context_type> ctx,
                                                    unsigned long address) noexcept {
  static_cast<void>(ctx); // Installing the thread pointer needs no backend state.
  return sys_set_thread_pointer(address);
}

void traits::debug_write(reloco::value_ref<context_type> ctx, reloco::string_view text) noexcept {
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

void traits::terminate(reloco::value_ref<context_type> ctx, int status) noexcept {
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
constexpr std::uint64_t asynchronous_signals = ~(signal_bit(SIGILL) | signal_bit(SIGTRAP) | signal_bit(SIGBUS) |
                                                 signal_bit(SIGFPE) | signal_bit(SIGSEGV) | signal_bit(SIGSYS));

} // namespace

void traits::wait(reloco::value_ref<context_type> ctx, const wait_word &word, std::uint32_t expected) noexcept {
  static_cast<void>(ctx); // Futexes need no backend state.
  sys_futex(word, FUTEX_WAIT_PRIVATE, expected);
}

void traits::wake_one(reloco::value_ref<context_type> ctx, const wait_word &word) noexcept {
  static_cast<void>(ctx);
  sys_futex(word, FUTEX_WAKE_PRIVATE, 1U);
}

void traits::wake_all(reloco::value_ref<context_type> ctx, const wait_word &word) noexcept {
  static_cast<void>(ctx);
  sys_futex(word, FUTEX_WAKE_PRIVATE, 0x7fffffffU); // INT_MAX: every waiter
}

unsigned long traits::current_thread(reloco::value_ref<const context_type> ctx) noexcept {
  static_cast<void>(ctx);
  return sys_gettid();
}

traits::signal_mask_type traits::block_signals(reloco::value_ref<context_type> ctx) noexcept {
  static_cast<void>(ctx);
  return signal_mask_type{.bits = sys_sigprocmask(SIG_BLOCK, asynchronous_signals)};
}

void traits::restore_signals(reloco::value_ref<context_type> ctx, signal_mask_type saved) noexcept {
  static_cast<void>(ctx);
  static_cast<void>(sys_sigprocmask(SIG_SETMASK, saved.bits));
}

} // namespace microlinker::os
