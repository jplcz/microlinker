// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file backend.hpp
 * @brief The contract between the loader and the operating system it runs on.
 *
 * The loader never calls the OS directly: every kernel abstraction it uses (address space, protections, files,
 * the thread pointer, diagnostics output, termination and the optional kernel hooks) goes through
 * `os_backend_traits<Tag>`. Code outside a backend must not issue system calls, use libc wrappers of them, or
 * write privileged/OS-owned registers. New kernel needs are added to this contract, not called directly.
 *
 * The contract follows following reloco's tag + `*_traits<Tag>` +
 * `context_type` provider pattern (reloco `docs/extending.md`, CODING_STANDARDS section 12):
 *
 * - an empty tag names the backend;
 * - `os_backend_traits<Tag>` declares `context_type` (the backend's state, held by value by its owner) and
 *   `file_type` (an open-file handle), and provides static operations;
 * - every operation takes the context shared, as `reloco::value_ref<const context_type>` (Rust's `&self`): the
 *   loader, its locks and its heap all hold it at once, from any thread, so the context is Sync and whatever it
 *   changes sits in an atomic or a lock (`ctx` and `cctx` below are the same type).
 *
 * Addresses are integers (`address_range`), not pointers: the backend may manage memory the loader cannot touch
 * directly yet, and a homebrew kernel may load images into another address space.
 *
 * The operations that act on a range the caller names (`release`, `try_allocate_at`, `unreserve`, `try_map_file`,
 * `try_protect`, the shared-RELRO pair) and `try_set_thread_pointer` are unsafe functions (RELOCO_UNSAFE), as
 * `munmap`, `mmap(MAP_FIXED)`, `mprotect` and `arch_prctl` are in Rust: the caller owns the range and nothing
 * reaches it through a reference. The loader goes through owners that check this (`rtld::image_pages`, the heap).
 *
 * Required operations (checked by the `os_backend` concept):
 *
 * | Operation | Purpose |
 * |---|---|
 * | `page_size(cctx) -> std::size_t` | Mapping granularity |
 * | `try_allocate(ctx, size, alignment, protection, name) -> result<address_range>` | New zeroed memory anywhere (Haiku
 * `create_area(B_ANY_ADDRESS)`, `mmap`) | | `release(ctx, range) -> void` | Free memory from `try_allocate` | |
 * `try_reserve(ctx, size, alignment) -> result<address_range>` | Keep an address range free for exact placements; no
 * memory, nothing accessible (Haiku `_kern_reserve_address_range`, `mmap(PROT_NONE)`) | | `try_allocate_at(ctx, range,
 * protection, name) -> result<void>` | New zeroed memory at exactly `range`, inside a reservation
 * (`create_area(B_EXACT_ADDRESS)`, `mmap(MAP_FIXED)`) | | `unreserve(ctx, range) -> void` | Give back a reservation
 * together with everything allocated or mapped inside it | | `try_open(ctx, path) -> result<file_type>` | Open an image
 * file by path | | `try_file_size(ctx, file) -> result<std::uint64_t>` | Size of an open file | | `try_read(ctx, file,
 * offset, out) -> result<std::size_t>` | Read up to `out.size()` bytes at `offset` | | `close(ctx, file) -> void` |
 * Close an open file | | `try_set_thread_pointer(ctx, address) -> result<void>` | Install the calling thread's TLS
 * thread pointer (a register write, `arch_prctl`, `set_thread_area`, ...) | | `debug_write(ctx, text) -> void` | Write
 * diagnostics text (a console, serial port or kernel log); may drop it | | `terminate(ctx, status) -> void` | End the
 * process after a fatal error; `[[noreturn]]` |
 *
 * Optional operations are detected at compile time. Omit one entirely rather than stubbing it to fail, so that
 * "unsupported" and "failed this time" stay distinguishable (CODING_STANDARDS 7.7):
 *
 * | Operation | Concept | Purpose |
 * |---|---|---|
 * | `try_map_file(ctx, file, offset, range, protection, name) -> result<void>` | `can_map_file` | Map file pages at
 * exactly `range`, inside a reservation, instead of copying (Haiku `_kern_map_file(B_EXACT_ADDRESS)`) | |
 * `try_protect(ctx, range, protection) -> result<void>` | `can_change_protection` | Change the access of memory already
 * allocated or mapped (`mprotect`, Haiku `_kern_set_memory_protection`) | | `try_register_image(ctx, info) ->
 * result<image_handle_type>` and `unregister_image(ctx, handle) -> void` | `can_register_images` | Tell the kernel
 * about a loaded image (as Haiku does) | | `preloaded_image_count(cctx) -> std::size_t` and `try_preloaded_image(cctx,
 * index) -> result<preloaded_image>` | `can_query_preloaded_images` | Images the kernel mapped before the loader ran:
 * the application, the loader itself, preloaded libraries, a vDSO | | `try_attach_shared_relro(ctx, key, range) ->
 * result<bool>` and `try_publish_shared_relro(ctx, key, range) -> result<void>` | `can_share_relro` | Reuse one
 * relocated copy of an image's RELRO pages across processes | | `try_read_bindings(ctx, key, out) -> result<void>` and
 * `try_write_bindings(ctx, key, data) -> result<void>` | `can_cache_bindings` | Keep symbol bindings from one start of
 * a program to the next | | `query_cpu_features(cctx) -> cpu_features` |
 * `can_query_cpu_features` | The CPU's capability bits (Linux `AT_HWCAP` / `AT_HWCAP2`), passed to IFUNC resolvers | |
 * `try_provide_library(ctx, name) -> result<provided_library<file_type, library_handle_type>>`, `release_library(ctx,
 * handle) -> void` and `library_service_forked(ctx, libraries) -> void` | `can_provide_libraries` | A service that
 * loads or fetches libraries on demand (over IPC, from the network, ...) instead of, or before, the file system | |
 * `try_file_identity(ctx, file) -> result<file_identity>` | `can_identify_files` | Which file an open file is (device
 * and inode), so one file reached by two names (symlinks, hard links) is loaded once | | `is_secure(cctx) -> bool` |
 * `can_query_security` | The process runs with more privilege than its invoker (setuid / setgid, Linux `AT_SECURE`):
 * the loader then trusts only system directories (secure mode) | | `static constexpr std::size_t namespace_limit` |
 * `can_isolate_namespaces` | Link-map namespaces (`dlmopen`): how many may exist at once, the base one included.
 * Without it, only the base namespace exists | | `try_open_code(ctx, range) -> result<unsigned long>`,
 * `close_code(ctx, range, view) -> void` and `synchronize_code(ctx, range) -> result<void>` | `can_patch_code` | Change
 * code that other threads or CPUs may be executing (`rtld::live_patcher`) |
 *
 * Memory is created with its access, as kernels that only have "create an area" and "map a file" calls (Haiku)
 * need. A reservation holds no memory: it only keeps a range free for one image's segments, and the only thing the
 * loader does with it is place memory at exact addresses inside it (`try_allocate_at`, `try_map_file`, the
 * `MAP_FIXED` / `B_EXACT_ADDRESS` equivalents) and give it back (`unreserve`). It never changes the access of the
 * reservation itself: `try_protect` applies only to memory placed in it. Changing access afterwards is optional
 * (`can_change_protection`). Without it, RELRO stays writable, objects with text relocations are refused, and an image
 * can be loaded only if every segment that is not writable is mapped from the file (`can_map_file`) and has no
 * zero-filled tail in its last file page.
 *
 * Region names: `try_allocate`, `try_allocate_at` and `try_map_file` take a `name` saying what the memory holds
 * (a library's file name and segment, the loader heap), for systems that name memory regions (Haiku areas, Linux
 * `[anon:...]` mappings). It is borrowed for the call and not NUL-terminated, at most `region_name_length<Tag>()`
 * characters, and a backend may ignore it. A backend states its kernel's limit as
 * `static constexpr std::size_t region_name_length` (characters, without a terminator: 31 on Haiku, whose
 * `B_OS_NAME_LENGTH` of 32 includes it); without it the loader keeps names to `default_region_name_length`.
 *
 * A complete, declarations-only archetype is `microlinker::os::archetype_backend_tag`
 * (`<microlinker/os/backend_archetype.hpp>`); `<microlinker/os/linux.hpp>` is a working backend.
 */

#include <microlinker/config.hpp>

#include <reloco/detail/assert.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/send_sync.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>

namespace microlinker::os {

/**
 * @brief The CPU capability bits IFUNC resolvers choose implementations by, in the kernel's encoding for the
 *        architecture (Linux and FreeBSD `AT_HWCAP` / `AT_HWCAP2`). Zero means "nothing beyond the baseline".
 */
struct cpu_features {
  unsigned long hwcap = 0;
  unsigned long hwcap2 = 0;
  /// RISC-V: address of a function with `__riscv_hwprobe`'s signature and result, which IFUNC resolvers get as
  /// their second argument (glibc's convention); 0 if the backend has none.
  unsigned long riscv_hwprobe = 0;
};

/** @brief The longest region name the loader passes to a backend that does not state its own limit. */
inline constexpr std::size_t default_region_name_length = 31;

/** @brief A range of addresses in the address space images are loaded into. */
struct address_range {
  unsigned long base = 0;
  std::size_t size = 0;
};

/** @brief Access permissions of a memory range. */
struct memory_protection {
  bool read = false;
  bool write = false;
  bool execute = false;
};

/** @brief What the loader tells a kernel about an image it loaded (see `can_register_images`). */
struct RELOCO_POINTER image_info {
  reloco::string_view path{};      ///< Path the image was opened from; borrowed for the call only.
  reloco::string_view soname{};    ///< `DT_SONAME`, empty if absent; borrowed for the call only.
  address_range mapping{};         ///< The whole reservation.
  unsigned long load_bias = 0;    ///< Added to every `p_vaddr` of the image.
  unsigned long dynamic = 0;      ///< Run-time address of `PT_DYNAMIC`, 0 if absent.
  unsigned long entry = 0;        ///< Run-time entry point, 0 if none.
  std::uint16_t machine = 0;       ///< `e_machine`.
};

/** @brief What a kernel-mapped image is to the process. */
enum class image_role : std::uint8_t {
  main_executable, ///< The application. The loader links it instead of opening it.
  loader,          ///< The dynamic loader's own image.
  library,         ///< A shared object the kernel mapped ahead of time.
  vdso,            ///< A kernel-provided shared object (Linux vDSO and the like).
};

/**
 * @brief An image the kernel mapped into the address space before the loader ran.
 *
 * Addresses are in the loader's own address space and readable. The loader takes such images as already mapped
 * (it reads their headers from memory and never maps them again) but still relocates and links them, unless the
 * kernel has done that too.
 *
 * At least one of `header` and `phdr` is non-zero. With only `phdr`, the load bias comes from the image's
 * `PT_PHDR` entry (`phdr - PT_PHDR.p_vaddr`), as for a Linux executable described by `AT_PHDR`.
 */
struct RELOCO_POINTER preloaded_image {
  image_role role = image_role::library;
  unsigned long header = 0; ///< Address of the ELF header, 0 if the kernel did not say.
  unsigned long phdr = 0;   ///< Address of the program header table, 0 to read it through `header`.
  std::size_t phnum = 0;     ///< Program header count (with `phdr`).
  unsigned long entry = 0;  ///< Run-time entry point, 0 if none or unknown.
  bool relocated = false;    ///< The kernel already applied the image's relocations.
  reloco::string_view path{}; ///< Path or name, empty if unknown; borrowed from the backend context.
};

/**
 * @brief Which file an open file is, independent of the name it was opened by (`can_identify_files`): symlinks,
 *        hard links and different spellings of one path give the same identity.
 *
 * Opaque to the loader, which only compares identities; a POSIX kernel reports the device and the inode. Both are
 * file-system numbers, 64-bit on every host (as `statx` reports them), not addresses.
 */
struct file_identity {
  std::uint64_t device = 0; ///< The file system (or volume) holding the file.
  std::uint64_t object = 0; ///< The file within it (inode, vnode, ...).

  [[nodiscard]] friend bool operator==(const file_identity &, const file_identity &) noexcept = default;
};

/**
 * @brief Identifies one relocated RELRO image for sharing (`can_share_relro`).
 *
 * Relocated RELRO contents are identical only for the same file at the same load address with the same
 * dependencies resolved to the same addresses, so the key covers all of them. `identity` is a content hash
 * (for example the GNU build ID) and `dependencies` a digest of the resolved dependency addresses; the loader
 * computes both.
 */
struct RELOCO_POINTER relro_key {
  reloco::string_view soname{};       ///< `DT_SONAME` or path; borrowed for the call only.
  reloco::span<const std::byte> identity{}; ///< Content identity, such as the GNU build ID; borrowed for the call.
  unsigned long load_bias = 0;
  std::uint64_t dependencies = 0;
};

/**
 * @brief Names the saved symbol bindings of one open (`can_cache_bindings`). `digest` covers every file they depend on.
 */
struct RELOCO_POINTER binding_key {
  reloco::string_view name{}; ///< The opened object's `DT_SONAME` or path; borrowed for the call only.
  std::uint64_t digest = 0;
};

/**
 * @brief Primary template, intentionally undefined: each backend specializes it.
 *
 * Instantiating it unspecialized is a compile error, which is the intended "you forgot to specialize
 * os_backend_traits" diagnostic.
 */
template <typename Tag> struct os_backend_traits;

/**
 * @brief The word the loader's locks block on (`wait` / `wake_one` / `wake_all`).
 *
 * The loader builds its own locks from atomics in its own memory and asks the backend only to block and wake
 * threads on such a word, the way a Linux futex, a FreeBSD `_umtx_op`, a Haiku semaphore pool or an RTOS event
 * group keyed by address can. A backend for a system without threads may implement `wait` as an immediate return
 * and the wakes as no-ops: callers always re-check the word.
 */
using wait_word = std::atomic<std::uint32_t>;

/**
 * @brief The mandatory part of the backend contract.
 *
 * `file_type` (and `signal_mask_type`, `image_handle_type` where present) are small handles passed by value.
 */
template <typename Tag>
concept os_backend =
    requires {
      typename os_backend_traits<Tag>::context_type;
      typename os_backend_traits<Tag>::file_type;
    } &&
    // Every thread reaches the context: through the loader's hooks, its lock and its heap (Rust: `Context: Sync`).
    reloco::is_sync_v<typename os_backend_traits<Tag>::context_type> &&
    requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx,
             reloco::value_ref<const typename os_backend_traits<Tag>::context_type> cctx,
             typename os_backend_traits<Tag>::file_type file, std::size_t size, std::uint64_t offset,
             address_range range, memory_protection protection, reloco::string_view path, reloco::span<std::byte> out,
             unsigned long address, int status, const wait_word &word, std::uint32_t expected) {
      { os_backend_traits<Tag>::page_size(cctx) } noexcept -> std::same_as<std::size_t>;
      {
        os_backend_traits<Tag>::try_allocate(ctx, size, size, protection, path)
      } noexcept -> std::same_as<reloco::result<address_range>>;
      { os_backend_traits<Tag>::release(ctx, range) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::try_reserve(ctx, size, size) } noexcept -> std::same_as<reloco::result<address_range>>;
      {
        os_backend_traits<Tag>::try_allocate_at(ctx, range, protection, path)
      } noexcept -> std::same_as<reloco::result<void>>;
      { os_backend_traits<Tag>::unreserve(ctx, range) } noexcept -> std::same_as<void>;
      {
        os_backend_traits<Tag>::try_open(ctx, path)
      } noexcept -> std::same_as<reloco::result<typename os_backend_traits<Tag>::file_type>>;
      { os_backend_traits<Tag>::try_file_size(ctx, file) } noexcept -> std::same_as<reloco::result<std::uint64_t>>;
      { os_backend_traits<Tag>::try_read(ctx, file, offset, out)
      } noexcept -> std::same_as<reloco::result<std::size_t>>;
      { os_backend_traits<Tag>::close(ctx, file) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::try_set_thread_pointer(ctx, address) } noexcept -> std::same_as<reloco::result<void>>;
      { os_backend_traits<Tag>::debug_write(ctx, path) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::terminate(ctx, status) } noexcept -> std::same_as<void>;
      // Threads. `wait` blocks while `word == expected` and may return spuriously; `current_thread` is non-zero
      // and unique among the live threads of the process (it may change in a forked child).
      { os_backend_traits<Tag>::wait(ctx, word, expected) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::wake_one(ctx, word) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::wake_all(ctx, word) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::current_thread(cctx) } noexcept -> std::same_as<unsigned long>;
    };

/**
 * @brief The backend can defer asynchronous signals (or the system's equivalent) on the calling thread.
 *
 * The loader blocks them while it holds its lock, so a handler that calls into the loader (a lazily bound
 * function, `dlsym`, `dl_iterate_phdr`, a first TLS access) never runs on a thread that is in the middle of
 * changing the loader's state. Synchronous fault signals should stay unblocked: a fault inside the loader must
 * still be reported. Without this capability the loader relies on its lock being recursive and on lock-free
 * readers only.
 */
template <typename Tag>
concept can_mask_signals = os_backend<Tag> && requires { typename os_backend_traits<Tag>::signal_mask_type; } &&
                           requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx,
                                    typename os_backend_traits<Tag>::signal_mask_type saved) {
                             {
                               os_backend_traits<Tag>::block_signals(ctx)
                             } noexcept -> std::same_as<typename os_backend_traits<Tag>::signal_mask_type>;
                             { os_backend_traits<Tag>::restore_signals(ctx, saved) } noexcept -> std::same_as<void>;
                           };

/** @brief The backend can map file pages directly into a reservation. */
template <typename Tag>
concept can_map_file =
    os_backend<Tag> && requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx,
                                typename os_backend_traits<Tag>::file_type file, std::uint64_t offset,
                                address_range range, memory_protection protection, reloco::string_view name) {
      {
        os_backend_traits<Tag>::try_map_file(ctx, file, offset, range, protection, name)
      } noexcept -> std::same_as<reloco::result<void>>;
    };

