// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file loader.hpp
 * @brief Loading an object with its dependencies, resolving symbols across them, and relocating them.
 *
 * `loader<Tag>::try_open(name, mode)` (`dlopen`) loads `name` and everything it needs:
 *
 * 1. **Breadth-first dependency walk.** The object's `DT_NEEDED` entries are resolved in order, then those of
 *    each newly loaded object, so the load order is breadth-first. A name that matches an object already loaded
 *    (by path, `DT_SONAME` or file name) reuses it, so a library needed twice is loaded once. Names without `/` are
 *    searched for as `search.hpp` describes.
 * 2. **Scopes.** The opened object and its dependencies, breadth first, form its *search list*. A symbol reference
 *    of an object binds to the first definition in the global scope (ELF interposition), then in the search lists
 *    of the groups it was loaded with (`RTLD_LOCAL`); with `open_mode::deepbind` the other way round. Symbols with
 *    hidden or protected visibility, and any symbol of an object linked with `DF_SYMBOLIC`, bind to the
 *    referencing object's own definition first. An undefined weak reference binds to 0. An undefined strong
 *    reference fails the load, and `last_error()` names the symbol and the object that needs it. With
 *    `open_mode::global` the search list then joins the global scope.
 * 3. **Relocation**, dependencies before their dependents (reverse load order), all bound immediately.
 * 4. **Publication** to the debugger (`_r_debug`), if `loader_options::publish_to_debugger`, then initializers.
 *
 * If any step fails, every object this call loaded is unmapped again, and the loader is left exactly as before.
 *
 * **Lifetime.** Each open is matched by a `try_close` (`dlclose`). An object stays loaded while it is open, is
 * `nodelete`, or is reachable from such an object through `DT_NEEDED` or through a symbol binding to an object
 * outside its dependencies (glibc's `l_reldeps`). Closing runs the finalizers of everything no longer reachable,
 * latest initialized first, then unloads it and frees its TLS module id for reuse.
 *
 * **Namespaces.** `try_open` takes the namespace to open in (`dlmopen`); each has its own objects, global scope
 * and debugger list (see `link_namespace`).
 *
 * **Lazy binding.** With `open_mode::lazy`, PLT slots are bound on first call (`plt.hpp`). That path does not take
 * the loader lock: it reads the scopes through `lookup_gate`, which writers enter only for short windows that run
 * no user code, so a first call cannot deadlock against an initializer that waits for another thread.
 * All other public operations take the loader lock (README design point 13).
 */

#include <algorithm>
#include <microlinker/arch/host.hpp>
#include <microlinker/config.hpp>
#include <microlinker/elf/constants.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/elf_file.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/elf/symbols.hpp>
#include <microlinker/elf/versions.hpp>
#include <microlinker/loader_config.hpp>
#include <microlinker/log.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/rtld/audit.hpp>
#include <microlinker/rtld/binding_cache.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/ifunc.hpp>
#include <microlinker/rtld/image_signature.hpp>
#include <microlinker/rtld/lock.hpp>
#include <microlinker/rtld/map.hpp>
#include <microlinker/rtld/memory.hpp>
#include <microlinker/rtld/object_info.hpp>
#include <microlinker/rtld/plt.hpp>
#include <microlinker/rtld/relocate.hpp>
#include <microlinker/rtld/search.hpp>
#include <microlinker/rtld/tls.hpp>
#include <microlinker/rtld_abi.h>
#include <microlinker/tls/static_tls.hpp>

#include <reloco/allocator.hpp>
#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/convert.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/error.hpp>
#include <reloco/inline_string.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/sso_vector.hpp>
#include <reloco/string.hpp>
#include <reloco/string_view.hpp>
#include <reloco/unique_ptr.hpp>
#include <reloco/value_ref.hpp>
#include <reloco/vector.hpp>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace microlinker::rtld {


/** @brief What initializers receive, as with glibc: `void init(int argc, char **argv, char **envp)`. Borrowed. */
struct RELOCO_POINTER init_arguments {
  int argc = 0;
  char **argv = nullptr;
  char **envp = nullptr;
};

/** @brief A symbol the loader itself provides, found after every loaded object (as `ld.so`'s own exports are). */
struct RELOCO_POINTER builtin_symbol {
  reloco::string_view name{};
  unsigned long address = 0;
};

/** @brief How `loader::try_open` opens an object: the `dlopen` mode bits. */
struct open_mode {
  bool global = false;   ///< `RTLD_GLOBAL`: the object's search list joins the global scope.
  bool nodelete = false; ///< `RTLD_NODELETE`: never unload the object.
  bool noload = false;   ///< `RTLD_NOLOAD`: only reopen an object already loaded.
  bool deepbind = false; ///< `RTLD_DEEPBIND`: the new objects search their own group before the global scope.
  bool lazy = false;     ///< `RTLD_LAZY`: bind the new objects' PLT slots on first call (see `loader_options`).
};

/** @brief Run-time policy of a `loader`. The strings are borrowed for the loader's lifetime. */
struct RELOCO_POINTER loader_options {
  reloco::string_view library_path{}; ///< Colon-separated; the `LD_LIBRARY_PATH` role (the caller reads the environment).
  reloco::string_view system_path{};  ///< Colon-separated; searched last.
  bool publish_to_debugger = true;    ///< Chain loaded objects into `_r_debug`.
  /// `share` is `protect` without the backend's `can_share_relro`, and in secure mode.
  relro_mode relro = relro_mode::MICROLINKER_DEFAULT_RELRO_MODE;
  init_arguments arguments{};         ///< Passed to every initializer.
  reloco::span<const builtin_symbol> builtins{}; ///< Searched after the global scope (`__tls_get_addr`, ...).
  /// Honour `open_mode::lazy`. False binds everything immediately (the `LD_BIND_NOW` role). Objects linked with
  /// `DT_BIND_NOW` / `DF_1_NOW`, or whose PLT GOT is in RELRO, are always bound immediately.
  bool allow_lazy = true;
  /// Secure mode, for programs more privileged than their invoker: the library path is ignored and only absolute
  /// `DT_RPATH` / `DT_RUNPATH` entries without `$ORIGIN` count (search.hpp). Also on when the backend says the
  /// process is privileged (`os::can_query_security`).
  bool secure = false;
  /// Bytes every thread's static TLS area keeps free for objects that need static TLS (`DF_STATIC_TLS`, initial-
  /// exec accesses) and are loaded once threads exist; glibc reserves about as much. 0 refuses such objects.
  std::size_t static_tls_surplus = 1664;
  /// Save what symbol references are bound to, and start faster the next time (`binding_cache.hpp`), if the backend
  /// has a place for it (`os::can_cache_bindings`). Never in secure mode.
  bool cache_bindings = true;
  /// Watches and may change what is loaded and bound (`audit.hpp`). First calls through lazily bound PLT slots then
  /// take the loader lock.
  reloco::optional<const auditor &> audit{};
  /// Only files it accepts are loaded (`image_signature.hpp`). They are read into memory whole, checked, and loaded
  /// from there: their pages are not shared with other processes.
  reloco::optional<const image_verifier &> verifier{};
  /// The files cannot change once they are written (a read-only file system, fs-verity): after the check they are
  /// mapped as always, and what was read is forgotten.
  bool verified_files_are_immutable = false;
};

/** @brief One loaded object. Its address is stable while it is loaded: debuggers hold pointers to `debug`. */
class RELOCO_OWNER loaded_object {
public:
  loaded_object(mapped_image &&mapped, reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept
      : image(std::move(mapped)), path(alloc), needed(alloc), reldeps(alloc), local_scopes(alloc), search_list(alloc),
        filtees(alloc), ifuncs(alloc) {}
  loaded_object(const loaded_object &) = delete;
  loaded_object(loaded_object &&) = delete;
  loaded_object &operator=(const loaded_object &) = delete;
  loaded_object &operator=(loaded_object &&) = delete;
  ~loaded_object() = default;

  /** @brief The path the object was opened from. */
  [[nodiscard]] reloco::string_view path_view() const & noexcept RELOCO_LIFETIMEBOUND { return path.view(); }
  reloco::string_view path_view() const && = delete;

  /** @brief The object's memory, checked against its segments. */
  [[nodiscard]] elf::image_view view() const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("The object stays mapped for as long as it is loaded, which outlives any view of it handed out here.") {
      return unsafe_image_view(image);
    }
  }
  elf::image_view view() const && = delete;

  link_map debug{};            ///< Entry in `_r_debug`'s list.
  mapped_image image;
  elf::dynamic_info dynamic{};
  reloco::string path;         ///< Kept NUL-terminated by `reloco::string`, so `debug.l_name` can point into it.
  reloco::sso_vector<object_id, 4> needed; ///< Resolved `DT_NEEDED`, in order.
  bool published = false;
  bool initialized = false;      ///< Its initializers have run; its finalizers will.
  bool tls_static = false;       ///< Its TLS block is in the static TLS area, at `tls_offset`.
  unsigned long tls_module = 0;  ///< TLS module id, 0 if the object has no `PT_TLS`.
  unsigned long tls_offset = 0;  ///< Static TLS offset (see `static_tls_layout`), valid when `tls_static`.

  /** @brief What a reference to `sym`, defined here, binds to. */
  [[nodiscard]] symbol_binding binding_of(const elf::symbol &sym) const noexcept {
    return symbol_binding{.address = sym.type() == elf::stt_tls ? 0U : image.runtime(sym.value),
                          .value = sym.value,
                          .size = sym.size,
                          .tls_module = tls_module,
                          .tls_offset = tls_offset,
                          .tls_static = tls_static};
  }
  std::uint32_t init_sequence = 0; ///< Order in which initializers ran; finalizers run in the reverse order.
  std::uint32_t open_count = 0;    ///< Opens (`try_open`) not yet matched by a `try_close`.
  /// The root whose open loaded it, `no_object` for a root: `RTLD_NEXT` searches that root's search list.
  object_id loaded_by = no_object;
  object_id id = no_object;         ///< Its own id (lazy binding starts from the object).
  namespace_id ns = base_namespace; ///< The namespace it was loaded into.
  std::size_t lazy_slots = 0;       ///< `JUMP_SLOT`s left for lazy binding.
  bool ifuncs_ready = false;        ///< `ifuncs` holds every exported IFUNC: no resolver runs after loading.
  bool prerelocated = false;        ///< Relocated before the loader knew it (the loader's own image).
  /// The file it was loaded from (`os::can_identify_files`), so that another name for that file finds it.
  reloco::optional<os::file_identity> file_id{};
  bool committed = false; ///< Its open succeeded: it is in the load order and may be unloaded.
  /// Its place among commits (1, 2, ...): `dl_iterate_phdr` resumes after the last object it reported by this.
  std::uint64_t load_serial = 0;
  /// Generation at which `tls_module` was assigned (the loader's `tls_assigned_` entry), kept here for readers
  /// without the loader lock, which must not read the loader's module tables.
  unsigned long tls_assigned = 0;
  /// Next in the loader's list of unloaded objects a `dl_iterate_phdr` may still be reporting (`retired_`).
  reloco::unique_ptr<loaded_object> next_retired{};
  bool nodelete = false;  ///< Never unloaded: `DF_1_NODELETE` or `open_mode::nodelete`.
  bool global = false;    ///< In the global scope.
  bool deepbind = false;  ///< Its references search its local scopes before the global scope.
  bool audited = false;   ///< `auditor::opened` was called for it, and `closed` was not yet.
  bool audit_from = false; ///< `audit_interest::from`.
  bool audit_to = false;   ///< `audit_interest::to`.
  unsigned long audit_cookie = 0;
  bool closing = false;   ///< Being unloaded: name matching no longer finds it.
  bool reachable = false; ///< Scratch mark of the unloading sweep.
  /// Objects outside `needed` that its references bound to: they stay loaded while it does (glibc's `l_reldeps`).
  reloco::sso_vector<object_id, 2> reldeps;
  /// Roots whose search lists its references search after the global scope (`RTLD_LOCAL` groups).
  reloco::sso_vector<object_id, 2> local_scopes;
  /// Itself and its dependencies, breadth first: what `try_lookup_in` searches. Built when it is opened.
  reloco::vector<object_id> search_list;

  /// An exported IFUNC symbol and the implementation its resolver picked.
  struct ifunc_value {
    std::uint32_t index = 0;
    unsigned long address = 0;
  };
  /// Its filtees (`DT_FILTER` / `DT_AUXILIARY`) that are loaded, in order: definitions of the filter come from them.
  reloco::sso_vector<object_id, 1> filtees;

  /// Its exported IFUNCs, resolved once after it was relocated, so lazy binding never runs a resolver (user code
  /// that might touch the vector registers the trampoline does not save).
  reloco::vector<ifunc_value> ifuncs;
};

template <typename Tag>
  requires os::os_backend<Tag>
class loader;

/**
 * @brief What a `loader` keeps under its lock: the objects, namespaces, scopes and TLS bookkeeping, and the
 *        operations on them. Rust's `State` in `ReentrantMutex<RefCell<State>>`: the loader lends it out exclusively
 *        for one phase of an operation at a time, and runs initializers and finalizers between phases, so an
 *        initializer that opens or closes objects borrows it afresh instead of aliasing a borrow in progress.
 */
template <typename Tag>
  requires os::os_backend<Tag>
class RELOCO_OWNER loader_state {
  template <typename T>
    requires os::os_backend<T>
  friend class loader;

public:
  using traits = os::os_backend_traits<Tag>;

private:
  /// Placeholder handle when the backend has no library service.
  struct no_library_handle {};
  template <typename T, bool = os::can_provide_libraries<T>> struct library_handle_of {
    using type = no_library_handle;
  };
  template <typename T> struct library_handle_of<T, true> {
    using type = typename os::os_backend_traits<T>::library_handle_type;
  };
  using library_handle = typename library_handle_of<Tag>::type;

  /// An object the library service provided, and the service's handle on it.
  struct provided_record {
    object_id object = no_object;
    library_handle handle{};
  };

  /// Placeholder handle when the kernel does not track images.
  struct no_image_handle {};
  template <typename T, bool = os::can_register_images<T>> struct image_handle_of {
    using type = no_image_handle;
  };
  template <typename T> struct image_handle_of<T, true> {
    using type = typename os::os_backend_traits<T>::image_handle_type;
  };
  using image_handle = typename image_handle_of<Tag>::type;

  /// An object registered with the kernel (`can_register_images`), and the kernel's handle on it.
  struct registered_record {
    object_id object = no_object;
    image_handle handle{};
  };

public:
  using context_type = typename traits::context_type;

  /** @brief Longest message `last_error()` keeps. */
  static constexpr std::size_t error_capacity = 256;
  static_assert(error_capacity + 1U == MICROLINKER_RTLD_ERROR_SIZE, "rtld_abi.h promises buffers that fit");

  /// What an open leaves for the owning loader to run once the state is released: the program's preinit array
  /// (`preinit`, if the open loaded the program), then the initializers of `order`, dependencies first.
  struct RELOCO_OWNER init_plan {
    explicit init_plan(reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept : order(alloc) {}
    reloco::sso_vector<object_id, 8> order;
    object_id preinit = no_object;
  };

  /// `gate` is the owning loader's lookup gate, and `registration` what `try_activate` publishes: the loader's hooks
  /// and address.
  loader_state(reloco::value_ref<const context_type> ctx RELOCO_LIFETIMEBOUND,
               const lookup_gate<Tag> &gate RELOCO_LIFETIMEBOUND, reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND,
               loader_options options RELOCO_LIFETIMEBOUND, active_loader registration RELOCO_LIFETIMEBOUND) noexcept
      : ctx_(ctx), alloc_(alloc), options_(options), writer_(gate), objects_(alloc), provided_(alloc),
        registered_(alloc), base_space_(alloc), namespaces_(alloc), tls_modules_(alloc), tls_assigned_(alloc),
        registration_(registration) {
    if constexpr (os::can_query_cpu_features<Tag>) {
      cpu_ = traits::query_cpu_features(reloco::value_ref<const context_type>(ctx_));
    }
    secure_ = options_.secure;
    if constexpr (os::can_query_security<Tag>) {
      secure_ = secure_ || traits::is_secure(reloco::value_ref<const context_type>(ctx_));
    }
  }

  /** @brief Whether the loader runs in secure mode (`loader_options::secure`, or a privileged process). */
  [[nodiscard]] bool secure() const noexcept { return secure_; }
  loader_state(const loader_state &) = delete;
  loader_state(loader_state &&) = delete;
  loader_state &operator=(const loader_state &) = delete;
  loader_state &operator=(loader_state &&) = delete;

  /** @brief Unmaps everything (the owning `loader` ran the finalizers) and gives up the active-loader slot. */
  ~loader_state() {
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (objects_[index]) {
        objects_[index]->closing = true;
      }
    }
    unload_closing();
    reclaim_retired(true); // no iteration outlives the loader
    if (shared_error_ != 0U) {
      RELOCO_UNSAFE("shared_error_ is the block of thread_error_bytes this loader allocated through alloc_, freed once here") {
        alloc_.deallocate(std::bit_cast<void *>(shared_error_), thread_error_bytes);
      }
    }
    const active_loader *expected = &registration_;
    static_cast<void>(active_loader_slot().compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel));
  }

  /**
   * @brief Makes this the process's active loader: the one behind `__tls_get_addr`, the TLS descriptors and the
   *        libc interface (`rtld_abi.h`). A dynamic loader activates itself at startup, before libc runs.
   *
   * Allocating thread TLS activates the loader too. It stays active until destroyed.
   * @return Success if this loader is (now) active, `error::already_exists` if another one is.
   */
  [[nodiscard]] reloco::result<void> try_activate() noexcept {
    const active_loader *expected = nullptr;
    if (active_loader_slot().compare_exchange_strong(expected, &registration_, std::memory_order_acq_rel) ||
        expected == &registration_) {
      return {};
    }
    return reloco::unexpected(reloco::error::already_exists);
  }

  /**
   * @brief Opens `name` (`dlopen`): a path, or a file name to search for. Loads it with its dependencies if needed,
   *        relocates them, publishes them to the debugger and runs their initializers, dependencies first.
   *
   * Every successful open must be matched by one `try_close`. Opening an object already loaded counts another open,
   * and with `mode.global` (or `DF_1_GLOBAL` on the object) moves its search list into the global scope.
   * Initializers run with the loader lock held, which is recursive: an initializer may open and close objects.
   *
   * `ns` is the namespace to open it in (`dlmopen`): names, dependencies and the global scope are all per
   * namespace, so each namespace gets its own copy of a library. `new_namespace` starts a fresh one (not with
   * `mode.global`), which ends when its last object is unloaded; the backend limits how many exist at once
   * (`os::namespace_limit`).
   *
   * `opener` is the object calling `dlopen`, if known (`find_containing` on the caller's address): a name
   * without a `/` is then searched as one of its dependencies would be (its `DT_RPATH` if it has no
   * `DT_RUNPATH`, the library path, its `DT_RUNPATH`, the system path), as glibc's `dlopen` does. Without it
   * only the library path and the system path are searched.
   * @return The object's id. On failure the loader is unchanged and `last_error()` says why. With `mode.noload`,
   *         an object not loaded yet is `error::not_found`, without a message.
   */
  [[nodiscard]] reloco::result<object_id> try_open(reloco::string_view name, open_mode mode, namespace_id ns,
                                                   object_id opener, init_plan &plan) noexcept {
    error_.clear();
    // Consumed by the root's search (try_load_root); dependencies are searched from their requester as always.
    opener_ = live(opener) ? opener : no_object;
    auto opened = try_open_namespaced(name, mode, ns, plan);
    opener_ = no_object;
    return opened;
  }

  /// The object holding `address` (code or data of a loaded object), e.g. a `dlopen` caller's return address.
  [[nodiscard]] reloco::result<object_id> try_find_object(unsigned long address) const noexcept {
    return find_containing(address);
  }

  /// The object of namespace `ns` that is loaded as `name`: a path, or a soname (or file name, if it has none).
  [[nodiscard]] reloco::result<object_id> try_find_loaded(reloco::string_view name,
                                                          namespace_id ns = base_namespace) const noexcept {
    return find_loaded(name, ns);
  }

  /// Another open of the loaded object `id`, whatever it was loaded for.
  [[nodiscard]] reloco::result<void> try_hold(object_id id) noexcept {
    if (!live(id) || at(id).closing) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    if (at(id).open_count == UINT32_MAX) {
      return reloco::unexpected(reloco::error::capacity_exceeded);
    }
    if (at(id).search_list.empty()) {
      RELOCO_RETURN_IF_ERROR(try_build_own_search_list(id)); // so far only a dependency
    }
    ++at_mut(id).open_count;
    return {};
  }

private:
  [[nodiscard]] reloco::result<object_id> try_open_namespaced(reloco::string_view name, open_mode mode, namespace_id ns,
                                                              init_plan &plan) noexcept {
    const bool fresh = ns == new_namespace;
    if (fresh) {
      if (mode.global || mode.noload) {
        note(mode.global ? "a new namespace cannot be opened global" : "");
        return reloco::unexpected(mode.global ? reloco::error::invalid_argument : reloco::error::not_found);
      }
      ns = RELOCO_TRY(try_create_namespace());
    } else if (!namespace_live(ns)) {
      note("invalid namespace");
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    auto opened = try_open_in(name, mode, ns, plan);
    if (!opened.has_value() && fresh) {
      drop_namespace(ns);
    }
    return opened;
  }

public:

  /** @brief How the program starts (`try_load_program`, `try_adopt_program`). Its strings are borrowed for the call. */
  struct RELOCO_POINTER program_start {
    bool lazy = false; ///< `RTLD_LAZY` for the program and its dependencies.
    /// Non-zero: give the calling (main) thread its TLS before any initializer runs, with a libc TCB of this
    /// many bytes and alignment (`try_allocate_thread_tls`), and install its thread pointer through the backend.
    std::size_t main_tcb_size = 0;
    std::size_t main_tcb_align = 16;
    /// The preload list (`LD_PRELOAD`), as `try_preload` takes it; loaded with the program, right after it in its
    /// search list and the global scope (glibc's order: program, preloads, dependencies).
    reloco::string_view preload{};
  };

  /**
   * @brief Loads the program (the executable) and its dependencies into the base namespace, global and kept
   *        loaded, and runs its `DT_PREINIT_ARRAY` before any initializer, its dependencies' included (only the
   *        program's preinit array runs, as with glibc). Once per loader.
   * @return The program's id (also `program()`); `error::invalid_argument` if there already is one, or `path` is
   *         loaded already.
   */
  [[nodiscard]] reloco::result<object_id> try_load_program(reloco::string_view path, program_start start,
                                                           init_plan &plan) noexcept {
    error_.clear();
    if (program_ != no_object || find_loaded(path, base_namespace).has_value()) {
      note("the program is loaded already");
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    start_ = start;
    loading_program_ = true;
    auto loaded =
        try_open_in(path, open_mode{.global = true, .nodelete = true, .lazy = start.lazy}, base_namespace, plan);
    loading_program_ = false;
    return loaded;
  }

  /**
   * @brief Like `try_load_program`, for a program the caller already opened through the backend (`file`; the
   *        kernel's `AT_EXECFD`, which binfmt_misc passes for execute-only binaries). The loader owns `file` and
   *        closes it, whether or not the load succeeds; `path` names the program, and its directory is the
   *        program's `$ORIGIN`.
   */
  [[nodiscard]] reloco::result<object_id> try_load_program_file(typename traits::file_type file,
                                                                reloco::string_view path, program_start start,
                                                                init_plan &plan) noexcept {
    error_.clear();
    if (program_ != no_object) {
      traits::close(ctx_, file);
      note("the program is loaded already");
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    program_file_ = file;
    start_ = start;
    loading_program_ = true;
    auto loaded =
        try_open_in(path, open_mode{.global = true, .nodelete = true, .lazy = start.lazy}, base_namespace, plan);
    loading_program_ = false;
    if (program_file_.has_value()) {
      traits::close(ctx_, *program_file_); // never reached the root mapping (an error before it)
      program_file_.reset();
    }
    return loaded;
  }

  /**
   * @brief Like `try_load_program`, for a program the kernel mapped already (`image`, from
   *        `os::can_query_preloaded_images`): it is adopted, not mapped, then linked, and its initializers run
   *        (preinit array first). `path` names it (`AT_EXECFN`).
   */
  [[nodiscard]] reloco::result<object_id> try_adopt_program(const os::preloaded_image &image, reloco::string_view path,
                                                            program_start start, init_plan &plan) noexcept {
    error_.clear();
    if (program_ != no_object) {
      note("the program is loaded already");
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    adopting_ = image;
    start_ = start;
    loading_program_ = true;
    auto loaded =
        try_open_in(path, open_mode{.global = true, .nodelete = true, .lazy = start.lazy}, base_namespace, plan);
    loading_program_ = false;
    adopting_.reset();
    return loaded;
  }

  /**
   * @brief Adopts the loader's own image (`image`, already relocated by itself) as a loaded object named `path`,
   *        kept loaded and outside the global scope: objects that name it in `DT_NEEDED` find it by its soname.
   */
  [[nodiscard]] reloco::result<object_id> try_adopt_loader(const os::preloaded_image &image, reloco::string_view path,
                                                           init_plan &plan) noexcept {
    error_.clear();
    adopting_ = image;
    adopting_loader_ = true;
    auto loaded = try_open_in(path, open_mode{.nodelete = true}, base_namespace, plan);
    adopting_loader_ = false;
    adopting_.reset();
    return loaded;
  }

  /** @brief The program `try_load_program` loaded, `no_object` if none. */
  [[nodiscard]] object_id program() const noexcept { return program_; }

  /** @brief The namespace object `id` belongs to. Checked tier: `id` must name a loaded object. */
  [[nodiscard]] namespace_id namespace_of(object_id id) const noexcept {
    RELOCO_ASSERT(live(id), "loader: not a loaded object");
    return at(id).ns;
  }

  /** @brief How many symbol references were bound as saved, without looking them up (`loader_options::cache_bindings`).
   */
  [[nodiscard]] std::size_t bindings_reused() const noexcept { return bindings_reused_; }

private:
  [[nodiscard]] reloco::result<object_id> try_open_in(reloco::string_view name, open_mode mode, namespace_id ns,
                                                      init_plan &plan) noexcept {
    auto existing = find_loaded(name, ns);
    if (existing.has_value()) {
      return try_reopen(*existing, mode);
    }
    if (mode.noload) {
      // RTLD_NOLOAD under another name of a loaded file (a path: bare names match by soname above).
      if constexpr (os::can_identify_files<Tag>) {
        if (name.find('/') != reloco::string_view::npos) {
          auto file = traits::try_open(ctx_, name);
          if (file.has_value()) {
            auto identity = traits::try_file_identity(ctx_, *file);
            traits::close(ctx_, *file);
            auto loaded = identity.has_value() ? find_by_identity(*identity, ns)
                                               : reloco::result<object_id>(reloco::unexpected(identity.error()));
            if (loaded.has_value()) {
              return try_reopen(*loaded, mode);
            }
          }
        }
      }
      return reloco::unexpected(reloco::error::not_found);
    }
    const std::size_t tls_modules_before = tls_modules_.size();
    const tls::static_tls_layout<arch::host_arch> tls_layout_before(tls_layout_);
    const std::size_t tls_align_before = tls_max_align_;
    reloco::sso_vector<object_id, 8> added(alloc_);
    report_activity(ns, audit_activity::adding);
    auto loaded = try_load_new(name, added, ns);
    if (loaded.has_value() && (added.empty() || added[0] != *loaded)) {
      // The name led to a file that is loaded already under another name: open that object again.
      report_activity(ns, audit_activity::consistent);
      return try_reopen(*loaded, mode);
    }
    if (loaded.has_value()) {
      auto linked = try_link(*loaded, added, mode, plan.order);
      if (!linked.has_value()) {
        loaded = reloco::unexpected(linked.error());
      }
    }
    if (!loaded.has_value()) {
      for (const object_id id : reloco::span<const object_id>(added)) {
        release_tls_module(id);
      }
      trim_tls_modules(tls_modules_before);
      tls_layout_ = tls::static_tls_layout<arch::host_arch>(tls_layout_before);
      tls_max_align_ = tls_align_before;
      discard(added);
      report_activity(ns, audit_activity::consistent);
      return reloco::unexpected(loaded.error());
    }
    initialize_late_static_tls(reloco::span<const object_id>(added));
    commit(*loaded, added, mode);
    if (loading_program_) {
      loading_program_ = false; // before running code that may open more objects
      program_ = *loaded;
      if (start_.main_tcb_size != 0U) {
        // The main thread's TLS, before any initializer can touch TLS. Nothing can be undone now: fatal.
        auto tp = try_allocate_thread_tls_locked(start_.main_tcb_size, start_.main_tcb_align, 0);
        const bool installed = tp.has_value() && [this, &tp] {
          RELOCO_UNSAFE("tp is the main thread's TLS block just set up, which the loader keeps for the process") {
            return traits::try_set_thread_pointer(ctx_, *tp).has_value();
          }
        }();
        if (!installed) {
          traits::debug_write(ctx_, "microlinker: cannot set up the main thread's TLS\n");
          traits::terminate(ctx_, 127);
        }
      }
      plan.preinit = program_; // its preinit array runs first, ahead of every initializer
    }
    report_activity(ns, audit_activity::consistent);
    return *loaded; // the initializers in plan.order run once the state is released
  }

public:

  /**
   * @brief Drops one open of `id` (`dlclose`), then unloads every object nothing keeps loaded any more, running
   *        their finalizers first (latest initialized first).
   * @return `error::invalid_argument` (with a message) if `id` is not an open object.
   */
  [[nodiscard]] reloco::result<void> try_close(object_id id) noexcept {
    error_.clear();
    if (!live(id) || at(id).open_count == 0U) {
      note("invalid handle");
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    --at_mut(id).open_count;
    return {}; // the owning loader collects what this released
  }

  /**
   * @brief Run-time address of the first definition of `symbol` in namespace `ns`'s global scope
   *        (`dlsym(RTLD_DEFAULT)`). An empty `version` asks for the default version, another the definition in
   *        exactly that version (`dlvsym`).
   */
  [[nodiscard]] reloco::result<unsigned long> try_lookup(reloco::string_view symbol,
                                                         reloco::string_view version = {},
                                                         namespace_id ns = base_namespace) noexcept {
    if (!namespace_live(ns)) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const elf::version_request request = request_of(version);
    auto found = try_find_in(reloco::span<const object_id>(space(ns).scope), symbol, request, no_object);
    if (!found.has_value() && found.error() == reloco::error::not_found) {
      found = try_find_builtin(symbol);
    }
    return address_of(found);
  }

  /** @brief Like `try_lookup`, in `handle`'s search list: the object, then its dependencies (`dlsym(handle)`). */
  [[nodiscard]] reloco::result<unsigned long> try_lookup_in(object_id handle, reloco::string_view symbol,
                                                            reloco::string_view version = {}) noexcept {
    if (!live(handle)) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    reloco::vector<object_id> built(alloc_);
    const reloco::span<const object_id> order = RELOCO_TRY(try_search_order(handle, built));
    auto found = try_find_in(order, symbol, request_of(version), no_object);
    if (!found.has_value() && found.error() == reloco::error::not_found) {
      found = try_find_builtin(symbol);
    }
    return address_of(found);
  }

  /**
   * @brief Like `try_lookup`, for the next definition after the object holding `caller` (`dlsym(RTLD_NEXT)`): in
   *        the search list of the root that object was loaded with, after the object itself.
   * @return `error::invalid_argument` if `caller` is in no loaded object.
   */
  [[nodiscard]] reloco::result<unsigned long> try_lookup_next(unsigned long caller,
                                                              reloco::string_view symbol,
                                                              reloco::string_view version = {}) noexcept {
    const object_id from = RELOCO_TRY(find_containing(caller));
    const object_id root = at(from).loaded_by == no_object ? from : at(from).loaded_by;
    reloco::vector<object_id> built(alloc_);
    const reloco::span<const object_id> order = RELOCO_TRY(try_search_order(root, built));
    std::size_t position = 0;
    while (position < order.size() && order[position] != from) {
      ++position;
    }
    const std::size_t after = position < order.size() ? position + 1U : order.size();
    auto found = try_find_in(order.subspan(after), symbol, request_of(version), no_object);
    if (!found.has_value() && found.error() == reloco::error::not_found) {
      found = try_find_builtin(symbol);
    }
    return address_of(found);
  }

  /**
   * @brief The object holding `address`, and the symbol whose extent holds it (`dladdr`): a defined, non-TLS
   *        symbol with `value <= address < value + size`, or exactly `address` when its size is 0; the highest such.
   * @return `error::not_found` if no loaded object holds `address`. Valid until the object is unloaded.
   */
  [[nodiscard]] reloco::result<address_info>
  try_find_address(unsigned long address) const & noexcept RELOCO_LIFETIMEBOUND {
    const object_id id = RELOCO_TRY(find_containing(address));
    const loaded_object &object = at(id);
    address_info info{.object = id, .path = object.path_view(), .base = object.image.pages.range().base};
    const elf::image_view view = object.view();
    auto count = elf::try_symbol_count(view, object.dynamic);
    if (!count.has_value()) {
      return info; // no hash table: the object, without a symbol
    }
    bool found = false;
    elf::symbol best{};
    for (unsigned long index = 1; index < *count; ++index) {
      auto sym = elf::try_read_symbol(view, object.dynamic, index);
      if (!sym.has_value()) {
        break;
      }
      if (!sym->defined() || sym->shndx == elf::shn_abs || sym->value == 0U || sym->type() == elf::stt_tls) {
        continue;
      }
      const unsigned long start = object.image.runtime(sym->value);
      const bool inside = address >= start && (sym->size == 0U ? address == start : address - start < sym->size);
      if (inside && (!found || sym->value > best.value)) {
        best = *sym;
        found = true;
      }
    }
    if (found) {
      auto name = elf::try_symbol_name(view, object.dynamic, best);
      if (name.has_value()) {
        info.symbol = *name;
        info.symbol_address = object.image.runtime(best.value);
      }
    }
    return info;
  }
  reloco::result<address_info> try_find_address(unsigned long address) const && = delete;

private:
  /// Where `for_each_phdr` is: the namespace, and the load serial of the last object it reported there (with the
  /// position just after it, which still holds unless the load order changed).
  struct phdr_cursor {
    namespace_id ns = 0;
    std::size_t index = 0;
    std::uint64_t serial = 0;
  };

  /// Copies what `dl_iterate_phdr` reports of the object after `cursor` to `info` and moves past it; false when
  /// there is none. Inside the lookup gate (or with the loader lock).
  bool next_phdr(phdr_cursor &cursor, phdr_info &info, bool thread_blocks) const noexcept {
    for (; cursor.ns <= namespaces_.size(); ++cursor.ns) {
      if (namespace_live(cursor.ns)) {
        const reloco::span<const object_id> order(space(cursor.ns).load_order);
        std::size_t index = cursor.index;
        // Serials grow along the load order: when the order changed, find the first object after the last one.
        const bool moved = cursor.serial != 0U && (index == 0U || index > order.size() ||
                                                   at(order[index - 1U]).load_serial != cursor.serial);
        if (moved) {
          index = 0;
          while (index < order.size() && at(order[index]).load_serial <= cursor.serial) {
            ++index;
          }
        }
        if (index < order.size()) {
          const loaded_object &object = at(order[index]);
          info = info_of(object, thread_blocks);
          cursor.index = index + 1U;
          cursor.serial = object.load_serial;
          return true;
        }
      }
      cursor.index = 0;
      cursor.serial = 0;
    }
    return false;
  }

public:

  /** @brief What `dl_iterate_phdr` reports of object `id` (`dlinfo` `RTLD_DI_PHDR`, `RTLD_DI_TLS_MODID`). */
  [[nodiscard]] phdr_info describe(object_id id) const & noexcept RELOCO_LIFETIMEBOUND {
    return info_of(at(id), false);
  }
  phdr_info describe(object_id id) const && = delete;

  /** @brief The directory `$ORIGIN` stands for in object `id`'s search paths (`dlinfo` `RTLD_DI_ORIGIN`). */
  [[nodiscard]] reloco::string_view origin(object_id id) const & noexcept RELOCO_LIFETIMEBOUND {
    return directory_of(at(id).path_view());
  }
  reloco::string_view origin(object_id id) const && = delete;

  /** @brief Where a directory of `for_each_search_directory` comes from. */
  enum class search_source : std::uint8_t {
    rpath,        ///< The object's `DT_RPATH` (only without `DT_RUNPATH`).
    library_path, ///< `loader_options::library_path` (`LD_LIBRARY_PATH`; not in secure mode).
    runpath,      ///< The object's `DT_RUNPATH`.
    system,       ///< `loader_options::system_path`.
  };

  /**
   * @brief Calls `fn(directory, source)` for each directory searched, in order, for a dependency of object `id`
   *        named without a `/` (`dlinfo` `RTLD_DI_SERINFO`): `$ORIGIN` expanded, entries secure mode or an
   *        unsupported token rule out left out, an empty entry as `.`. `directory` is NUL-terminated and lives
   *        for the call. Stops at the first non-zero result of `fn` and returns it, else 0.
   */
  template <typename Fn> int for_each_search_directory(object_id id, const Fn &fn) const noexcept {
    const loaded_object &from = at(id);
    const elf::image_view view = from.view();
    const reloco::string_view origin_dir = directory_of(from.path_view());
    const auto rpath = from.dynamic.try_rpath(view);
    const auto runpath = from.dynamic.try_runpath(view);
    const reloco::array<reloco::string_view, 4> lists = {
        rpath.has_value() && !runpath.has_value() ? *rpath : reloco::string_view(),
        secure_ ? reloco::string_view() : options_.library_path,
        runpath.has_value() ? *runpath : reloco::string_view(),
        options_.system_path,
    };
    constexpr reloco::array<search_source, 4> sources = {search_source::rpath, search_source::library_path,
                                                         search_source::runpath, search_source::system};
    path_buffer directory{};
    for (std::size_t index = 0; index < lists.size(); ++index) {
      const bool own_paths = index == 0U || index == 2U; // as try_search: the object's DT_RPATH / DT_RUNPATH
      reloco::string_view list = lists[index];
      reloco::string_view entry{};
      bool more = !list.empty();
      while (next_path_entry(list, entry, more)) {
        if ((secure_ && own_paths && !trusted_entry(entry)) ||
            !try_build_candidate(entry, origin_dir, "", directory).has_value()) {
          continue;
        }
        if (directory.size() > 1U) {
          directory.truncate(directory.size() - 1U); // the '/' try_build_candidate puts before a name
        }
        const int result = fn(directory.view(), sources[index]);
        if (result != 0) {
          return result;
        }
      }
    }
    return 0;
  }

  /** @brief Ids of namespace `ns`'s global scope, in lookup order. Valid until the next open or close. */
  [[nodiscard]] reloco::span<const object_id> scope(namespace_id ns = base_namespace) const & noexcept
      RELOCO_LIFETIMEBOUND {
    return namespace_live(ns) ? reloco::span<const object_id>(space(ns).scope) : reloco::span<const object_id>();
  }
  reloco::span<const object_id> scope(namespace_id ns = base_namespace) const && = delete;

private:
  /// What `dl_iterate_phdr` reports of `object`; `thread_blocks` adds the calling thread's TLS block (only for
  /// threads whose TLS this loader set up).
  [[nodiscard]] phdr_info info_of(const loaded_object &object RELOCO_LIFETIMEBOUND,
                                  bool thread_blocks) const & noexcept RELOCO_LIFETIMEBOUND {
    const bool mapped = object.image.phdr != 0U;
    return phdr_info{.load_bias = object.image.load_bias,
                     .name = object.path_view(),
                     .phdr = mapped ? object.image.runtime(object.image.phdr) : 0UL,
                     .phnum = mapped ? object.image.phnum : 0U,
                     .adds = adds_,
                     .subs = subs_,
                     .tls_module = object.tls_module,
                     .tls_data = thread_blocks ? thread_block_of(object) : 0UL};
  }
  phdr_info info_of(const loaded_object &object, bool thread_blocks) const && = delete;

public:

  /**
   * @brief Allocates and initializes one thread's TLS: the static blocks, a TCB of `tcb_size` bytes for libc
   *        (aligned to `tcb_align`) and the DTV. Returns the thread pointer to install.
   *
   * Variant II (x86): the TCB starts at the thread pointer, with the self pointer in its first word and the DTV
   * pointer in the second, and `tcb_size` is at least two words. Variant I (Arm, AArch64, RISC-V): the TCB sits
   * just below the thread pointer (below the DTV word on RISC-V). The first allocation freezes the static TLS
   * area: objects loaded later get dynamically allocated blocks, and one that requires static TLS is refused.
   *
   * `copy_from`, if not 0, is an existing thread pointer whose libc TCB bytes are copied into the new TCB; the
   * words the loader owns (the self and DTV pointers) are set for the new thread afterwards.
   *
   * Allocating activates the loader (`try_activate`), as `__tls_get_addr` must reach it.
   * @return The thread pointer, or `error::already_exists` if another loader is active, `error::invalid_argument`
   *         for a bad alignment, or the allocator's error.
   */
  [[nodiscard]] reloco::result<unsigned long> try_allocate_thread_tls(std::size_t tcb_size, std::size_t tcb_align,
                                                                       unsigned long copy_from = 0) noexcept {
    return try_allocate_thread_tls_locked(tcb_size, tcb_align, copy_from);
  }

  /** @brief Frees TLS from `try_allocate_thread_tls`; `thread_pointer` must no longer be in use. */
  void free_thread_tls(unsigned long thread_pointer) noexcept {
    free_thread_tls_locked(thread_pointer);
  }

  /**
   * @brief Frees the dynamically allocated TLS blocks (objects loaded after threads existed) of the thread
   *        `thread_pointer`, which is exiting; its static blocks and TCB stay until `free_thread_tls`. A later TLS
   *        access from that thread would allocate fresh blocks.
   */
  void release_dynamic_tls(unsigned long thread_pointer) noexcept {
    release_dynamic_tls_locked(thread_pointer);
  }

  /** @brief Number of loaded objects. */
  [[nodiscard]] std::size_t object_count() const noexcept {
    std::size_t count = 0;
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      count += objects_[index] ? 1U : 0U;
    }
    return count;
  }

  /** @brief Whether `id` names a loaded object. */
  [[nodiscard]] bool is_loaded(object_id id) const noexcept { return live(id); }

  /** @brief Object `id`. Checked tier: `id` must name a loaded object of this loader. */
  [[nodiscard]] const loaded_object &object(object_id id) const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_ASSERT(live(id), "loader: not a loaded object");
    return *objects_[id];
  }
  const loaded_object &object(object_id id) const && = delete;


  /** @brief Why the last failed operation failed, or empty. */
  [[nodiscard]] reloco::string_view last_error() const & noexcept RELOCO_LIFETIMEBOUND { return error_.view(); }
  reloco::string_view last_error() const && = delete;

private:
  static constexpr std::size_t header_bytes = 4096;

  /// Id of `objects_[index]`. `try_map_path` keeps the object count below `UINT32_MAX`, so the mask never cuts.
  [[nodiscard]] static object_id id_of(std::size_t index) noexcept {
    RELOCO_ASSERT(index < std::size_t{UINT32_MAX}, "loader: object index out of range");
    return static_cast<object_id>(index & 0xffffffffU);
  }

  /// Whether `id` names a loaded object. A slot is empty after its object was unloaded, until a load reuses it.
  [[nodiscard]] bool live(object_id id) const noexcept { return id < objects_.size() && objects_[id]; }

  /// Object `id`. Every object is boxed and keeps its address while it is loaded, however `objects_` grows.
  [[nodiscard]] const loaded_object &at(object_id id) const & noexcept RELOCO_LIFETIMEBOUND { return *objects_[id]; }
  const loaded_object &at(object_id id) const && = delete;
  /// Object `id`, to change.
  [[nodiscard]] loaded_object &at_mut(object_id id) & noexcept RELOCO_LIFETIMEBOUND { return *objects_[id]; }
  loaded_object &at_mut(object_id id) && = delete;

  /// Tells the library service the process forked (`os::can_provide_libraries`): what it provided is still loaded.
  void forked() noexcept {
    if constexpr (os::can_provide_libraries<Tag>) {
      const os::loaded_libraries<library_handle> libraries(this, provided_.size(), &provided_entry);
      traits::library_service_forked(ctx_, libraries);
    }
  }

  /// Appends to `error_`, truncating silently: a diagnostic must never be the reason an operation fails.
  void note(reloco::string_view text) noexcept { append_note(error_, text); }

  /// Appends `text` to `error`, truncated to its capacity. Static, so that a caller can write `error_` while it
  /// reads `objects_`: disjoint fields, where calling `note` would need the whole state.
  static void append_note(reloco::inline_string<error_capacity> &error, reloco::string_view text) noexcept {
    const std::size_t room = error_capacity - error.size();
    static_cast<void>(error.try_append(text.substr(0, room)));
  }

  /// `note` of object `id`'s path.
  void note_path(object_id id) noexcept { append_note(error_, objects_[id]->path_view()); }

  /// Reports that reference `index` of `id` found no definition.
  void note_undefined(object_id id, std::uint32_t index) noexcept {
    const loaded_object &from = *objects_[id];
    const elf::image_view view = from.view();
    auto sym = elf::try_read_symbol(view, from.dynamic, index);
    auto name = sym.has_value() ? elf::try_symbol_name(view, from.dynamic, *sym)
                                : reloco::result<reloco::string_view>(reloco::unexpected(sym.error()));
    auto version = try_requested_version(from, index);
    append_note(error_, "undefined symbol ");
    append_note(error_, name.has_value() ? *name : reloco::string_view("?"));
    if (version.has_value() && !version->name.empty()) {
      append_note(error_, version->hidden ? "@" : "@@");
      append_note(error_, version->name);
    }
    append_note(error_, " (referenced by ");
    append_note(error_, from.path_view());
    append_note(error_, ")");
  }

  [[nodiscard]] bool matches(const loaded_object &object, reloco::string_view name) const noexcept {
    const reloco::string_view path = object.path_view();
    if (name.find('/') != reloco::string_view::npos) {
      return path == name;
    }
    auto soname = object.dynamic.try_soname(object.view());
    if (soname.has_value()) {
      return *soname == name;
    }
    return file_name_of(path) == name;
  }

  [[nodiscard]] reloco::result<object_id> find_loaded(reloco::string_view name, namespace_id ns) const noexcept {
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      // An object being unloaded is gone as far as names go: opening it again loads a fresh copy.
      if (objects_[index] && objects_[index]->ns == ns && !objects_[index]->closing &&
          matches(*objects_[index], name)) {
        return id_of(index);
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// The loaded object whose mapping holds `address`.
  [[nodiscard]] reloco::result<object_id> find_containing(unsigned long address) const noexcept {
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (objects_[index]) {
        const os::address_range range = objects_[index]->image.pages.range();
        if (address >= range.base && address - range.base < range.size) {
          return id_of(index);
        }
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// The next name of the preload list `names` (colon or space separated) at or after `start`, which moves past it;
  /// empty at the end. In secure mode a path is reported and skipped.
  [[nodiscard]] reloco::string_view next_preload(reloco::string_view names RELOCO_LIFETIMEBOUND,
                                                 std::size_t &start) noexcept {
    while (start < names.size()) {
      std::size_t end = start;
      while (end < names.size() && names[end] != ':' && names[end] != ' ') {
        ++end;
      }
      const reloco::string_view name = names.substr(start, end - start);
      start = end + 1U;
      if (name.empty()) {
        continue;
      }
      if (secure_ && name.find('/') != reloco::string_view::npos) {
        report_preload(name, "a path is not allowed in secure mode");
        continue;
      }
      return name;
    }
    return {};
  }

  /// Moves the base scope entries from `from` on (what a preload just added) to the end of the preloads.
  void move_to_front(std::size_t from) noexcept {
    const lookup_write_guard<Tag> writing(writer_);
    auto &scope = space_mut(base_namespace).scope;
    const std::size_t moved = scope.size() - from;
    // [preload_end_, from) then the new entries becomes the new entries then [preload_end_, from).
    reloco::span<object_id>(scope).subspan(preload_end_).rotate_left(from - preload_end_);
    preload_end_ += moved;
  }

  /// A preload that was skipped, on the diagnostics output (glibc prints the same kind of line).
  void report_preload(reloco::string_view name, reloco::string_view reason) const noexcept {
    microfmt::buffer_sink<log::line_capacity> line;
    microfmt::format_to(line.as_sink(), "microlinker: object {} from the preload list cannot be loaded: {}; ignored\n",
                        name, reason);
    traits::debug_write(ctx_, line.view());
  }

  /// Opens and maps `path`, stores it in a free slot of `objects_` (not yet in any scope) and appends its id to
  /// `added`.
  [[nodiscard]] reloco::result<object_id> try_map_path(reloco::string_view path,
                                                       reloco::sso_vector<object_id, 8> &added) noexcept {
    const typename traits::file_type file = RELOCO_TRY(traits::try_open(ctx_, path));
    return try_map_opened(file, path, added);
  }

  /// Asks the library service (`os::can_provide_libraries`) for `name` and maps what it hands over; keeps its
  /// handle until the object is unmapped. `error::not_found` when there is no service or it does not have `name`.
  [[nodiscard]] reloco::result<object_id> try_map_provided(reloco::string_view name,
                                                           reloco::sso_vector<object_id, 8> &added) noexcept {
    if constexpr (os::can_provide_libraries<Tag>) {
      RELOCO_RETURN_IF_ERROR(provided_.try_reserve(provided_.size() + 1U)); // so recording the handle cannot fail
      const auto provided = RELOCO_TRY(traits::try_provide_library(ctx_, name));
      const std::size_t added_before = added.size();
      auto mapped = try_map_opened(provided.file, name, added);
      if (!mapped.has_value()) {
        traits::release_library(ctx_, provided.handle);
        // The service had it, so the search must not go on as if it did not.
        return reloco::unexpected(mapped.error() == reloco::error::not_found ? reloco::error::io_error
                                                                              : mapped.error());
      }
      if (added.size() == added_before) {
        traits::release_library(ctx_, provided.handle); // a file already loaded: that object keeps its own handle
        return *mapped;
      }
      RELOCO_RETURN_IF_ERROR(provided_.try_push_back(provided_record{.object = *mapped, .handle = provided.handle}));
      return *mapped;
    } else {
      static_cast<void>(name);
      static_cast<void>(added);
      return reloco::unexpected(reloco::error::not_found);
    }
  }

  /**
   * Registers the image of `object` (about to become object `id`) with the kernel (`can_register_images`), as
   * Haiku's runtime_loader does: right after mapping, before relocation, so that a fault in relocation, an IFUNC
   * resolver or an initializer is already attributed to the image. Images the kernel mapped are its own already.
   * A refusal fails the load.
   */
  [[nodiscard]] reloco::result<void> try_register_image(const loaded_object &object, object_id id) noexcept {
    if constexpr (os::can_register_images<Tag>) {
      if (object.image.pages.adopted()) {
        return {};
      }
      RELOCO_RETURN_IF_ERROR(registered_.try_reserve(registered_.size() + 1U)); // so recording cannot fail
      const mapped_image &image = object.image;
      auto soname = object.dynamic.try_soname(object.view());
      const os::image_info info{
          .path = object.path_view(),
          .soname = soname.has_value() ? *soname : reloco::string_view(),
          .mapping = image.pages.range(),
          .load_bias = image.load_bias,
          .dynamic = image.dynamic.size != 0U ? image.runtime(image.dynamic.vaddr) : 0UL,
          .entry = image.entry != 0U ? image.runtime(image.entry) : 0UL,
          .machine = arch::arch_traits<arch::host_arch>::machine,
      };
      auto handle = traits::try_register_image(ctx_, info);
      if (!handle.has_value()) {
        note(object.path_view());
        note(": the kernel refused to register the image");
        return reloco::unexpected(handle.error());
      }
      RELOCO_RETURN_IF_ERROR(registered_.try_push_back(registered_record{.object = id, .handle = *handle}));
    } else {
      static_cast<void>(object);
      static_cast<void>(id);
    }
    return {};
  }

  /// Unregisters the image of `id` from the kernel, if it was registered. Call before `id` is unmapped.
  void unregister_image(object_id id) noexcept {
    if constexpr (os::can_register_images<Tag>) {
      for (std::size_t index = 0; index < registered_.size(); ++index) {
        if (registered_[index].object == id) {
          traits::unregister_image(ctx_, registered_[index].handle);
          static_cast<void>(registered_.try_erase_at(index)); // in range: cannot fail
          return;
        }
      }
    } else {
      static_cast<void>(id);
    }
  }

  /// Gives the library service back its handle on `id`, if `id` came from it. Call when `id` is unmapped.
  void release_provided(object_id id) noexcept {
    if constexpr (os::can_provide_libraries<Tag>) {
      for (std::size_t index = 0; index < provided_.size(); ++index) {
        if (provided_[index].object == id) {
          traits::release_library(ctx_, provided_[index].handle);
          static_cast<void>(provided_.try_erase_at(index)); // in range: cannot fail
          return;
        }
      }
    } else {
      static_cast<void>(id);
    }
  }

  /// Unmaps `id`, gives back its service handle and frees its slot (`trim_slots` afterwards).
  void drop_object(object_id id) noexcept {
    unregister_image(id); // while the image is still mapped, as the kernel last saw it
    unmap_image<Tag>(ctx_, at_mut(id).image);
    release_provided(id);
    objects_[id].reset();
  }

  /// `drop_object` for an object an iteration under way may have reported: frees its slot and its kernel
  /// registration, but keeps its memory, its mapping and its service handle until `reclaim_retired`.
  void retire_object(object_id id) noexcept {
    unregister_image(id);
    if constexpr (os::can_provide_libraries<Tag>) {
      for (provided_record &record : provided_) {
        if (record.object == id) {
          record.object = no_object; // its slot may be reused: released with the rest of the retired objects
        }
      }
    }
    reloco::unique_ptr<loaded_object> object = reloco::take(objects_[id]);
    object->next_retired = reloco::take(retired_);
    retired_ = std::move(object);
  }

  /// Unmaps and frees the retired objects once no iteration is under way (`force`: none can be). Loader lock held.
  void reclaim_retired(bool force) noexcept {
    if (!retired_ || (!force && iterating_.load(std::memory_order_acquire) != 0U)) {
      return;
    }
    while (retired_) {
      reloco::unique_ptr<loaded_object> object = reloco::take(retired_);
      // One at a time: no recursion through the chain.
      retired_ = reloco::take(object->next_retired);
      unmap_image<Tag>(ctx_, object->image);
    }
    if constexpr (os::can_provide_libraries<Tag>) {
      const reloco::value_ref<const context_type> ctx = ctx_;
      provided_.retain([ctx](const provided_record &record) noexcept {
        if (record.object != no_object) {
          return true;
        }
        traits::release_library(ctx, record.handle);
        return false;
      });
    }
  }

  /// Maps `file` (opened as `path`, closed here) like `try_map_path`. When the backend identifies files and this
  /// one is loaded already in the namespace being loaded into (under another name: a symlink, a hard link, another
  /// directory), that object is the result and nothing is mapped or added.
  [[nodiscard]] reloco::result<object_id> try_map_opened(typename traits::file_type file, reloco::string_view path,
                                                         reloco::sso_vector<object_id, 8> &added) noexcept {
    reloco::optional<os::file_identity> identity{};
    if constexpr (os::can_identify_files<Tag>) {
      auto queried = traits::try_file_identity(ctx_, file);
      if (queried.has_value()) { // without an identity the file is simply not matched
        auto loaded = find_by_identity(*queried, loading_ns_);
        if (loaded.has_value()) {
          traits::close(ctx_, file);
          return *loaded;
        }
        identity = *queried;
      }
    }
    auto mapped = options_.verifier.has_value() ? try_map_verified(file, path) : try_map_file(file, file_name_of(path));
    traits::close(ctx_, file); // the mapping keeps the pages
    if (!mapped.has_value()) {
      return reloco::unexpected(mapped.error());
    }
    auto stored = try_store_mapped(std::move(*mapped), path, added);
    if (stored.has_value()) {
      at_mut(*stored).file_id = identity;
    }
    return stored;
  }

  /// The object of namespace `ns` loaded from the file `identity` names, unless it is being unloaded.
  [[nodiscard]] reloco::result<object_id> find_by_identity(const os::file_identity &identity,
                                                           namespace_id ns) const noexcept {
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      const auto &object = objects_[index];
      if (object && object->ns == ns && !object->closing && object->file_id.has_value() &&
          *object->file_id == identity) {
        return id_of(index);
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// Stores the image `mapped` (unmapped here on failure, unless adopted) as a new object named `path`.
  [[nodiscard]] reloco::result<object_id> try_store_mapped(mapped_image mapped_value RELOCO_LIFETIME_CAPTURE_BY_THIS,
                                                           reloco::string_view path,
                                                           reloco::sso_vector<object_id, 8> &added) noexcept {
    reloco::result<mapped_image> mapped(std::move(mapped_value));
    std::size_t slot = 0;
    while (slot < objects_.size() && objects_[slot]) {
      ++slot;
    }
    reloco::result<void> reserved{};
    if (slot == objects_.size()) {
      if (objects_.size() >= std::size_t{UINT32_MAX}) {
        reserved = reloco::unexpected(reloco::error::capacity_exceeded);
      } else {
        // Reserved before storing, so that storing the object cannot fail. Growing may move the table.
        const lookup_write_guard<Tag> writing(writer_);
        reserved = objects_.try_reserve(objects_.size() + 1U);
      }
    }
    if (reserved.has_value()) {
      reserved = added.try_reserve(added.size() + 1U);
    }
    if (!reserved.has_value()) {
      unmap_image<Tag>(ctx_, *mapped);
      return reloco::unexpected(reserved.error());
    }
    // The box first, the image moved in once it exists: a failed allocation leaves the image to unmap here.
    auto allocated = reloco::unique_ptr<loaded_object>::try_allocate(alloc_, mapped_image(alloc_), alloc_);
    if (!allocated.has_value()) {
      unmap_image<Tag>(ctx_, *mapped);
      return reloco::unexpected(allocated.error());
    }
    reloco::unique_ptr<loaded_object> object = std::move(*allocated);
    object->image = std::move(*mapped);
    auto ready = try_parse_dynamic(*object);
    reloco::result<void> stored{};
    if (ready.has_value()) {
      object->dynamic = *ready;
      stored = try_check_object(*object, path);
      if (stored.has_value()) {
        stored = try_store_path(*object, path);
      }
    } else {
      stored = reloco::unexpected(ready.error());
    }
    if (stored.has_value()) {
      stored = try_register_image(*object, id_of(slot)); // the last step that can fail
    }
    if (!stored.has_value()) {
      unmap_image<Tag>(ctx_, object->image);
      return reloco::unexpected(stored.error());
    }
    object->id = id_of(slot);
    const lookup_write_guard<Tag> writing(writer_);
    if (slot == objects_.size()) {
      RELOCO_RETURN_IF_ERROR(objects_.try_push_back(std::move(object))); // capacity reserved above: cannot fail
    } else {
      objects_[slot] = std::move(object);
    }
    RELOCO_RETURN_IF_ERROR(added.try_push_back(id_of(slot))); // reserved above
    return id_of(slot);
  }

  /// `try_map_file` for a file that `loader_options::verifier` must accept first.
  [[nodiscard]] reloco::result<mapped_image> try_map_verified(typename traits::file_type file,
                                                              reloco::string_view path) noexcept {
    const std::uint64_t size = RELOCO_TRY(traits::try_file_size(ctx_, file));
    reloco::vector<std::byte> contents(alloc_);
    RELOCO_RETURN_IF_ERROR(contents.try_resize(RELOCO_TRY(reloco::try_from<std::size_t>(size))));
    std::size_t done = 0;
    while (done < contents.size()) {
      const std::size_t read =
          RELOCO_TRY(traits::try_read(ctx_, file, done, reloco::span<std::byte>(contents).subspan(done)));
      if (read == 0U) {
        return reloco::unexpected(reloco::error::io_error); // cut short meanwhile
      }
      done += read;
    }
    const reloco::span<const std::byte> bytes(contents);
    // Not an ELF file, or for another machine: a search goes on, as without a verifier.
    if (!arch::matches<arch::host_arch>(RELOCO_TRY(elf::elf_file::try_parse(bytes, size)))) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    const auto verified = options_.verifier->verify(path, bytes);
    if (!verified.has_value() || verified->empty()) {
      note(path);
      note(": no valid signature; ");
      return reloco::unexpected(reloco::error::security_violation);
    }
    const elf::elf_file elf = RELOCO_TRY(elf::elf_file::try_parse(*verified, verified->size()));
    reloco::optional<reloco::span<const std::byte>> copy{};
    if (!options_.verified_files_are_immutable) {
      copy = *verified;
    }
    return try_map_image<Tag>(ctx_, file, elf, alloc_, file_name_of(path), copy);
  }

  [[nodiscard]] reloco::result<mapped_image> try_map_file(typename traits::file_type file,
                                                          reloco::string_view name) noexcept {
    reloco::array<std::byte, header_bytes> header{};
    const std::uint64_t size = RELOCO_TRY(traits::try_file_size(ctx_, file));
    if (size == 0U) {
      return reloco::unexpected(reloco::error::invalid_argument); // empty: not an ELF file
    }
    const reloco::span<std::byte> buffer(header);
    const std::size_t prefix = size < header_bytes ? static_cast<std::size_t>(size) : header_bytes;
    const reloco::span<std::byte> want = RELOCO_TRY(buffer.try_first(prefix));
    const std::size_t read = RELOCO_TRY(traits::try_read(ctx_, file, 0, want));
    const reloco::span<const std::byte> bytes = RELOCO_TRY(reloco::span<const std::byte>(header).try_first(read));
    const elf::elf_file elf = RELOCO_TRY(elf::elf_file::try_parse(bytes, size));
    return try_map_image<Tag>(ctx_, file, elf, alloc_, name);
  }

  [[nodiscard]] static reloco::result<elf::dynamic_info> try_parse_dynamic(const loaded_object &object) noexcept {
    if (!object.image.dynamic.present()) {
      return reloco::unexpected(reloco::error::invalid_argument); // not a dynamic object
    }
    return elf::dynamic_info::try_parse(object.view(), object.image.dynamic.vaddr, object.image.dynamic.size);
  }

  /// Policy checks on a freshly mapped object, before it joins the loader.
  [[nodiscard]] reloco::result<void> try_check_object(const loaded_object &object, reloco::string_view path) noexcept {
    if ((object.image.stack_flags & elf::pf_x) != 0U) {
      // Refused outright, as glibc 2.41 does by default: making every thread's stack executable for one library
      // is not worth it. security_violation also stops the search from trying the next directory.
      note(path);
      note(": requires an executable stack");
      return reloco::unexpected(reloco::error::security_violation);
    }
    const elf::image_view view = object.view();
    // Validated now, so running them later (when failure can no longer be reported) cannot hit a bad table.
    for (const elf::table_range &table : {object.dynamic.init_array, object.dynamic.fini_array}) {
      if (table.size != 0U && !view.try_bytes(table.vaddr, table.size).has_value()) {
        note(path);
        note(": initializer or finalizer table outside the image");
        return reloco::unexpected(reloco::error::invalid_argument);
      }
    }
    return {};
  }

  [[nodiscard]] static reloco::result<void> try_store_path(loaded_object &object, reloco::string_view path) noexcept {
    return object.path.try_assign(path);
  }

  /// Whether a failure to load a search candidate means "try the next directory" rather than "fail the load".
  [[nodiscard]] static bool skippable(reloco::error error) noexcept {
    // Missing files, other architectures and non-ELF files in a search directory are normal.
    return error == reloco::error::not_found || error == reloco::error::unsupported_operation ||
           error == reloco::error::invalid_argument || error == reloco::error::permission_denied;
  }

  /// Tries each entry of `list` (colon-separated) as the directory of `name`; with `trusted_only`, only
  /// `trusted_entry` ones (an object's own search paths in secure mode).
  [[nodiscard]] reloco::result<object_id> try_search_list(reloco::string_view list, reloco::string_view origin,
                                                          reloco::string_view name,
                                                          reloco::sso_vector<object_id, 8> &added, audit_search kind,
                                                          object_id requester, bool trusted_only = false) noexcept {
    path_buffer candidate{};
    reloco::string_view entry{};
    bool more = !list.empty();
    while (next_path_entry(list, entry, more)) {
      if (trusted_only && !trusted_entry(entry)) {
        continue; // secure mode: $ORIGIN and relative entries could point anywhere the invoker likes
      }
      if (!try_build_candidate(entry, origin, name, candidate).has_value()) {
        continue; // unsupported token or too long: skip the entry, as glibc does
      }
      const reloco::string_view path = audited_name(options_.audit, candidate.view(), kind, audit_view(requester));
      if (path.empty()) {
        continue; // the auditor's wish
      }
      auto loaded = try_map_path(path, added);
      if (loaded.has_value() || !skippable(loaded.error())) {
        return loaded;
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// Finds `name` for `requester` (search.hpp order) and maps it. `name` must not be a view into the state (a name
  /// in a loaded image): mapping changes the state, so callers copy such a name first.
  [[nodiscard]] reloco::result<object_id> try_search(reloco::string_view name, object_id requester,
                                                     reloco::sso_vector<object_id, 8> &added) noexcept {
    name = audited_name(options_.audit, name, audit_search::name, audit_view(requester));
    return name.empty() ? reloco::result<object_id>(reloco::unexpected(reloco::error::not_found))
                        : try_search_as(name, requester, added);
  }

  /// `try_search` for the name the auditor agreed to.
  [[nodiscard]] reloco::result<object_id> try_search_as(reloco::string_view name, object_id requester,
                                                        reloco::sso_vector<object_id, 8> &added) noexcept {
    auto provided = try_map_provided(name, added);
    if (provided.has_value() || provided.error() != reloco::error::not_found) {
      return provided;
    }
    if (name.find('/') != reloco::string_view::npos) {
      return try_map_path(name, added);
    }
    // The requester's directory and its DT_RPATH / DT_RUNPATH, copied out of its image into one allocation first:
    // mapping a candidate changes the state they are read from.
    reloco::string paths(alloc_);
    std::size_t origin_size = 0;
    std::size_t rpath_size = 0;
    {
      const loaded_object &from = at(requester);
      const elf::image_view view = from.view();
      const reloco::string_view origin = directory_of(from.path_view());
      const auto rpath = from.dynamic.try_rpath(view);
      const auto runpath = from.dynamic.try_runpath(view);
      const reloco::string_view own_rpath = rpath.has_value() && !runpath.has_value() ? *rpath : reloco::string_view();
      const reloco::string_view own_runpath = runpath.has_value() ? *runpath : reloco::string_view();
      RELOCO_RETURN_IF_ERROR(paths.try_append_all(origin, own_rpath, own_runpath));
      origin_size = origin.size();
      rpath_size = own_rpath.size();
    }
    const reloco::string_view copied = paths.view();
    const reloco::string_view origin = copied.substr(0, origin_size);
    const reloco::array<reloco::string_view, 4> lists = {
        copied.substr(origin_size, rpath_size),
        secure_ ? reloco::string_view() : options_.library_path,
        copied.substr(origin_size + rpath_size),
        options_.system_path,
    };
    for (std::size_t index = 0; index < lists.size(); ++index) {
      const bool own_paths = index == 0U || index == 2U; // the object's DT_RPATH / DT_RUNPATH
      constexpr reloco::array<audit_search, 4> kinds = {audit_search::rpath, audit_search::library_path,
                                                        audit_search::runpath, audit_search::system};
      auto loaded = try_search_list(lists[index], origin, name, added, kinds[index], requester, secure_ && own_paths);
      if (loaded.has_value() || loaded.error() != reloco::error::not_found) {
        return loaded;
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// The root: a path is opened as given; a bare name is searched in the loader's own lists only.
  [[nodiscard]] reloco::result<object_id> try_load_root(reloco::string_view name,
                                                        reloco::sso_vector<object_id, 8> &added) noexcept {
    name = audited_name(options_.audit, name, audit_search::name, audit_view(opener_));
    if (name.empty()) {
      return reloco::unexpected(reloco::error::not_found); // the auditor's wish
    }
    auto provided = try_map_provided(name, added);
    if (provided.has_value() || provided.error() != reloco::error::not_found) {
      return provided;
    }
    if (name.find('/') != reloco::string_view::npos) {
      return try_map_path(name, added);
    }
    if (opener_ != no_object) {
      const object_id opener = opener_;
      opener_ = no_object; // only the root: its dependencies search from their own requesters
      return try_search_as(name, opener, added);
    }
    for (const audit_search kind : {audit_search::library_path, audit_search::system}) {
      const bool system = kind == audit_search::system;
      const reloco::string_view list =
          system ? options_.system_path : (secure_ ? reloco::string_view() : options_.library_path);
      auto loaded = try_search_list(list, ".", name, added, kind, no_object);
      if (loaded.has_value() || loaded.error() != reloco::error::not_found) {
        return loaded;
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /**
   * Stores the image the kernel mapped (`image`) as the new object `name`. The ELF header is where the segment
   * mapping file offset 0 starts; without `image.header` it is found through the program headers at
   * `image.phdr`, whose `PT_PHDR` gives the load bias.
   */
  [[nodiscard]] reloco::result<object_id> try_adopt_root(const os::preloaded_image &image, reloco::string_view name,
                                                         reloco::sso_vector<object_id, 8> &added) noexcept {
    const unsigned long page = traits::page_size(reloco::value_ref<const context_type>(ctx_));
    unsigned long header = image.header;
    if (header == 0U) {
      header = RELOCO_TRY(header_from_program_headers(image.phdr, image.phnum));
    }
    RELOCO_UNSAFE("The headers of a mapped image fit in its first page (try_parse checks the program headers are inside).")
    const reloco::span<const std::byte> first = unsafe_bytes(os::address_range{.base = header, .size = page});
    const elf::elf_file elf = RELOCO_TRY(elf::elf_file::try_parse(first, ~std::uint64_t{0}));
    unsigned long first_vaddr = 0;
    bool found = false;
    for (std::size_t index = 0; index < elf.program_header_count() && !found; ++index) {
      const elf::program_header phdr = elf.program_header_at(index);
      if (phdr.type == elf::pt_load && phdr.offset == 0U) {
        first_vaddr = phdr.vaddr;
        found = true;
      }
    }
    if (!found) {
      return reloco::unexpected(reloco::error::unsupported_operation); // the headers are not mapped
    }
    RELOCO_UNSAFE("image is one of the backend's preloaded images: the kernel mapped it there and keeps it mapped")
    mapped_image mapped = RELOCO_TRY(
        try_adopt_image<Tag>(reloco::value_ref<const context_type>(ctx_), elf, header - first_vaddr, alloc_));
    const object_id id = RELOCO_TRY(try_store_mapped(std::move(mapped), name, added));
    at_mut(id).prerelocated = adopting_loader_ || image.relocated;
    if constexpr (os::can_identify_files<Tag>) {
      // Never opened by the loader: open its path once for the identity, so another name for the file finds it.
      // Best effort: a name that is not a path (or a file gone since) just leaves it unidentified.
      auto file = traits::try_open(ctx_, name);
      if (file.has_value()) {
        auto identity = traits::try_file_identity(ctx_, *file);
        traits::close(ctx_, *file);
        if (identity.has_value()) {
          at_mut(id).file_id = *identity;
        }
      }
    }
    return id;
  }

  /// The ELF header of the image whose `phnum` program headers the kernel mapped at `phdr`: `PT_PHDR` gives the
  /// load bias, and the header starts the `PT_LOAD` at file offset 0.
  [[nodiscard]] static reloco::result<unsigned long> header_from_program_headers(unsigned long phdr,
                                                                                 std::size_t phnum) noexcept {
    constexpr bool elf64 = sizeof(unsigned long) == 8U;
    constexpr std::size_t entry = elf64 ? 56U : 32U;
    unsigned long bias = 0;
    bool has_bias = false;
    unsigned long header_vaddr = 0;
    bool has_header = false;
    RELOCO_UNSAFE("The kernel mapped `phnum` host-class program headers at `phdr` (AT_PHDR / AT_PHNUM).")
    const reloco::span<const std::byte> table =
        unsafe_bytes(os::address_range{.base = phdr, .size = RELOCO_TRY(reloco::checked_mul(phnum, entry))});
    const auto word_at = [&table](std::size_t at) noexcept {
      reloco::array<std::byte, sizeof(unsigned long)> word{};
      word.as_span().copy_from(table.subspan(at, word.size()));
      return std::bit_cast<unsigned long>(word);
    };
    const auto type_at = [&table](std::size_t at) noexcept {
      reloco::array<std::byte, 4> word{};
      word.as_span().copy_from(table.subspan(at, word.size()));
      return std::bit_cast<std::uint32_t>(word);
    };
    // Elf64_Phdr: type, flags, offset, vaddr. Elf32_Phdr: type, offset, vaddr.
    constexpr std::size_t offset_at = elf64 ? 8U : 4U;
    constexpr std::size_t vaddr_at = elf64 ? 16U : 8U;
    for (std::size_t index = 0; index < phnum; ++index) {
      const std::size_t base = index * entry;
      const std::uint32_t type = type_at(base);
      if (type == elf::pt_phdr) {
        bias = phdr - word_at(base + vaddr_at);
        has_bias = true;
      } else if (type == elf::pt_load && word_at(base + offset_at) == 0U && !has_header) {
        header_vaddr = word_at(base + vaddr_at);
        has_header = true;
      }
    }
    if (!has_bias || !has_header) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    return bias + header_vaddr;
  }

  /// The program's preloads (`start_.preload`), as its first dependencies. One that cannot be loaded is reported
  /// and left out; only running out of memory fails the program.
  [[nodiscard]] reloco::result<void> try_load_preloads(object_id program, reloco::sso_vector<object_id, 8> &added,
                                                       namespace_id ns) noexcept {
    const reloco::string_view names = start_.preload;
    std::size_t start = 0;
    for (reloco::string_view name = next_preload(names, start); !name.empty(); name = next_preload(names, start)) {
      const std::size_t error_mark = error_.size();
      auto preload = find_loaded(name, ns);
      if (!preload.has_value()) {
        preload = try_search(name, program, added);
      }
      if (!preload.has_value()) {
        if (preload.error() == reloco::error::allocation_failed) {
          return reloco::unexpected(preload.error());
        }
        report_preload(name, "not found");
        error_.truncate(error_mark);
        continue;
      }
      at_mut(*preload).ns = ns;
      at_mut(*preload).nodelete = true;
      RELOCO_RETURN_IF_ERROR(at_mut(program).needed.try_push_back(*preload));
    }
    return {};
  }

  /// Loads the filtees of `requester` (searched like its dependencies). A missing standard filtee fails the load;
  /// a missing auxiliary one is left out, and the filter's own definitions serve instead.
  [[nodiscard]] reloco::result<void> try_load_filtees(object_id requester, reloco::sso_vector<object_id, 8> &added,
                                                      namespace_id ns) noexcept {
    const std::size_t count = at(requester).dynamic.filtee_count;
    reloco::string wanted(alloc_); // a name to search, copied out of its image: searching changes the state
    for (std::size_t slot = 0; slot < count; ++slot) {
      bool auxiliary = false;
      reloco::result<object_id> loaded = reloco::unexpected(reloco::error::not_found);
      {
        const loaded_object &object = at(requester);
        const elf::dynamic_info::filtee filtee = RELOCO_TRY(object.dynamic.try_filtee(object.view(), slot));
        auxiliary = filtee.auxiliary;
        loaded = find_loaded(filtee.name, ns);
        if (!loaded.has_value()) {
          RELOCO_RETURN_IF_ERROR(wanted.try_assign(filtee.name));
        }
      }
      const std::size_t error_mark = error_.size();
      if (!loaded.has_value()) {
        loaded = try_search(wanted.view(), requester, added);
        if (loaded.has_value()) {
          at_mut(*loaded).ns = ns;
        }
      }
      if (!loaded.has_value()) {
        if (auxiliary && loaded.error() != reloco::error::allocation_failed) {
          error_.truncate(error_mark); // optional: forget why it could not be loaded
          continue;
        }
        note("cannot load filtee ");
        note(wanted.view());
        note(" (of ");
        note_path(requester);
        note(")");
        return reloco::unexpected(loaded.error());
      }
      if (*loaded != requester && !contains(reloco::span<const object_id>(at(requester).filtees), *loaded)) {
        RELOCO_RETURN_IF_ERROR(at_mut(requester).filtees.try_push_back(*loaded));
      }
    }
    return {};
  }

  /// Maps `name` and its missing dependencies (their ids go to `added`, in load order), checks their versions and
  /// gives them TLS modules. Nothing is relocated or in a scope yet.
  [[nodiscard]] reloco::result<object_id> try_load_new(reloco::string_view name, reloco::sso_vector<object_id, 8> &added,
                                                       namespace_id ns) noexcept {
    loading_ns_ = ns; // where try_map_opened looks for a file loaded under another name
    reloco::result<object_id> root = reloco::unexpected(reloco::error::not_found);
    if (adopting_.has_value()) {
      const os::preloaded_image image = *adopting_; // a copy: adopting it changes the state
      root = try_adopt_root(image, name, added);
    } else if (program_file_.has_value()) {
      const typename traits::file_type file = *program_file_;
      program_file_.reset(); // try_map_opened closes it
      root = try_map_opened(file, name, added);
    } else {
      root = try_load_root(name, added);
    }
    if (!root.has_value()) {
      note("cannot load ");
      note(name);
      return root;
    }
    at_mut(*root).ns = ns;
    // Breadth-first: `added` grows while it is walked; each new object's needs are resolved in turn.
    if (loading_program_ && !start_.preload.empty()) {
      RELOCO_RETURN_IF_ERROR(try_load_preloads(*root, added, ns));
    }
    reloco::string wanted(alloc_); // a name to search, copied out of its image: searching changes the state
    for (std::size_t index = 0; index < added.size(); ++index) {
      const object_id requester = added[index];
      const std::size_t count = at(requester).dynamic.needed_count;
      for (std::size_t slot = 0; slot < count; ++slot) {
        reloco::result<object_id> dependency = reloco::unexpected(reloco::error::not_found);
        {
          const loaded_object &object = at(requester);
          const reloco::string_view needed = RELOCO_TRY(object.dynamic.try_needed(object.view(), slot));
          dependency = find_loaded(needed, ns);
          if (!dependency.has_value()) {
            RELOCO_RETURN_IF_ERROR(wanted.try_assign(needed));
          }
        }
        if (!dependency.has_value()) {
          dependency = try_search(wanted.view(), requester, added);
          if (dependency.has_value()) {
            at_mut(*dependency).ns = ns; // before the next name match
          }
        }
        if (!dependency.has_value()) {
          note("cannot load ");
          note(wanted.view());
          note(" (needed by ");
          note_path(requester);
          note(")");
          return reloco::unexpected(dependency.error());
        }
        RELOCO_RETURN_IF_ERROR(at_mut(requester).needed.try_push_back(*dependency));
      }
      RELOCO_RETURN_IF_ERROR(try_load_filtees(requester, added, ns));
    }
    for (const object_id id : reloco::span<const object_id>(added)) {
      RELOCO_RETURN_IF_ERROR(try_check_versions(id));
    }
    for (const object_id id : reloco::span<const object_id>(added)) {
      RELOCO_RETURN_IF_ERROR(try_assign_tls(id));
    }
    return *root;
  }

  /**
   * Links the objects `try_load_new` loaded for `root`: builds the root's search list, makes it the new objects'
   * local scope, relocates them (dependencies first), protects their RELRO and orders their initializers. Also
   * reserves everything `commit` needs, so the open cannot fail after this.
   */
  [[nodiscard]] reloco::result<void> try_link(object_id root, reloco::span<const object_id> added, open_mode mode,
                                              reloco::sso_vector<object_id, 8> &init_order) noexcept {
    RELOCO_RETURN_IF_ERROR(try_check_openable(root));
    RELOCO_RETURN_IF_ERROR(try_build_own_search_list(root));
    {
      const lookup_write_guard<Tag> writing(writer_); // reserving may move lists lazy binding reads
      const std::size_t members = at(root).search_list.size();
      link_namespace &space_of_root = space_mut(at(root).ns);
      RELOCO_RETURN_IF_ERROR(space_of_root.scope.try_reserve(space_of_root.scope.size() + members));
      RELOCO_RETURN_IF_ERROR(space_of_root.load_order.try_reserve(space_of_root.load_order.size() + added.size()));
      for (std::size_t member = 0; member < members; ++member) {
        loaded_object &object = at_mut(at(root).search_list[member]);
        RELOCO_RETURN_IF_ERROR(object.local_scopes.try_reserve(object.local_scopes.size() + 1U));
      }
    }
    for (const object_id id : added) {
      loaded_object &object = at_mut(id);
      object.loaded_by = id == root ? no_object : root;
      object.deepbind = mode.deepbind;
      RELOCO_RETURN_IF_ERROR(object.local_scopes.try_push_back(root)); // reserved above
    }
    report_opened(added);
    // Dependencies first: they come later in breadth-first order.
    // The trampoline reaches the active loader: if another one is active, bind immediately instead.
    const bool lazy = mode.lazy && options_.allow_lazy && has_lazy_binding && try_activate().has_value();
    open_bindings cache(alloc_);
    if (!try_prepare_bindings(cache, root, added, lazy).has_value()) {
      cache.mode = open_bindings::use::off;
    }
    for (std::size_t index = added.size(); index > 0U; --index) {
      const object_id id = added[index - 1U];
      if (!at(id).prerelocated) {
        RELOCO_RETURN_IF_ERROR(try_relocate_text_aware(id, lazy && can_bind_lazily(at(id)), cache, index - 1U));
      }
      if (effective_relro_mode<Tag>(options_.relro) == relro_mode::share && !secure_ && !at(id).prerelocated) {
        share_relro(id);
      }
      if (options_.relro != relro_mode::off) {
        auto protected_relro = try_protect_relro<Tag>(ctx_, at_mut(id).image);
        if (!protected_relro.has_value()) {
          note("cannot protect RELRO of ");
          note_path(id);
          return reloco::unexpected(protected_relro.error());
        }
      }
    }
    save_bindings(cache, root);
    // Ordered before anything is published, so a failure here still rolls back cleanly.
    return try_init_order(root, added, init_order);
  }

  /**
   * `relro_mode::share`: replaces the object's just relocated RELRO pages with a copy another process published
   * under the same key, or publishes them. The backend replaces only pages whose contents match, so the key
   * (build ID, load bias, the dependencies' load biases) only has to make a match likely. Best effort: a failure
   * leaves the object's own pages.
   */
  void share_relro(object_id object_index) const noexcept {
    if constexpr (os::can_share_relro<Tag>) {
      const loaded_object &object = at(object_index);
      const unsigned long page = traits::page_size(reloco::value_ref<const context_type>(ctx_));
      const os::address_range pages = relro_pages(object.image, page);
      const elf::table_range id = object.image.build_id;
      if (pages.size == 0U || id.size == 0U) {
        return; // without a build ID nothing says two files are the same
      }
      auto identity = object.view().try_bytes(id.vaddr, id.size);
      if (!identity.has_value()) {
        return;
      }
      std::uint64_t digest = 0xcbf29ce484222325ULL; // FNV-1a over the dependencies' load biases
      for (const object_id dependency : reloco::span<const object_id>(object.needed)) {
        unsigned long bias = at(dependency).image.load_bias;
        for (std::size_t byte = 0; byte < sizeof bias; ++byte) {
          digest = (digest ^ (bias & 0xffU)) * 0x100000001b3ULL;
          bias >>= 8U;
        }
      }
      auto soname = object.dynamic.has_soname ? object.dynamic.try_soname(object.view())
                                              : reloco::result<reloco::string_view>(object.path_view());
      const os::relro_key key{.soname = soname.has_value() ? *soname : object.path_view(),
                              .identity = reloco::span<const std::byte>(*identity),
                              .load_bias = object.image.load_bias,
                              .dependencies = digest};
      auto attached = object.image.pages.template try_attach_shared_relro<Tag>(ctx_, key, pages);
      if (attached.has_value() && !*attached) {
        static_cast<void>(object.image.pages.template try_publish_shared_relro<Tag>(ctx_, key, pages));
      }
    } else {
      static_cast<void>(object_index);
    }
  }

  /// `DF_1_NOOPEN` objects may be loaded as dependencies, never opened by name.
  [[nodiscard]] reloco::result<void> try_check_openable(object_id id) noexcept {
    if ((at(id).dynamic.flags_1 & elf::df_1_noopen) != 0U) {
      note_path(id);
      note(": cannot be opened (DF_1_NOOPEN)");
      return reloco::unexpected(reloco::error::permission_denied);
    }
    return {};
  }

  /// Whether opening `object` with `mode` puts its search list into the global scope.
  [[nodiscard]] static bool opens_global(const loaded_object &object, open_mode mode) noexcept {
    return mode.global || (object.dynamic.flags_1 & elf::df_1_global) != 0U;
  }

  /// Makes a linked open visible: load order, global scope, local scopes of existing members, debugger. Everything
  /// it stores was reserved by `try_link`, so it cannot fail.
  void commit(object_id root, reloco::span<const object_id> added, open_mode mode) noexcept {
    reclaim_retired(false);
    const lookup_write_guard<Tag> writing(writer_);
    at_mut(root).open_count = 1;
    const namespace_id ns = at(root).ns;
    bool new_tls = false;
    for (const object_id id : added) {
      const std::uint64_t serial = ++adds_;
      loaded_object &object = at_mut(id);
      object.committed = true;
      object.nodelete = (object.dynamic.flags_1 & elf::df_1_nodelete) != 0U;
      object.load_serial = serial;
      new_tls = new_tls || object.tls_module != 0U;
      static_cast<void>(space_mut(ns).load_order.try_push_back(id)); // reserved
    }
    at_mut(root).nodelete = at(root).nodelete || mode.nodelete;
    // Existing objects of the group also search it from now on (glibc extends their scope the same way).
    for (std::size_t member = 0; member < at(root).search_list.size(); ++member) {
      loaded_object &object = at_mut(at(root).search_list[member]);
      if (!contains(reloco::span<const object_id>(object.local_scopes), root)) {
        static_cast<void>(object.local_scopes.try_push_back(root)); // reserved
      }
    }
    if (opens_global(at(root), mode)) {
      promote(root);
    }
    if (new_tls) {
      tls_generation().fetch_add(1, std::memory_order_acq_rel);
    }
    publish(added);
  }

  /// Another open of the loaded object `id`.
  [[nodiscard]] reloco::result<object_id> try_reopen(object_id id, open_mode mode) noexcept {
    RELOCO_RETURN_IF_ERROR(try_check_openable(id));
    if (at(id).open_count == UINT32_MAX) {
      return reloco::unexpected(reloco::error::capacity_exceeded);
    }
    if (at(id).search_list.empty()) {
      RELOCO_RETURN_IF_ERROR(try_build_own_search_list(id)); // so far only a dependency
    }
    if (opens_global(at(id), mode)) {
      const lookup_write_guard<Tag> writing(writer_);
      const std::size_t members = at(id).search_list.size();
      link_namespace &home = space_mut(at(id).ns);
      RELOCO_RETURN_IF_ERROR(home.scope.try_reserve(home.scope.size() + members));
      promote(id);
    }
    loaded_object &object = at_mut(id);
    ++object.open_count;
    object.nodelete = object.nodelete || mode.nodelete;
    return id;
  }

  /// Appends the members of `root`'s search list that are not global yet to the global scope (room reserved).
  void promote(object_id root) noexcept {
    const namespace_id ns = at(root).ns;
    for (std::size_t member = 0; member < at(root).search_list.size(); ++member) {
      const object_id id = at(root).search_list[member];
      if (!at(id).global) {
        at_mut(id).global = true;
        static_cast<void>(space_mut(ns).scope.try_push_back(id)); // reserved by the caller
      }
    }
  }

  /// `root` and its dependencies, breadth first, each once.
  [[nodiscard]] reloco::result<void> try_build_search_list(object_id root,
                                                           reloco::vector<object_id> &list) const noexcept {
    list.clear();
    RELOCO_RETURN_IF_ERROR(list.try_push_back(root));
    for (std::size_t index = 0; index < list.size(); ++index) {
      const loaded_object &object = at(list[index]);
      for (const object_id dependency : reloco::span<const object_id>(object.needed)) {
        if (!contains(reloco::span<const object_id>(list), dependency)) {
          RELOCO_RETURN_IF_ERROR(list.try_push_back(dependency));
        }
      }
    }
    return {};
  }

  /// Builds `root`'s own search list: in a new list first, which then replaces the old one.
  [[nodiscard]] reloco::result<void> try_build_own_search_list(object_id root) noexcept {
    reloco::vector<object_id> list(alloc_);
    RELOCO_RETURN_IF_ERROR(try_build_search_list(root, list));
    at_mut(root).search_list = std::move(list);
    return {};
  }

  /// `id`'s search list: its own once opened, else built into `scratch`.
  [[nodiscard]] reloco::result<reloco::span<const object_id>>
  try_search_order(object_id id,
                   reloco::vector<object_id> &scratch RELOCO_LIFETIMEBOUND) const noexcept RELOCO_LIFETIMEBOUND {
    const loaded_object &object = at(id);
    if (!object.search_list.empty()) {
      return reloco::span<const object_id>(object.search_list);
    }
    RELOCO_RETURN_IF_ERROR(try_build_search_list(id, scratch));
    return reloco::span<const object_id>(scratch);
  }

  /// Unmaps the objects of a failed open (never published or committed) and frees their slots.
  void discard(reloco::span<const object_id> added) noexcept {
    for (std::size_t index = added.size(); index > 0U; --index) {
      report_closed(added[index - 1U]);
    }
    const lookup_write_guard<Tag> writing(writer_);
    for (std::size_t index = added.size(); index > 0U; --index) {
      drop_object(added[index - 1U]);
    }
    trim_slots();
  }

  /// Drops empty slots at the end of `objects_`.
  void trim_slots() noexcept {
    while (!objects_.empty() && !objects_[objects_.size() - 1U]) {
      objects_.pop_back();
    }
  }

  /// Every non-weak `DT_VERNEED` version of `id` must be defined by the dependency it names.
  [[nodiscard]] reloco::result<void> try_check_versions(object_id id) noexcept {
    // Walking the requirements reads the object: which one failed is reported once the walk is done.
    reloco::optional<std::size_t> missing{};
    std::size_t position = 0;
    reloco::result<void> checked{};
    {
      const loaded_object &object = at(id);
      auto check = [this, &object, &missing,
                    &position](const elf::version_requirement &requirement) noexcept -> reloco::result<bool> {
        const std::size_t current = position++;
        auto defined = try_check_requirement(object, requirement);
        if (!defined.has_value() && defined.error() == reloco::error::not_found) {
          missing = current;
        }
        return defined;
      };
      checked = elf::try_for_each_version_requirement(object.view(), object.dynamic, check);
    }
    if (missing.has_value()) {
      note_missing_version(id, *missing);
    }
    return checked;
  }

  /// Whether the dependency `requirement` names defines it: true if it does, if the requirement is weak, or if no
  /// dependency has that name (nothing to check against: glibc does the same).
  [[nodiscard]] reloco::result<bool> try_check_requirement(const loaded_object &object,
                                                           const elf::version_requirement &requirement) const noexcept {
    for (const object_id provider : reloco::span<const object_id>(object.needed)) {
      if (matches(at(provider), requirement.file)) {
        const loaded_object &defining = at(provider);
        auto defined =
            elf::try_find_version_definition(defining.view(), defining.dynamic, requirement.name, requirement.hash);
        if (defined.has_value() || (requirement.flags & elf::ver_flg_weak) != 0U) {
          return true;
        }
        return reloco::unexpected(defined.error());
      }
    }
    return true;
  }

  /// Reports requirement `position` (in walk order) of `id` as not found.
  void note_missing_version(object_id id, std::size_t position) noexcept {
    const loaded_object &object = *objects_[id];
    reloco::inline_string<error_capacity> &error = error_;
    std::size_t current = 0;
    auto report = [&object, &error, &current,
                   position](const elf::version_requirement &requirement) noexcept -> reloco::result<bool> {
      if (current++ != position) {
        return true;
      }
      append_note(error, requirement.file);
      append_note(error, ": version ");
      append_note(error, requirement.name);
      append_note(error, " not found (required by ");
      append_note(error, object.path_view());
      append_note(error, ")");
      return false;
    };
    static_cast<void>(elf::try_for_each_version_requirement(object.view(), object.dynamic, report));
  }

  /// What relocating `object` needs beyond symbols.
  [[nodiscard]] relocation_context context_for(const loaded_object &object) const noexcept {
    relocation_context context{.tls_self = object.binding_of(elf::symbol{.info = elf::stt_tls}), .cpu = cpu_};
    if constexpr (has_tlsdesc_static) {
      context.tlsdesc_static = std::bit_cast<unsigned long>(&microlinker_tlsdesc_static);
    }
    if constexpr (has_tlsdesc_dynamic) {
      context.tlsdesc_dynamic = std::bit_cast<unsigned long>(&microlinker_tlsdesc_dynamic);
    }
    return context;
  }

  /// Whether `object` may leave its PLT slots for later: it does not insist on immediate binding, and the slots
  /// after its PLT GOT header are outside RELRO (read-only before the first call). The header itself may be in
  /// RELRO, as linkers place it with `-z relro -z lazy`: it is written once, before RELRO is protected.
  [[nodiscard]] static bool can_bind_lazily(const loaded_object &object) noexcept {
    const elf::dynamic_info &dynamic = object.dynamic;
    if (dynamic.bind_now() || dynamic.pltgot == 0U || !dynamic.jmprel.present()) {
      return false;
    }
    const elf::table_range &relro = object.image.relro;
    const unsigned long word = sizeof(unsigned long);
    const unsigned long first =
        reloco::saturating_sum(dynamic.pltgot, reloco::saturating_product(plt_header_of<arch::host_arch>.words, word));
    const unsigned long entry_size = word * (dynamic.jmprel_is_rela ? 3U : 2U);
    const unsigned long end = reloco::saturating_sum(first, dynamic.jmprel.size / entry_size * word);
    return relro.size == 0U || end <= relro.vaddr || (first >= relro.vaddr && first - relro.vaddr >= relro.size);
  }

  /// A binding, and the object `requester` must record in its `reldeps` for it (`no_object`: none).
  struct resolved {
    symbol_binding binding{};
    object_id note = no_object;
    object_id object = no_object; ///< Where the definition is; none for a builtin and for nothing at all.
    std::uint32_t symbol = 0;     ///< Its index in that object's symbol table.
  };

  /// `object` as an auditor sees it.
  [[nodiscard]] audit_object audit_view(object_id id) const & noexcept RELOCO_LIFETIMEBOUND {
    if (!live(id)) {
      return {};
    }
    const loaded_object &object = at(id);
    return {.id = id,
            .ns = object.ns,
            .path = object.path_view(),
            .load_bias = object.image.load_bias,
            .link_map = std::bit_cast<unsigned long>(&object.debug),
            .cookie = object.audit_cookie};
  }
  audit_object audit_view(object_id id) const && = delete;

  /// What to look for instead of `name`, as the auditor says; empty for nothing at all. Static: the answer is `name`
  /// or the auditor's own, and does not refer to the state.
  [[nodiscard]] static reloco::string_view audited_name(reloco::optional<const auditor &> audit RELOCO_LIFETIMEBOUND,
                                                        reloco::string_view name RELOCO_LIFETIMEBOUND,
                                                        audit_search kind, const audit_object &requester) noexcept {
    return audit.has_value() ? audit->search(name, kind, requester) : name;
  }

  void report_activity(namespace_id ns, audit_activity what) const noexcept {
    if (options_.audit.has_value()) {
      options_.audit->activity(ns, what);
    }
  }

  /// Tells the auditor about the new objects, in load order.
  void report_opened(reloco::span<const object_id> added) noexcept {
    if (!options_.audit.has_value()) {
      return;
    }
    for (const object_id id : added) {
      describe_to_debugger(id);
      const audit_interest interest = options_.audit->opened(audit_view(id));
      loaded_object &object = at_mut(id);
      object.audited = true;
      object.audit_from = interest.from;
      object.audit_to = interest.to;
      object.audit_cookie = interest.cookie;
    }
  }

  void report_preinit(object_id program) const noexcept {
    if (options_.audit.has_value()) {
      options_.audit->preinit(audit_view(program));
    }
  }

  void report_closed(object_id id) noexcept {
    if (options_.audit.has_value() && at(id).audited) {
      options_.audit->closed(audit_view(id));
      at_mut(id).audited = false;
    }
  }

  /// The address the auditor wants for `found`, which `requester` refers to as `name`.
  [[nodiscard]] unsigned long audited_address(object_id requester, reloco::string_view name,
                                              reloco::string_view version, const resolved &found, unsigned long address,
                                              bool dlsym) const noexcept {
    if (!options_.audit.has_value() || !live(found.object) || !at(found.object).audit_to ||
        (live(requester) && !at(requester).audit_from)) {
      return address;
    }
    const loaded_object &to = at(found.object);
    auto sym = elf::try_read_symbol(to.view(), to.dynamic, found.symbol);
    if (!sym.has_value() || sym->type() == elf::stt_tls) {
      return address;
    }
    return options_.audit->bound({.name = name,
                                  .version = version,
                                  .from = audit_view(requester),
                                  .to = audit_view(found.object),
                                  .address = address,
                                  .size = found.binding.size,
                                  .index = found.symbol,
                                  .info = sym->info,
                                  .other = sym->other,
                                  .dlsym = dlsym});
  }

  /// `found`, bound where the auditor wants it: the binding of reference `index` (`sym`) of `requester`.
  [[nodiscard]] symbol_binding audited_binding(object_id requester, std::uint32_t index, const elf::symbol &sym,
                                               const resolved &found, symbol_lookup lookup) const noexcept {
    symbol_binding binding = found.binding;
    if (options_.audit.has_value() && lookup != symbol_lookup::copy && found.object != no_object) {
      const loaded_object &from = at(requester);
      auto name = elf::try_symbol_name(from.view(), from.dynamic, sym);
      auto version = try_requested_version(from, index);
      binding.address =
          audited_address(requester, name.has_value() ? *name : reloco::string_view(),
                          version.has_value() ? version->name : reloco::string_view(), found, binding.address, false);
    }
    return binding;
  }

  /// The bindings of the objects one open relocates: read from those saved, or taken down to be saved.
  struct RELOCO_OWNER open_bindings {
    explicit open_bindings(reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept
        : table(alloc), scope(alloc), first(alloc) {}
    enum class use : std::uint8_t { off, read, record };
    use mode = use::off;
    std::uint64_t digest = 0;
    binding_table table;
    reloco::vector<object_id> scope;   ///< Every object a reference may bind to, in the order they are searched.
    reloco::vector<std::size_t> first; ///< Of each object relocated: where its references start; then the end.
  };

  /// One more than the highest symbol that `object`'s relocations refer to.
  [[nodiscard]] static reloco::result<std::size_t> try_reference_count(const loaded_object &object) noexcept {
    const elf::image_view view = object.view();
    const auto count = [&view](const elf::table_range &table, bool rela,
                               std::size_t so_far) noexcept -> reloco::result<std::size_t> {
      const unsigned long entry = sizeof(unsigned long) * (rela ? 3U : 2U);
      for (unsigned long at = 0; table.size - at >= entry; at += entry) {
        const auto r = RELOCO_TRY(detail::try_read_relocation(view, table.vaddr + at, rela));
        so_far = r.symbol >= so_far ? std::size_t{r.symbol} + 1U : so_far;
      }
      return so_far;
    };
    std::size_t n = RELOCO_TRY(count(object.dynamic.rel, false, 0));
    n = RELOCO_TRY(count(object.dynamic.rela, true, n));
    return count(object.dynamic.jmprel, object.dynamic.jmprel_is_rela, n);
  }

  /// Adds `ids` to the scope of `cache` and to `digest`; fails if one of them is no object to save bindings for.
  [[nodiscard]] reloco::result<void> try_add_scope(open_bindings &cache, scope_digest &digest,
                                                   reloco::span<const object_id> ids) const noexcept {
    for (const object_id id : ids) {
      const loaded_object &object = at(id);
      const elf::table_range build_id = object.image.build_id;
      if (build_id.size == 0U || !object.filtees.empty()) {
        return reloco::unexpected(reloco::error::unsupported_operation);
      }
      digest.add(std::uint64_t{build_id.size});
      digest.add(RELOCO_TRY(object.view().try_bytes(build_id.vaddr, build_id.size)));
      RELOCO_RETURN_IF_ERROR(cache.scope.try_push_back(id));
    }
    digest.add(std::uint64_t{ids.size()});
    return {};
  }

  /// The saved bindings for the objects `added` by opening `root`. Without them (`mode` stays `off`) it only takes
  /// longer, so no failure in here matters.
  [[nodiscard]] reloco::result<void> try_prepare_bindings(open_bindings &cache, object_id root,
                                                          reloco::span<const object_id> added,
                                                          bool lazy) const noexcept {
    if constexpr (os::can_cache_bindings<Tag>) {
      if (secure_ || !options_.cache_bindings) {
        return {};
      }
      scope_digest digest;
      digest.add(std::uint64_t{arch::arch_traits<arch::host_arch>::machine});
      digest.add(std::uint64_t{lazy ? 1U : 0U} | std::uint64_t{at(root).deepbind ? 2U : 0U});
      const reloco::span<const object_id> global(space(at(root).ns).scope);
      const reloco::span<const object_id> group(at(root).search_list); // the local scope of all of `added`
      const bool group_first = at(root).deepbind;
      RELOCO_RETURN_IF_ERROR(try_add_scope(cache, digest, group_first ? group : global));
      RELOCO_RETURN_IF_ERROR(try_add_scope(cache, digest, group_first ? global : group));
      std::size_t references = 0;
      for (const object_id id : added) {
        RELOCO_RETURN_IF_ERROR(cache.first.try_push_back(references));
        const loaded_object &object = at(id);
        const elf::table_range build_id = object.image.build_id;
        if (build_id.size == 0U) {
          return reloco::unexpected(reloco::error::unsupported_operation);
        }
        digest.add(RELOCO_TRY(object.view().try_bytes(build_id.vaddr, build_id.size)));
        if (!object.prerelocated) {
          references = RELOCO_TRY(reloco::checked_add(references, RELOCO_TRY(try_reference_count(object))));
        }
      }
      RELOCO_RETURN_IF_ERROR(cache.first.try_push_back(references));
      if (references == 0U) {
        return {};
      }
      cache.digest = digest.value();
      RELOCO_RETURN_IF_ERROR(cache.table.try_reset(cache.digest, references));
      auto read = traits::try_read_bindings(ctx_, binding_key_of(root, cache.digest), cache.table.writable_bytes());
      if (read.has_value()) {
        cache.mode = cache.table.valid(cache.digest, references) ? open_bindings::use::read : open_bindings::use::off;
      } else if (read.error() == reloco::error::not_found) {
        RELOCO_RETURN_IF_ERROR(cache.table.try_reset(cache.digest, references));
        cache.mode = open_bindings::use::record;
      }
    } else {
      static_cast<void>(cache);
      static_cast<void>(root);
      static_cast<void>(added);
      static_cast<void>(lazy);
    }
    return {};
  }

  [[nodiscard]] os::binding_key binding_key_of(object_id root,
                                               std::uint64_t digest) const noexcept RELOCO_LIFETIMEBOUND {
    const loaded_object &object = at(root);
    auto soname = object.dynamic.has_soname ? object.dynamic.try_soname(object.view())
                                            : reloco::result<reloco::string_view>(file_name_of(object.path_view()));
    return {.name = soname.has_value() ? *soname : reloco::string_view(), .digest = digest};
  }

  /// Saves the bindings just made, for the next time. Best effort.
  void save_bindings(const open_bindings &cache, object_id root) const noexcept {
    if constexpr (os::can_cache_bindings<Tag>) {
      if (cache.mode == open_bindings::use::record) {
        static_cast<void>(traits::try_write_bindings(ctx_, binding_key_of(root, cache.digest), cache.table.bytes()));
      }
    } else {
      static_cast<void>(cache);
      static_cast<void>(root);
    }
  }

  /// The saved binding `saved` of a reference of `requester` to `sym`, if it still is one: nothing makes the caller
  /// look the symbol up.
  [[nodiscard]] reloco::optional<resolved> cached(const open_bindings &cache, cached_binding saved, object_id requester,
                                                  const elf::symbol &sym) const noexcept {
    if (saved.object == binding_unknown) {
      return reloco::nullopt;
    }
    const loaded_object &from = at(requester);
    auto name = elf::try_symbol_name(from.view(), from.dynamic, sym);
    if (!name.has_value()) {
      return reloco::nullopt;
    }
    if (saved.object == binding_nowhere) {
      if (auto builtin = try_find_builtin(*name); builtin.has_value()) {
        return resolved{.binding = builtin->binding};
      }
      return sym.binding() == elf::stb_weak ? reloco::optional<resolved>(resolved{}) : reloco::nullopt;
    }
    const std::size_t place = saved.object - binding_first_object;
    if (place >= cache.scope.size()) {
      return reloco::nullopt;
    }
    const object_id id = cache.scope[place];
    const loaded_object &object = at(id);
    auto target = elf::try_read_symbol(object.view(), object.dynamic, saved.symbol);
    if (!target.has_value() || !target->defined() || target->binding() == elf::stb_local) {
      return reloco::nullopt;
    }
    auto target_name = elf::try_symbol_name(object.view(), object.dynamic, *target);
    if (!target_name.has_value() || *target_name != *name) {
      return reloco::nullopt;
    }
    return resolved{.binding = bind(object, saved.symbol, *target),
                    .note = needs_note(requester, id) ? id : no_object,
                    .object = id,
                    .symbol = saved.symbol};
  }

  /// What to save for the binding `found`.
  [[nodiscard]] static cached_binding to_save(const open_bindings &cache, const resolved &found) noexcept {
    if (found.object == no_object) {
      return {.object = binding_nowhere, .symbol = 0};
    }
    for (std::size_t place = 0; place < cache.scope.size(); ++place) {
      if (cache.scope[place] == found.object) {
        return {.object = static_cast<std::uint32_t>(place & 0x7fffffffU) + binding_first_object,
                .symbol = found.symbol};
      }
    }
    return {};
  }

  /// Relocates the object `added[place]`, whose bindings are in `cache` from `cache.first[place]` on.
  [[nodiscard]] reloco::result<void> try_relocate_object(object_id id, bool lazy, open_bindings &cache,
                                                         std::size_t place) noexcept {
    const bool caching = cache.mode != open_bindings::use::off;
    const std::size_t first = caching ? cache.first[place] : 0U;
    // The relocator reads the object while it runs: the bindings it makes are recorded once it is done.
    reloco::sso_vector<object_id, 8> notes(alloc_);
    std::size_t reused = 0;      // references bound as saved
    std::uint32_t undefined = 0; // the reference that found no definition, if relocating fails with not_found
    reloco::result<relocation_stats> applied = reloco::unexpected(reloco::error::not_found);
    {
      const loaded_object &object = at(id);
      auto resolve = [this, id, first, &cache, &notes, &reused,
                      &undefined](std::uint32_t index, const elf::symbol &sym,
                                  symbol_lookup lookup) noexcept -> reloco::result<symbol_binding> {
        const bool cacheable =
            cache.mode != open_bindings::use::off && lookup != symbol_lookup::copy && !binds_itself(at(id), sym);
        const std::size_t slot = first + index; // in an array of at most binding_table::max_entries
        if (cacheable && cache.mode == open_bindings::use::read) {
          if (auto saved = cached(cache, cache.table.get(slot), id, sym); saved.has_value()) {
            if (saved->note != no_object && !contains(reloco::span<const object_id>(notes), saved->note)) {
              RELOCO_RETURN_IF_ERROR(notes.try_push_back(saved->note));
            }
            ++reused;
            return audited_binding(id, index, sym, *saved, lookup);
          }
        }
        auto found = try_resolve(id, index, sym, lookup);
        if (!found.has_value()) {
          undefined = index;
          return reloco::unexpected(found.error());
        }
        if (cacheable && cache.mode == open_bindings::use::record) {
          cache.table.set(slot, to_save(cache, *found));
        }
        if (found->note != no_object && !contains(reloco::span<const object_id>(notes), found->note)) {
          RELOCO_RETURN_IF_ERROR(notes.try_push_back(found->note));
        }
        return audited_binding(id, index, sym, *found, lookup);
      };
      relocation_context context = context_for(object);
      if constexpr (has_lazy_binding) {
        context.lazy_plt = lazy;
        context.plt_resolver = std::bit_cast<unsigned long>(&microlinker_plt_resolve);
        context.plt_cookie = std::bit_cast<unsigned long>(&object); // boxed: stays put while loaded
      }
      applied = try_relocate<arch::host_arch>(object.view(), object.dynamic, object.image.load_bias, resolve, context);
    }
    if (!applied.has_value()) {
      if (applied.error() == reloco::error::not_found) {
        note_undefined(id, undefined);
      } else if (error_.empty()) {
        note("cannot relocate ");
        note_path(id);
      }
      return reloco::unexpected(applied.error());
    }
    at_mut(id).lazy_slots = applied->lazy;
    bindings_reused_ = reloco::saturating_add(bindings_reused_, reused);
    for (const object_id target : reloco::span<const object_id>(notes)) {
      RELOCO_RETURN_IF_ERROR(try_note_binding(id, target));
    }
    return {};
  }

  /// Relocates `id` and resolves its IFUNCs, with its read-only segments opened for that time if it has text
  /// relocations (`DT_TEXTREL`); a failure leaves them open, which does not matter: the object is discarded.
  [[nodiscard]] reloco::result<void> try_relocate_text_aware(object_id id, bool lazy, open_bindings &cache,
                                                             std::size_t place) noexcept {
    const bool text = at(id).dynamic.text_relocations();
    if (text) {
      auto opened = try_set_text_writable<Tag>(ctx_, at_mut(id).image, true);
      if (!opened.has_value()) {
        note("cannot make the text of ");
        note_path(id);
        note(" writable for its text relocations");
        return reloco::unexpected(opened.error());
      }
    }
    RELOCO_RETURN_IF_ERROR(try_relocate_object(id, lazy, cache, place));
    RELOCO_RETURN_IF_ERROR(try_resolve_ifuncs(id));
    if (text) {
      RELOCO_RETURN_IF_ERROR(try_set_text_writable<Tag>(ctx_, at_mut(id).image, false));
    }
    return {};
  }

  /// Runs the resolver of each exported IFUNC of the relocated `id` once and keeps the result.
  [[nodiscard]] reloco::result<void> try_resolve_ifuncs(object_id id) noexcept {
    auto count = elf::try_symbol_count(at(id).view(), at(id).dynamic);
    if (count.has_value()) {
      for (unsigned long index = 1; index < *count; ++index) {
        const elf::symbol sym = RELOCO_TRY(elf::try_read_symbol(at(id).view(), at(id).dynamic, index));
        if (sym.type() == elf::stt_gnu_ifunc && sym.defined() && sym.binding() != elf::stb_local) {
          const unsigned long address = call_ifunc_resolver(at(id).image.runtime(sym.value), cpu_);
          RELOCO_RETURN_IF_ERROR(at_mut(id).ifuncs.try_push_back(loaded_object::ifunc_value{
              .index = static_cast<std::uint32_t>(index & 0xffffffffU), .address = address}));
        }
      }
    } else if (count.error() != reloco::error::unsupported_operation) {
      return reloco::unexpected(count.error());
    }
    at_mut(id).ifuncs_ready = true;
    return {};
  }

  /// A definition found by a lookup, and the object that has it (`no_object` for a builtin).
  struct definition {
    symbol_binding binding{};
    object_id object = no_object;
    std::uint32_t symbol = 0; ///< Its index in the object's symbol table.
  };

  /// The version request of a public lookup: the default version if `version` is empty.
  [[nodiscard]] static elf::version_request request_of(reloco::string_view version RELOCO_LIFETIMEBOUND) noexcept {
    if (version.empty()) {
      return elf::version_request{};
    }
    return elf::version_request{.name = version, .hash = elf::sysv_hash(version)};
  }

  /// The address a public lookup returns. A TLS variable has one per thread: the calling thread's, through the
  /// libc interface (`tls_for_caller_`, whose threads have TLS this loader set up); none through the C++ API.
  [[nodiscard]] reloco::result<unsigned long> address_of(const reloco::result<definition> &found) noexcept {
    if (!found.has_value()) {
      return reloco::unexpected(found.error());
    }
    looked_up_ = resolved{.binding = found->binding, .object = found->object, .symbol = found->symbol};
    if (found->binding.tls_module != 0U && found->binding.address == 0U) {
      if (!tls_for_caller_) {
        return reloco::unexpected(reloco::error::unsupported_operation);
      }
      const unsigned long module = found->binding.tls_module;
      const unsigned long block = calling_thread_block(module);
      return block != 0U ? block + found->binding.value
                         : std::bit_cast<unsigned long>(tls_slow(read_thread_pointer(), module, found->binding.value));
    }
    return found->binding.address;
  }

  /// The calling thread's block of TLS module `module`, 0 if it has none yet. The thread's TLS must be this
  /// loader's. A DTV entry counts only if the DTV is at least as new as the module id's current owner.
  /// `calling_thread_block` for an object in the load order, from its own fields only (lock-free readers).
  [[nodiscard]] unsigned long thread_block_of(const loaded_object &object) const noexcept {
    const unsigned long module = object.tls_module;
    if (module == 0U) {
      return 0;
    }
    const word_type *const dtv = dtv_of(read_thread_pointer()); // the calling thread's: only it changes it
    RELOCO_UNSAFE("dtv is the calling thread's DTV (or null); its header words and slots 1..dtv[-1] are valid, per the layout tls.hpp documents") {
      if (dtv == nullptr || module > dtv[-1] || dtv[0] < object.tls_assigned) {
        return 0;
      }
      return dtv[module];
    }
  }

  [[nodiscard]] unsigned long calling_thread_block(unsigned long module) const noexcept {
    if (module == 0U || module > tls_modules_.size() || tls_modules_[module - 1U] == no_object) {
      return 0;
    }
    const word_type *const dtv = dtv_of(read_thread_pointer());
    RELOCO_UNSAFE("dtv is the calling thread's DTV (or null); its header words and slots 1..dtv[-1] are valid, per the layout tls.hpp documents") {
      if (dtv == nullptr || module > dtv[-1] || dtv[0] < tls_assigned_[module - 1U]) {
        return 0;
      }
      return dtv[module];
    }
  }

  /// What `sym` (symbol `index`), defined by `object`, binds to: for an IFUNC, the implementation its resolver picks
  /// (cached once the object is loaded; only references made while it is being relocated call the resolver).
  [[nodiscard]] symbol_binding bind(const loaded_object &object, std::uint32_t index,
                                    const elf::symbol &sym) const noexcept {
    symbol_binding binding = object.binding_of(sym);
    if (sym.type() == elf::stt_gnu_ifunc && sym.defined()) {
      if (object.ifuncs_ready) {
        for (const loaded_object::ifunc_value &cached : reloco::span<const loaded_object::ifunc_value>(object.ifuncs)) {
          if (cached.index == index) {
            binding.address = cached.address;
            return binding;
          }
        }
      }
      binding.address = call_ifunc_resolver(binding.address, cpu_);
    }
    return binding;
  }

  /// Deepest chain of filters followed (a filtee that is itself a filter); deeper ones, or cycles, stop there.
  static constexpr unsigned max_filter_depth = 4;

  /**
   * The first definition of `name` in `version` among the objects `ids`, skipping object `skip` (for `COPY`).
   *
   * A definition in a filter comes from its filtees instead, the first that defines the symbol. If none does, an
   * auxiliary filter's own definition serves, while a standard filter is taken not to define the symbol at all.
   */
  [[nodiscard]] reloco::result<definition> try_find_in(reloco::span<const object_id> ids, reloco::string_view name,
                                                       const elf::version_request &version, object_id skip,
                                                       unsigned depth = 0) const noexcept {
    for (const object_id id : ids) {
      if (id == skip) {
        continue;
      }
      const loaded_object &object = at(id);
      auto match = elf::try_find_symbol(object.view(), object.dynamic, name, version);
      if (!match.has_value()) {
        if (match.error() == reloco::error::not_found) {
          continue;
        }
        return reloco::unexpected(match.error());
      }
      if (!object.filtees.empty() && depth < max_filter_depth) {
        auto filtered =
            try_find_in(reloco::span<const object_id>(object.filtees), name, version, skip, depth + 1U);
        if (filtered.has_value() || filtered.error() != reloco::error::not_found) {
          return filtered;
        }
        if (object.dynamic.standard_filter) {
          continue; // the filter only names the interface: no filtee has it, so it is not defined here
        }
      }
      return definition{.binding = bind(object, match->index, match->sym), .object = id, .symbol = match->index};
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// `name` among the loader's own symbols, searched after every object.
  [[nodiscard]] reloco::result<definition> try_find_builtin(reloco::string_view name) const noexcept {
    for (const builtin_symbol &builtin : options_.builtins) {
      if (builtin.name == name) {
        return definition{.binding = symbol_binding{.address = builtin.address, .value = builtin.address}};
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// `name` in the search lists of `from`'s local scopes, in order.
  [[nodiscard]] reloco::result<definition> try_find_local(const loaded_object &from, reloco::string_view name,
                                                          const elf::version_request &version,
                                                          object_id skip) const noexcept {
    for (const object_id root : reloco::span<const object_id>(from.local_scopes)) {
      auto found = try_find_in(reloco::span<const object_id>(at(root).search_list), name, version, skip);
      if (found.has_value() || found.error() != reloco::error::not_found) {
        return found;
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// What a reference of `requester` binds to: the global scope then its local scopes (the other way round with
  /// `deepbind`), then the builtins. Skips object `skip` (for `COPY`).
  [[nodiscard]] reloco::result<definition> try_find_for(object_id requester, reloco::string_view name,
                                                        const elf::version_request &version,
                                                        object_id skip) const noexcept {
    const loaded_object &from = at(requester);
    const reloco::span<const object_id> global(space(from.ns).scope);
    auto found = from.deepbind ? try_find_local(from, name, version, skip) : try_find_in(global, name, version, skip);
    if (found.has_value() || found.error() != reloco::error::not_found) {
      return found;
    }
    found = from.deepbind ? try_find_in(global, name, version, skip) : try_find_local(from, name, version, skip);
    if (found.has_value() || found.error() != reloco::error::not_found) {
      return found;
    }
    return try_find_builtin(name);
  }

  /// Records that `requester` bound a symbol of `target`, so `target` stays loaded while `requester` is.
  [[nodiscard]] reloco::result<void> try_note_binding(object_id requester, object_id target) noexcept {
    if (target == no_object || target == requester) {
      return {};
    }
    if (!needs_note(requester, target)) {
      return {};
    }
    const lookup_write_guard<Tag> writing(writer_); // lazy binding reads `reldeps` (needs_note)
    return at_mut(requester).reldeps.try_push_back(target);
  }

  /**
   * The version reference `index` of `from` asks for: the `DT_VERNEED` entry its `DT_VERSYM` index names, or, for
   * a symbol the object defines itself, its own `DT_VERDEF` entry. Unversioned if neither exists.
   */
  [[nodiscard]] static reloco::result<elf::version_request> try_requested_version(const loaded_object &from,
                                                                                  std::uint32_t index) noexcept {
    const elf::image_view view = from.view();
    auto raw = elf::try_version_index(view, from.dynamic, index);
    if (!raw.has_value()) {
      if (raw.error() == reloco::error::not_found) {
        return elf::version_request{}; // the object has no version table
      }
      return reloco::unexpected(raw.error());
    }
    const auto version_index = static_cast<std::uint16_t>(*raw & elf::versym_index_mask);
    if (version_index <= elf::ver_ndx_global) {
      return elf::version_request{};
    }
    auto needed = elf::try_find_version_requirement(view, from.dynamic, version_index);
    if (needed.has_value()) {
      return elf::version_request{.name = needed->name, .hash = needed->hash, .hidden = needed->hidden};
    }
    if (needed.error() != reloco::error::not_found) {
      return reloco::unexpected(needed.error());
    }
    auto defined = elf::try_find_version_definition(view, from.dynamic, version_index);
    if (defined.has_value()) {
      return elf::version_request{.name = defined->name, .hash = defined->hash, .hidden = false};
    }
    if (defined.error() != reloco::error::not_found) {
      return reloco::unexpected(defined.error());
    }
    return elf::version_request{};
  }

  /// Whether a binding of `requester` to `target` must be recorded in `requester.reldeps`.
  [[nodiscard]] bool needs_note(object_id requester, object_id target) const noexcept {
    if (target == no_object || target == requester) {
      return false;
    }
    const loaded_object &from = at(requester);
    return !at(target).nodelete && !contains(reloco::span<const object_id>(from.needed), target) &&
           !contains(reloco::span<const object_id>(from.reldeps), target);
  }

  /// Whether a reference of `from` to `sym` stays within `from`.
  [[nodiscard]] static bool binds_itself(const loaded_object &from, const elf::symbol &sym) noexcept {
    const std::uint8_t visibility = sym.other & 3U; // STV_DEFAULT = 0
    return sym.defined() &&
           (sym.binding() == elf::stb_local || visibility != 0U || (from.dynamic.flags & elf::df_symbolic) != 0U);
  }

  /// Binds reference `index` of `requester`, to `sym` (see the file comment for the scopes). A `COPY` lookup skips
  /// `requester`, whose own definition is the copy's destination. Reads only: what the binding needs recorded comes
  /// back in `resolved::note`, for the caller to record once it no longer reads the object; `error::not_found`
  /// leaves the report to the caller (`note_undefined`).
  [[nodiscard]] reloco::result<resolved> try_resolve(object_id requester, std::uint32_t index, const elf::symbol &sym,
                                                     symbol_lookup lookup) const noexcept {
    const loaded_object &from = at(requester);
    const bool copy = lookup == symbol_lookup::copy;
    if (!copy && binds_itself(from, sym)) {
      return resolved{.binding = bind(from, index, sym)};
    }
    const reloco::string_view name = RELOCO_TRY(elf::try_symbol_name(from.view(), from.dynamic, sym));
    const elf::version_request version = RELOCO_TRY(try_requested_version(from, index));
    auto found = try_find_for(requester, name, version, copy ? requester : no_object);
    if (found.has_value()) {
      return resolved{.binding = found->binding,
                      .note = needs_note(requester, found->object) ? found->object : no_object,
                      .object = found->object,
                      .symbol = found->symbol};
    }
    if (found.error() != reloco::error::not_found) {
      return reloco::unexpected(found.error());
    }
    if (sym.binding() == elf::stb_weak) {
      return resolved{};
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// Fills in the object's `link_map`.
  void describe_to_debugger(object_id id) noexcept {
    loaded_object &object = at_mut(id);
    RELOCO_UNSAFE("link_map is the debugger ABI: raw pointers into the object, which stays put while it is loaded.") {
      object.debug.l_addr = object.image.load_bias;
      object.debug.l_name = object.path.data(); // never empty, so this is the string's own NUL-terminated buffer
      object.debug.l_ld = std::bit_cast<void *>(object.image.runtime(object.dynamic.dynamic_vaddr));
    }
  }

  void publish(reloco::span<const object_id> added) noexcept {
    if (!options_.publish_to_debugger || added.empty()) {
      return;
    }
    const namespace_id ns = at(added[0]).ns; // one open fills one namespace
    debug_begin(debug_list(ns), RT_ADD);
    for (const object_id id : added) {
      describe_to_debugger(id);
      at_mut(id).published = true;
      RELOCO_UNSAFE("the object is boxed, so its link_map stays put while it is loaded; unpublish takes it out of the "
                    "list before the object goes, and the list is the namespace's, not the object's") {
        link_map *const map = &at_mut(id).debug;
        debug_append(debug_list(ns), *map);
      }
    }
    debug_end(debug_list(ns));
  }

  /// Whether `id` is already in `ids`.
  [[nodiscard]] static bool contains(reloco::span<const object_id> ids, object_id id) noexcept {
    for (const object_id candidate : ids) {
      if (candidate == id) {
        return true;
      }
    }
    return false;
  }

  /**
   * Initialization order of the objects this load added (`added`): a depth-first post-order from
   * `root` along `DT_NEEDED`, so every object comes after its dependencies, siblings in `DT_NEEDED` order. A
   * dependency cycle is broken where the walk first meets it, as in glibc.
   */
  [[nodiscard]] reloco::result<void> try_init_order(object_id root, reloco::span<const object_id> added,
                                                    reloco::sso_vector<object_id, 8> &order) noexcept {
    struct frame {
      object_id id = 0;
      std::size_t next = 0;
    };
    if (!contains(added, root)) {
      return {};
    }
    reloco::sso_vector<frame, 8> stack(alloc_);
    RELOCO_RETURN_IF_ERROR(stack.try_push_back(frame{.id = root, .next = 0}));
    while (!stack.empty()) {
      const std::size_t top = stack.size() - 1U;
      const frame current = stack[top];
      const loaded_object &object = at(current.id);
      // Dependencies, then filtees: both must be initialized before the object.
      if (current.next < object.needed.size() + object.filtees.size()) {
        stack[top].next = current.next + 1U;
        const object_id child = current.next < object.needed.size()
                                    ? object.needed[current.next]
                                    : object.filtees[current.next - object.needed.size()];
        bool on_stack = false;
        for (const frame &entry : reloco::span<const frame>(stack)) {
          on_stack = on_stack || entry.id == child;
        }
        if (contains(added, child) && !on_stack && !contains(reloco::span<const object_id>(order), child)) {
          RELOCO_RETURN_IF_ERROR(stack.try_push_back(frame{.id = child, .next = 0}));
        }
        continue;
      }
      RELOCO_RETURN_IF_ERROR(order.try_push_back(current.id));
      stack.pop_back();
    }
    return {};
  }

  /// Address `value` read from an image as a code pointer, or 0 for the 0 / all-ones placeholders.
  [[nodiscard]] static unsigned long code_address(unsigned long value) noexcept {
    return value == ~0UL ? 0UL : value;
  }

  /// The code tables an object runs, by `code_entry`.
  enum class code_table : std::uint8_t {
    init,    ///< `DT_INIT`, then `DT_INIT_ARRAY` in order.
    preinit, ///< `DT_PREINIT_ARRAY` in order (the program's only).
    fini,    ///< `DT_FINI_ARRAY` in reverse, then `DT_FINI`.
  };

  /// Marks object `id` initialized, as its initializers are about to run, and gives their arguments; none if it is
  /// no longer loaded or was initialized already (an initializer that loads more objects must not re-enter it).
  [[nodiscard]] reloco::optional<init_arguments> begin_initializing(object_id id) noexcept {
    if (!live(id) || at(id).initialized) {
      return reloco::nullopt;
    }
    const auto sequence = ++init_counter_;
    loaded_object &object = at_mut(id);
    object.initialized = true;
    object.init_sequence = sequence;
    return options_.arguments;
  }

  /// What every initializer is passed.
  [[nodiscard]] init_arguments arguments() const noexcept { return options_.arguments; }

  /// The latest initialized object (only one that is `closing` if `only_closing`), marked finalized as its
  /// finalizers are about to run; none when there is none left. Finalizers may load objects, so each round looks
  /// afresh rather than going through a list made up front.
  [[nodiscard]] reloco::optional<object_id> take_next_finalized(bool only_closing) noexcept {
    object_id latest = no_object;
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (!objects_[index]) {
        continue;
      }
      const loaded_object &candidate = *objects_[index];
      if (candidate.initialized && (!only_closing || candidate.closing) &&
          (latest == no_object || candidate.init_sequence > at(latest).init_sequence)) {
        latest = id_of(index);
      }
    }
    if (latest == no_object) {
      return reloco::nullopt;
    }
    at_mut(latest).initialized = false;
    return latest;
  }

  /**
   * Entry `step` of object `id`'s code table `table`: its code address, or 0 for an entry that runs nothing (a 0 or
   * all-ones placeholder; try_check_object validated the tables, so a read that fails is skipped too). None past the
   * last entry, or once `id` is no longer loaded: the code that ran before may have closed it.
   */
  [[nodiscard]] reloco::optional<unsigned long> code_entry(object_id id, code_table table,
                                                           unsigned long step) const noexcept {
    if (!live(id)) {
      return reloco::nullopt;
    }
    const loaded_object &object = at(id);
    const elf::image_view view = object.view();
    const unsigned long word = view.word_size();
    const elf::table_range range = table == code_table::init      ? object.dynamic.init_array
                                   : table == code_table::preinit ? object.dynamic.preinit_array
                                                                  : object.dynamic.fini_array;
    const unsigned long count = range.size / word;
    const unsigned long single = table == code_table::init   ? object.dynamic.init
                                 : table == code_table::fini ? object.dynamic.fini
                                                             : 0UL;
    const auto runtime_single = [&object, single]() noexcept {
      return single != 0U ? object.image.runtime(single) : 0UL;
    };
    unsigned long index = step;
    if (table == code_table::init) {
      if (step == 0U) {
        return runtime_single();
      }
      index = step - 1U;
    }
    if (index < count) {
      const unsigned long slot = table == code_table::fini ? count - 1U - index : index;
      auto value = view.try_read_word(range.vaddr + slot * word);
      return value.has_value() ? code_address(*value) : 0UL;
    }
    if (table == code_table::fini && index == count) {
      return runtime_single();
    }
    return reloco::nullopt;
  }

  /**
   * Gives object `id` a TLS module id if it has `PT_TLS`, and a static TLS block while the static area is not
   * frozen yet (no thread TLS allocated). After that, objects get dynamic blocks, allocated per thread on first
   * use; one that requires static TLS (`DF_STATIC_TLS`) is refused, as existing threads have no room for it.
   */
  [[nodiscard]] reloco::result<void> try_assign_tls(object_id id) noexcept {
    const elf::program_header tls = at(id).image.tls;
    if (tls.type != elf::pt_tls) {
      return {};
    }
    const unsigned long align = tls.align == 0U ? 1U : tls.align;
    if ((align & (align - 1U)) != 0U || (tls.vaddr & (align - 1U)) != 0U || tls.filesz > tls.memsz) {
      note_path(id);
      note(": malformed PT_TLS");
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const std::size_t size = RELOCO_TRY(reloco::try_from<std::size_t>(tls.memsz));
    const std::size_t alignment = RELOCO_TRY(reloco::try_from<std::size_t>(align));
    if (tls_frozen_) {
      // Threads exist: a block in the surplus if the object needs static TLS (every thread gets it initialized
      // once the object is relocated, initialize_late_static_tls), else dynamic blocks, allocated on first use.
      if ((at(id).dynamic.flags & elf::df_static_tls) != 0U) {
        const tls::static_tls_layout<arch::host_arch> before = tls_layout_;
        auto offset = tls_layout_.try_add(size, alignment);
        if (!offset.has_value() || tls_layout_.extent() > tls_capacity_ || alignment > thread_tls_align()) {
          tls_layout_ = before;
          note_path(id);
          note(": needs static TLS, but threads already exist and the surplus has no room for it");
          return reloco::unexpected(reloco::error::resource_exhausted);
        }
        at_mut(id).tls_offset = *offset;
        at_mut(id).tls_static = true;
      }
    } else {
      const auto offset = RELOCO_TRY(tls_layout_.try_add(size, alignment));
      at_mut(id).tls_offset = offset;
      at_mut(id).tls_static = true;
      tls_max_align_ = alignment > tls_max_align_ ? alignment : tls_max_align_;
    }
    std::size_t slot = 0; // the lowest free module id, as glibc reuses them
    while (slot < tls_modules_.size() && tls_modules_[slot] != no_object) {
      ++slot;
    }
    if (slot == tls_modules_.size()) {
      RELOCO_RETURN_IF_ERROR(tls_assigned_.try_reserve(slot + 1U));
      RELOCO_RETURN_IF_ERROR(tls_modules_.try_push_back(id));
      RELOCO_RETURN_IF_ERROR(tls_assigned_.try_push_back(0UL)); // reserved
    }
    tls_modules_[slot] = id;
    // The generation the open's commit moves to: DTVs from before it may still hold a previous owner's block.
    const auto assigned = tls_generation().load(std::memory_order_acquire) + 1U;
    tls_assigned_[slot] = assigned;
    loaded_object &object = at_mut(id);
    object.tls_assigned = assigned;
    object.tls_module = slot + 1U;
    return {};
  }

  /// Frees `object`'s module id (its blocks in threads are freed when each thread next updates its DTV).
  void release_tls_module(object_id id) noexcept {
    const unsigned long module = at(id).tls_module;
    if (module != 0U) {
      tls_modules_[module - 1U] = no_object;
      at_mut(id).tls_module = 0;
    }
  }

  /// Drops free module ids at the end, down to `floor` ids.
  void trim_tls_modules(std::size_t floor) noexcept {
    while (tls_modules_.size() > floor && tls_modules_[tls_modules_.size() - 1U] == no_object) {
      tls_modules_.pop_back();
      tls_assigned_.pop_back();
    }
  }

  /// Rounds `value` up to `align` (a power of two).
  [[nodiscard]] static reloco::result<unsigned long> try_align_up(unsigned long value,
                                                                                   std::size_t align) noexcept {
    const unsigned long mask = RELOCO_TRY(reloco::checked_sub(static_cast<unsigned long>(align), 1UL));
    const unsigned long bumped = RELOCO_TRY(reloco::checked_add(value, mask));
    return bumped & ~mask;
  }

  /// Fills `bytes` bytes at `address` with zero, then copies object `id`'s TLS initialization image there.
  void initialize_block(const loaded_object &object, unsigned long address) const noexcept {
    const elf::program_header &tls = object.image.tls;
    RELOCO_UNSAFE("The block was allocated for this module's memsz bytes; the image is validated by try_bytes.")
    const reloco::span<std::byte> block =
        unsafe_bytes(os::address_range{.base = address, .size = static_cast<std::size_t>(tls.memsz)});
    auto image = object.view().try_bytes(tls.vaddr, tls.filesz);
    if (!image.has_value()) {
      block.fill(std::byte{0});
      return; // try_assign_tls checked filesz <= memsz; the image lies in a loaded segment
    }
    // The initialization image, then zeros for the rest (.tbss): each byte written once.
    const reloco::span<const std::byte> source = *image;
    block.first(source.size()).copy_from(source);
    block.subspan(source.size()).fill(std::byte{0});
  }

  using word_type = unsigned long;
  static constexpr std::size_t word_size = sizeof(word_type);
  using host_traits = arch::arch_traits<arch::host_arch>;
  static_assert(host_traits::tls_dtv_slot >= 0 || host_traits::tls_dtv_slot == -std::ptrdiff_t{sizeof(word_type)},
                "a DTV slot below the thread pointer is the word just below it");
  /// Bytes the DTV word takes below the thread pointer (RISC-V), 0 where it is inside the TCB.
  static constexpr std::size_t dtv_bytes_below = host_traits::tls_dtv_slot < 0 ? sizeof(word_type) : 0U;

  /// Allocates a zeroed DTV with room for `slots` modules; returns `dtv` (pointing at the generation word).
  [[nodiscard]] reloco::result<word_type *> try_allocate_dtv(std::size_t slots) noexcept {
    const std::size_t words = RELOCO_TRY(reloco::checked_add(slots, dtv_header_words + 1U));
    const std::size_t bytes = RELOCO_TRY(reloco::checked_mul(words, word_size));
    RELOCO_UNSAFE("a raw block for the DTV, owned by this loader and freed by free_dtv")
    const reloco::mem_block block = RELOCO_TRY(alloc_.allocate(bytes, alignof(word_type)));
    RELOCO_UNSAFE("A fresh allocation of `words` words, used only through the DTV layout tls.hpp documents.") {
      auto *const base = static_cast<word_type *>(block.ptr);
      std::fill_n(base, words, word_type{0});
      word_type *const dtv = base + dtv_header_words;
      dtv[-1] = slots;
      return dtv;
    }
  }

  void free_dtv(word_type *dtv) noexcept {
    RELOCO_UNSAFE("dtv came from try_allocate_dtv, whose block starts dtv_header_words before it and holds dtv[-1] + 1 slots") {
      const std::size_t words = dtv[-1] + dtv_header_words + 1U;
      alloc_.deallocate(dtv - dtv_header_words, words * word_size);
    }
  }

  /// The DTV pointer of the thread whose thread pointer is `tp`.
  [[nodiscard]] static word_type *&dtv_of(unsigned long tp) noexcept {
    RELOCO_UNSAFE("tp is the thread pointer of a thread this loader set up, whose TCB holds the DTV pointer at tls_dtv_slot") {
      return *std::bit_cast<word_type **>(tp + static_cast<unsigned long>(host_traits::tls_dtv_slot));
    }
  }

  [[nodiscard]] reloco::result<unsigned long> try_allocate_thread_tls_locked(std::size_t tcb_size, std::size_t tcb_align,
                                                                              unsigned long copy_from) noexcept {
    if (tcb_align == 0U || (tcb_align & (tcb_align - 1U)) != 0U) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    RELOCO_RETURN_IF_ERROR(try_activate());
    if (!tls_frozen_) {
      tls_capacity_ = RELOCO_TRY(reloco::checked_add(tls_layout_.extent(), options_.static_tls_surplus));
      if (options_.static_tls_surplus != 0U) {
        // Room for the alignment of objects that may come into the surplus (glibc aligns it so too).
        tls_max_align_ = tls_max_align_ > surplus_align ? tls_max_align_ : surplus_align;
      }
      tls_frozen_ = true;
    }
    const std::size_t capacity = tls_capacity_;
    std::size_t align = thread_tls_align();
    align = align > tcb_align ? align : tcb_align;
    constexpr bool variant_2 = host_traits::tls == arch::tls_variant::variant_2;
    // Variant II: [static blocks][TCB at tp]. Variant I: [TCB][DTV word on RISC-V][tp: arch TCB, static blocks].
    const std::size_t tcb = variant_2 && tcb_size < 2U * word_size ? 2U * word_size : tcb_size;
    const std::size_t below = variant_2 ? capacity : RELOCO_TRY(reloco::checked_add(tcb, dtv_bytes_below));
    const std::size_t above = variant_2 ? tcb : capacity;
    const std::size_t total = RELOCO_TRY(reloco::checked_add(RELOCO_TRY(reloco::checked_add(below, above)), align));

    word_type *const dtv = RELOCO_TRY(try_allocate_dtv(tls_modules_.size() + 8U));
    RELOCO_UNSAFE("a raw block for the thread's static TLS and TCB, owned by this loader and freed by free_thread_tls")
    auto block = alloc_.allocate(total, alignof(word_type));
    if (!block.has_value()) {
      free_dtv(dtv);
      return reloco::unexpected(block.error());
    }
    const unsigned long base = std::bit_cast<unsigned long>(block->ptr);
    RELOCO_UNSAFE("base is the block of total bytes just allocated, which only this call uses yet") {
      for (std::byte &b : unsafe_bytes(os::address_range{.base = base, .size = total})) {
        b = std::byte{0};
      }
    }
    const unsigned long tp = RELOCO_TRY(try_align_up(base + below, align));
    if (copy_from != 0U) {
      copy_libc_tcb(copy_from, tp, tcb_size);
    }

    RELOCO_UNSAFE("dtv was just allocated with room for every module, and tp lies in the block just allocated; the thread list is changed only under the loader lock") {
      dtv[-3] = base;
      dtv[-2] = total;
      dtv[0] = tls_generation().load(std::memory_order_acquire);
      // First in the list of threads (DTV words -5 and -4).
      dtv[-4] = threads_;
      if (threads_ != 0U) {
        dtv_of(threads_)[-5] = tp;
      }
      threads_ = tp;
      if constexpr (variant_2) {
        *std::bit_cast<unsigned long *>(tp) = tp; // the TCB's self pointer
      }
      dtv_of(tp) = dtv;
      for (std::size_t module = 1; module <= tls_modules_.size(); ++module) {
        if (tls_modules_[module - 1U] == no_object) {
          continue;
        }
        const loaded_object &object = at(tls_modules_[module - 1U]);
        if (!object.tls_static) {
          continue;
        }
        const unsigned long address = static_block(tp, object);
        initialize_block(object, address);
        dtv[module] = address;
      }
    }
    return tp;
  }

  /// Alignment of every thread's static TLS area once there is a surplus: up to this, objects fit in it.
  static constexpr std::size_t surplus_align = 64;

  /// The alignment every thread's static TLS area has.
  [[nodiscard]] std::size_t thread_tls_align() const noexcept {
    return tls_max_align_ > word_size ? tls_max_align_ : word_size;
  }

  /// Address of `object`'s static TLS block in the thread `tp`.
  [[nodiscard]] static unsigned long static_block(unsigned long tp, const loaded_object &object) noexcept {
    return host_traits::tls == arch::tls_variant::variant_2 ? tp - object.tls_offset : tp + object.tls_offset;
  }

  /// Initializes the static blocks the new objects `added` took from the surplus in every thread. Their DTV slots
  /// stay empty until `__tls_get_addr` sets them (`tls_slow`), as other threads may be reading their DTVs.
  void initialize_late_static_tls(reloco::span<const object_id> added) noexcept {
    if (!tls_frozen_) {
      return;
    }
    for (const object_id id : added) {
      const loaded_object &object = at(id);
      if (!object.tls_static) {
        continue;
      }
      for (unsigned long tp = threads_; tp != 0U;) {
        initialize_block(object, static_block(tp, object));
        RELOCO_UNSAFE("tp is a thread in this loader's list, whose DTV links the next one (word -4) under the loader lock") {
          tp = dtv_of(tp)[-4];
        }
      }
    }
  }

  /// Copies the libc part of thread `from`'s TCB (`tcb_size` bytes, minus the words the loader owns) to `to`.
  static void copy_libc_tcb(unsigned long from, unsigned long to, std::size_t tcb_size) noexcept {
    constexpr bool variant_2 = host_traits::tls == arch::tls_variant::variant_2;
    // Variant II: [tp: self, DTV, libc...]. Variant I: [libc TCB][DTV word on RISC-V][tp].
    const std::size_t skip = variant_2 ? 2U * word_size : 0U;
    const unsigned long start = variant_2 ? 0UL : 0UL - static_cast<unsigned long>(tcb_size + dtv_bytes_below);
    RELOCO_UNSAFE("Both TCBs are live allocations of at least `tcb_size` bytes at these offsets from their thread pointers.") {
      const auto *const source = std::bit_cast<const std::byte *>(from + start);
      auto *const target = std::bit_cast<std::byte *>(to + start);
      std::copy(source + skip, source + tcb_size, target + skip);
    }
  }

  /// Whether `address` lies in the static TLS allocation of the thread whose DTV is `dtv`.
  [[nodiscard]] static bool in_static_area(const word_type *dtv, unsigned long address) noexcept {
    RELOCO_UNSAFE("dtv[-3] / dtv[-2]: the thread allocation's start and size (the DTV header, see tls.hpp).") {
      return address - dtv[-3] < dtv[-2];
    }
  }

  /**
   * Allocates and initializes a dynamic TLS block for `object`. Two words before the block record the allocation
   * (its start and size), so the block can be freed after its module is gone.
   */
  [[nodiscard]] reloco::result<unsigned long> try_allocate_dynamic_block(const loaded_object &object) const noexcept {
    const std::size_t size = RELOCO_TRY(reloco::try_from<std::size_t>(object.image.tls.memsz));
    const std::size_t declared = RELOCO_TRY(reloco::try_from<std::size_t>(object.image.tls.align));
    const std::size_t align = declared > word_size ? declared : word_size;
    const std::size_t header = align > 2U * word_size ? align : 2U * word_size; // both powers of two
    const std::size_t total = RELOCO_TRY(reloco::checked_add(header, size));
    RELOCO_UNSAFE("a raw block for a dynamic TLS block, owned by this loader and freed by free_dynamic_block")
    const reloco::mem_block block = RELOCO_TRY(alloc_.allocate(total, align));
    const unsigned long address = std::bit_cast<unsigned long>(block.ptr) + header;
    RELOCO_UNSAFE("address lies header bytes into the block just allocated, and header holds the two words written before it") {
      auto *const words = std::bit_cast<word_type *>(address);
      words[-2] = std::bit_cast<unsigned long>(block.ptr);
      words[-1] = total;
    }
    initialize_block(object, address);
    return address;
  }

  /// Frees a block from `try_allocate_dynamic_block`.
  void free_dynamic_block(unsigned long address) const noexcept {
    RELOCO_UNSAFE("address came from try_allocate_dynamic_block, which stored the block and its size in the two words before it") {
      const auto *const words = std::bit_cast<const word_type *>(address);
      alloc_.deallocate(std::bit_cast<void *>(words[-2]), words[-1]);
    }
  }

  /// Frees the dynamic blocks in DTV slots `1..dtv[-1]` for which `stale(module)` holds, and clears those slots.
  template <typename Stale> void release_dynamic_blocks(word_type *dtv, const Stale &stale) const noexcept {
    RELOCO_UNSAFE("dtv is a DTV of a thread this loader set up: slots 1..dtv[-1] are valid") {
      const std::size_t slots = dtv[-1];
      for (std::size_t module = 1; module <= slots; ++module) {
        if (dtv[module] != 0U && stale(module)) {
          if (!in_static_area(dtv, dtv[module])) {
            free_dynamic_block(dtv[module]);
          }
          dtv[module] = 0;
        }
      }
    }
  }

  void release_dynamic_tls_locked(unsigned long tp) noexcept {
    word_type *const dtv = dtv_of(tp);
    RELOCO_UNSAFE("dtv is the DTV of a thread this loader set up: its slots 1..dtv[-1] are valid") {
      // Only dynamic blocks: the static ones live in the thread's allocation until free_thread_tls.
      release_dynamic_blocks(dtv, [dtv](std::size_t module) noexcept { return !in_static_area(dtv, dtv[module]); });
    }
  }

  void free_thread_tls_locked(unsigned long tp) noexcept {
    release_dynamic_tls_locked(tp);
    word_type *const dtv = dtv_of(tp);
    RELOCO_UNSAFE("dtv is the DTV of a thread this loader set up; the thread list is changed only under the loader lock") {
      // Out of the list of threads.
      const unsigned long previous = dtv[-5];
      const unsigned long next = dtv[-4];
      if (previous != 0U) {
        dtv_of(previous)[-4] = next;
      } else {
        threads_ = next;
      }
      if (next != 0U) {
        dtv_of(next)[-5] = previous;
      }
      alloc_.deallocate(std::bit_cast<void *>(dtv[-3]), dtv[-2]);
      if (dtv[-6] != 0U) {
        alloc_.deallocate(std::bit_cast<void *>(dtv[-6]), thread_error_bytes);
      }
    }
    free_dtv(dtv);
  }

  /// `__tls_get_addr`'s slow path: grow the DTV, allocate a dynamic block, bring the generation up to date.
  void *tls_slow(unsigned long tp, unsigned long module, unsigned long offset) & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_ASSERT(module != 0U && module <= tls_modules_.size() && tls_modules_[module - 1U] != no_object,
                  "__tls_get_addr: unknown TLS module");
    word_type *dtv = dtv_of(tp);
    RELOCO_UNSAFE("dtv is the calling thread's DTV, which this loader set up and only that thread changes outside the loader lock") {
      // Blocks of modules unloaded (or whose id was reassigned) since this DTV was last brought up to date.
      const unsigned long seen = dtv[0];
      release_dynamic_blocks(dtv, [this, seen](std::size_t slot) noexcept {
        return slot > tls_modules_.size() || tls_modules_[slot - 1U] == no_object || tls_assigned_[slot - 1U] > seen;
      });
      if (module > dtv[-1]) {
        auto grown = try_allocate_dtv(tls_modules_.size() + 8U);
        RELOCO_ASSERT(grown.has_value(), "__tls_get_addr: out of memory for the DTV");
        word_type *const next = *grown;
        std::copy_n(dtv, dtv[-1] + 1U, next);
        next[-6] = dtv[-6];
        next[-5] = dtv[-5];
        next[-4] = dtv[-4];
        next[-3] = dtv[-3];
        next[-2] = dtv[-2];
        free_dtv(dtv);
        dtv = next;
        dtv_of(tp) = dtv;
      }
      const loaded_object &object = at(tls_modules_[module - 1U]);
      if (dtv[module] == 0U && object.tls_static) {
        dtv[module] = static_block(tp, object); // in the surplus: loaded after this thread was set up
      } else if (dtv[module] == 0U) {
        auto block = try_allocate_dynamic_block(object);
        RELOCO_ASSERT(block.has_value(), "__tls_get_addr: out of memory for a TLS block");
        dtv[module] = *block;
      }
      dtv[0] = tls_generation().load(std::memory_order_acquire);
      return std::bit_cast<void *>(dtv[module] + offset);
    }
  }

  /// Entry `index` of `provided_` for `os::loaded_libraries`: the handle and the name the service was asked for.
  static os::loaded_library<library_handle> provided_entry(const void *self RELOCO_LIFETIMEBOUND,
                                                           std::size_t index) noexcept {
    RELOCO_UNSAFE("self is the loader that handed itself to the library service, which outlives the service's use of it")
    const loader_state &ld = *static_cast<const loader_state *>(self);
    const provided_record &record = ld.provided_[index];
    return os::loaded_library<library_handle>{.handle = record.handle, .name = ld.at(record.object).path_view()};
  }

  /// Copies `error_` (or, if it is empty and `fallback` is not, `fallback`) into `out`, NUL-terminated, truncated.
  void copy_error(reloco::span<char> out, reloco::string_view fallback = {}) const noexcept {
    const reloco::string_view text = error_.empty() ? fallback : error_.view();
    if (out.empty()) {
      return;
    }
    const std::size_t length = text.size() < out.size() - 1U ? text.size() : out.size() - 1U;
    out.first(length).copy_from(reloco::span<const char>(text).first(length));
    out[length] = '\0';
  }

  /// The object whose handle (`link_map`) is `handle`.
  [[nodiscard]] reloco::result<object_id> find_handle(unsigned long handle) const noexcept {
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (objects_[index] && std::bit_cast<unsigned long>(&objects_[index]->debug) == handle) {
        return id_of(index);
      }
    }
    return reloco::unexpected(reloco::error::invalid_argument);
  }

  /// Binds PLT slot `index` of the object `cookie` names (its address, stored by `try_relocate_object`), reading
  /// only: a binding the object must record in its `reldeps` fails with `error::try_again`, its target in `pending`,
  /// and the slot unchanged (`try_bind_lazy_recorded` records it and binds again).
  [[nodiscard]] reloco::result<unsigned long> try_bind_lazy(unsigned long cookie, unsigned long index,
                                                            object_id &pending) const noexcept {
    RELOCO_UNSAFE("The cookie is the object's own address, which the PLT GOT header got from this loader; calling through a PLT of the object means it is loaded.")
    const loaded_object &object = *std::bit_cast<const loaded_object *>(cookie);
    const object_id requester = object.id;
    auto resolve = [this, requester, &pending](std::uint32_t symbol, const elf::symbol &sym,
                                               symbol_lookup lookup) noexcept -> reloco::result<symbol_binding> {
      const resolved found = RELOCO_TRY(try_resolve(requester, symbol, sym, lookup));
      if (found.note != no_object) {
        pending = found.note;
        return reloco::unexpected(reloco::error::try_again);
      }
      return audited_binding(requester, symbol, sym, found, lookup);
    };
    return try_bind_lazy_slot<arch::host_arch>(object.view(), object.dynamic, object.image.load_bias, index, resolve,
                                               context_for(object));
  }

  /// `try_bind_lazy` for the lock holder: records what the binding needs in `reldeps` first.
  [[nodiscard]] reloco::result<unsigned long> try_bind_lazy_recorded(unsigned long cookie,
                                                                     unsigned long index) noexcept {
    object_id pending = no_object;
    auto bound = try_bind_lazy(cookie, index, pending);
    if (bound.has_value() || bound.error() != reloco::error::try_again || pending == no_object) {
      return bound;
    }
    object_id requester = no_object;
    RELOCO_UNSAFE("as in try_bind_lazy: the cookie is the address of an object that is loaded") {
      requester = std::bit_cast<const loaded_object *>(cookie)->id;
    }
    RELOCO_RETURN_IF_ERROR(try_note_binding(requester, pending));
    pending = no_object;
    return try_bind_lazy(cookie, index, pending);
  }

  /// A PLT slot that cannot be bound: there is no caller to report to, so report it as glibc does and terminate.
  [[noreturn]] void lazy_binding_failed(unsigned long cookie, unsigned long index) const noexcept {
    RELOCO_UNSAFE("cookie is the loaded_object the PLT stub was set up with; it stays loaded while its code runs")
    const loaded_object &object = *std::bit_cast<const loaded_object *>(cookie);
    reloco::string_view name = "?";
    const elf::image_view view = object.view();
    const bool rela = object.dynamic.jmprel_is_rela;
    const unsigned long entry_size = view.word_size() * (rela ? 3UL : 2UL);
    auto at_entry = detail::try_record_address(object.dynamic.jmprel, index, entry_size);
    auto entry = at_entry.has_value() ? detail::try_read_relocation(view, *at_entry, rela)
                                      : reloco::result<detail::relocation>(reloco::unexpected(at_entry.error()));
    if (entry.has_value()) {
      auto sym = elf::try_read_symbol(view, object.dynamic, entry->symbol);
      auto text = sym.has_value() ? elf::try_symbol_name(view, object.dynamic, *sym)
                                  : reloco::result<reloco::string_view>(reloco::unexpected(sym.error()));
      name = text.has_value() ? *text : name;
    }
    microfmt::buffer_sink<log::line_capacity> line;
    const microfmt::sink out = line.as_sink();
    microfmt::format_to(out, "microlinker: symbol lookup error: {}: undefined symbol: {}\n", object.path_view(), name);
    traits::debug_write(ctx_, line.view());
    traits::terminate(ctx_, 127);
  }

  /// A thread's `dlerror` state: a pending flag, then the NUL-terminated message.
  static constexpr std::size_t thread_error_bytes = 1U + error_capacity + 1U;

  /// The calling thread's `dlerror` state, allocated on first use (`create`): in its DTV header (`dtv[-6]`) when
  /// this loader set up its TLS, else in one state shared by every other thread. nullptr if there is none (yet,
  /// or no memory). Loader lock held.
  [[nodiscard]] reloco::span<char> thread_error_state(bool create) & noexcept RELOCO_LIFETIMEBOUND {
    word_type *slot = &shared_error_;
    const unsigned long tp = read_thread_pointer();
    reloco::span<char> state{};
    RELOCO_UNSAFE("the threads in this loader's list have DTVs it set up, linked through word -4, changed only under "
                  "the loader lock; a non-zero slot is a block of thread_error_bytes chars this loader allocated") {
      for (unsigned long thread = threads_; thread != 0U; thread = dtv_of(thread)[-4]) {
        if (thread == tp) {
          slot = &dtv_of(tp)[-6];
          break;
        }
      }
      if (*slot == 0U && create) {
        auto block = alloc_.allocate(thread_error_bytes, 1U);
        if (block.has_value()) {
          *slot = std::bit_cast<unsigned long>(block->ptr);
          std::bit_cast<char *>(*slot)[0] = 0; // nothing pending
        }
      }
      if (*slot != 0U) {
        state = reloco::span<char>(std::bit_cast<char *>(*slot), thread_error_bytes);
      }
    }
    return state;
  }

  /// `dlerror`'s message for the calling thread: kept until `take_thread_error`, or lost without memory for it.
  void set_thread_error(reloco::string_view message) noexcept {
    const reloco::span<char> state = thread_error_state(true);
    if (state.empty()) {
      return; // out of memory: the error is lost, as glibc loses it when it cannot allocate the message
    }
    const std::size_t length = message.size() < error_capacity ? message.size() : error_capacity;
    state.subspan(1U, length).copy_from(reloco::span<const char>(message).first(length));
    state[1U + length] = '\0';
    state[0] = 1;
  }

  /// The calling thread's pending `dlerror` message, then none until the next error; nullptr if there is none.
  [[nodiscard]] const char *take_thread_error() & noexcept RELOCO_LIFETIMEBOUND {
    const reloco::span<char> state = thread_error_state(false);
    if (state.empty() || state[0] == 0) {
      return nullptr;
    }
    state[0] = 0; // reported: the next dlerror says nothing until another error
    return state.subspan(1U).data(); // NUL-terminated by set_thread_error
  }

  /// The handle (`link_map`) the libc interface knows object `id` by.
  [[nodiscard]] unsigned long handle_of(object_id id) const noexcept {
    return std::bit_cast<unsigned long>(&at(id).debug);
  }

  /// `dlopen(NULL)`: the program's handle, its open counted so that its close balances; 0, with the message in
  /// `error`, when the loader did not start the program.
  [[nodiscard]] unsigned long open_program(reloco::span<char> error) noexcept {
    error_.clear();
    if (program_ == no_object) {
      note("no program: the loader did not start this process");
      copy_error(error);
      return 0;
    }
    ++at_mut(program_).open_count;
    return handle_of(program_);
  }

  /// Where a libc `dlopen` opens: the calling object (none if `caller` is in no loaded object), and the namespace.
  struct open_target {
    object_id opener = no_object;
    namespace_id ns = new_namespace;
  };

  /// The `open_target` of a `dlopen` from `caller` into `lmid`: the caller's paths are searched for a bare name, and
  /// MICROLINKER_NAMESPACE_CALLER is its namespace (the program's when the caller is in no loaded object, as with
  /// glibc's __LM_ID_CALLER). LM_ID_NEWLM is -1; any other negative or oversized id names no namespace.
  [[nodiscard]] open_target libc_open_target(long lmid, unsigned long caller) const noexcept {
    auto from = caller != 0U ? find_containing(caller)
                             : reloco::result<object_id>(reloco::unexpected(reloco::error::not_found));
    open_target target{.opener = from.has_value() ? *from : no_object};
    if (lmid == MICROLINKER_NAMESPACE_CALLER) {
      lmid = from.has_value() ? static_cast<long>(at(*from).ns) : MICROLINKER_NAMESPACE_BASE;
    }
    if (lmid != -1L) {
      auto converted = reloco::try_from<namespace_id>(lmid);
      target.ns = converted.has_value() && *converted != new_namespace ? *converted : new_namespace - 1U;
    }
    return target;
  }

  /// `dlsym` / `dlvsym` for the libc interface: `handle` 0 is the caller's own namespace (the base one for code
  /// outside any loaded object: the program, libc, ...), all-ones `RTLD_NEXT`. 0, with the message in `error`, if
  /// there is no such symbol.
  [[nodiscard]] unsigned long libc_symbol(unsigned long handle, reloco::string_view name, reloco::string_view version,
                                          unsigned long caller, reloco::span<char> error) noexcept {
    error_.clear();
    tls_for_caller_ = true; // a libc thread: TLS variables resolve to the caller's copy
    reloco::result<unsigned long> found = reloco::unexpected(reloco::error::invalid_argument);
    if (handle == 0U) {
      auto from = find_containing(caller);
      found = try_lookup(name, version, from.has_value() ? at(*from).ns : base_namespace);
    } else if (handle == ~0UL) {
      found = try_lookup_next(caller, name, version);
    } else {
      auto id = find_handle(handle);
      if (id.has_value() && *id == program_) {
        found = try_lookup(name, version, base_namespace); // dlopen(NULL)'s handle: the global scope
      } else if (id.has_value()) {
        found = try_lookup_in(*id, name, version);
      }
    }
    tls_for_caller_ = false;
    if (found.has_value()) {
      auto from = find_containing(caller);
      return audited_address(from.has_value() ? *from : no_object, name, version, looked_up_, *found, true);
    }
    if (found.error() == reloco::error::invalid_argument || found.error() == reloco::error::unsupported_operation) {
      note("invalid handle"); // unsupported_operation is not reached: TLS symbols resolve here
    } else {
      note("undefined symbol ");
      note(name);
    }
    copy_error(error);
    return 0;
  }

  /// `dlinfo` `RTLD_DI_ORIGIN`: object `handle`'s `$ORIGIN` into `out`, NUL-terminated and truncated; its full
  /// length, or -1 for an unknown handle.
  [[nodiscard]] long libc_origin(unsigned long handle, reloco::span<char> out) const noexcept {
    auto id = find_handle(handle);
    if (!id.has_value()) {
      return -1L;
    }
    const reloco::string_view text = origin(*id);
    if (!out.empty()) {
      const std::size_t length = text.size() < out.size() - 1U ? text.size() : out.size() - 1U;
      out.first(length).copy_from(reloco::span<const char>(text).first(length));
      out[length] = '\0';
    }
    const auto length = reloco::try_from<long>(text.size()); // a path never comes near LONG_MAX
    return length.has_value() ? *length : -1L;
  }

  /// Takes namespace `ns`'s closing objects out of its debugger list, as one change.
  void unpublish_closing(namespace_id ns) noexcept {
    bool any = false;
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      any = any || (objects_[index] && objects_[index]->ns == ns && objects_[index]->closing &&
                    objects_[index]->published);
    }
    if (!any) {
      return;
    }
    debug_begin(debug_list(ns), RT_DELETE);
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (objects_[index] && objects_[index]->ns == ns && objects_[index]->closing && objects_[index]->published) {
        RELOCO_UNSAFE("a published object's link_map is in its namespace's list (publish put it there)") {
          link_map *const map = &objects_[index]->debug;
          debug_remove(debug_list(ns), *map);
        }
        objects_[index]->published = false;
      }
    }
    debug_end(debug_list(ns));
  }

  /// One link-map namespace: its global scope, its load order and its debugger list. Boxed (except the base one,
  /// which the loader holds), so `debug` keeps its address while debuggers follow the chain.
  class RELOCO_OWNER link_namespace {
  public:
    explicit link_namespace(reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept
        : scope(alloc), load_order(alloc) {}
    link_namespace(const link_namespace &) = delete;
    link_namespace(link_namespace &&) = delete;
    link_namespace &operator=(const link_namespace &) = delete;
    link_namespace &operator=(link_namespace &&) = delete;
    ~link_namespace() = default;

    r_debug_extended debug{};                    ///< Unused in the base namespace, whose list is `_r_debug`.
    reloco::sso_vector<object_id, 8> scope;      ///< The global scope, in lookup order.
    reloco::sso_vector<object_id, 8> load_order; ///< Committed objects in load order (`for_each_phdr`).
    bool removing = false;                       ///< The auditor was told that objects are being removed.
    bool chained = false;                        ///< `debug` is in the debugger's namespace chain.
  };

  [[nodiscard]] bool namespace_live(namespace_id ns) const noexcept {
    return ns == base_namespace || (ns <= namespaces_.size() && namespaces_[ns - 1U]);
  }

  /// Namespace `ns`, which must be live.
  [[nodiscard]] const link_namespace &space(namespace_id ns) const & noexcept RELOCO_LIFETIMEBOUND {
    return ns == base_namespace ? base_space_ : *namespaces_[ns - 1U];
  }
  const link_namespace &space(namespace_id ns) const && = delete;
  /// Namespace `ns`, to change.
  [[nodiscard]] link_namespace &space_mut(namespace_id ns) & noexcept RELOCO_LIFETIMEBOUND {
    return ns == base_namespace ? base_space_ : *namespaces_[ns - 1U];
  }
  link_namespace &space_mut(namespace_id ns) && = delete;

  /// The debugger list of namespace `ns`.
  [[nodiscard]] r_debug &debug_list(namespace_id ns) & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("a debugger list's raw pointers change only through debug.hpp, from the loader whose state is lent "
                  "out (one at a time, under the loader lock); _r_debug is that loader's too, and debuggers read it "
                  "with the process stopped") {
      return ns == base_namespace ? _r_debug : space_mut(ns).debug.base;
    }
  }

  /// Starts an empty namespace in the lowest free id, within the backend's limit.
  [[nodiscard]] reloco::result<namespace_id> try_create_namespace() noexcept {
    std::size_t slot = 0;
    std::size_t live_count = 1; // the base namespace
    for (std::size_t index = 0; index < namespaces_.size(); ++index) {
      if (namespaces_[index]) {
        ++live_count;
      } else if (slot == 0U) {
        slot = index + 1U;
      }
    }
    if (live_count >= os::namespace_limit<Tag>()) {
      note("no more namespaces available");
      return reloco::unexpected(reloco::error::resource_exhausted);
    }
    if (slot == 0U) {
      const lookup_write_guard<Tag> writing(writer_);
      RELOCO_RETURN_IF_ERROR(namespaces_.try_reserve(namespaces_.size() + 1U));
    }
    auto created = reloco::unique_ptr<link_namespace>::try_allocate(alloc_, alloc_);
    if (!created.has_value()) {
      return reloco::unexpected(created.error());
    }
    {
      const lookup_write_guard<Tag> writing(writer_);
      if (slot == 0U) {
        RELOCO_RETURN_IF_ERROR(namespaces_.try_push_back(std::move(*created))); // reserved
        slot = namespaces_.size();
      } else {
        namespaces_[slot - 1U] = std::move(*created);
      }
    }
    const auto ns = static_cast<namespace_id>(slot & 0xffffffffU); // at most namespace_limit, far below 2^32
    if (options_.publish_to_debugger) {
      RELOCO_UNSAFE("the namespace is boxed, so it stays put; drop_namespace unchains it before it goes") {
        debug_link_namespace(space_mut(ns).debug);
      }
      space_mut(ns).chained = true;
    }
    return ns;
  }

  /// Ends the empty namespace `ns`.
  void drop_namespace(namespace_id ns) noexcept {
    if (ns == base_namespace || !namespace_live(ns)) {
      return;
    }
    if (space(ns).chained) {
      RELOCO_UNSAFE("chained: try_create_namespace linked it") { debug_unlink_namespace(space_mut(ns).debug); }
    }
    const lookup_write_guard<Tag> writing(writer_);
    namespaces_[ns - 1U].reset();
    while (!namespaces_.empty() && !namespaces_[namespaces_.size() - 1U]) {
      namespaces_.pop_back();
    }
  }

  /// Starts a `loader::collect`; inside one (a finalizer closed objects) asks it for another sweep instead, and is
  /// false.
  [[nodiscard]] bool begin_collect() noexcept {
    if (collecting_) {
      collect_again_ = true;
      return false;
    }
    collecting_ = true;
    return true;
  }

  /// One sweep of `loader::collect`: marks `closing` every object nothing keeps loaded (not open, not `nodelete`,
  /// and not reachable from such an object through `needed` or `reldeps`). False if there is none.
  [[nodiscard]] bool mark_closing() noexcept {
    collect_again_ = false;
    mark_reachable();
    bool any = false;
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (objects_[index] && !objects_[index]->reachable) {
        objects_[index]->closing = true;
        any = true;
      }
    }
    if (any && options_.audit.has_value()) {
      for (namespace_id ns = 0; ns <= namespaces_.size(); ++ns) {
        if (namespace_live(ns) && any_closing(ns)) {
          space_mut(ns).removing = true;
          report_activity(ns, audit_activity::removing);
        }
      }
    }
    return any;
  }

  [[nodiscard]] bool any_closing(namespace_id ns) const noexcept {
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (objects_[index] && objects_[index]->closing && objects_[index]->ns == ns) {
        return true;
      }
    }
    return false;
  }

  /// Unloads what `mark_closing` marked, once its finalizers ran; whether a finalizer asked for another sweep.
  [[nodiscard]] bool finish_sweep() noexcept {
    unload_closing();
    for (namespace_id ns = 0; ns <= namespaces_.size(); ++ns) {
      if (namespace_live(ns) && space(ns).removing) { // one whose last object went is gone itself
        space_mut(ns).removing = false;
        report_activity(ns, audit_activity::consistent);
      }
    }
    return collect_again_;
  }

  void end_collect() noexcept { collecting_ = false; }

  /// Sets `reachable` on every object that must stay loaded. Iterates to a fixed point instead of keeping a work
  /// list, so the sweep never allocates and cannot fail.
  void mark_reachable() noexcept {
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (objects_[index]) {
        loaded_object &object = *objects_[index];
        object.reachable = !object.committed || object.open_count != 0U || object.nodelete;
      }
    }
    bool changed = true;
    while (changed) {
      changed = false;
      for (std::size_t index = 0; index < objects_.size(); ++index) {
        if (!objects_[index] || !objects_[index]->reachable) {
          continue;
        }
        // Its edges, re-read for each one: marking writes the table they are in.
        const auto self = static_cast<object_id>(index);
        for (std::size_t edge = 0; edge < edge_count(at(self)); ++edge) {
          const object_id id = edge_at(at(self), edge);
          if (!at(id).reachable) {
            at_mut(id).reachable = true;
            changed = true;
          }
        }
      }
    }
  }

  /// How many objects the object keeps loaded: its needed objects, filtees and runtime dependencies.
  [[nodiscard]] static std::size_t edge_count(const loaded_object &object) noexcept {
    return object.needed.size() + object.filtees.size() + object.reldeps.size();
  }
  /// The object's edge `edge` (below edge_count), in needed, filtee, runtime dependency order.
  [[nodiscard]] static object_id edge_at(const loaded_object &object, std::size_t edge) noexcept {
    if (edge < object.needed.size()) {
      return object.needed[edge];
    }
    edge -= object.needed.size();
    if (edge < object.filtees.size()) {
      return object.filtees[edge];
    }
    return object.reldeps[edge - object.filtees.size()];
  }

  /// Whether an id survives the unload under way: its object is not `closing`.
  [[nodiscard]] auto survivor() const & noexcept RELOCO_LIFETIMEBOUND {
    return [this](object_id id) noexcept { return !at(id).closing; };
  }

  /// Unpublishes, unmaps and forgets every `closing` object, after removing it from the scopes of the rest.
  void unload_closing() noexcept {
    reclaim_retired(false);
    for (std::size_t index = objects_.size(); index > 0U; --index) {
      if (objects_[index - 1U] && objects_[index - 1U]->closing) {
        report_closed(id_of(index - 1U)); // while it is still mapped, and before the gate is shut
      }
    }
    const lookup_write_guard<Tag> writing(writer_);
    // Each list is taken out while it is filtered (Rust's mem::take): the filter reads the other objects, and is made
    // for each list, so that it borrows the state only while it filters.
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (objects_[index] && !objects_[index]->closing) {
        const object_id id = id_of(index);
        auto scopes = reloco::replace(at_mut(id).local_scopes, reloco::sso_vector<object_id, 2>(alloc_));
        scopes.retain(survivor());
        at_mut(id).local_scopes = std::move(scopes);
        const object_id loaded_by = at(id).loaded_by;
        if (loaded_by != no_object && at(loaded_by).closing) {
          at_mut(id).loaded_by = no_object;
        }
      }
    }
    for (namespace_id ns = 0; ns <= namespaces_.size(); ++ns) {
      if (namespace_live(ns)) {
        auto scope = reloco::replace(space_mut(ns).scope, reloco::sso_vector<object_id, 8>(alloc_));
        scope.retain(survivor());
        space_mut(ns).scope = std::move(scope);
        auto load_order = reloco::replace(space_mut(ns).load_order, reloco::sso_vector<object_id, 8>(alloc_));
        load_order.retain(survivor());
        space_mut(ns).load_order = std::move(load_order);
        unpublish_closing(ns);
      }
    }
    bool released_tls = false;
    for (std::size_t index = objects_.size(); index > 0U; --index) {
      const object_id id = id_of(index - 1U);
      if (!live(id) || !at(id).closing) {
        continue;
      }
      loaded_object &object = at_mut(id);
      released_tls = released_tls || object.tls_module != 0U;
      release_tls_module(id);
      // Out of every load order now: an iteration that starts from here on cannot report it. One under way may
      // have, and keeps using what it copied (announced before it copied: see for_each_phdr_with).
      if (iterating_.load(std::memory_order_seq_cst) == 0U) {
        drop_object(id);
      } else {
        retire_object(id);
      }
      ++subs_;
    }
    trim_slots();
    for (namespace_id ns = 1; ns <= namespaces_.size(); ++ns) {
      if (namespace_live(ns) && space(ns).load_order.empty()) {
        drop_namespace(ns); // its last object is gone
      }
    }
    if (released_tls) {
      // Every thread's DTV is out of date now: its next TLS access frees the unloaded modules' blocks.
      tls_generation().fetch_add(1, std::memory_order_acq_rel);
    }
  }

  reloco::value_ref<const context_type> ctx_;
  reloco::allocator_ref alloc_{};
  loader_options options_{};
  bool secure_ = false; ///< Secure mode: `options_.secure`, or the backend says the process is privileged.
  std::size_t preload_end_ = 0;
  object_id program_ = no_object; ///< The program (`try_load_program`).
  reloco::optional<os::preloaded_image> adopting_{}; ///< The kernel-mapped image the open in progress adopts.
  program_start start_{};          ///< How the program being loaded starts.
  bool adopting_loader_ = false;   ///< The image being adopted is the loader's own.
  namespace_id loading_ns_ = base_namespace; ///< The namespace `try_load_new` is loading into.
  /// The open program file `try_load_program_file` maps as the root, until it is consumed (or closed).
  reloco::optional<typename traits::file_type> program_file_{};
  object_id opener_ = no_object; ///< The object calling the open in progress (`try_open`'s `opener`).
  std::size_t bindings_reused_ = 0;
  resolved looked_up_{};          ///< What `address_of` gave the address of last.
  bool loading_program_ = false;  ///< `try_load_program` is opening the program.
  bool tls_for_caller_ = false; ///< A lookup for the libc interface: TLS symbols give the calling thread's address. ///< Base scope entries before this index came from `try_preload`.
  /// Opens the owning loader's gate: lazy binding reads lookup state without the lock; changes to it go through here.
  lookup_writer<Tag> writer_;
  reloco::vector<reloco::unique_ptr<loaded_object>> objects_;
  /// The objects the library service provided, with its handles on them (`os::can_provide_libraries`).
  reloco::vector<provided_record> provided_;
  reloco::vector<registered_record> registered_; ///< Images registered with the kernel, by object.
  reloco::inline_string<error_capacity> error_{};
  std::uint32_t init_counter_ = 0;
  link_namespace base_space_;                                 ///< The base namespace.
  reloco::vector<reloco::unique_ptr<link_namespace>> namespaces_; ///< Namespace n is namespaces_[n - 1]; null when free.
  std::uint64_t adds_ = 0;
  std::uint64_t subs_ = 0;
  /// Iterations of `for_each_phdr` under way, which may still use what they copied of unloaded objects.
  mutable std::atomic<std::uint32_t> iterating_{0};
  /// Unloaded objects kept for those iterations (chained through `next_retired`); freed by `reclaim_retired`.
  reloco::unique_ptr<loaded_object> retired_{};
  bool collecting_ = false;    ///< `collect` is running (a finalizer may close objects).
  bool collect_again_ = false; ///< A close inside `collect` asks for another sweep.
  reloco::sso_vector<object_id, 4> tls_modules_; ///< Module id m is tls_modules_[m - 1]; `no_object` when free.
  /// Generation at which each module id was last assigned: a DTV older than that holds a previous owner's block.
  reloco::sso_vector<unsigned long, 4> tls_assigned_;
  tls::static_tls_layout<arch::host_arch> tls_layout_{};
  std::size_t tls_max_align_ = 1;
  bool tls_frozen_ = false; ///< Thread TLS exists: the static area can no longer grow past `tls_capacity_`.
  std::size_t tls_capacity_ = 0; ///< Bytes of every thread's static TLS area: the extent at freezing, plus surplus.
  unsigned long threads_ = 0;    ///< Thread pointer of the newest thread with TLS this loader set up (list head).
  word_type shared_error_ = 0;   ///< `dlerror` state of threads whose TLS this loader did not set up (0: none yet).
  os::cpu_features cpu_{};  ///< For IFUNC resolvers (`os::can_query_cpu_features`).
  active_loader registration_; ///< Published by try_activate: the owning loader's hooks and address.
};

} // namespace microlinker::rtld

/// Any thread may hold the loader lock and work on the state: nothing in it belongs to the thread that made it.
template <typename Tag>
  requires microlinker::os::os_backend<Tag>
struct RELOCO_UNSAFE("its raw pointers are the loaded objects' own link maps, the loader's hooks, and the program's "
                     "arguments, which no thread owns") reloco::is_send<microlinker::rtld::loader_state<Tag>>
    : std::true_type {};

namespace microlinker::rtld {

/**
 * @brief Loads objects and their dependencies into one global scope.
 *
 * Shared between threads (`const`, Rust's `&self`): every operation takes the loader lock, which is recursive, and
 * borrows the `loader_state` it guards exclusively for one phase at a time. Initializers and finalizers run between
 * phases with the lock still held, so one that opens or closes objects nests its own operation inside; code that
 * runs inside a phase (an IFUNC resolver) and calls back into the loader is stopped by the borrow check. Lazy
 * binding and `for_each_phdr` read the state without the lock, through its `lookup_gate`.
 */
template <typename Tag>
  requires os::os_backend<Tag>
class RELOCO_OWNER loader {
  using state_type = loader_state<Tag>;
  using state_cell = reloco::ref_cell<state_type>;
  using state_mutex = loader_mutex<Tag, state_cell>;
  using state_lock = typename state_mutex::guard;
  using init_plan = typename state_type::init_plan;
  using code_table = typename state_type::code_table;

public:
  using traits = os::os_backend_traits<Tag>;
  using context_type = typename traits::context_type;
  using program_start = typename state_type::program_start;
  using search_source = typename state_type::search_source;

  /** @brief Longest message `last_error()` keeps. */
  static constexpr std::size_t error_capacity = state_type::error_capacity;

  /** @brief The state lent for reading, with the loader lock held: what `state()` returns. */
  class RELOCO_POINTER state_ref {
  public:
    explicit state_ref(const state_mutex &mutex RELOCO_LIFETIMEBOUND) noexcept
        : held_(mutex), borrowed_(borrow(held_)) {}
    state_ref(const state_ref &) = delete;
    state_ref(state_ref &&) = delete;
    state_ref &operator=(const state_ref &) = delete;
    state_ref &operator=(state_ref &&) = delete;
    ~state_ref() = default;

    [[nodiscard]] const state_type &operator*() const & noexcept RELOCO_LIFETIMEBOUND { return *borrowed_; }
    [[nodiscard]] const state_type *operator->() const & noexcept RELOCO_LIFETIMEBOUND { return &*borrowed_; }

  private:
    [[nodiscard]] static typename state_cell::ref_guard borrow(const state_lock &held RELOCO_LIFETIMEBOUND) noexcept {
      auto shared = held->try_borrow();
      RELOCO_ASSERT(shared.has_value(), "loader: its state was asked for while an operation of its own changes it");
      return std::move(shared).value();
    }

    state_lock held_;
    typename state_cell::ref_guard borrowed_;
  };

  loader(reloco::value_ref<const context_type> ctx RELOCO_LIFETIMEBOUND,
         reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND, loader_options options RELOCO_LIFETIMEBOUND) noexcept
      : alloc_(alloc), gate_(ctx), state_(ctx, std::in_place, ctx, gate_, alloc, options, registration_of(*this)),
        audited_(options.audit.has_value()) {}
  loader(const loader &) = delete;
  loader(loader &&) = delete;
  loader &operator=(const loader &) = delete;
  loader &operator=(loader &&) = delete;

  /** @brief Runs every finalizer (latest initialized first), then unmaps everything. Free thread TLS first. */
  ~loader() {
    const state_lock held(state_);
    run_finalizers(false);
  }

  /**
   * @brief The state, for reading, with the loader lock held while the result lives: the loaded objects
   *        (`object`), why the last operation failed (`last_error`), the global scopes (`scope`), what `dladdr` and
   *        `dlinfo` report (`try_find_address`, `describe`, `origin`, `for_each_search_directory`).
   *
   * Opening, closing or looking up while it lives is a borrow conflict, and asserts.
   */
  [[nodiscard]] state_ref state() const & noexcept RELOCO_LIFETIMEBOUND { return state_ref(state_); }
  state_ref state() const && = delete;

  /** @brief Whether the loader runs in secure mode (`loader_options::secure`, or a privileged process). */
  [[nodiscard]] bool secure() const noexcept {
    return read_state([](const state_type &state) noexcept { return state.secure(); });
  }

  /**
   * @brief Makes this the process's active loader: the one behind `__tls_get_addr`, the TLS descriptors and the
   *        libc interface (`rtld_abi.h`). A dynamic loader activates itself at startup, before libc runs.
   *
   * Allocating thread TLS activates the loader too. It stays active until destroyed.
   * @return Success if this loader is (now) active, `error::already_exists` if another one is.
   */
  [[nodiscard]] reloco::result<void> try_activate() const noexcept {
    return with_state([](state_type &state) noexcept { return state.try_activate(); });
  }

  /**
   * @brief Opens `name` (`dlopen`): a path, or a file name to search for. Loads it with its dependencies if needed,
   *        relocates them, publishes them to the debugger and runs their initializers, dependencies first.
   *
   * Every successful open must be matched by one `try_close`. Opening an object already loaded counts another open,
   * and with `mode.global` (or `DF_1_GLOBAL` on the object) moves its search list into the global scope.
   * Initializers run with the loader lock held, which is recursive: an initializer may open and close objects.
   *
   * `ns` is the namespace to open it in (`dlmopen`): names, dependencies and the global scope are all per
   * namespace, so each namespace gets its own copy of a library. `new_namespace` starts a fresh one (not with
   * `mode.global`), which ends when its last object is unloaded; the backend limits how many exist at once
   * (`os::namespace_limit`).
   *
   * `opener` is the object calling `dlopen`, if known (`try_find_object` on the caller's address): a name
   * without a `/` is then searched as one of its dependencies would be (its `DT_RPATH` if it has no
   * `DT_RUNPATH`, the library path, its `DT_RUNPATH`, the system path), as glibc's `dlopen` does. Without it
   * only the library path and the system path are searched.
   * @return The object's id. On failure the loader is unchanged and `last_error()` says why. With `mode.noload`,
   *         an object not loaded yet is `error::not_found`, without a message.
   */
  [[nodiscard]] reloco::result<object_id> try_open(reloco::string_view name, open_mode mode,
                                                   namespace_id ns = base_namespace,
                                                   object_id opener = no_object) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    const state_lock held(state_);
    init_plan plan(alloc_);
    auto opened = with_state([name, mode, ns, opener, &plan](state_type &state) noexcept {
      return state.try_open(name, mode, ns, opener, plan);
    });
    run_initializers(plan);
    return opened;
  }

  /** @brief `try_open(name, {.global = true})`: how a program's own dependencies are loaded. */
  [[nodiscard]] reloco::result<object_id> try_load(reloco::string_view name) const noexcept {
    return try_open(name, open_mode{.global = true});
  }

  /// The object holding `address` (code or data of a loaded object), e.g. a `dlopen` caller's return address.
  [[nodiscard]] reloco::result<object_id> try_find_object(unsigned long address) const noexcept {
    return read_state([address](const state_type &state) noexcept { return state.try_find_object(address); });
  }

  /** @brief Keeps the loaded object `id` loaded until one more `try_close`. */
  [[nodiscard]] reloco::result<void> try_hold(object_id id) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    return with_state([id](state_type &state) noexcept { return state.try_hold(id); });
  }

  /**
   * @brief Loads the preload list (the `LD_PRELOAD` role; the caller reads the environment): names separated by
   *        colons or spaces, each opened global and kept loaded, and placed at the front of the base namespace's
   *        global scope, after earlier preloads and ahead of everything else, so their definitions interpose.
   *
   * A name that cannot be loaded is reported on the diagnostics output and skipped, as glibc does. In secure mode
   * names with a `/` are skipped, and bare names are found only in the system path.
   * @return How many names were loaded.
   */
  [[nodiscard]] reloco::result<std::size_t> try_preload(reloco::string_view names) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    const state_lock held(state_);
    std::size_t loaded = 0;
    std::size_t start = 0;
    for (;;) {
      const reloco::string_view name =
          with_state([names, &start](state_type &state) noexcept { return state.next_preload(names, start); });
      if (name.empty()) {
        return loaded;
      }
      const std::size_t before =
          read_state([](const state_type &state) noexcept { return state.space(base_namespace).scope.size(); });
      const bool opened = try_open(name, open_mode{.global = true, .nodelete = true}).has_value();
      with_state([name, before, opened](state_type &state) noexcept {
        if (opened) {
          state.move_to_front(before);
        } else {
          state.report_preload(name, state.error_.view());
        }
      });
      loaded += opened ? 1U : 0U;
    }
  }

  /**
   * @brief Runs the finalizers of every initialized object, latest initialized first, the program's included: the
   *        program's exit (the `rtld_fini` the `ld.so` hands to the entry point, as glibc's `_dl_fini`). Objects
   *        stay loaded; each object's finalizers run at most once, so a second call does nothing.
   */
  void run_exit_finalizers() const noexcept {
    const state_lock held(state_);
    run_finalizers(false);
  }

  /**
   * @brief Loads the program (the executable) and its dependencies into the base namespace, global and kept
   *        loaded, and runs its `DT_PREINIT_ARRAY` before any initializer, its dependencies' included (only the
   *        program's preinit array runs, as with glibc). Once per loader.
   * @return The program's id (also `program()`); `error::invalid_argument` if there already is one, or `path` is
   *         loaded already.
   */
  [[nodiscard]] reloco::result<object_id> try_load_program(reloco::string_view path,
                                                           program_start start = {}) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    const state_lock held(state_);
    init_plan plan(alloc_);
    auto loaded = with_state(
        [path, start, &plan](state_type &state) noexcept { return state.try_load_program(path, start, plan); });
    run_initializers(plan);
    return loaded;
  }

  /**
   * @brief Like `try_load_program`, for a program the caller already opened through the backend (`file`; the
   *        kernel's `AT_EXECFD`, which binfmt_misc passes for execute-only binaries). The loader owns `file` and
   *        closes it, whether or not the load succeeds; `path` names the program, and its directory is the
   *        program's `$ORIGIN`.
   */
  [[nodiscard]] reloco::result<object_id> try_load_program_file(typename traits::file_type file,
                                                                reloco::string_view path,
                                                                program_start start = {}) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    const state_lock held(state_);
    init_plan plan(alloc_);
    auto loaded = with_state([file, path, start, &plan](state_type &state) noexcept {
      return state.try_load_program_file(file, path, start, plan);
    });
    run_initializers(plan);
    return loaded;
  }

  /**
   * @brief Like `try_load_program`, for a program the kernel mapped already (`image`, from
   *        `os::can_query_preloaded_images`): it is adopted, not mapped, then linked, and its initializers run
   *        (preinit array first). `path` names it (`AT_EXECFN`).
   */
  [[nodiscard]] reloco::result<object_id> try_adopt_program(const os::preloaded_image &image, reloco::string_view path,
                                                            program_start start = {}) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    const state_lock held(state_);
    init_plan plan(alloc_);
    auto loaded = with_state([&image, path, start, &plan](state_type &state) noexcept {
      return state.try_adopt_program(image, path, start, plan);
    });
    run_initializers(plan);
    return loaded;
  }

  /**
   * @brief Adopts the loader's own image (`image`, already relocated by itself) as a loaded object named `path`,
   *        kept loaded and outside the global scope: objects that name it in `DT_NEEDED` find it by its soname.
   */
  [[nodiscard]] reloco::result<object_id> try_adopt_loader(const os::preloaded_image &image,
                                                           reloco::string_view path) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    const state_lock held(state_);
    init_plan plan(alloc_);
    auto loaded = with_state(
        [&image, path, &plan](state_type &state) noexcept { return state.try_adopt_loader(image, path, plan); });
    run_initializers(plan);
    return loaded;
  }

  /** @brief The program `try_load_program` loaded, `no_object` if none. */
  [[nodiscard]] object_id program() const noexcept {
    return read_state([](const state_type &state) noexcept { return state.program(); });
  }

  /** @brief The namespace object `id` belongs to. Checked tier: `id` must name a loaded object. */
  [[nodiscard]] namespace_id namespace_of(object_id id) const noexcept {
    return read_state([id](const state_type &state) noexcept { return state.namespace_of(id); });
  }

  /**
   * @brief Drops one open of `id` (`dlclose`), then unloads every object nothing keeps loaded any more, running
   *        their finalizers first (latest initialized first).
   * @return `error::invalid_argument` (with a message) if `id` is not an open object.
   */
  [[nodiscard]] reloco::result<void> try_close(object_id id) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    const state_lock held(state_);
    RELOCO_RETURN_IF_ERROR(with_state([id](state_type &state) noexcept { return state.try_close(id); }));
    collect();
    return {};
  }

  /**
   * @brief Run-time address of the first definition of `symbol` in namespace `ns`'s global scope
   *        (`dlsym(RTLD_DEFAULT)`). An empty `version` asks for the default version, another the definition in
   *        exactly that version (`dlvsym`).
   */
  [[nodiscard]] reloco::result<unsigned long> try_lookup(reloco::string_view symbol, reloco::string_view version = {},
                                                         namespace_id ns = base_namespace) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    return with_state(
        [symbol, version, ns](state_type &state) noexcept { return state.try_lookup(symbol, version, ns); });
  }

  /** @brief Like `try_lookup`, in `handle`'s search list: the object, then its dependencies (`dlsym(handle)`). */
  [[nodiscard]] reloco::result<unsigned long> try_lookup_in(object_id handle, reloco::string_view symbol,
                                                            reloco::string_view version = {}) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    return with_state(
        [handle, symbol, version](state_type &state) noexcept { return state.try_lookup_in(handle, symbol, version); });
  }

  /**
   * @brief Like `try_lookup`, for the next definition after the object holding `caller` (`dlsym(RTLD_NEXT)`): in
   *        the search list of the root that object was loaded with, after the object itself.
   * @return `error::invalid_argument` if `caller` is in no loaded object.
   */
  [[nodiscard]] reloco::result<unsigned long> try_lookup_next(unsigned long caller, reloco::string_view symbol,
                                                              reloco::string_view version = {}) const noexcept {
    if (reentered()) {
      return reloco::unexpected(reloco::error::busy);
    }
    return with_state([caller, symbol, version](state_type &state) noexcept {
      return state.try_lookup_next(caller, symbol, version);
    });
  }

  /**
   * @brief Calls `fn(const phdr_info &)` for each loaded object (`dl_iterate_phdr`), namespace by namespace, each in
   *        load order, until it returns non-zero, and returns that value (0 if it never does).
   *
   * It does not take the loader lock: an unwinder walking the objects for an exception thrown on a thread that an
   * initializer waits for does not deadlock. Each object's information is copied through the `lookup_gate`, and
   * `fn` runs outside it, so `fn` may open or close objects. An object opened meanwhile is reported if it comes
   * later in load order; one unloaded meanwhile is not reported any more, and what an object already reported
   * points to (its name, its program headers) stays mapped until every iteration under way has finished.
   */
  template <typename Fn> int for_each_phdr(Fn fn) const noexcept { return for_each_phdr_with(std::move(fn), false); }

  /**
   * @brief Allocates and initializes one thread's TLS: the static blocks, a TCB of `tcb_size` bytes for libc
   *        (aligned to `tcb_align`) and the DTV. Returns the thread pointer to install.
   *
   * Variant II (x86): the TCB starts at the thread pointer, with the self pointer in its first word and the DTV
   * pointer in the second, and `tcb_size` is at least two words. Variant I (Arm, AArch64, RISC-V): the TCB sits
   * just below the thread pointer (below the DTV word on RISC-V). The first allocation freezes the static TLS
   * area: objects loaded later get dynamically allocated blocks, and one that requires static TLS is refused.
   *
   * `copy_from`, if not 0, is an existing thread pointer whose libc TCB bytes are copied into the new TCB; the
   * words the loader owns (the self and DTV pointers) are set for the new thread afterwards.
   *
   * Allocating activates the loader (`try_activate`), as `__tls_get_addr` must reach it.
   * @return The thread pointer, or `error::already_exists` if another loader is active, `error::invalid_argument`
   *         for a bad alignment, or the allocator's error.
   */
  [[nodiscard]] reloco::result<unsigned long> try_allocate_thread_tls(std::size_t tcb_size, std::size_t tcb_align,
                                                                      unsigned long copy_from = 0) const noexcept {
    return with_state([tcb_size, tcb_align, copy_from](state_type &state) noexcept {
      return state.try_allocate_thread_tls(tcb_size, tcb_align, copy_from);
    });
  }

  /** @brief Frees TLS from `try_allocate_thread_tls`; `thread_pointer` must no longer be in use. */
  void free_thread_tls(unsigned long thread_pointer) const noexcept {
    with_state([thread_pointer](state_type &state) noexcept { state.free_thread_tls(thread_pointer); });
  }

  /**
   * @brief Frees the dynamically allocated TLS blocks (objects loaded after threads existed) of the thread
   *        `thread_pointer`, which is exiting; its static blocks and TCB stay until `free_thread_tls`. A later TLS
   *        access from that thread would allocate fresh blocks.
   */
  void release_dynamic_tls(unsigned long thread_pointer) const noexcept {
    with_state([thread_pointer](state_type &state) noexcept { state.release_dynamic_tls(thread_pointer); });
  }

  /** @brief Number of loaded objects. */
  [[nodiscard]] std::size_t object_count() const noexcept {
    return read_state([](const state_type &state) noexcept { return state.object_count(); });
  }

  /** @brief Whether `id` names a loaded object. */
  [[nodiscard]] bool is_loaded(object_id id) const noexcept {
    return read_state([id](const state_type &state) noexcept { return state.is_loaded(id); });
  }

private:
  /// What a libc entry point reports when `reentered`.
  static constexpr reloco::string_view busy_message =
      "the loader was called back from inside one of its own operations";

  /// Whether the calling thread is inside a phase of an operation of this loader: code the phase runs (an IFUNC
  /// resolver, a `dlinfo` visit) called back. The state is borrowed then, so any operation fails.
  [[nodiscard]] bool reentered() const noexcept {
    if (!state_.held_by_current_thread()) {
      return false;
    }
    const state_lock held(state_);
    return !held->try_borrow_mut().has_value();
  }

  /// Copies `message` into a libc error buffer, NUL-terminated, truncated.
  static void copy_message(reloco::span<char> out, reloco::string_view message) noexcept {
    if (out.empty()) {
      return;
    }
    const std::size_t length = message.size() < out.size() - 1U ? message.size() : out.size() - 1U;
    out.first(length).copy_from(reloco::span<const char>(message).first(length));
    out[length] = '\0';
  }

  /// Runs `fn(state_type &)` with the lock held and the state borrowed exclusively; returns what `fn` returns.
  template <typename Fn> auto with_state(const Fn &fn) const noexcept {
    const state_lock held(state_);
    auto borrowed = held->try_borrow_mut();
    RELOCO_ASSERT(borrowed.has_value(),
                  "loader: called back while an operation of its own changes its state (from an IFUNC resolver?)");
    return fn(**borrowed);
  }

  /// Runs `fn(const state_type &)` with the lock held and the state borrowed shared; returns what `fn` returns.
  template <typename Fn> auto read_state(const Fn &fn) const noexcept {
    const state_lock held(state_);
    auto shared = held->try_borrow();
    RELOCO_ASSERT(shared.has_value(),
                  "loader: called back while an operation of its own changes its state (from an IFUNC resolver?)");
    return fn(**shared);
  }

  /// Runs what an open left in `plan`: the program's preinit array, then each object's initializers. Lock held.
  void run_initializers(const init_plan &plan) const noexcept {
    if (plan.preinit != no_object) {
      read_state([&plan](const state_type &state) noexcept { state.report_preinit(plan.preinit); });
      const init_arguments arguments = read_state([](const state_type &state) noexcept { return state.arguments(); });
      run_init_table(plan.preinit, code_table::preinit, arguments);
    }
    for (const object_id id : reloco::span<const object_id>(plan.order)) {
      const auto arguments = with_state([id](state_type &state) noexcept { return state.begin_initializing(id); });
      if (arguments.has_value()) {
        run_init_table(id, code_table::init, *arguments);
      }
    }
  }

  /// Calls each entry of object `id`'s initializer table `table`, reading each one afresh: the code that ran
  /// before it may have opened or closed objects, `id` itself among them.
  void run_init_table(object_id id, code_table table, const init_arguments &arguments) const noexcept {
    using init_function = void (*)(int, char **, char **);
    for (unsigned long step = 0;; ++step) {
      const auto address =
          read_state([id, table, step](const state_type &state) noexcept { return state.code_entry(id, table, step); });
      if (!address.has_value()) {
        return;
      }
      if (*address != 0U) {
        RELOCO_UNSAFE(
            "The address comes from the relocated image's initializers: running it is what loading the object means.") {
          const init_function init = std::bit_cast<init_function>(*address);
          init(arguments.argc, arguments.argv, arguments.envp);
        }
      }
    }
  }

  /// Runs the finalizers of every initialized object (only those `closing` if `only_closing`), latest initialized
  /// first; each object's `DT_FINI_ARRAY` in reverse, then its `DT_FINI`. Lock held.
  void run_finalizers(bool only_closing) const noexcept {
    using fini_function = void (*)();
    for (;;) {
      const auto next =
          with_state([only_closing](state_type &state) noexcept { return state.take_next_finalized(only_closing); });
      if (!next.has_value()) {
        return;
      }
      const object_id id = *next;
      for (unsigned long step = 0;; ++step) {
        const auto address = read_state(
            [id, step](const state_type &state) noexcept { return state.code_entry(id, code_table::fini, step); });
        if (!address.has_value()) {
          break;
        }
        if (*address != 0U) {
          RELOCO_UNSAFE("the address comes from the relocated image's finalizers: running it is what unloading the "
                        "object means") {
            const fini_function fini = std::bit_cast<fini_function>(*address);
            fini();
          }
        }
      }
    }
  }

  /**
   * Unloads every object nothing keeps loaded: not open, not `nodelete`, and not reachable from such an object
   * through `needed` or `reldeps`. Their finalizers run first, latest initialized first; a finalizer that closes
   * objects itself only schedules another sweep. Lock held.
   */
  void collect() const noexcept {
    if (!with_state([](state_type &state) noexcept { return state.begin_collect(); })) {
      return;
    }
    for (bool again = true; again;) {
      if (!with_state([](state_type &state) noexcept { return state.mark_closing(); })) {
        break;
      }
      run_finalizers(true);
      again = with_state([](state_type &state) noexcept { return state.finish_sweep(); });
    }
    with_state([](state_type &state) noexcept { state.end_collect(); });
  }

  /// `for_each_phdr`; with `thread_blocks`, each object's `tls_data` is the calling thread's block, which only a
  /// thread whose TLS this loader set up has.
  /// `fn` is called once per object and may change what it captures (Rust's `mut f: impl FnMut`).
  template <typename Fn> int for_each_phdr_with(Fn fn, bool thread_blocks) const noexcept {
    // The lock holder (an initializer, say) excludes writers already: it borrows the state instead of waiting at
    // the gate for itself.
    const bool holder = state_.held_by_current_thread();
    const bool in_phase = holder && reentered(); // a phase on this thread called this: it reads without the gate
    RELOCO_UNSAFE("readers without the lock reach the state through its lookup gate: iterating_ is atomic, and "
                  "next_phdr reads only what the lock holder changes inside the gate's write windows; what it copies "
                  "stays mapped until iterating_ drops (retire_object)") {
      const state_type &unlocked = *state_.unlocked_value().as_ptr();
      // Announced before the first copy: unloading sees it and keeps what was reported (retire_object).
      unlocked.iterating_.fetch_add(1U, std::memory_order_seq_cst);
      typename state_type::phdr_cursor cursor{};
      int result = 0;
      for (;;) {
        phdr_info info{};
        bool found = false;
        if (holder && !in_phase) {
          found = read_state([&cursor, &info, thread_blocks](const state_type &state) noexcept {
            return state.next_phdr(cursor, info, thread_blocks);
          });
        } else if (in_phase) {
          found = unlocked.next_phdr(cursor, info, thread_blocks);
        } else {
          const lookup_read_guard<Tag> reading(gate_);
          found = unlocked.next_phdr(cursor, info, thread_blocks);
        }
        if (!found) {
          break;
        }
        result = fn(info); // outside the gate and the borrow: it may open or close objects
        if (result != 0) {
          break;
        }
      }
      unlocked.iterating_.fetch_sub(1U, std::memory_order_release); // pairs with reclaim_retired's acquire
      return result;
    }
  }

  /// What `try_activate` publishes for `self`: its hooks and its address, which the hooks get back as `self`.
  [[nodiscard]] static active_loader registration_of(const loader &self RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_UNSAFE("the registration is published only while self is alive: the state that holds it is self's own, and "
                  "its destructor withdraws it") {
      return active_loader{.hooks = &hooks_, .loader = &self};
    }
  }

  // The active-loader hooks (tls.hpp). `self` is the `loader` the registration names: it is active, so alive.
  [[nodiscard]] static const loader &self_of(const void *self RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_UNSAFE("self is the loader the registration names: it is the active loader, so alive (the active-loader "
                  "hooks' contract)") {
      return *static_cast<const loader *>(self);
    }
  }

  static void *hook_tls_slow(const void *self, unsigned long tp, unsigned long module, unsigned long offset) noexcept {
    const loader &ld = self_of(self);
    if (ld.reentered()) {
      RELOCO_UNSAFE("code a phase runs (an IFUNC resolver) touched TLS: the phase is suspended in that call on this "
                    "thread, which holds the lock, and tls_slow changes only this thread's DTV and its own blocks") {
        return ld.state_.unlocked_value().as_ptr()->tls_slow(tp, module, offset);
      }
    }
    return ld.with_state(
        [tp, module, offset](state_type &state) noexcept { return state.tls_slow(tp, module, offset); });
  }
  static unsigned long hook_allocate_tls(const void *self, unsigned long copy_from, std::size_t tcb_size,
                                         std::size_t tcb_align) noexcept {
    auto tp = self_of(self).try_allocate_thread_tls(tcb_size, tcb_align, copy_from);
    return tp.has_value() ? *tp : 0UL;
  }
  static void hook_free_tls(const void *self, unsigned long tp) noexcept { self_of(self).free_thread_tls(tp); }
  static void hook_thread_exit(const void *self, unsigned long tp) noexcept { self_of(self).release_dynamic_tls(tp); }
  static void hook_fork_prepare(const void *self) noexcept RELOCO_NO_THREAD_SAFETY_ANALYSIS {
    self_of(self).state_.raw_lock().fork_prepare();
  }
  static void hook_fork_parent(const void *self) noexcept RELOCO_NO_THREAD_SAFETY_ANALYSIS {
    self_of(self).state_.raw_lock().fork_parent();
  }
  static void hook_fork_child(const void *self) noexcept RELOCO_NO_THREAD_SAFETY_ANALYSIS {
    const loader &ld = self_of(self);
    ld.state_.raw_lock().fork_child();
    ld.with_state([](state_type &state) noexcept { state.forked(); });
  }

  // Each libc entry point holds the (recursive) lock across the operation and the copy of its message.
  static unsigned long hook_open(const void *self, long lmid, reloco::string_view name, unsigned mode,
                                 unsigned long caller, reloco::span<char> error) noexcept {
    const loader &ld = self_of(self);
    if (ld.reentered()) {
      copy_message(error, busy_message);
      return 0;
    }
    const state_lock held(ld.state_);
    if (name.empty()) {
      return ld.with_state([error](state_type &state) noexcept { return state.open_program(error); });
    }
    const auto target = ld.read_state(
        [lmid, caller](const state_type &state) noexcept { return state.libc_open_target(lmid, caller); });
    auto id = ld.try_open(name,
                          open_mode{.global = (mode & MICROLINKER_OPEN_GLOBAL) != 0U,
                                    .nodelete = (mode & MICROLINKER_OPEN_NODELETE) != 0U,
                                    .noload = (mode & MICROLINKER_OPEN_NOLOAD) != 0U,
                                    .deepbind = (mode & MICROLINKER_OPEN_DEEPBIND) != 0U,
                                    .lazy = (mode & MICROLINKER_OPEN_LAZY) != 0U},
                          target.ns, target.opener);
    return ld.read_state([&id, error](const state_type &state) noexcept {
      if (!id.has_value()) {
        state.copy_error(error);
        return 0UL;
      }
      return state.handle_of(*id);
    });
  }
  static int hook_close(const void *self, unsigned long handle, reloco::span<char> error) noexcept {
    const loader &ld = self_of(self);
    if (ld.reentered()) {
      copy_message(error, busy_message);
      return -1;
    }
    const state_lock held(ld.state_);
    auto id = ld.read_state([handle](const state_type &state) noexcept { return state.find_handle(handle); });
    auto closed = id.has_value() ? ld.try_close(*id) : reloco::result<void>(reloco::unexpected(id.error()));
    if (!closed.has_value()) {
      ld.read_state([error](const state_type &state) noexcept { state.copy_error(error, "invalid handle"); });
      return -1;
    }
    return 0;
  }
  static unsigned long hook_symbol(const void *self, unsigned long handle, reloco::string_view name,
                                   reloco::string_view version, unsigned long caller,
                                   reloco::span<char> error) noexcept {
    const loader &ld = self_of(self);
    if (ld.reentered()) {
      copy_message(error, busy_message);
      return 0;
    }
    return ld.with_state([handle, name, version, caller, error](state_type &state) noexcept {
      return state.libc_symbol(handle, name, version, caller, error);
    });
  }
  static bool hook_address(const void *self, unsigned long address, address_info &info) noexcept {
    if (self_of(self).reentered()) {
      return false;
    }
    const state_ref state = self_of(self).state();
    auto found = state->try_find_address(address);
    if (!found.has_value()) {
      return false;
    }
    // dladdr's contract: what it reports of an object (its path, a symbol name) is valid until the object is
    // unloaded, not just while the lock is held, which no borrow of the state can say.
    RELOCO_UNSAFE("path and symbol are the object's own path and a name in its mapped image: both stay put until it "
                  "is unloaded, which is as long as dladdr promises them") {
      info = address_info{.object = found->object,
                          .path = reloco::unsafe_unbound(found->path),
                          .base = found->base,
                          .symbol = reloco::unsafe_unbound(found->symbol),
                          .symbol_address = found->symbol_address};
    }
    return true;
  }

  static unsigned long hook_plt_fixup(const void *self, unsigned long cookie, unsigned long index) noexcept {
    const loader &ld = self_of(self);
    reloco::result<unsigned long> bound = reloco::unexpected(reloco::error::try_again);
    // The lock holder (an initializer, say) excludes writers already and borrows the state, unless a phase it is in
    // called this (an IFUNC resolver): that reads as a reader does, without the gate, and records no `reldeps`.
    const bool holder = ld.state_.held_by_current_thread();
    const bool in_phase = holder && ld.reentered();
    if ((!holder && !ld.audited_) || in_phase) { // an auditor runs under the lock, so that it cannot hold up the gate
      RELOCO_UNSAFE("a lazy binder without the lock reaches the state through its lookup gate alone, and one inside a "
                    "phase on the lock holder's thread, whose phase is suspended in this call: in lazy_reader mode it "
                    "reads only what the lock holder changes inside the gate's write windows, and changes nothing but "
                    "the PLT slot of the object whose code calls it") {
        const state_type &unlocked = *ld.state_.unlocked_value().as_ptr();
        object_id pending = no_object; // recorded below, under the lock
        if (in_phase) {
          bound = unlocked.try_bind_lazy(cookie, index, pending);
        } else {
          const lookup_read_guard<Tag> reading(ld.gate_);
          bound = unlocked.try_bind_lazy(cookie, index, pending);
        }
      }
    }
    if (!in_phase && !bound.has_value() && bound.error() == reloco::error::try_again) {
      // The binding needs bookkeeping only the lock holder may do (a new `reldeps` entry): bind again under it.
      bound = ld.with_state(
          [cookie, index](state_type &state) noexcept { return state.try_bind_lazy_recorded(cookie, index); });
    }
    if (!bound.has_value()) {
      RELOCO_UNSAFE("the binding failed, so the process ends here: lazy_binding_failed only reads the object the PLT "
                    "stub names, which stays loaded while its code runs") {
        ld.state_.unlocked_value().as_ptr()->lazy_binding_failed(cookie, index);
      }
    }
    return *bound;
  }

  static long hook_address_namespace(const void *self, unsigned long address) noexcept {
    if (self_of(self).reentered()) {
      return -1L;
    }
    return self_of(self).read_state([address](const state_type &state) noexcept {
      auto id = state.find_containing(address);
      return id.has_value() ? static_cast<long>(state.at(*id).ns) : -1L;
    });
  }
  static long hook_handle_namespace(const void *self, unsigned long handle) noexcept {
    if (self_of(self).reentered()) {
      return -1L;
    }
    return self_of(self).read_state([handle](const state_type &state) noexcept {
      auto id = state.find_handle(handle);
      return id.has_value() ? static_cast<long>(state.at(*id).ns) : -1L;
    });
  }
  static int hook_handle_phdr(const void *self, unsigned long handle, int (*visit)(const phdr_info &, void *) noexcept,
                              void *data) noexcept {
    if (self_of(self).reentered()) {
      return -1;
    }
    const state_ref state = self_of(self).state();
    auto id = state->find_handle(handle);
    if (!id.has_value()) {
      return -1;
    }
    return visit(state->info_of(state->at(*id), true), data);
  }
  static long hook_origin(const void *self, unsigned long handle, reloco::span<char> out) noexcept {
    if (self_of(self).reentered()) {
      return -1L;
    }
    return self_of(self).read_state(
        [handle, out](const state_type &state) noexcept { return state.libc_origin(handle, out); });
  }
  static int hook_search_path(const void *self, unsigned long handle,
                              int (*visit)(reloco::string_view directory, unsigned source, void *data) noexcept,
                              void *data) noexcept {
    if (self_of(self).reentered()) {
      return -1;
    }
    const state_ref state = self_of(self).state();
    auto id = state->find_handle(handle);
    if (!id.has_value()) {
      return -1;
    }
    return state->for_each_search_directory(
        *id, [visit, data](reloco::string_view directory, search_source source) noexcept {
          return visit(directory, static_cast<unsigned>(source), data);
        });
  }
  static int hook_iterate_phdr(const void *self, int (*visit)(const phdr_info &, void *) noexcept,
                               void *data) noexcept {
    return self_of(self).for_each_phdr_with([visit, data](const phdr_info &info) noexcept { return visit(info, data); },
                                            true);
  }
  static void hook_set_thread_error(const void *self, reloco::string_view message) noexcept {
    if (self_of(self).reentered()) {
      return; // lost, as when there is no memory for it
    }
    self_of(self).with_state([message](state_type &state) noexcept { state.set_thread_error(message); });
  }
  static const char *hook_take_thread_error(const void *self) noexcept {
    if (self_of(self).reentered()) {
      return nullptr;
    }
    return self_of(self).with_state([](state_type &state) noexcept { return state.take_thread_error(); });
  }

  static constexpr loader_hooks hooks_{
      .tls_slow = &hook_tls_slow,
      .allocate_tls = &hook_allocate_tls,
      .free_tls = &hook_free_tls,
      .thread_exit = &hook_thread_exit,
      .fork_prepare = &hook_fork_prepare,
      .fork_parent = &hook_fork_parent,
      .fork_child = &hook_fork_child,
      .open = &hook_open,
      .close = &hook_close,
      .symbol = &hook_symbol,
      .address = &hook_address,
      .iterate_phdr = &hook_iterate_phdr,
      .address_namespace = &hook_address_namespace,
      .plt_fixup = &hook_plt_fixup,
      .handle_namespace = &hook_handle_namespace,
      .handle_phdr = &hook_handle_phdr,
      .origin = &hook_origin,
      .set_thread_error = &hook_set_thread_error,
      .take_thread_error = &hook_take_thread_error,
      .search_path = &hook_search_path,
  };

  reloco::allocator_ref alloc_; ///< What `init_plan`s allocate from: the state's allocator.
  /// Lazy binding and `for_each_phdr` read the state without the lock through this; the state's writers enter it.
  lookup_gate<Tag> gate_;
  state_mutex state_;
  const bool audited_; ///< Whether `loader_options::audit` is set.
};

} // namespace microlinker::rtld
