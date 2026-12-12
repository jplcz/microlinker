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

#include <reloco/string_view.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

// The C ABI is raw pointers, as in abi.cpp.
RELOCO_BEGIN_UNSAFE_CODE
RELOCO_BEGIN_UNSAFE_BUFFER_USAGE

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
  serpath paths[1];
};

const microlinker_rtld_ops *ops() noexcept { return microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION); }

/// Records `message` as the calling thread's dlerror, unless it is empty (an RTLD_NOLOAD miss, a success).
void fail(const char *message) noexcept {
  if (message == nullptr || message[0] == '\0') {
    return;
  }
  const microlinker::rtld::active_loader *const loader =
      microlinker::rtld::active_loader_slot().load(std::memory_order_acquire);
  if (loader != nullptr) {
    loader->hooks->set_thread_error(loader->loader, reloco::string_view(message));
  }
}

void *open_for(long lmid, const char *file, int mode, const void *caller) noexcept {
  char error[MICROLINKER_RTLD_ERROR_SIZE] = {};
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
  void *const handle = ops()->open_from(lmid, file, flags, caller, error, sizeof error);
  if (handle == nullptr) {
    fail(error);
  }
  return handle;
}

void *symbol_for(void *handle, const char *name, const char *version, const void *caller) noexcept {
  char error[MICROLINKER_RTLD_ERROR_SIZE] = {};
  void *const address = ops()->symbol(handle, name, version, caller, error, sizeof error);
  if (address == nullptr) {
    fail(error);
  }
  return address;
}

/// The program headers, TLS module and TLS block of `handle`, as dl_iterate_phdr reports them.
bool describe(void *handle, microlinker_phdr_info &info) noexcept {
  const int found = ops()->handle_phdr(
      handle,
      [](microlinker_phdr_info *phdr, std::size_t, void *data) -> int {
        *static_cast<microlinker_phdr_info *>(data) = *phdr;
        return 0;
      },
      &info);
  return found >= 0;
}

/// RTLD_DI_SERINFOSIZE (`fill` false) and RTLD_DI_SERINFO (`fill` true), as glibc lays them out: the header,
/// `count` entries, then the strings.
int search_info(void *handle, serinfo *info, bool fill) noexcept {
  struct walk {
    serinfo *info;
    bool fill;
    unsigned count;
    std::size_t strings;
    char *next; // where the next string goes (fill)
  } state{.info = info, .fill = fill, .count = 0, .strings = 0, .next = nullptr};
  if (fill) {
    if (info->count == 0U) {
      return 0;
    }
    state.next = reinterpret_cast<char *>(&info->paths[info->count]);
  }
  const int result = ops()->search_path(
      handle,
      [](const char *directory, unsigned source, void *data) -> int {
        auto *const walking = static_cast<walk *>(data);
        std::size_t length = 0;
        while (directory[length] != '\0') {
          ++length;
        }
        if (walking->fill) {
          if (walking->count >= walking->info->count) {
            return 1; // the search path grew since RTLD_DI_SERINFOSIZE
          }
          for (std::size_t index = 0; index <= length; ++index) {
            walking->next[index] = directory[index];
          }
          walking->info->paths[walking->count] = serpath{.name = walking->next, .flags = source};
          walking->next += length + 1U;
        }
        ++walking->count;
        walking->strings += length + 1U;
        return 0;
      },
      &state);
  if (result < 0) {
    fail("invalid handle");
    return -1;
  }
  if (result > 0) {
    fail("the search path changed since RTLD_DI_SERINFOSIZE");
    return -1;
  }
  if (!fill) {
    const std::size_t entries = state.count > 0U ? state.count : 1U;
    info->count = state.count;
    info->size = offsetof(serinfo, paths) + entries * sizeof(serpath) + state.strings;
  }
  return 0;
}

} // namespace

extern "C" {

MICROLINKER_RTLD_ABI void *dlopen(const char *file, int mode) {
  return open_for(MICROLINKER_NAMESPACE_CALLER, file, mode, __builtin_return_address(0));
}

MICROLINKER_RTLD_ABI void *dlmopen(long lmid, const char *file, int mode) {
  return open_for(lmid, file, mode, __builtin_return_address(0));
}

MICROLINKER_RTLD_ABI int dlclose(void *handle) {
  char error[MICROLINKER_RTLD_ERROR_SIZE] = {};
  const int result = ops()->close(handle, error, sizeof error);
  if (result != 0) {
    fail(error);
  }
  return result;
}

MICROLINKER_RTLD_ABI void *dlsym(void *handle, const char *name) {
  return symbol_for(handle, name, nullptr, __builtin_return_address(0));
}

MICROLINKER_RTLD_ABI void *dlvsym(void *handle, const char *name, const char *version) {
  return symbol_for(handle, name, version, __builtin_return_address(0));
}

MICROLINKER_RTLD_ABI char *dlerror() {
  const microlinker::rtld::active_loader *const loader =
      microlinker::rtld::active_loader_slot().load(std::memory_order_acquire);
  return loader == nullptr ? nullptr : const_cast<char *>(loader->hooks->take_thread_error(loader->loader));
}

MICROLINKER_RTLD_ABI int dladdr(const void *address, microlinker_symbol_info *info) {
  return ops()->address(address, info);
}

MICROLINKER_RTLD_ABI int dl_iterate_phdr(int (*callback)(microlinker_phdr_info *info, std::size_t size, void *data),
                                         void *data) {
  return ops()->iterate_phdr(callback, data);
}

MICROLINKER_RTLD_ABI int dlinfo(void *handle, int request, void *arg) {
  switch (request) {
  case rtld_di_lmid: {
    const long lmid = ops()->handle_namespace(handle);
    if (lmid < 0L) {
      break;
    }
    *static_cast<long *>(arg) = lmid;
    return 0;
  }
  case rtld_di_linkmap:
    if (ops()->handle_namespace(handle) < 0L) {
      break;
    }
    *static_cast<void **>(arg) = handle; // a handle is the object's struct link_map
    return 0;
  case rtld_di_origin:
    if (ops()->origin(handle, static_cast<char *>(arg), origin_capacity) < 0L) {
      break;
    }
    return 0;
  case rtld_di_serinfosize:
    return search_info(handle, static_cast<serinfo *>(arg), false);
  case rtld_di_serinfo:
    return search_info(handle, static_cast<serinfo *>(arg), true);
  case rtld_di_tls_modid:
  case rtld_di_tls_data:
  case rtld_di_phdr: {
    microlinker_phdr_info info{};
    if (!describe(handle, info)) {
      break;
    }
    if (request == rtld_di_tls_modid) {
      *static_cast<std::size_t *>(arg) = info.tls_modid;
      return 0;
    }
    if (request == rtld_di_tls_data) {
      *static_cast<void **>(arg) = info.tls_data;
      return 0;
    }
    *static_cast<const void **>(arg) = info.phdr;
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

RELOCO_END_UNSAFE_BUFFER_USAGE
RELOCO_END_UNSAFE_CODE
