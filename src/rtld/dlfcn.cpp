// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The dl* functions microlinker-ld.so exports itself (symbol version MICROLINKER_1.1), as FreeBSD's rtld does:
// for programs without libc, and for a libc that would rather bind to them than build its own on the libc
// interface (rtld_abi.h), which these are written on. A libc that defines them comes first in lookup order and
// wins.
//
// The RTLD_* and RTLD_DI_* values and the structures are glibc's (<dlfcn.h>, <link.h>), so its headers declare
// these functions correctly. dlopen and dlsym find their caller by their own return address: called through a
// wrapper, the wrapper is the caller (RTLD_NEXT, the caller's namespace and search paths).
//
// Compiled into the ld.so only: in the core library they would collide with a host libc's.

#include <microlinker/config.hpp>
#include <microlinker/rtld/tls.hpp>
#include <microlinker/rtld_abi.h>

#include <reloco/array.hpp>
#include <reloco/mem.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

// The C ABI is raw pointers, as in abi.cpp.

namespace {

// glibc's <dlfcn.h> values (the same on every Linux architecture microlinker supports).
constexpr int rtld_lazy = 0x00001;
constexpr int rtld_now = 0x00002;
constexpr int rtld_binding_mask = 0x3;
static_assert((rtld_lazy | rtld_now) == rtld_binding_mask, "RTLD_NOW is the binding bits other than RTLD_LAZY");
constexpr int rtld_noload = 0x00004;
constexpr int rtld_deepbind = 0x00008;
constexpr int rtld_global = 0x00100;
constexpr int rtld_nodelete = 0x01000;

constexpr int rtld_di_lmid = 1;
constexpr int rtld_di_linkmap = 2;
constexpr int rtld_di_serinfo = 4;
constexpr int rtld_di_serinfosize = 5;
constexpr int rtld_di_origin = 6;
constexpr int rtld_di_tls_modid = 9;
constexpr int rtld_di_tls_data = 10;
constexpr int rtld_di_phdr = 11;

constexpr std::size_t origin_capacity = 4096; // RTLD_DI_ORIGIN's buffer is PATH_MAX bytes

/// glibc's `Dl_serpath` and `Dl_serinfo`.
struct serpath {
  char *name;
  unsigned flags;
};
struct serinfo {
  std::size_t size;
  unsigned count;
  RELOCO_UNSAFE("glibc's layout: a flexible array of count entries, which only search_info indexes, within the "
                "size the caller allocated")
  serpath paths[1];
};

/// A dlerror message buffer, as the libc interface fills it.
using error_text = reloco::array<char, MICROLINKER_RTLD_ERROR_SIZE>;

const microlinker_rtld_ops &ops() noexcept {
  RELOCO_UNSAFE("the ld.so's own interface table, a constant that lives as long as the process") {
    return *microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
  }
}

/// The text before the first NUL of `chars`, or all of them (Rust's CStr::from_bytes_until_nul, lenient).
reloco::string_view until_nul(reloco::span<const char> chars RELOCO_LIFETIMEBOUND) noexcept {
  const reloco::string_view text(chars);
  const std::size_t end = text.find('\0');
  return end == reloco::string_view::npos ? text : text.substr(0, end);
}

/// Records `message` as the calling thread's dlerror, unless it is empty (an RTLD_NOLOAD miss, a success).
void fail(reloco::string_view message) noexcept {
  if (message.empty()) {
    return;
  }
  if (const auto loader = microlinker::rtld::active_registration(); loader.has_value()) {
    loader->table().set_thread_error(loader->loader, message);
  }
}

void fail(const error_text &error) noexcept { fail(until_nul(reloco::span<const char>(error))); }

RELOCO_UNSAFE("callers pass dlopen's arguments: file is null or a NUL-terminated string")
void *open_for(long lmid, const char *file, int mode, const void *caller) noexcept {
  error_text error{};
  if ((mode & rtld_binding_mask) == 0) {
    fail("invalid mode for dlopen(): Invalid argument");
    return nullptr;
  }
  unsigned flags = 0;
  flags |= (mode & rtld_binding_mask) == rtld_lazy ? MICROLINKER_OPEN_LAZY : 0U; // RTLD_NOW (or both): immediate
  flags |= (mode & rtld_global) != 0 ? MICROLINKER_OPEN_GLOBAL : 0U;
  flags |= (mode & rtld_nodelete) != 0 ? MICROLINKER_OPEN_NODELETE : 0U;
  flags |= (mode & rtld_noload) != 0 ? MICROLINKER_OPEN_NOLOAD : 0U;
  flags |= (mode & rtld_deepbind) != 0 ? MICROLINKER_OPEN_DEEPBIND : 0U;
  void *handle = nullptr;
  RELOCO_UNSAFE("file is null or a C string (this function's contract); error is error.size() chars; a handle "
                "names the object's link_map, not file") {
    handle = reloco::unsafe_unbound(ops().open_from(lmid, file, flags, caller, error.data(), error.size()));
  }
  if (handle == nullptr) {
    fail(error);
  }
  return handle;
}

RELOCO_UNSAFE("callers pass dlsym's arguments: name and version are null or NUL-terminated strings")
void *symbol_for(void *handle, const char *name, const char *version, const void *caller) noexcept {
  error_text error{};
  void *address = nullptr;
  RELOCO_UNSAFE("name and version are null or C strings (this function's contract); error is error.size() chars; "
                "the address lies in a loaded object, not in the arguments") {
    address = reloco::unsafe_unbound(ops().symbol(handle, name, version, caller, error.data(), error.size()));
  }
  if (address == nullptr) {
    fail(error);
  }
  return address;
}

/// The program headers, TLS module and TLS block of `handle`, as dl_iterate_phdr reports them.
bool describe(void *handle, microlinker_phdr_info &info) noexcept {
  RELOCO_UNSAFE("the callback reads data back as the microlinker_phdr_info passed with it, during this call only, "
                "and phdr is the loader's record of one object") {
    const int found = ops().handle_phdr(
        handle,
        [](microlinker_phdr_info *phdr, std::size_t, void *data) -> int {
          *static_cast<microlinker_phdr_info *>(data) = *phdr;
          return 0;
        },
        &info);
    return found >= 0;
  }
}

/// RTLD_DI_SERINFOSIZE (`fill` false) and RTLD_DI_SERINFO (`fill` true), as glibc lays them out: the header,
/// `count` entries, then the strings.
RELOCO_UNSAFE("callers pass dlinfo's argument: a Dl_serinfo, for fill of the size RTLD_DI_SERINFOSIZE reported")
int search_info(void *handle, serinfo *info, bool fill) noexcept {
  struct walk {
    serinfo *info;
    bool fill;
    unsigned count;
    std::size_t strings;
    char *next; // where the next string goes (fill)
  };
  int result = 0;
  unsigned count = 0;
  std::size_t strings = 0;
  RELOCO_UNSAFE("info is a Dl_serinfo of the size RTLD_DI_SERINFOSIZE reported (this function's contract): count "
                "entries, then room for the strings, which the walk checks against the count it reported; the "
                "callback reads data back as the walk passed with it, during this call only, and each directory "
                "is NUL-terminated") {
    walk state{.info = info, .fill = fill, .count = 0, .strings = 0, .next = nullptr};
    if (fill) {
      if (info->count == 0U) {
        return 0;
      }
      state.next = reinterpret_cast<char *>(&info->paths[info->count]);
    }
    result = ops().search_path(
        handle,
        [](const char *directory, unsigned source, void *data) -> int {
          auto *const walking = static_cast<walk *>(data);
          const reloco::string_view name(directory);
          if (walking->fill) {
            if (walking->count >= walking->info->count) {
              return 1; // the search path grew since RTLD_DI_SERINFOSIZE
            }
            std::copy_n(directory, name.size() + 1U, walking->next); // with its NUL
            walking->info->paths[walking->count] = serpath{.name = walking->next, .flags = source};
            walking->next += name.size() + 1U;
          }
          ++walking->count;
          walking->strings += name.size() + 1U;
          return 0;
        },
        &state);
    count = state.count;
    strings = state.strings;
  }
  if (result < 0) {
    fail("invalid handle");
    return -1;
  }
  if (result > 0) {
    fail("the search path changed since RTLD_DI_SERINFOSIZE");
    return -1;
  }
  if (!fill) {
    const std::size_t entries = count > 0U ? count : 1U;
    RELOCO_UNSAFE("info is the caller's Dl_serinfo header (this function's contract)") {
      info->count = count;
      info->size = offsetof(serinfo, paths) + entries * sizeof(serpath) + strings;
    }
  }
  return 0;
}

/// Writes `value` to dlinfo's `arg`, which the request says points to a T.
template <typename T>
RELOCO_UNSAFE("callers pass dlinfo's arg for a request whose result is a T")
void store(void *arg, T value) noexcept {
  RELOCO_UNSAFE("this function's contract") { *static_cast<T *>(arg) = value; }
}

} // namespace

