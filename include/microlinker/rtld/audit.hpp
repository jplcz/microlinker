// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file audit.hpp
 * @brief `auditor`: a tool that watches what the loader does, and may change it (`loader_options::audit`).
 *
 * It is told what is searched for and may name something else, which objects are opened and closed, and what every
 * symbol reference is bound to, and may bind it to something else. glibc's `LD_AUDIT` libraries do the same;
 * `microlinker-ld.so` runs them through this interface.
 *
 * Every function is called with the loader lock held, while the loader is at work: opening, closing or looking up in
 * it from there fails with `error::busy`. What a call is passed is borrowed for that call.
 */

#include <microlinker/config.hpp>
#include <microlinker/rtld/object_info.hpp>

#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <cstdint>

namespace microlinker::rtld {

/** @brief What a name given to `auditor::search` is. */
enum class audit_search : std::uint8_t {
  name,         ///< As it was asked for: a file name to search, or a path.
  rpath,        ///< A path to try, from the `DT_RPATH` of the object that needs it.
  library_path, ///< A path to try, from `loader_options::library_path`.
  runpath,      ///< A path to try, from the `DT_RUNPATH` of the object that needs it.
  system,       ///< A path to try, from `loader_options::system_path`.
};

/** @brief What the loader is about to do to a namespace, or that it is done. */
enum class audit_activity : std::uint8_t { consistent, adding, removing };

/** @brief A loaded object, as an auditor sees it. */
struct RELOCO_POINTER audit_object {
  object_id id = no_object; ///< `no_object`: none (the program itself is asked for, say).
  namespace_id ns = base_namespace;
  reloco::string_view path{}; ///< NUL-terminated.
  unsigned long load_bias = 0;
  unsigned long link_map = 0; ///< Address of its `struct link_map`, there until the object is unloaded.
  unsigned long cookie = 0;   ///< What the auditor returned for it from `opened`.
};

/** @brief What an auditor wants to hear about an object. */
struct audit_interest {
  bool from = true;         ///< Bindings of this object's references (glibc's `LA_FLG_BINDFROM`).
  bool to = true;           ///< Bindings to this object's definitions (`LA_FLG_BINDTO`).
  unsigned long cookie = 0; ///< The auditor's own, back in every `audit_object` for it.
};

/** @brief A symbol reference and the definition the loader found for it. */
struct RELOCO_POINTER audit_binding {
  reloco::string_view name{};    ///< NUL-terminated.
  reloco::string_view version{}; ///< The version asked for, empty if none.
  audit_object from{};           ///< Who refers to it.
  audit_object to{};             ///< Who defines it.
  unsigned long address = 0;     ///< Its address (of an IFUNC: of the implementation its resolver picked).
  unsigned long size = 0;        ///< `st_size` of the definition.
  std::uint32_t index = 0;       ///< Its index in the symbol table of `to`.
  std::uint8_t info = 0;         ///< `st_info` of the definition: its binding and type.
  std::uint8_t other = 0;        ///< `st_other` of the definition.
  bool dlsym = false;            ///< Looked up by name at run time, not by a relocation.
};

/**
 * @brief Watches a loader. Derive from it and override what is of interest; the rest does nothing.
 *
 * The functions are `const`: an auditor that counts or remembers keeps that in cells or atomics. They must not allocate
 * from the loader's heap for longer than the call, and `bound` may run on any thread (one at a time).
 */
class auditor {
public:
  auditor(const auditor &) = delete;
  auditor(auditor &&) = delete;
  auditor &operator=(const auditor &) = delete;
  auditor &operator=(auditor &&) = delete;

  /**
   * @brief @p name is about to be searched (`audit_search::name`), or a path of it tried. @p requester needs it.
   * @return What to use in its place: @p name itself, or a string that stays until the next call; empty to go on as if
   *         there were no such file.
   */
  [[nodiscard]] virtual reloco::string_view search(reloco::string_view name RELOCO_LIFETIMEBOUND, audit_search kind,
                                                   const audit_object &requester) const noexcept RELOCO_LIFETIMEBOUND {
    static_cast<void>(kind);
    static_cast<void>(requester);
    return name;
  }
  /** @brief Objects are about to be added to or removed from @p ns, or all is as it should be again. */
  virtual void activity(namespace_id ns, audit_activity what) const noexcept {
    static_cast<void>(ns);
    static_cast<void>(what);
  }
  /** @brief @p object is mapped, and not relocated yet. */
  [[nodiscard]] virtual audit_interest opened(const audit_object &object) const noexcept {
    static_cast<void>(object);
    return {};
  }
  /** @brief @p object has run its finalizers and is about to be unmapped, or could not be linked. */
  virtual void closed(const audit_object &object) const noexcept { static_cast<void>(object); }
  /** @brief Everything @p program needs is loaded and relocated; no initializer has run. */
  virtual void preinit(const audit_object &program) const noexcept { static_cast<void>(program); }
  /**
   * @brief A reference was bound (not those to thread-local variables, nor those within one object that nothing can
   *        interpose, nor those to what the loader itself provides).
   * @return The address to use: `binding.address`, or another one.
   */
  [[nodiscard]] virtual unsigned long bound(const audit_binding &binding) const noexcept { return binding.address; }

protected:
  constexpr auditor() noexcept = default;
  ~auditor() = default; ///< Never deleted through this interface.
};

} // namespace microlinker::rtld
