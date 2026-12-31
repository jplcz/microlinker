// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file audit.hpp
 * @brief The libraries of `LD_AUDIT` in `microlinker-ld.so`: `rtld::auditor` on top of their `la_*` functions
 *        (`microlinker/audit_abi.h`, glibc's `rtld-audit(7)`).
 */

#include <microlinker/audit_abi.h>
#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/audit.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/allocator.hpp>
#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string.hpp>
#include <reloco/string_view.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

namespace microlinker::ldso {

/** @brief Runs the audit libraries. Each lives in a namespace of its own, which none of them is told about. */
class audit_libraries final : public rtld::auditor {
public:
  using loader_type = rtld::loader<os::linux_backend_tag>;

  /// More libraries than this in `LD_AUDIT` are ignored.
  static constexpr std::size_t max_libraries = 4;

  explicit audit_libraries(reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept
      : alloc_(alloc), wanted_(reloco::string(alloc)) {}

  /**
   * @brief Opens the audit library `name`, before the program is loaded.
   * @return false if it cannot be opened, has no `la_version`, or wants another version of the interface.
   */
  [[nodiscard]] bool load(const loader_type &ld, reloco::string_view name) const noexcept {
    const std::size_t place = count_.get();
    if (place == max_libraries) {
      return false;
    }
    loading_.set(true); // no library is told about another one
    const bool loaded = load_into(libraries_[place], ld, name);
    loading_.set(false);
    count_.set(loaded ? place + 1U : place);
    return loaded;
  }

  [[nodiscard]] reloco::string_view
  search(reloco::string_view name RELOCO_LIFETIMEBOUND, rtld::audit_search kind,
         const rtld::audit_object &requester) const noexcept RELOCO_LIFETIMEBOUND override;
  void activity(rtld::namespace_id ns, rtld::audit_activity what) const noexcept override;
  [[nodiscard]] rtld::audit_interest opened(const rtld::audit_object &object) const noexcept override;
  RELOCO_FREES(0) void closed(const rtld::audit_object &object) const noexcept override;
  void preinit(const rtld::audit_object &program) const noexcept override;
  [[nodiscard]] unsigned long bound(const rtld::audit_binding &binding) const noexcept override;

private:
  /// `Elf32_Sym` or `Elf64_Sym`, as this process has it.
  struct elf32_symbol {
    std::uint32_t name, value, size;
    unsigned char info, other;
    std::uint16_t shndx;
  };
  struct elf64_symbol {
    std::uint32_t name;
    unsigned char info, other;
    std::uint16_t shndx;
    std::uint64_t value, size;
  };
  using elf_symbol = std::conditional_t<sizeof(unsigned long) == 8U, elf64_symbol, elf32_symbol>;

  // The addresses of a library's functions, 0 for those it does not have.
  struct library {
    rtld::namespace_id ns = rtld::base_namespace;
    unsigned long search = 0;
    unsigned long activity = 0;
    unsigned long opened = 0;
    unsigned long closed = 0;
    unsigned long preinit = 0;
    unsigned long bound = 0;
  };
  /// One word for each library, for each object: `la_objopen`'s cookies. The auditor's own cookie is its address.
  using cookies = reloco::array<unsigned long, max_libraries>;

  using la_version = unsigned (*)(unsigned);
  using la_objsearch = char *(*)(const char *, unsigned long *, unsigned);
  using la_activity = void (*)(unsigned long *, unsigned);
  using la_objopen = unsigned (*)(::link_map *, long, unsigned long *);
  using la_objclose = unsigned (*)(unsigned long *);
  using la_preinit = void (*)(unsigned long *);
  using la_symbind = unsigned long (*)(elf_symbol *, unsigned, unsigned long *, unsigned long *, unsigned *,
                                       const char *);

  [[nodiscard]] static bool load_into(const reloco::cell<library> &out, const loader_type &ld,
                                      reloco::string_view name) noexcept {
    // Bound at once: a first call through a lazy slot would need the loader that is calling.
    auto id = ld.try_open(name, rtld::open_mode{.nodelete = true}, rtld::new_namespace);
    if (!id.has_value()) {
      return false;
    }
    const auto find = [&ld, &id](reloco::string_view symbol) noexcept {
      auto address = ld.try_lookup_in(*id, symbol);
      return address.has_value() ? *address : 0UL;
    };
    const unsigned long version = find("la_version");
    if (version == 0U) {
      return false;
    }
    unsigned wanted = 0;
    RELOCO_UNSAFE("the library's la_version, with the interface's signature; the library stays loaded") {
      wanted = std::bit_cast<la_version>(version)(MICROLINKER_LAV_CURRENT);
    }
    if (wanted == 0U || wanted > MICROLINKER_LAV_CURRENT) {
      return false;
    }
    out.set(library{.ns = ld.namespace_of(*id),
                    .search = find("la_objsearch"),
                    .activity = find("la_activity"),
                    .opened = find("la_objopen"),
                    .closed = find("la_objclose"),
                    .preinit = find("la_preinit"),
                    .bound = find(sizeof(unsigned long) == 8U ? "la_symbind64" : "la_symbind32")});
    return true;
  }

  /// Whether to say nothing of what happens in `ns`: an audit library is being loaded, or lives there.
  [[nodiscard]] bool silent(rtld::namespace_id ns) const noexcept {
    if (loading_.get() || count_.get() == 0U) {
      return true;
    }
    for (std::size_t place = 0; place < count_.get(); ++place) {
      if (libraries_[place].get().ns == ns) {
        return true;
      }
    }
    return false;
  }

  /// Library `place`'s cookie for the object whose own cookie is `cookie`; `nobody` for no object.
  RELOCO_UNSAFE("cookie is 0 or what `opened` returned for an object that `closed` has not been called for")
  [[nodiscard]] static unsigned long *cookie_of(unsigned long cookie, std::size_t place,
                                                unsigned long &nobody RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_UNSAFE("this function's contract; the loader calls its auditor under its lock, one call at a time") {
      return cookie != 0U ? &(*std::bit_cast<cookies *>(cookie))[place] : &nobody;
    }
  }

  reloco::allocator_ref alloc_;
  reloco::array<reloco::cell<library>, max_libraries> libraries_{};
  reloco::cell<std::size_t> count_{0};
  reloco::cell<bool> loading_{false};
  reloco::cell<unsigned long> head_{0};     ///< The program's cookie: what `la_activity` is passed.
  reloco::ref_cell<reloco::string> wanted_; ///< The name `search` is asked about, NUL-terminated.
};

inline reloco::string_view audit_libraries::search(reloco::string_view name, rtld::audit_search kind,
                                                   const rtld::audit_object &requester) const noexcept {
  if (silent(requester.ns)) {
    return name;
  }
  auto wanted = wanted_.try_borrow_mut();
  if (!wanted.has_value() || !(*wanted)->try_assign(name).has_value()) {
    return name;
  }
  unsigned flag = MICROLINKER_LA_SER_ORIG;
  switch (kind) {
  case rtld::audit_search::name:
    break;
  case rtld::audit_search::library_path:
    flag = MICROLINKER_LA_SER_LIBPATH;
    break;
  case rtld::audit_search::rpath:
  case rtld::audit_search::runpath:
    flag = MICROLINKER_LA_SER_RUNPATH;
    break;
  case rtld::audit_search::system:
    flag = MICROLINKER_LA_SER_DEFAULT;
    break;
  }
  bool asked = false;
  RELOCO_UNSAFE(
      "la_objsearch has the interface's signature, and returns null, its argument, or a NUL-terminated string "
      "that stays until its next call; the argument is this object's own string, unchanged until then") {
    const char *text = (*wanted)->data();
    for (std::size_t place = 0; place < count_.get(); ++place) {
      const unsigned long function = libraries_[place].get().search;
      if (function != 0U) {
        unsigned long nobody = 0;
        text = std::bit_cast<la_objsearch>(function)(text, cookie_of(requester.cookie, place, nobody), flag);
        if (text == nullptr) {
          return {};
        }
        asked = true;
      }
    }
    if (asked) {
      std::size_t length = 0;
      while (text[length] != '\0') {
        ++length;
      }
      return reloco::unsafe_unbound(reloco::string_view(reloco::span<const char>(text, length)));
    }
  }
  return name;
}

inline void audit_libraries::activity(rtld::namespace_id ns, rtld::audit_activity what) const noexcept {
  if (silent(ns)) {
    return;
  }
  const unsigned flag = what == rtld::audit_activity::adding     ? MICROLINKER_LA_ACT_ADD
                        : what == rtld::audit_activity::removing ? MICROLINKER_LA_ACT_DELETE
                                                                 : MICROLINKER_LA_ACT_CONSISTENT;
  for (std::size_t place = 0; place < count_.get(); ++place) {
    const unsigned long function = libraries_[place].get().activity;
    if (function != 0U) {
      unsigned long nobody = 0;
      RELOCO_UNSAFE("la_activity has the interface's signature, and the program is never closed before the end") {
        std::bit_cast<la_activity>(function)(cookie_of(head_.get(), place, nobody), flag);
      }
    }
  }
}

inline rtld::audit_interest audit_libraries::opened(const rtld::audit_object &object) const noexcept {
  constexpr rtld::audit_interest none{.from = false, .to = false, .cookie = 0};
  if (silent(object.ns)) {
    return none;
  }
  unsigned long cookie = 0;
  RELOCO_UNSAFE("a fresh block for the cookies; the loader keeps its address as the object's, and `closed` frees it") {
    auto block = alloc_.allocate(sizeof(cookies), alignof(cookies));
    if (!block.has_value()) {
      return none;
    }
    cookie = std::bit_cast<unsigned long>(::new (block->ptr) cookies{});
  }
  if (head_.get() == 0U && object.ns == rtld::base_namespace) {
    head_.set(cookie); // the program: the first object the libraries hear of
  }
  unsigned flags = 0;
  for (std::size_t place = 0; place < count_.get(); ++place) {
    const unsigned long function = libraries_[place].get().opened;
    unsigned long nobody = 0;
    RELOCO_UNSAFE("la_objopen has the interface's signature; the link map stays until the object is unloaded, and the "
                  "cookie was just allocated") {
      unsigned long *const own = cookie_of(cookie, place, nobody);
      *own = object.link_map; // as with glibc, until the library sets it
      if (function != 0U) {
        flags |= std::bit_cast<la_objopen>(function)(std::bit_cast<::link_map *>(object.link_map),
                                                     static_cast<long>(object.ns), own);
      }
    }
  }
  return {.from = (flags & MICROLINKER_LA_FLG_BINDFROM) != 0U,
          .to = (flags & MICROLINKER_LA_FLG_BINDTO) != 0U,
          .cookie = cookie};
}

inline void audit_libraries::closed(const rtld::audit_object &object) const noexcept {
  if (object.cookie == 0U) {
    return;
  }
  for (std::size_t place = 0; place < count_.get(); ++place) {
    const unsigned long function = libraries_[place].get().closed;
    if (function != 0U) {
      unsigned long nobody = 0;
      RELOCO_UNSAFE("la_objclose has the interface's signature") {
        static_cast<void>(std::bit_cast<la_objclose>(function)(cookie_of(object.cookie, place, nobody)));
      }
    }
  }
  if (head_.get() == object.cookie) {
    head_.set(0);
  }
  RELOCO_UNSAFE("`opened` allocated the cookies from alloc_, and the loader forgets the object now") {
    alloc_.deallocate(std::bit_cast<void *>(object.cookie), sizeof(cookies));
  }
}

inline void audit_libraries::preinit(const rtld::audit_object &program) const noexcept {
  for (std::size_t place = 0; place < count_.get(); ++place) {
    const unsigned long function = libraries_[place].get().preinit;
    if (function != 0U && program.cookie != 0U) {
      unsigned long nobody = 0;
      RELOCO_UNSAFE("la_preinit has the interface's signature") {
        std::bit_cast<la_preinit>(function)(cookie_of(program.cookie, place, nobody));
      }
    }
  }
}

inline unsigned long audit_libraries::bound(const rtld::audit_binding &binding) const noexcept {
  constexpr unsigned type_function = 2;
  constexpr unsigned type_ifunc = 10;
  const unsigned type = binding.info & 0xfU;
  if (!binding.dlsym && type != type_function && type != type_ifunc) {
    return binding.address; // as with glibc, calls and what is looked up at run time
  }
  unsigned flags = binding.dlsym ? MICROLINKER_LA_SYMB_DLSYM : 0U;
  unsigned long address = binding.address;
  for (std::size_t place = 0; place < count_.get(); ++place) {
    const unsigned long function = libraries_[place].get().bound;
    if (function == 0U) {
      continue;
    }
    elf_symbol symbol{};
    symbol.value = address;
    symbol.size = static_cast<decltype(symbol.size)>(binding.size);
    symbol.info = binding.info;
    symbol.other = binding.other;
    symbol.shndx = 1; // defined
    unsigned long nobody = 0;
    unsigned long nobody_either = 0;
    unsigned long wanted = 0;
    RELOCO_UNSAFE(
        "la_symbind has the interface's signature; the name comes NUL-terminated (audit_binding), and all else "
        "is this function's own for the call") {
      wanted = std::bit_cast<la_symbind>(function)(
          &symbol, binding.index, cookie_of(binding.from.cookie, place, nobody),
          cookie_of(binding.to.cookie, place, nobody_either), &flags, binding.name.data());
    }
    if (wanted != address) {
      flags |= MICROLINKER_LA_SYMB_ALTVALUE;
      address = wanted;
    }
  }
  return address;
}

} // namespace microlinker::ldso
