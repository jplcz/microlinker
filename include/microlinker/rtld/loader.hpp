// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file loader.hpp
 * @brief Loading an object with its dependencies, resolving symbols across them, and relocating them.
 *
 * `loader<Tag>::try_load(name)` loads `name` and everything it needs:
 *
 * 1. **Breadth-first dependency walk.** The object's `DT_NEEDED` entries are resolved in order, then those of
 *    each newly loaded object, so the load order is breadth-first. A name that matches an object already loaded
 *    (by path, `DT_SONAME` or file name) reuses it, so a library needed twice is loaded once. Names without `/` are
 *    searched for as `search.hpp` describes.
 * 2. **Global scope.** Newly loaded objects are appended to one global symbol scope, in load order. A symbol
 *    reference binds to the first definition in that scope (ELF interposition), except that symbols with hidden
 *    or protected visibility, or any symbol of an object linked with `DF_SYMBOLIC`, bind to the referencing
 *    object's own definition first. An undefined weak reference binds to 0. An undefined strong reference fails
 *    the load, and `last_error()` names the symbol and the object that needs it.
 * 3. **Relocation**, dependencies before their dependents (reverse load order), all bound immediately.
 * 4. **Publication** to the debugger (`_r_debug`), if `loader_options::publish_to_debugger`.
 *
 * If any step fails, every object this call loaded is unmapped again, and the loader is left exactly as before.
 *
 * Not yet: link-map namespaces (one global scope for now), local scopes for `dlopen(RTLD_LOCAL)`, reference
 * counting and unloading of single objects, symbol versioning, lazy binding, TLS, `IRELATIVE`/IFUNC, initializers.
 * All public operations take the loader lock; lock-free lookup arrives with lazy binding (README design point 13).
 */

#include <microlinker/arch/host.hpp>
#include <microlinker/config.hpp>
#include <microlinker/elf/constants.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/elf_file.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/elf/symbols.hpp>
#include <microlinker/elf/versions.hpp>
#include <microlinker/loader_config.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/ifunc.hpp>
#include <microlinker/rtld/lock.hpp>
#include <microlinker/rtld/map.hpp>
#include <microlinker/rtld/memory.hpp>
#include <microlinker/rtld/relocate.hpp>
#include <microlinker/rtld/search.hpp>
#include <microlinker/rtld/tls.hpp>
#include <microlinker/tls/static_tls.hpp>

#include <reloco/allocator.hpp>
#include <reloco/array.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/error.hpp>
#include <reloco/inline_string.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/sso_vector.hpp>
#include <reloco/string.hpp>
#include <reloco/string_view.hpp>
#include <reloco/unique_ptr.hpp>
#include <reloco/value_ref.hpp>
#include <reloco/vector.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace microlinker::rtld {

/** @brief Index of a loaded object in its loader. */
using object_id = std::uint32_t;

/** @brief An `object_id` naming no object. */
inline constexpr object_id no_object = ~object_id{0};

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

/** @brief Run-time policy of a `loader`. The strings are borrowed for the loader's lifetime. */
struct RELOCO_POINTER loader_options {
  reloco::string_view library_path{}; ///< Colon-separated; the `LD_LIBRARY_PATH` role (the caller reads the environment).
  reloco::string_view system_path{};  ///< Colon-separated; searched last.
  bool publish_to_debugger = true;    ///< Chain loaded objects into `_r_debug`.
  relro_mode relro = relro_mode::MICROLINKER_DEFAULT_RELRO_MODE; ///< `share` is applied as `protect` for now.
  init_arguments arguments{};         ///< Passed to every initializer.
  reloco::span<const builtin_symbol> builtins{}; ///< Searched after the global scope (`__tls_get_addr`, ...).
};

/** @brief One loaded object. Its address is stable while it is loaded: debuggers hold pointers to `debug`. */
class RELOCO_OWNER loaded_object {
public:
  loaded_object(mapped_image &&mapped, reloco::allocator_ref alloc) noexcept
      : image(std::move(mapped)), path(alloc), needed(alloc) {}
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
    // The object stays mapped for as long as it is loaded, which outlives any view of it handed out here.
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    return unsafe_image_view(image);
    RELOCO_END_UNSAFE_BUFFER_USAGE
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
};

/** @brief Loads objects and their dependencies into one global scope. */
template <typename Tag>
  requires os::os_backend<Tag>
class RELOCO_OWNER loader {
public:
  using traits = os::os_backend_traits<Tag>;
  using context_type = typename traits::context_type;

  /** @brief Longest message `last_error()` keeps. */
  static constexpr std::size_t error_capacity = 256;

  loader(reloco::value_ref<context_type> ctx RELOCO_LIFETIMEBOUND, reloco::allocator_ref alloc,
         loader_options options) noexcept
      : ctx_(ctx), alloc_(alloc), options_(options), lock_(ctx), objects_(alloc), scope_(alloc),
        tls_modules_(alloc) {
    if constexpr (os::can_query_cpu_features<Tag>) {
      cpu_ = traits::query_cpu_features(reloco::value_ref<const context_type>(*ctx_));
    }
  }
  loader(const loader &) = delete;
  loader(loader &&) = delete;
  loader &operator=(const loader &) = delete;
  loader &operator=(loader &&) = delete;