/** @brief What a library service hands over: an open file for the library and the service's handle on it. */
template <typename File, typename Handle> struct provided_library {
  File file{};
  Handle handle{};
};

/** @brief One library instance the process holds from the service: its handle and the name it was asked for. */
template <typename Handle> struct RELOCO_POINTER loaded_library {
  Handle handle{};
  reloco::string_view name{}; ///< Borrowed from the loader; valid during the call it was passed to.
};

/**
 * @brief The library instances a process holds from its service, as an iterable view (`for (auto library :
 *        libraries)`). Valid only during the call it is passed to; it allocates nothing.
 */
template <typename Handle> class RELOCO_POINTER loaded_libraries {
public:
  /// Entry `index` of the loader's record `owner`.
  using entry_function = loaded_library<Handle> (*)(const void *owner, std::size_t index) noexcept;

  loaded_libraries(const void *owner RELOCO_LIFETIMEBOUND, std::size_t count, entry_function entry) noexcept
      : owner_(owner), count_(count), entry_(entry) {}

  class RELOCO_POINTER iterator {
  public:
    using value_type = loaded_library<Handle>;
    using difference_type = std::ptrdiff_t;

    iterator() noexcept = default;
    iterator(const loaded_libraries &range RELOCO_LIFETIMEBOUND, std::size_t index) noexcept
        : range_(range), index_(index) {}

    [[nodiscard]] value_type operator*() const noexcept {
      RELOCO_ASSERT(range_.has_value(), "loaded_libraries: dereferencing an unset iterator");
      return range_.value()[index_];
    }
    iterator &operator++() noexcept {
      ++index_;
      return *this;
    }
    iterator operator++(int) noexcept {
      iterator before = *this;
      ++index_;
      return before;
    }
    [[nodiscard]] bool operator==(const iterator &other) const noexcept { return index_ == other.index_; }

  private:
    reloco::optional<const loaded_libraries &> range_{};
    std::size_t index_ = 0;
  };

  [[nodiscard]] std::size_t size() const noexcept { return count_; }
  [[nodiscard]] bool empty() const noexcept { return count_ == 0U; }
  [[nodiscard]] loaded_library<Handle> operator[](std::size_t index) const noexcept {
    RELOCO_ASSERT(index < count_, "loaded_libraries: index out of range");
    return entry_(owner_, index);
  }
  [[nodiscard]] iterator begin() const noexcept RELOCO_LIFETIMEBOUND { return iterator(*this, 0); }
  [[nodiscard]] iterator end() const noexcept RELOCO_LIFETIMEBOUND { return iterator(*this, count_); }

private:
  const void *owner_;
  std::size_t count_;
  entry_function entry_;
};

