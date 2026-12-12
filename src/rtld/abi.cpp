// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The libc interface (rtld_abi.h): a constant table of plain C functions, each forwarding to the active loader
// (tls.hpp). With no active loader they fail softly: allocate_tls, open and symbol return NULL (with a message),
// close returns -1, address and iterate_phdr report nothing, the rest do nothing.

#include <microlinker/rtld/object_info.hpp>
#include <microlinker/rtld/startup.hpp>
#include <microlinker/rtld/tls.hpp>
#include <microlinker/rtld_abi.h>

#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

// The whole interface is the C ABI's raw pointers and function pointers: thread pointers travel as void *, the
// active loader as a pointer to its registration. Converted to native words at this boundary only.
RELOCO_BEGIN_UNSAFE_CODE

namespace {

using microlinker::rtld::active_loader;

const active_loader *active() noexcept {
  return microlinker::rtld::active_loader_slot().load(std::memory_order_acquire);
}

void *allocate_tls(void *copy_from, std::size_t tcb_size, std::size_t tcb_align) noexcept {
  const active_loader *const loader = active();
  if (loader == nullptr) {
    return nullptr;
  }
  const unsigned long tp =
      loader->hooks->allocate_tls(loader->loader, std::bit_cast<unsigned long>(copy_from), tcb_size, tcb_align);
  return std::bit_cast<void *>(tp);
}

void free_tls(void *thread_pointer, std::size_t tcb_size, std::size_t tcb_align) noexcept {
  static_cast<void>(tcb_size); // the loader recorded the allocation's size
  static_cast<void>(tcb_align);
  const active_loader *const loader = active();
  if (loader != nullptr && thread_pointer != nullptr) {
    loader->hooks->free_tls(loader->loader, std::bit_cast<unsigned long>(thread_pointer));
  }
}

void thread_exit() noexcept {
  const active_loader *const loader = active();
  if (loader != nullptr) {
    loader->hooks->thread_exit(loader->loader, microlinker::rtld::read_thread_pointer());
  }
}

void fork_prepare() noexcept {
  const active_loader *const loader = active();
  if (loader != nullptr) {
    loader->hooks->fork_prepare(loader->loader);
  }
}

void fork_parent() noexcept {
  const active_loader *const loader = active();
  if (loader != nullptr) {
    loader->hooks->fork_parent(loader->loader);
  }
}

void fork_child() noexcept {
  const active_loader *const loader = active();
  if (loader != nullptr) {
    loader->hooks->fork_child(loader->loader);
  }
}

/// The caller's error buffer.
reloco::span<char> error_buffer(char *error, std::size_t error_size) noexcept {
  return error == nullptr ? reloco::span<char>() : reloco::span<char>(error, error_size);
}

/// Writes `text` to `out`, NUL-terminated and truncated.
void report(reloco::span<char> out, reloco::string_view text) noexcept {
  if (out.empty()) {
    return;
  }
  const std::size_t length = text.size() < out.size() - 1U ? text.size() : out.size() - 1U;
  for (std::size_t index = 0; index < length; ++index) {
    out[index] = text[index];
  }
  out[length] = '\0';
}

constexpr reloco::string_view no_loader = "no active dynamic loader";

void *open_object(long lmid, const char *name, unsigned mode, char *error, std::size_t error_size) noexcept {
  const reloco::span<char> out = error_buffer(error, error_size);
  report(out, "");
  const active_loader *const loader = active();
  if (loader == nullptr) {
    report(out, no_loader);
    return nullptr;
  }
  // NULL is the program itself, as "" is.
  const reloco::string_view wanted = name == nullptr ? reloco::string_view() : reloco::string_view(name);
  return std::bit_cast<void *>(loader->hooks->open(loader->loader, lmid, wanted, mode, 0UL, out));
}

void *open_from(long lmid, const char *name, unsigned mode, const void *caller, char *error,
                std::size_t error_size) noexcept {
  const reloco::span<char> out = error_buffer(error, error_size);
  report(out, "");
  const active_loader *const loader = active();
  if (loader == nullptr) {
    report(out, no_loader);
    return nullptr;
  }
  const reloco::string_view wanted = name == nullptr ? reloco::string_view() : reloco::string_view(name);
  return std::bit_cast<void *>(
      loader->hooks->open(loader->loader, lmid, wanted, mode, std::bit_cast<unsigned long>(caller), out));
}

int close_object(void *handle, char *error, std::size_t error_size) noexcept {
  const reloco::span<char> out = error_buffer(error, error_size);
  report(out, "");
  const active_loader *const loader = active();
  if (loader == nullptr) {
    report(out, no_loader);
    return -1;
  }
  return loader->hooks->close(loader->loader, std::bit_cast<unsigned long>(handle), out);
}

void *find_symbol(void *handle, const char *name, const char *version, const void *caller, char *error,
                  std::size_t error_size) noexcept {
  const reloco::span<char> out = error_buffer(error, error_size);
  report(out, "");
  const active_loader *const loader = active();
  if (loader == nullptr || name == nullptr) {
    report(out, loader == nullptr ? no_loader : reloco::string_view("no symbol name"));
    return nullptr;
  }
  const reloco::string_view wanted_version = version == nullptr ? reloco::string_view() : reloco::string_view(version);
  return std::bit_cast<void *>(loader->hooks->symbol(loader->loader, std::bit_cast<unsigned long>(handle),
                                                     reloco::string_view(name), wanted_version,
                                                     std::bit_cast<unsigned long>(caller), out));
}

int describe_address(const void *address, microlinker_symbol_info *info) noexcept {
  const active_loader *const loader = active();
  microlinker::rtld::address_info found{};
  if (loader == nullptr || info == nullptr ||
      !loader->hooks->address(loader->loader, std::bit_cast<unsigned long>(address), found)) {
    return 0;
  }
  // The views come from NUL-terminated strings (the object's path, its string table).
  info->file = found.path.data();
  info->base = std::bit_cast<void *>(found.base);
  info->symbol = found.symbol.empty() ? nullptr : found.symbol.data();
  info->address = std::bit_cast<void *>(found.symbol_address);
  return 1;
}

using phdr_callback = int (*)(microlinker_phdr_info *, std::size_t, void *);

struct visit_state {
  phdr_callback callback;
  void *data;
};

int visit_object(const microlinker::rtld::phdr_info &object, void *state) noexcept {
  const auto *const visit = static_cast<const visit_state *>(state);
  microlinker_phdr_info info{
      .addr = object.load_bias,
      .name = object.name.data(),
      .phdr = std::bit_cast<const void *>(object.phdr),
      .phnum = static_cast<std::uint16_t>(object.phnum), // e_phnum is 16 bits
      .adds = object.adds,
      .subs = object.subs,
      .tls_modid = object.tls_module,
      .tls_data = std::bit_cast<void *>(object.tls_data),
  };
  return visit->callback(&info, sizeof info, visit->data);
}

int iterate_phdr(phdr_callback callback, void *data) noexcept {
  const active_loader *const loader = active();
  if (loader == nullptr || callback == nullptr) {
    return 0;
  }
  visit_state state{.callback = callback, .data = data};
  return loader->hooks->iterate_phdr(loader->loader, &visit_object, &state);
}

int handle_phdr(void *handle, phdr_callback callback, void *data) noexcept {
  const active_loader *const loader = active();
  if (loader == nullptr || callback == nullptr) {
    return -1;
  }
  visit_state state{.callback = callback, .data = data};
  return loader->hooks->handle_phdr(loader->loader, std::bit_cast<unsigned long>(handle), &visit_object, &state);
}

long object_origin(void *handle, char *buffer, std::size_t size) noexcept {
  const active_loader *const loader = active();
  if (loader == nullptr) {
    return -1L;
  }
  const reloco::span<char> out = buffer == nullptr ? reloco::span<char>() : reloco::span<char>(buffer, size);
  return loader->hooks->origin(loader->loader, std::bit_cast<unsigned long>(handle), out);
}

using search_callback = int (*)(const char *, unsigned, void *);

struct search_state {
  search_callback callback;
  void *data;
};

int visit_directory(reloco::string_view directory, unsigned source, void *state) noexcept {
  const auto *const visit = static_cast<const search_state *>(state);
  // The loader's sources (loader::search_source): DT_RPATH, the library path, DT_RUNPATH, the system path.
  unsigned flag = MICROLINKER_SEARCH_DEFAULT;
  switch (source) {
  case 0U:
  case 2U:
    flag = MICROLINKER_SEARCH_RUNPATH; // glibc reports DT_RPATH and DT_RUNPATH alike
    break;
  case 1U:
    flag = MICROLINKER_SEARCH_LIBPATH;
    break;
  default:
    break;
  }
  return visit->callback(directory.data(), flag, visit->data); // NUL-terminated (the loader's path buffer)
}

int search_path(void *handle, search_callback callback, void *data) noexcept {
  const active_loader *const loader = active();
  if (loader == nullptr || callback == nullptr) {
    return -1;
  }
  search_state state{.callback = callback, .data = data};
  return loader->hooks->search_path(loader->loader, std::bit_cast<unsigned long>(handle), &visit_directory, &state);
}

long handle_namespace(void *handle) noexcept {
  const active_loader *const loader = active();
  return loader == nullptr ? -1L : loader->hooks->handle_namespace(loader->loader, std::bit_cast<unsigned long>(handle));
}

int is_initial_namespace(const void *address) noexcept {
  const active_loader *const loader = active();
  if (loader == nullptr) {
    return 1;
  }
  // Code outside every loaded object (the program before it runs under the loader, a static libc) is initial.
  return loader->hooks->address_namespace(loader->loader, std::bit_cast<unsigned long>(address)) <= 0L ? 1 : 0;
}

// What set_startup_state recorded: addresses, so that the state is constant-initialized and needs no
// relocation. Written once at startup, before other threads exist; read-only afterwards.
constinit unsigned long startup_auxv = 0;
constinit std::size_t startup_auxv_words = 0;
constinit unsigned long startup_name = 0;

std::uintptr_t get_auxval(std::uintptr_t type, int *found) noexcept {
  RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
  const reloco::span<const unsigned long> auxv(std::bit_cast<const unsigned long *>(startup_auxv),
                                               startup_auxv_words);
  RELOCO_END_UNSAFE_BUFFER_USAGE
  for (std::size_t index = 0; index + 1U < auxv.size() && auxv[index] != 0U; index += 2U) {
    if (auxv[index] == type) {
      if (found != nullptr) {
        *found = 1;
      }
      return auxv[index + 1U];
    }
  }
  if (found != nullptr) {
    *found = 0;
  }
  return 0;
}

const char *program_name() noexcept {
  return startup_name != 0U ? std::bit_cast<const char *>(startup_name) : "";
}

constexpr microlinker_rtld_ops interface_table{
    .version = MICROLINKER_RTLD_ABI_VERSION,
    .size = sizeof(microlinker_rtld_ops),
    .allocate_tls = &allocate_tls,
    .free_tls = &free_tls,
    .thread_exit = &thread_exit,
    .fork_prepare = &fork_prepare,
    .fork_parent = &fork_parent,
    .fork_child = &fork_child,
    .open = &open_object,
    .close = &close_object,
    .symbol = &find_symbol,
    .address = &describe_address,
    .iterate_phdr = &iterate_phdr,
    .handle_namespace = &handle_namespace,
    .is_initial_namespace = &is_initial_namespace,
    .getauxval = &get_auxval,
    .program_name = &program_name,
    .handle_phdr = &handle_phdr,
    .origin = &object_origin,
    .search_path = &search_path,
    .open_from = &open_from,
};

} // namespace

namespace microlinker::rtld {

void set_startup_state(reloco::span<const unsigned long> auxv, reloco::string_view name) noexcept {
  RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
  startup_auxv = std::bit_cast<unsigned long>(auxv.unsafe_data());
  startup_name = std::bit_cast<unsigned long>(name.unsafe_data());
  RELOCO_END_UNSAFE_BUFFER_USAGE
  startup_auxv_words = auxv.size();
}

} // namespace microlinker::rtld

extern "C" MICROLINKER_RTLD_ABI const microlinker_rtld_ops *microlinker_rtld_interface(std::uint32_t version) {
  return version == MICROLINKER_RTLD_ABI_VERSION ? &interface_table : nullptr;
}

RELOCO_END_UNSAFE_CODE