  /** @brief Runs every finalizer (reverse initialization order), then unmaps everything. Free thread TLS first. */
  ~loader() {
    const loader_lock_guard<Tag> guard(lock_);
    run_finalizers();
    unload_from(0);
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
   * @brief Loads `name` (a path, or a file name to search for) with its dependencies, relocates them, publishes
   *        them to the debugger and runs their initializers, dependencies first.
   *
   * Initializers run with the loader lock held, which is recursive: an initializer may load further objects.
   * @return The object's id. If it was already loaded, its existing id. On failure the loader is unchanged and
   *         `last_error()` says why.
   */
  [[nodiscard]] reloco::result<object_id> try_load(reloco::string_view name RELOCO_COPIES) noexcept {
    const loader_lock_guard<Tag> guard(lock_);
    error_.clear();
    auto existing = find_loaded(name);
    if (existing.has_value()) {
      return *existing;
    }
    const std::size_t first_new = objects_.size();
    const std::size_t scope_before = scope_.size();
    const std::size_t tls_modules_before = tls_modules_.size();
    const tls::static_tls_layout<arch::host_arch> tls_layout_before(tls_layout_);
    const std::size_t tls_align_before = tls_max_align_;
    reloco::sso_vector<object_id, 8> init_order(alloc_);
    auto loaded = try_load_new(name);
    if (loaded.has_value()) {
      // Ordered before anything is published, so a failure here still rolls back cleanly.
      auto ordered = try_init_order(*loaded, first_new, init_order);
      if (!ordered.has_value()) {
        loaded = reloco::unexpected(ordered.error());
      }
    }
    if (!loaded.has_value()) {
      unload_from(first_new);
      scope_.truncate(scope_before);
      tls_modules_.truncate(tls_modules_before);
      tls_layout_ = tls::static_tls_layout<arch::host_arch>(tls_layout_before);
      tls_max_align_ = tls_align_before;
      return reloco::unexpected(loaded.error());
    }
    if (tls_modules_.size() != tls_modules_before) {
      tls_generation().fetch_add(1, std::memory_order_acq_rel);
    }
    publish(first_new);
    for (const object_id id : reloco::span<const object_id>(init_order)) {
      run_initializers(at(id));
    }
    return *loaded;
  }

  /** @brief Run-time address of the first default-version definition of `symbol` in the global scope (`dlsym`). */
  [[nodiscard]] reloco::result<unsigned long> try_lookup(reloco::string_view symbol RELOCO_COPIES) noexcept {
    const loader_lock_guard<Tag> guard(lock_);
    return address_of(try_lookup_scope(symbol, elf::version_request{}));
  }

  /** @brief Run-time address of the first definition of `symbol` in version `version` (`dlvsym`). */
  [[nodiscard]] reloco::result<unsigned long> try_lookup(reloco::string_view symbol RELOCO_COPIES,
                                                         reloco::string_view version RELOCO_COPIES) noexcept {
    const loader_lock_guard<Tag> guard(lock_);
    return address_of(
        try_lookup_scope(symbol, elf::version_request{.name = version, .hash = elf::sysv_hash(version)}));
  }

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
    const loader_lock_guard<Tag> guard(lock_);
    return try_allocate_thread_tls_locked(tcb_size, tcb_align, copy_from);
  }

  /** @brief Frees TLS from `try_allocate_thread_tls`; `thread_pointer` must no longer be in use. */
  void free_thread_tls(unsigned long thread_pointer) noexcept {
    const loader_lock_guard<Tag> guard(lock_);
    free_thread_tls_locked(thread_pointer);
  }

  /**
   * @brief Frees the dynamically allocated TLS blocks (objects loaded after threads existed) of the thread
   *        `thread_pointer`, which is exiting; its static blocks and TCB stay until `free_thread_tls`. A later TLS
   *        access from that thread would allocate fresh blocks.
   */
  void release_dynamic_tls(unsigned long thread_pointer) noexcept {
    const loader_lock_guard<Tag> guard(lock_);
    release_dynamic_tls_locked(thread_pointer);
  }

  [[nodiscard]] std::size_t object_count() noexcept {
    const loader_lock_guard<Tag> guard(lock_);
    return objects_.size();
  }

  /** @brief Object `id`. Checked tier: `id` must have come from this loader. */
  [[nodiscard]] const loaded_object &object(object_id id) const & noexcept RELOCO_LIFETIMEBOUND {
    return *objects_[id];
  }
  const loaded_object &object(object_id id) const && = delete;