/**
 * @brief A service loads libraries on demand: embedded and microkernel systems that fetch them over IPC, from
 *        flash or from the network when a process needs them, rather than from a file system the loader searches.
 *
 * - `try_provide_library(ctx, name)` is asked first for every name the loader needs, exactly as written (a
 *   `DT_NEEDED` entry or the name given to `dlopen`). It returns an open file, read and mapped through `try_read`
 *   / `try_map_file` like one from `try_open` and closed by the loader with `close` once mapped, and a handle on
 *   the service's instance. `error::not_found` lets the loader search its paths as usual; any other error fails
 *   the load.
 * - `release_library(ctx, handle)` closes the instance when the loader unmaps the object: on unloading, on a
 *   failed open, and when the loader is destroyed.
 * - `library_service_forked(ctx, libraries)` runs in the child of a `fork` (from the libc `fork_child` hook), with
 *   every instance the child now holds (`loaded_libraries`: handle and name), so the service can account them to
 *   the new process. It runs once per fork, also when the process holds none.
 */
template <typename Tag>
concept can_provide_libraries =
    os_backend<Tag> && requires { typename os_backend_traits<Tag>::library_handle_type; } &&
    requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx, reloco::string_view name,
             typename os_backend_traits<Tag>::library_handle_type handle,
             const loaded_libraries<typename os_backend_traits<Tag>::library_handle_type> &libraries) {
      {
        os_backend_traits<Tag>::try_provide_library(ctx, name)
      } noexcept -> std::same_as<reloco::result<provided_library<typename os_backend_traits<Tag>::file_type,
                                                                 typename os_backend_traits<Tag>::library_handle_type>>>;
      { os_backend_traits<Tag>::release_library(ctx, handle) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::library_service_forked(ctx, libraries) } noexcept -> std::same_as<void>;
    };