extern "C" {

// The exported functions are the C ABI: their callers vouch for the arguments, as dlopen's own contract says.

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") void *dlopen(const char *file, int mode) {
  RELOCO_UNSAFE("dlopen's contract: file is null or a C string") {
    return open_for(MICROLINKER_NAMESPACE_CALLER, file, mode, __builtin_return_address(0));
  }
}

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") void *dlmopen(long lmid, const char *file, int mode) {
  RELOCO_UNSAFE("dlmopen's contract: file is null or a C string") {
    return open_for(lmid, file, mode, __builtin_return_address(0));
  }
}

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") int dlclose(void *handle) {
  error_text error{};
  int result = 0;
  RELOCO_UNSAFE("error is error.size() chars") { result = ops().close(handle, error.data(), error.size()); }
  if (result != 0) {
    fail(error);
  }
  return result;
}

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") void *dlsym(void *handle, const char *name) {
  RELOCO_UNSAFE("dlsym's contract: name is a C string") {
    return symbol_for(handle, name, nullptr, __builtin_return_address(0));
  }
}

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") void *dlvsym(void *handle, const char *name, const char *version) {
  RELOCO_UNSAFE("dlvsym's contract: name and version are C strings") {
    return symbol_for(handle, name, version, __builtin_return_address(0));
  }
}

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") char *dlerror() {
  const auto loader = microlinker::rtld::active_registration();
  if (!loader.has_value()) {
    return nullptr;
  }
  RELOCO_UNSAFE("dlerror returns char * by its C signature; callers do not write through it (glibc's contract), "
                "and the message is the calling thread's, valid until its next dl* call") {
    return const_cast<char *>(reloco::unsafe_unbound(loader->table().take_thread_error(loader->loader)));
  }
}

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") int dladdr(const void *address, microlinker_symbol_info *info) {
  RELOCO_UNSAFE("dladdr's contract: info is null or the caller's struct") { return ops().address(address, info); }
}

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") int dl_iterate_phdr(int (*callback)(microlinker_phdr_info *info, std::size_t size, void *data),
                                         void *data) {
  RELOCO_UNSAFE("dl_iterate_phdr's contract: callback accepts data") { return ops().iterate_phdr(callback, data); }
}