  /** @brief Ids of the global scope, in lookup order. Valid until the next `try_load`. */
  [[nodiscard]] reloco::span<const object_id> scope() const & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::span<const object_id>(scope_);
  }
  reloco::span<const object_id> scope() const && = delete;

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

  /// Object `id`. Every object is boxed and keeps its address while it is loaded, however `objects_` grows.
  [[nodiscard]] loaded_object &at(object_id id) const & noexcept RELOCO_LIFETIMEBOUND { return *objects_[id]; }
  loaded_object &at(object_id id) const && = delete;

  /// Appends to `error_`, truncating silently: a diagnostic must never be the reason an operation fails.
  void note(reloco::string_view text) noexcept {
    const std::size_t room = error_capacity - error_.size();
    static_cast<void>(error_.try_append(text.substr(0, room)));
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

  [[nodiscard]] reloco::result<object_id> find_loaded(reloco::string_view name) const noexcept {
    for (std::size_t index = 0; index < objects_.size(); ++index) {
      if (matches(*objects_[index], name)) {
        return id_of(index);
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// Opens and maps `path`, and appends it to `objects_` (not yet to the scope).
  [[nodiscard]] reloco::result<object_id> try_map_path(reloco::string_view path) noexcept {
    if (objects_.size() >= std::size_t{UINT32_MAX}) {
      return reloco::unexpected(reloco::error::capacity_exceeded);
    }
    // Reserve the slot first, so that once the object is mapped, storing it cannot fail.
    RELOCO_RETURN_IF_ERROR(objects_.try_reserve(objects_.size() + 1U));
    const typename traits::file_type file = RELOCO_TRY(traits::try_open(ctx_, path));
    auto mapped = try_map_file(file);
    traits::close(ctx_, file); // the mapping keeps the pages
    if (!mapped.has_value()) {
      return reloco::unexpected(mapped.error());
    }
    auto allocated = reloco::unique_ptr<loaded_object>::try_allocate(alloc_, std::move(*mapped), alloc_);
    if (!allocated.has_value()) {
      unmap_image<Tag>(ctx_, *mapped); // try_allocate leaves its arguments alone when the allocation fails
      return reloco::unexpected(allocated.error());
    }
    reloco::unique_ptr<loaded_object> object = std::move(*allocated);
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
    if (!stored.has_value()) {
      unmap_image<Tag>(ctx_, object->image);
      return reloco::unexpected(stored.error());
    }
    RELOCO_RETURN_IF_ERROR(objects_.try_push_back(std::move(object))); // capacity reserved above: cannot fail
    return id_of(objects_.size() - 1U);
  }

  [[nodiscard]] reloco::result<mapped_image> try_map_file(typename traits::file_type file) noexcept {
    reloco::array<std::byte, header_bytes> header{};
    const std::uint64_t size = RELOCO_TRY(traits::try_file_size(ctx_, file));
    const reloco::span<std::byte> buffer(header);
    const std::size_t prefix = size < header_bytes ? static_cast<std::size_t>(size) : header_bytes;
    const reloco::span<std::byte> want = RELOCO_TRY(buffer.try_first(prefix));
    const std::size_t read = RELOCO_TRY(traits::try_read(ctx_, file, 0, want));
    const reloco::span<const std::byte> bytes = RELOCO_TRY(reloco::span<const std::byte>(header).try_first(read));
    const elf::elf_file elf = RELOCO_TRY(elf::elf_file::try_parse(bytes, size));
    return try_map_image<Tag>(ctx_, file, elf, alloc_);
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

  /// Tries each entry of `list` (colon-separated) as the directory of `name`.
  [[nodiscard]] reloco::result<object_id> try_search_list(reloco::string_view list, reloco::string_view origin,
                                                          reloco::string_view name) noexcept {
    path_buffer candidate{};
    reloco::string_view entry{};
    bool more = !list.empty();
    while (next_path_entry(list, entry, more)) {
      if (!try_build_candidate(entry, origin, name, candidate).has_value()) {
        continue; // unsupported token or too long: skip the entry, as glibc does
      }
      auto loaded = try_map_path(candidate.view());
      if (loaded.has_value() || !skippable(loaded.error())) {
        return loaded;
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// Finds `name` for `requester` (search.hpp order) and maps it.
  [[nodiscard]] reloco::result<object_id> try_search(reloco::string_view name, object_id requester) noexcept {
    if (name.find('/') != reloco::string_view::npos) {
      return try_map_path(name);
    }
    const loaded_object &from = at(requester);
    const elf::image_view view = from.view();
    const reloco::string_view origin = directory_of(from.path_view());
    const auto rpath = from.dynamic.try_rpath(view);
    const auto runpath = from.dynamic.try_runpath(view);
    const reloco::array<reloco::string_view, 4> lists = {
        rpath.has_value() && !runpath.has_value() ? *rpath : reloco::string_view(),
        options_.library_path,
        runpath.has_value() ? *runpath : reloco::string_view(),
        options_.system_path,
    };
    for (const reloco::string_view list : lists) {
      auto loaded = try_search_list(list, origin, name);
      if (loaded.has_value() || loaded.error() != reloco::error::not_found) {
        return loaded;
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /// The root: a path is opened as given; a bare name is searched in the loader's own lists only.
  [[nodiscard]] reloco::result<object_id> try_load_root(reloco::string_view name) noexcept {
    if (name.find('/') != reloco::string_view::npos) {
      return try_map_path(name);
    }
    for (const reloco::string_view list : {options_.library_path, options_.system_path}) {
      auto loaded = try_search_list(list, ".", name);
      if (loaded.has_value() || loaded.error() != reloco::error::not_found) {
        return loaded;
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  [[nodiscard]] reloco::result<object_id> try_load_new(reloco::string_view name) noexcept {
    const std::size_t first_new = objects_.size();
    auto root = try_load_root(name);
    if (!root.has_value()) {
      note("cannot load ");
      note(name);
      return root;
    }
    // Breadth-first: objects_ grows while it is walked; each new object's needs are resolved in turn.
    for (std::size_t index = first_new; index < objects_.size(); ++index) {
      const auto requester = id_of(index);
      loaded_object &object = at(requester);
      const std::size_t count = object.dynamic.needed_count;
      for (std::size_t slot = 0; slot < count; ++slot) {
        const reloco::string_view needed = RELOCO_TRY(object.dynamic.try_needed(object.view(), slot));
        auto dependency = find_loaded(needed);
        if (!dependency.has_value()) {
          dependency = try_search(needed, requester);
        }
        if (!dependency.has_value()) {
          note("cannot load ");
          note(needed);
          note(" (needed by ");
          note(object.path_view());
          note(")");
          return reloco::unexpected(dependency.error());
        }
        RELOCO_RETURN_IF_ERROR(object.needed.try_push_back(*dependency));
      }
    }
    for (std::size_t index = first_new; index < objects_.size(); ++index) {
      RELOCO_RETURN_IF_ERROR(try_check_versions(at(id_of(index))));
    }
    for (std::size_t index = first_new; index < objects_.size(); ++index) {
      RELOCO_RETURN_IF_ERROR(try_assign_tls(id_of(index)));
    }
    for (std::size_t index = first_new; index < objects_.size(); ++index) {
      RELOCO_RETURN_IF_ERROR(scope_.try_push_back(id_of(index)));
    }
    // Dependencies first: they come later in breadth-first order.
    for (std::size_t index = objects_.size(); index > first_new; --index) {
      const object_id id = id_of(index - 1U);
      RELOCO_RETURN_IF_ERROR(try_relocate_object(id));
      if (options_.relro != relro_mode::off) {
        auto protected_relro = try_protect_relro<Tag>(ctx_, at(id).image);
        if (!protected_relro.has_value()) {
          note("cannot protect RELRO of ");
          note(at(id).path_view());
          return reloco::unexpected(protected_relro.error());
        }
      }
    }
    return *root;
  }

  /// Every non-weak `DT_VERNEED` version of `object` must be defined by the dependency it names.
  [[nodiscard]] reloco::result<void> try_check_versions(const loaded_object &object) noexcept {
    auto check = [this, &object](const elf::version_requirement &requirement) noexcept -> reloco::result<bool> {
      const loaded_object *provider = nullptr;
      for (const object_id id : reloco::span<const object_id>(object.needed)) {
        if (matches(at(id), requirement.file)) {
          provider = &at(id);
          break;
        }
      }
      if (provider == nullptr) {
        return true; // not among the dependencies: nothing to check against (glibc does the same)
      }
      auto defined = elf::try_find_version_definition(provider->view(), provider->dynamic, requirement.name,
                                                      requirement.hash);
      if (defined.has_value() || (requirement.flags & elf::ver_flg_weak) != 0U) {
        return true;
      }
      if (defined.error() == reloco::error::not_found) {
        note(requirement.file);
        note(": version ");
        note(requirement.name);
        note(" not found (required by ");
        note(object.path_view());
        note(")");
      }
      return reloco::unexpected(defined.error());
    };
    return elf::try_for_each_version_requirement(object.view(), object.dynamic, check);
  }

  [[nodiscard]] reloco::result<void> try_relocate_object(object_id id) noexcept {
    const loaded_object &object = at(id);
    auto resolve = [this, id](std::uint32_t index, const elf::symbol &sym,
                              symbol_lookup lookup) noexcept -> reloco::result<symbol_binding> {
      return try_resolve(id, index, sym, lookup);
    };
    relocation_context context{.tls_self = object.binding_of(elf::symbol{.info = elf::stt_tls}), .cpu = cpu_};
    if constexpr (has_tlsdesc_static) {
      context.tlsdesc_static = std::bit_cast<unsigned long>(&microlinker_tlsdesc_static);
    }
    if constexpr (has_tlsdesc_dynamic) {
      context.tlsdesc_dynamic = std::bit_cast<unsigned long>(&microlinker_tlsdesc_dynamic);
    }
    auto applied =
        try_relocate<arch::host_arch>(object.view(), object.dynamic, object.image.load_bias, resolve, context);
    if (!applied.has_value()) {
      if (error_.empty()) {
        note("cannot relocate ");
        note(object.path_view());
      }
      return reloco::unexpected(applied.error());
    }
    return {};
  }

  /// The address a public lookup returns: TLS variables have none without a thread (that is `__tls_get_addr`).
  [[nodiscard]] static reloco::result<unsigned long> address_of(reloco::result<symbol_binding> binding) noexcept {
    if (!binding.has_value()) {
      return reloco::unexpected(binding.error());
    }
    if (binding->tls_module != 0U && binding->address == 0U) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    return binding->address;
  }

  /// What `sym`, defined by `object`, binds to: for an IFUNC, the implementation its resolver picks.
  [[nodiscard]] symbol_binding bind(const loaded_object &object, const elf::symbol &sym) const noexcept {
    symbol_binding binding = object.binding_of(sym);
    if (sym.type() == elf::stt_gnu_ifunc && sym.defined()) {
      binding.address = call_ifunc_resolver(binding.address, cpu_);
    }
    return binding;
  }

  /// The first definition of `name` in `version` in the global scope (skipping object `skip`, for `COPY`), then
  /// among the builtins.
  [[nodiscard]] reloco::result<symbol_binding> try_lookup_scope(reloco::string_view name,
                                                                const elf::version_request &version,
                                                                object_id skip = no_object) noexcept {
    for (const object_id id : reloco::span<const object_id>(scope_)) {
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
      return bind(object, match->sym);
    }
    for (const builtin_symbol &builtin : options_.builtins) {
      if (builtin.name == name) {
        return symbol_binding{.address = builtin.address, .value = builtin.address};
      }
    }
    return reloco::unexpected(reloco::error::not_found);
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

  /// Binds reference `index` of `requester`, to `sym` (README: global scope with interposition). A `COPY`
  /// lookup skips `requester`, whose own definition is the copy's destination.
  [[nodiscard]] reloco::result<symbol_binding> try_resolve(object_id requester, std::uint32_t index,
                                                           const elf::symbol &sym, symbol_lookup lookup) noexcept {
    const loaded_object &from = at(requester);
    const std::uint8_t visibility = sym.other & 3U; // STV_DEFAULT = 0
    const bool symbolic = (from.dynamic.flags & elf::df_symbolic) != 0U;
    const bool copy = lookup == symbol_lookup::copy;
    if (!copy && sym.defined() && (sym.binding() == elf::stb_local || visibility != 0U || symbolic)) {
      return bind(from, sym);
    }
    const reloco::string_view name = RELOCO_TRY(elf::try_symbol_name(from.view(), from.dynamic, sym));
    const elf::version_request version = RELOCO_TRY(try_requested_version(from, index));
    auto found = try_lookup_scope(name, version, copy ? requester : no_object);
    if (found.has_value() || found.error() != reloco::error::not_found) {
      return found;
    }
    if (sym.binding() == elf::stb_weak) {
      return symbol_binding{};
    }
    note("undefined symbol ");
    note(name);
    if (!version.name.empty()) {
      note(version.hidden ? "@" : "@@");
      note(version.name);
    }
    note(" (referenced by ");
    note(from.path_view());
    note(")");
    return reloco::unexpected(reloco::error::not_found);
  }

  void publish(std::size_t first_new) noexcept {
    if (!options_.publish_to_debugger || first_new == objects_.size()) {
      return;
    }
    debug_begin(RT_ADD);
    for (std::size_t index = first_new; index < objects_.size(); ++index) {
      loaded_object &object = at(id_of(index));
      // link_map is the debugger ABI: raw pointers into the object, which stays put while it is loaded.
      RELOCO_BEGIN_UNSAFE_CODE
      object.debug.l_addr = object.image.load_bias;
      object.debug.l_name = object.path.data(); // never empty, so this is the string's own NUL-terminated buffer
      object.debug.l_ld = std::bit_cast<void *>(object.image.runtime(object.dynamic.dynamic_vaddr));
      RELOCO_END_UNSAFE_CODE
      debug_append(object.debug);
      object.published = true;
    }
    debug_end();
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
   * Initialization order of the objects this load added (ids from `first_new` on): a depth-first post-order from
   * `root` along `DT_NEEDED`, so every object comes after its dependencies, siblings in `DT_NEEDED` order. A
   * dependency cycle is broken where the walk first meets it, as in glibc.
   */
  [[nodiscard]] reloco::result<void> try_init_order(object_id root, std::size_t first_new,
                                                    reloco::sso_vector<object_id, 8> &order) noexcept {
    struct RELOCO_COPYABLE frame {
      object_id id = 0;
      std::size_t next = 0;
    };
    if (root < first_new) {
      return {};
    }
    reloco::sso_vector<frame, 8> stack(alloc_);
    RELOCO_RETURN_IF_ERROR(stack.try_push_back(frame{.id = root, .next = 0}));
    while (!stack.empty()) {
      const std::size_t top = stack.size() - 1U;
      const frame current = stack[top];
      const loaded_object &object = at(current.id);
      if (current.next < object.needed.size()) {
        stack[top].next = current.next + 1U;
        const object_id child = object.needed[current.next];
        bool on_stack = false;
        for (const frame &entry : reloco::span<const frame>(stack)) {
          on_stack = on_stack || entry.id == child;
        }
        if (child >= first_new && !on_stack && !contains(reloco::span<const object_id>(order), child)) {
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

  /// Runs `DT_INIT`, then `DT_INIT_ARRAY` in order.
  void run_initializers(loaded_object &object) noexcept {
    if (object.initialized) {
      return;
    }
    object.initialized = true; // before running: an initializer that loads more objects must not re-enter this one
    object.init_sequence = ++init_counter_;
    using init_function = void (*)(int, char **, char **);
    const init_arguments arguments = options_.arguments;
    const auto call = [&arguments](unsigned long address) noexcept {
      // The address comes from the relocated image: running it is what loading the object means.
      RELOCO_BEGIN_UNSAFE_CODE
      std::bit_cast<init_function>(address)(arguments.argc, arguments.argv, arguments.envp);
      RELOCO_END_UNSAFE_CODE
    };
    if (object.dynamic.init != 0U) {
      call(object.image.runtime(object.dynamic.init));
    }
    for_each_table_entry(object, object.dynamic.init_array, false, call);
  }

  /// Runs every initialized object's `DT_FINI_ARRAY` (in reverse), then `DT_FINI`, latest initialized first.
  void run_finalizers() noexcept {
    using fini_function = void (*)();
    const auto call = [](unsigned long address) noexcept {
      RELOCO_BEGIN_UNSAFE_CODE
      std::bit_cast<fini_function>(address)();
      RELOCO_END_UNSAFE_CODE
    };
    for (;;) {
      // Finalizers may load objects; pick the latest initialized one each round rather than a precomputed list.
      loaded_object *latest = nullptr;
      for (std::size_t index = 0; index < objects_.size(); ++index) {
        loaded_object &candidate = at(id_of(index));
        if (candidate.initialized && (latest == nullptr || candidate.init_sequence > latest->init_sequence)) {
          latest = &candidate;
        }
      }
      if (latest == nullptr) {
        return;
      }
      latest->initialized = false;
      for_each_table_entry(*latest, latest->dynamic.fini_array, true, call);
      if (latest->dynamic.fini != 0U) {
        call(latest->image.runtime(latest->dynamic.fini));
      }
    }
  }

  /// Calls `fn(address)` for each code address in the word table `table`, forwards or in reverse.
  template <typename Fn>
  static void for_each_table_entry(const loaded_object &object, elf::table_range table, bool reverse,
                                   const Fn &fn) noexcept {
    const elf::image_view view = object.view();
    const unsigned long word = view.word_size();
    const unsigned long count = table.size / word;
    for (unsigned long step = 0; step < count; ++step) {
      const unsigned long slot = reverse ? count - 1U - step : step;
      // try_check_object validated the table, so these reads succeed; a failure just skips the entry.
      auto value = view.try_read_word(table.vaddr + slot * word);
      if (!value.has_value()) {
        continue;
      }
      const unsigned long address = code_address(*value);
      if (address != 0U) {
        fn(address);
      }
    }
  }

  /**
   * Gives object `id` a TLS module id if it has `PT_TLS`, and a static TLS block while the static area is not
   * frozen yet (no thread TLS allocated). After that, objects get dynamic blocks, allocated per thread on first
   * use; one that requires static TLS (`DF_STATIC_TLS`) is refused, as existing threads have no room for it.
   */
  [[nodiscard]] reloco::result<void> try_assign_tls(object_id id) noexcept {
    loaded_object &object = at(id);
    const elf::program_header &tls = object.image.tls;
    if (tls.type != elf::pt_tls) {
      return {};
    }
    const unsigned long align = tls.align == 0U ? 1U : tls.align;
    if ((align & (align - 1U)) != 0U || (tls.vaddr & (align - 1U)) != 0U || tls.filesz > tls.memsz) {
      note(object.path_view());
      note(": malformed PT_TLS");
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const std::size_t size = RELOCO_TRY(reloco::try_from<std::size_t>(tls.memsz));
    const std::size_t alignment = RELOCO_TRY(reloco::try_from<std::size_t>(align));
    if (tls_frozen_) {
      if ((object.dynamic.flags & elf::df_static_tls) != 0U) {
        note(object.path_view());
        note(": needs static TLS, but threads already exist");
        return reloco::unexpected(reloco::error::resource_exhausted);
      }
    } else {
      object.tls_offset = RELOCO_TRY(tls_layout_.try_add(size, alignment));
      object.tls_static = true;
      tls_max_align_ = alignment > tls_max_align_ ? alignment : tls_max_align_;
    }
    RELOCO_RETURN_IF_ERROR(tls_modules_.try_push_back(id));
    object.tls_module = tls_modules_.size();
    return {};
  }

  /// Rounds `value` up to `align` (a power of two).
  RELOCO_SAFE_MATH [[nodiscard]] static reloco::result<unsigned long> try_align_up(unsigned long value,
                                                                                   std::size_t align) noexcept {
    const unsigned long mask = RELOCO_TRY(reloco::checked_sub(static_cast<unsigned long>(align), 1UL));
    const unsigned long bumped = RELOCO_TRY(reloco::checked_add(value, mask));
    return bumped & ~mask;
  }

  /// Fills `bytes` bytes at `address` with zero, then copies object `id`'s TLS initialization image there.
  void initialize_block(const loaded_object &object, unsigned long address) noexcept {
    const elf::program_header &tls = object.image.tls;
    // The block was allocated for this module's memsz bytes; the image is validated by try_bytes.
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    const reloco::span<std::byte> block =
        unsafe_bytes(os::address_range{.base = address, .size = static_cast<std::size_t>(tls.memsz)});
    RELOCO_END_UNSAFE_BUFFER_USAGE
    for (std::byte &b : block) {
      b = std::byte{0};
    }
    auto image = object.view().try_bytes(tls.vaddr, tls.filesz);
    if (!image.has_value()) {
      return; // try_assign_tls checked filesz <= memsz; the image lies in a loaded segment
    }
    const reloco::span<const std::byte> source = *image;
    for (std::size_t index = 0; index < source.size(); ++index) {
      block[index] = source[index];
    }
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
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    const reloco::mem_block block = RELOCO_TRY(alloc_.allocate(bytes, alignof(word_type)));
    RELOCO_END_UNSAFE_BUFFER_USAGE
    // A fresh allocation of `words` words, used only through the DTV layout tls.hpp documents.
    RELOCO_BEGIN_UNSAFE_CODE
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    auto *const base = static_cast<word_type *>(block.ptr);
    for (std::size_t index = 0; index < words; ++index) {
      base[index] = 0;
    }
    word_type *const dtv = base + dtv_header_words;
    dtv[-1] = slots;
    RELOCO_END_UNSAFE_BUFFER_USAGE
    RELOCO_END_UNSAFE_CODE
    return dtv;
  }

  void free_dtv(word_type *dtv) noexcept {
    RELOCO_BEGIN_UNSAFE_CODE
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    const std::size_t words = dtv[-1] + dtv_header_words + 1U;
    alloc_.deallocate(dtv - dtv_header_words, words * word_size);
    RELOCO_END_UNSAFE_BUFFER_USAGE
    RELOCO_END_UNSAFE_CODE
  }

  /// The DTV pointer of the thread whose thread pointer is `tp`.
  [[nodiscard]] static word_type *&dtv_of(unsigned long tp) noexcept {
    RELOCO_BEGIN_UNSAFE_CODE
    return *std::bit_cast<word_type **>(tp + static_cast<unsigned long>(host_traits::tls_dtv_slot));
    RELOCO_END_UNSAFE_CODE
  }

  [[nodiscard]] reloco::result<unsigned long> try_allocate_thread_tls_locked(std::size_t tcb_size, std::size_t tcb_align,
                                                                              unsigned long copy_from) noexcept {
    if (tcb_align == 0U || (tcb_align & (tcb_align - 1U)) != 0U) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    RELOCO_RETURN_IF_ERROR(try_activate());
    tls_frozen_ = true;
    const std::size_t capacity = tls_layout_.extent();
    std::size_t align = tls_max_align_ > tcb_align ? tls_max_align_ : tcb_align;
    align = align > word_size ? align : word_size;
    constexpr bool variant_2 = host_traits::tls == arch::tls_variant::variant_2;
    // Variant II: [static blocks][TCB at tp]. Variant I: [TCB][DTV word on RISC-V][tp: arch TCB, static blocks].
    const std::size_t tcb = variant_2 && tcb_size < 2U * word_size ? 2U * word_size : tcb_size;
    const std::size_t below = variant_2 ? capacity : RELOCO_TRY(reloco::checked_add(tcb, dtv_bytes_below));
    const std::size_t above = variant_2 ? tcb : capacity;
    const std::size_t total = RELOCO_TRY(reloco::checked_add(RELOCO_TRY(reloco::checked_add(below, above)), align));

    word_type *const dtv = RELOCO_TRY(try_allocate_dtv(tls_modules_.size() + 8U));
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    auto block = alloc_.allocate(total, alignof(word_type));
    RELOCO_END_UNSAFE_BUFFER_USAGE
    if (!block.has_value()) {
      free_dtv(dtv);
      return reloco::unexpected(block.error());
    }
    const unsigned long base = std::bit_cast<unsigned long>(block->ptr);
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    for (std::byte &b : unsafe_bytes(os::address_range{.base = base, .size = total})) {
      b = std::byte{0};
    }
    RELOCO_END_UNSAFE_BUFFER_USAGE
    const unsigned long tp = RELOCO_TRY(try_align_up(base + below, align));
    if (copy_from != 0U) {
      copy_libc_tcb(copy_from, tp, tcb_size);
    }

    RELOCO_BEGIN_UNSAFE_CODE
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    dtv[-3] = base;
    dtv[-2] = total;
    dtv[0] = tls_generation().load(std::memory_order_acquire);
    if constexpr (variant_2) {
      *std::bit_cast<unsigned long *>(tp) = tp; // the TCB's self pointer
    }
    dtv_of(tp) = dtv;
    for (std::size_t module = 1; module <= tls_modules_.size(); ++module) {
      const loaded_object &object = at(tls_modules_[module - 1U]);
      if (!object.tls_static) {
        continue;
      }
      const unsigned long offset = object.tls_offset;
      const unsigned long address = variant_2 ? tp - offset : tp + offset;
      initialize_block(object, address);
      dtv[module] = address;
    }
    RELOCO_END_UNSAFE_BUFFER_USAGE
    RELOCO_END_UNSAFE_CODE
    return tp;
  }

  /// Copies the libc part of thread `from`'s TCB (`tcb_size` bytes, minus the words the loader owns) to `to`.
  static void copy_libc_tcb(unsigned long from, unsigned long to, std::size_t tcb_size) noexcept {
    constexpr bool variant_2 = host_traits::tls == arch::tls_variant::variant_2;
    // Variant II: [tp: self, DTV, libc...]. Variant I: [libc TCB][DTV word on RISC-V][tp].
    const std::size_t skip = variant_2 ? 2U * word_size : 0U;
    const unsigned long start = variant_2 ? 0UL : 0UL - static_cast<unsigned long>(tcb_size + dtv_bytes_below);
    // Both TCBs are live allocations of at least `tcb_size` bytes at these offsets from their thread pointers.
    RELOCO_BEGIN_UNSAFE_CODE
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    const auto *const source = std::bit_cast<const std::byte *>(from + start);
    auto *const target = std::bit_cast<std::byte *>(to + start);
    for (std::size_t index = skip; index < tcb_size; ++index) {
      target[index] = source[index];
    }
    RELOCO_END_UNSAFE_BUFFER_USAGE
    RELOCO_END_UNSAFE_CODE
  }

  void release_dynamic_tls_locked(unsigned long tp) noexcept {
    word_type *const dtv = dtv_of(tp);
    RELOCO_BEGIN_UNSAFE_CODE
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    const std::size_t slots = dtv[-1];
    for (std::size_t module = 1; module <= slots && module <= tls_modules_.size(); ++module) {
      const loaded_object &object = at(tls_modules_[module - 1U]);
      if (!object.tls_static && dtv[module] != 0U) {
        const std::size_t size = static_cast<std::size_t>(object.image.tls.memsz);
        alloc_.deallocate(std::bit_cast<void *>(dtv[module]), size == 0U ? 1U : size);
        dtv[module] = 0;
      }
    }
    RELOCO_END_UNSAFE_BUFFER_USAGE
    RELOCO_END_UNSAFE_CODE
  }

  void free_thread_tls_locked(unsigned long tp) noexcept {
    release_dynamic_tls_locked(tp);
    word_type *const dtv = dtv_of(tp);
    RELOCO_BEGIN_UNSAFE_CODE
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    alloc_.deallocate(std::bit_cast<void *>(dtv[-3]), dtv[-2]);
    RELOCO_END_UNSAFE_BUFFER_USAGE
    RELOCO_END_UNSAFE_CODE
    free_dtv(dtv);
  }

  /// `__tls_get_addr`'s slow path: grow the DTV, allocate a dynamic block, bring the generation up to date.
  void *tls_slow(unsigned long tp, unsigned long module, unsigned long offset) & noexcept RELOCO_LIFETIMEBOUND {
    const loader_lock_guard<Tag> guard(lock_);
    RELOCO_ASSERT(module != 0U && module <= tls_modules_.size(), "__tls_get_addr: unknown TLS module");
    word_type *dtv = dtv_of(tp);
    RELOCO_BEGIN_UNSAFE_CODE
    RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
    if (module > dtv[-1]) {
      auto grown = try_allocate_dtv(tls_modules_.size() + 8U);
      RELOCO_ASSERT(grown.has_value(), "__tls_get_addr: out of memory for the DTV");
      word_type *const next = *grown;
      for (std::size_t index = 0; index <= dtv[-1]; ++index) {
        next[index] = dtv[index];
      }
      next[-3] = dtv[-3];
      next[-2] = dtv[-2];
      free_dtv(dtv);
      dtv = next;
      dtv_of(tp) = dtv;
    }
    if (dtv[module] == 0U) {
      const loaded_object &object = at(tls_modules_[module - 1U]);
      const std::size_t size = static_cast<std::size_t>(object.image.tls.memsz);
      const std::size_t align = object.image.tls.align == 0U ? 1U : static_cast<std::size_t>(object.image.tls.align);
      auto block = alloc_.allocate(size == 0U ? 1U : size, align);
      RELOCO_ASSERT(block.has_value(), "__tls_get_addr: out of memory for a TLS block");
      dtv[module] = std::bit_cast<unsigned long>(block->ptr);
      initialize_block(object, dtv[module]);
    }
    dtv[0] = tls_generation().load(std::memory_order_acquire);
    return std::bit_cast<void *>(dtv[module] + offset);
    RELOCO_END_UNSAFE_BUFFER_USAGE
    RELOCO_END_UNSAFE_CODE
  }

  // The active-loader hooks (tls.hpp). `self` is the `loader` registration_ names: it is active, so alive.
  [[nodiscard]] static loader &self_of(void *self) noexcept {
    RELOCO_BEGIN_UNSAFE_CODE
    return *static_cast<loader *>(self);
    RELOCO_END_UNSAFE_CODE
  }

  static void *hook_tls_slow(void *self, unsigned long tp, unsigned long module, unsigned long offset) noexcept {
    return self_of(self).tls_slow(tp, module, offset);
  }
  static unsigned long hook_allocate_tls(void *self, unsigned long copy_from, std::size_t tcb_size,
                                         std::size_t tcb_align) noexcept {
    auto tp = self_of(self).try_allocate_thread_tls(tcb_size, tcb_align, copy_from);
    return tp.has_value() ? *tp : 0UL;
  }
  static void hook_free_tls(void *self, unsigned long tp) noexcept { self_of(self).free_thread_tls(tp); }
  static void hook_thread_exit(void *self, unsigned long tp) noexcept { self_of(self).release_dynamic_tls(tp); }
  static void hook_fork_prepare(void *self) noexcept RELOCO_NO_THREAD_SAFETY_ANALYSIS {
    self_of(self).lock_.fork_prepare();
  }
  static void hook_fork_parent(void *self) noexcept RELOCO_NO_THREAD_SAFETY_ANALYSIS {
    self_of(self).lock_.fork_parent();
  }
  static void hook_fork_child(void *self) noexcept RELOCO_NO_THREAD_SAFETY_ANALYSIS {
    self_of(self).lock_.fork_child();
  }

  static constexpr loader_hooks hooks_{
      .tls_slow = &hook_tls_slow,
      .allocate_tls = &hook_allocate_tls,
      .free_tls = &hook_free_tls,
      .thread_exit = &hook_thread_exit,
      .fork_prepare = &hook_fork_prepare,
      .fork_parent = &hook_fork_parent,
      .fork_child = &hook_fork_child,
  };

  /// Unpublishes, unmaps and forgets objects `first` onwards, last loaded first.
  void unload_from(std::size_t first) noexcept {
    bool any_published = false;
    for (std::size_t index = first; index < objects_.size(); ++index) {
      any_published = any_published || objects_[index]->published;
    }
    if (any_published) {
      debug_begin(RT_DELETE);
    }
    for (std::size_t index = objects_.size(); index > first; --index) {
      loaded_object &object = at(id_of(index - 1U));
      if (object.published) {
        debug_remove(object.debug);
        object.published = false;
      }
      unmap_image<Tag>(ctx_, object.image);
    }
    if (any_published) {
      debug_end();
    }
    objects_.truncate(first);
  }

  reloco::value_ref<context_type> ctx_;
  reloco::allocator_ref alloc_{};
  loader_options options_{};
  loader_lock<Tag> lock_;
  reloco::vector<reloco::unique_ptr<loaded_object>> objects_;
  reloco::sso_vector<object_id, 8> scope_;
  reloco::inline_string<error_capacity> error_{};
  std::uint32_t init_counter_ = 0;
  reloco::sso_vector<object_id, 4> tls_modules_; ///< Module id m is tls_modules_[m - 1].
  tls::static_tls_layout<arch::host_arch> tls_layout_{};
  std::size_t tls_max_align_ = 1;
  bool tls_frozen_ = false; ///< Thread TLS exists: the static area can no longer grow.
  os::cpu_features cpu_{};  ///< For IFUNC resolvers (`os::can_query_cpu_features`).
  active_loader registration_{.hooks = &hooks_, .loader = this}; ///< Published by try_activate.
};

} // namespace microlinker::rtld