/** @brief Memory access can be changed after the memory was created (RELRO, text relocations). */
template <typename Tag>
concept can_change_protection =
    os_backend<Tag> && requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx,
                                address_range range, memory_protection protection) {
      { os_backend_traits<Tag>::try_protect(ctx, range, protection) } noexcept -> std::same_as<reloco::result<void>>;
    };

/**
 * @brief The backend can tell which file an open file is (`file_identity`). The loader then recognizes a file it
 *        already loaded under another name (a symlink, a hard link, another search directory) and uses the
 *        loaded object instead of loading a second copy, as glibc does with the device and inode. Without it,
 *        objects are matched by name and soname only.
 */
template <typename Tag>
concept can_identify_files =
    os_backend<Tag> && requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx,
                                typename os_backend_traits<Tag>::file_type file) {
      { os_backend_traits<Tag>::try_file_identity(ctx, file) } noexcept -> std::same_as<reloco::result<file_identity>>;
    };

/** @brief The kernel wants to know about every image the loader maps (Haiku-style image registration). */
template <typename Tag>
concept can_register_images =
    os_backend<Tag> && requires { typename os_backend_traits<Tag>::image_handle_type; } &&
    requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx, const image_info &info,
             typename os_backend_traits<Tag>::image_handle_type handle) {
      {
        os_backend_traits<Tag>::try_register_image(ctx, info)
      } noexcept -> std::same_as<reloco::result<typename os_backend_traits<Tag>::image_handle_type>>;
      { os_backend_traits<Tag>::unregister_image(ctx, handle) } noexcept -> std::same_as<void>;
    };