MICROLINKER_RTLD_ABI RELOCO_UNSAFE_ATTR("glibc's dlfcn ABI: the loader defines it once, in place of libc's") int dlinfo(void *handle, int request, void *arg) {
  switch (request) {
  case rtld_di_lmid: {
    const long lmid = ops().handle_namespace(handle);
    if (lmid < 0L) {
      break;
    }
    RELOCO_UNSAFE("dlinfo's contract: RTLD_DI_LMID's arg is a Lmid_t") { store<long>(arg, lmid); }
    return 0;
  }
  case rtld_di_linkmap:
    if (ops().handle_namespace(handle) < 0L) {
      break;
    }
    RELOCO_UNSAFE("dlinfo's contract: RTLD_DI_LINKMAP's arg is a struct link_map *, and a handle is the object's "
                  "struct link_map") {
      store<void *>(arg, handle);
    }
    return 0;
  case rtld_di_origin: {
    long written = -1L;
    RELOCO_UNSAFE("dlinfo's contract: RTLD_DI_ORIGIN's arg is a buffer of PATH_MAX chars") {
      written = ops().origin(handle, static_cast<char *>(arg), origin_capacity);
    }
    if (written < 0L) {
      break;
    }
    return 0;
  }
  case rtld_di_serinfosize:
    RELOCO_UNSAFE("dlinfo's contract: RTLD_DI_SERINFOSIZE's arg is a Dl_serinfo header") {
      return search_info(handle, static_cast<serinfo *>(arg), false);
    }
  case rtld_di_serinfo:
    RELOCO_UNSAFE("dlinfo's contract: RTLD_DI_SERINFO's arg is a Dl_serinfo of the size RTLD_DI_SERINFOSIZE "
                  "reported") {
      return search_info(handle, static_cast<serinfo *>(arg), true);
    }
  case rtld_di_tls_modid:
  case rtld_di_tls_data:
  case rtld_di_phdr: {
    microlinker_phdr_info info{};
    if (!describe(handle, info)) {
      break;
    }
    RELOCO_UNSAFE("dlinfo's contract: arg points to what the request returns (a size_t, a void *, a const "
                  "ElfW(Phdr) *)") {
      if (request == rtld_di_tls_modid) {
        store<std::size_t>(arg, info.tls_modid);
        return 0;
      }
      if (request == rtld_di_tls_data) {
        store<void *>(arg, info.tls_data);
        return 0;
      }
      store<const void *>(arg, info.phdr);
    }
    return info.phnum; // glibc returns the number of program headers
  }
  default:
    fail("unsupported dlinfo request");
    return -1;
  }
  fail("invalid handle");
  return -1;
}

} // extern "C"