/**
 * @brief The backend knows whether the process is privileged beyond its invoker (setuid, setgid, file capabilities:
 *        Linux `AT_SECURE`). The loader then runs in secure mode (`loader_options::secure`).
 */
template <typename Tag>
concept can_query_security =
    os_backend<Tag> && requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> cctx) {
      { os_backend_traits<Tag>::is_secure(cctx) } noexcept -> std::same_as<bool>;
    };

/**
 * @brief Code can be changed while threads or CPUs execute it (`rtld::live_patcher`).
 *
 * - `try_open_code(ctx, range)` makes whole pages of code writable, while they stay executable all the time, and gives
 *   the address where they can be written: `range.base` itself, or another mapping of the same memory.
 * - `close_code(ctx, range, view)` ends that.
 * - `synchronize_code(ctx, range)` returns when no CPU can execute anymore what was in `range` before the last write:
 *   the data is out of the data cache, it is out of every instruction cache, and each CPU has gone through a context
 *   synchronization since (`isb`, `fence.i`, `iret`). A kernel sends an interrupt to the other CPUs for that; Linux
 *   has `membarrier` for programs.
 */
template <typename Tag>
concept can_patch_code =
    os_backend<Tag> && requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx,
                                address_range range, unsigned long view) {
      { os_backend_traits<Tag>::try_open_code(ctx, range) } noexcept -> std::same_as<reloco::result<unsigned long>>;
      { os_backend_traits<Tag>::close_code(ctx, range, view) } noexcept -> std::same_as<void>;
      { os_backend_traits<Tag>::synchronize_code(ctx, range) } noexcept -> std::same_as<reloco::result<void>>;
    };

/** @brief The backend knows the CPU's capability bits; without it IFUNC resolvers see only the baseline. */
template <typename Tag>
concept can_query_cpu_features =
    os_backend<Tag> && requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> cctx) {
      { os_backend_traits<Tag>::query_cpu_features(cctx) } noexcept -> std::same_as<cpu_features>;
    };

/**
 * @brief The process may hold several copies of one image, in separate link-map namespaces. A kernel that tracks
 *        images by name (as Haiku's registration does) may not allow that; such a backend leaves it out.
 */
template <typename Tag>
concept can_isolate_namespaces = os_backend<Tag> && requires {
  { os_backend_traits<Tag>::namespace_limit } -> std::convertible_to<std::size_t>;
} && (os_backend_traits<Tag>::namespace_limit >= 1U);

/**
 * @brief The longest region name (characters, without a terminator) the loader passes to backend `Tag`: its
 *        `region_name_length`, else `default_region_name_length`. Longer names are shortened by the loader.
 */
template <typename Tag> [[nodiscard]] constexpr std::size_t region_name_length() noexcept {
  if constexpr (requires {
                  { os_backend_traits<Tag>::region_name_length } -> std::convertible_to<std::size_t>;
                }) {
    return os_backend_traits<Tag>::region_name_length;
  } else {
    return default_region_name_length;
  }
}

/** @brief How many link-map namespaces the backend allows at once: its `namespace_limit`, else 1. */
template <typename Tag> [[nodiscard]] constexpr std::size_t namespace_limit() noexcept {
  if constexpr (can_isolate_namespaces<Tag>) {
    return os_backend_traits<Tag>::namespace_limit;
  } else {
    return 1;
  }
}

/** @brief The kernel maps images before the loader runs, and the loader can ask which. */
template <typename Tag>
concept can_query_preloaded_images =
    os_backend<Tag> &&
    requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> cctx, std::size_t index) {
      { os_backend_traits<Tag>::preloaded_image_count(cctx) } noexcept -> std::same_as<std::size_t>;
      {
        os_backend_traits<Tag>::try_preloaded_image(cctx, index)
      } noexcept -> std::same_as<reloco::result<preloaded_image>>;
    };

/**
 * @brief Relocated RELRO pages can be shared between processes (`relro_mode::share`).
 *
 * `try_attach_shared_relro` replaces `range` (relocated by the caller just before) with a shared read-only copy
 * published under `key`, and returns false when no copy exists yet. `try_publish_shared_relro` publishes
 * `range`, which the caller has just relocated, under `key`. The backend must compare contents before attaching
 * (as Android's RELRO sharing does) so that a stale or forged copy can never replace correct data.
 */
template <typename Tag>
concept can_share_relro =
    os_backend<Tag> && requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx,
                                const relro_key &key, address_range range) {
      {
        os_backend_traits<Tag>::try_attach_shared_relro(ctx, key, range)
      } noexcept -> std::same_as<reloco::result<bool>>;
      {
        os_backend_traits<Tag>::try_publish_shared_relro(ctx, key, range)
      } noexcept -> std::same_as<reloco::result<void>>;
    };

/**
 * @brief Symbol bindings can be kept from one start of a program to the next (`loader_options::cache_bindings`).
 *
 * `try_read_bindings` fills all of `out` with what was saved under `key`: `error::not_found` when there is nothing,
 * which makes the loader save, and any other error when it cannot be used. `try_write_bindings` saves `data`, whole or
 * not at all. The backend must not give out what someone else than the user (or the system) can have written.
 */
template <typename Tag>
concept can_cache_bindings =
    os_backend<Tag> &&
    requires(reloco::value_ref<const typename os_backend_traits<Tag>::context_type> ctx, const binding_key &key,
             reloco::span<std::byte> out, reloco::span<const std::byte> data) {
      { os_backend_traits<Tag>::try_read_bindings(ctx, key, out) } noexcept -> std::same_as<reloco::result<void>>;
      { os_backend_traits<Tag>::try_write_bindings(ctx, key, data) } noexcept -> std::same_as<reloco::result<void>>;
    };

} // namespace microlinker::os
