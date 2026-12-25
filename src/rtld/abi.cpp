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

namespace {

using microlinker::rtld::active_registration;

// Each conversion of an address to a pointer is its own unsafe block below: the C interface passes them as void *.

void *allocate_tls(void *copy_from, std::size_t tcb_size, std::size_t tcb_align) noexcept {
  const auto loader = active_registration();
  if (!loader.has_value()) {
    return nullptr;
  }
  const unsigned long tp =
      loader->table().allocate_tls(loader->loader, std::bit_cast<unsigned long>(copy_from), tcb_size, tcb_align);
  RELOCO_UNSAFE("the C interface returns the new thread pointer as a pointer: the address of the TCB just set up") {
    return std::bit_cast<void *>(tp);
  }
}

void free_tls(void *thread_pointer, std::size_t tcb_size, std::size_t tcb_align) noexcept {
  static_cast<void>(tcb_size); // the loader recorded the allocation's size
  static_cast<void>(tcb_align);
  const auto loader = active_registration();
  if (loader.has_value() && thread_pointer != nullptr) {
    loader->table().free_tls(loader->loader, std::bit_cast<unsigned long>(thread_pointer));
  }
}

void thread_exit() noexcept {
  const auto loader = active_registration();
  if (loader.has_value()) {
    loader->table().thread_exit(loader->loader, microlinker::rtld::read_thread_pointer());
  }
}

void fork_prepare() noexcept {
  const auto loader = active_registration();
  if (loader.has_value()) {
    loader->table().fork_prepare(loader->loader);
  }
}

void fork_parent() noexcept {
  const auto loader = active_registration();
  if (loader.has_value()) {
    loader->table().fork_parent(loader->loader);
  }
}

void fork_child() noexcept {
  const auto loader = active_registration();
  if (loader.has_value()) {
    loader->table().fork_child(loader->loader);
  }
}

/// The caller's error buffer of `error_size` chars, or none.
RELOCO_UNSAFE("callers pass null or a buffer of error_size chars")
reloco::span<char> error_buffer(char *error, std::size_t error_size) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    return error == nullptr ? reloco::span<char>() : reloco::span<char>(error, error_size);
  }
}

/// A C string the caller passed, or the empty view for null.
RELOCO_UNSAFE("callers pass null or a NUL-terminated string that outlives the view")
reloco::string_view c_string(const char *text) noexcept {
  RELOCO_UNSAFE("this function's contract") {
    return text == nullptr ? reloco::string_view() : reloco::string_view(text);
  }
}

/// Writes `text` to `out`, NUL-terminated and truncated.
void report(reloco::span<char> out, reloco::string_view text) noexcept {
  if (out.empty()) {
    return;
  }
  const std::size_t length = text.size() < out.size() - 1U ? text.size() : out.size() - 1U;
  out.first(length).copy_from(reloco::span<const char>(text).first(length));
  out[length] = '\0';
}

constexpr reloco::string_view no_loader = "no active dynamic loader";

/// A handle the loader returned (the address of its link_map), as the C interface hands it back.
void *handle_pointer(unsigned long handle) noexcept {
  RELOCO_UNSAFE("a handle is the address of an object's link_map, or 0: the C interface passes it as a pointer") {
    return std::bit_cast<void *>(handle);
  }
}

void *open_object(long lmid, const char *name, unsigned mode, char *error, std::size_t error_size) noexcept {
  reloco::span<char> out{};
  reloco::string_view wanted{}; // NULL is the program itself, as "" is
  RELOCO_UNSAFE("the C interface's contract: name is null or a C string, error null or error_size chars") {
    out = error_buffer(error, error_size);
    wanted = c_string(name);
  }
  report(out, "");
  const auto loader = active_registration();
  if (!loader.has_value()) {
    report(out, no_loader);
    return nullptr;
  }
  return handle_pointer(loader->table().open(loader->loader, lmid, wanted, mode, 0UL, out));
}

void *open_from(long lmid, const char *name, unsigned mode, const void *caller, char *error,
                std::size_t error_size) noexcept {
  reloco::span<char> out{};
  reloco::string_view wanted{};
  RELOCO_UNSAFE("the C interface's contract: name is null or a C string, error null or error_size chars") {
    out = error_buffer(error, error_size);
    wanted = c_string(name);
  }
  report(out, "");
  const auto loader = active_registration();
  if (!loader.has_value()) {
    report(out, no_loader);
    return nullptr;
  }
  return handle_pointer(
      loader->table().open(loader->loader, lmid, wanted, mode, std::bit_cast<unsigned long>(caller), out));
}

int close_object(void *handle, char *error, std::size_t error_size) noexcept {
  reloco::span<char> out{};
  RELOCO_UNSAFE("the C interface's contract: error is null or error_size chars") {
    out = error_buffer(error, error_size);
  }
  report(out, "");
  const auto loader = active_registration();
  if (!loader.has_value()) {
    report(out, no_loader);
    return -1;
  }
  return loader->table().close(loader->loader, std::bit_cast<unsigned long>(handle), out);
}

void *find_symbol(void *handle, const char *name, const char *version, const void *caller, char *error,
                  std::size_t error_size) noexcept {
  reloco::span<char> out{};
  reloco::string_view wanted{};
  reloco::string_view wanted_version{};
  RELOCO_UNSAFE("the C interface's contract: name and version are null or C strings, error null or error_size "
                "chars") {
    out = error_buffer(error, error_size);
    wanted = c_string(name);
    wanted_version = c_string(version);
  }
  report(out, "");
  const auto loader = active_registration();
  if (!loader.has_value() || name == nullptr) {
    report(out, !loader.has_value() ? no_loader : reloco::string_view("no symbol name"));
    return nullptr;
  }
  const unsigned long address = loader->table().symbol(loader->loader, std::bit_cast<unsigned long>(handle), wanted,
                                                       wanted_version, std::bit_cast<unsigned long>(caller), out);
  RELOCO_UNSAFE("the C interface returns the symbol's address as a pointer: an address in a loaded object") {
    return std::bit_cast<void *>(address);
  }
}

int describe_address(const void *address, microlinker_symbol_info *info) noexcept {
  const auto loader = active_registration();
  microlinker::rtld::address_info found{};
  if (!loader.has_value() || info == nullptr ||
      !loader->table().address(loader->loader, std::bit_cast<unsigned long>(address), found)) {
    return 0;
  }
  RELOCO_UNSAFE("info is the caller's struct, non-null (checked above); the views come from NUL-terminated strings "
                "(the object's path, its string table), valid until the object is closed (dladdr's contract), and "
                "the addresses lie in the object") {
    info->file = found.path.data();
    info->base = std::bit_cast<void *>(found.base);
    info->symbol = found.symbol.empty() ? nullptr : found.symbol.data();
    info->address = std::bit_cast<void *>(found.symbol_address);
  }
  return 1;
}

using phdr_callback = int (*)(microlinker_phdr_info *, std::size_t, void *);

struct visit_state {
  phdr_callback callback;
  void *data;
};

int visit_object(const microlinker::rtld::phdr_info &object, void *state) noexcept {
  RELOCO_UNSAFE("state is the visit_state iterate_phdr or handle_phdr passed along with this function; the "
                "C struct's pointers are the object's NUL-terminated name and addresses in it, valid during the "
                "callback (dl_iterate_phdr's contract)") {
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
}

int iterate_phdr(phdr_callback callback, void *data) noexcept {
  const auto loader = active_registration();
  if (!loader.has_value() || callback == nullptr) {
    return 0;
  }
  RELOCO_UNSAFE("visit_object reads the state back as a visit_state, during this call only") {
    visit_state state{.callback = callback, .data = data};
    return loader->table().iterate_phdr(loader->loader, &visit_object, &state);
  }
}

int handle_phdr(void *handle, phdr_callback callback, void *data) noexcept {
  const auto loader = active_registration();
  if (!loader.has_value() || callback == nullptr) {
    return -1;
  }
  RELOCO_UNSAFE("visit_object reads the state back as a visit_state, during this call only") {
    visit_state state{.callback = callback, .data = data};
    return loader->table().handle_phdr(loader->loader, std::bit_cast<unsigned long>(handle), &visit_object, &state);
  }
}

long object_origin(void *handle, char *buffer, std::size_t size) noexcept {
  const auto loader = active_registration();
  if (!loader.has_value()) {
    return -1L;
  }
  reloco::span<char> out{};
  RELOCO_UNSAFE("the C interface's contract: buffer is null or size chars") { out = error_buffer(buffer, size); }
  return loader->table().origin(loader->loader, std::bit_cast<unsigned long>(handle), out);
}

using search_callback = int (*)(const char *, unsigned, void *);

struct search_state {
  search_callback callback;
  void *data;
};

int visit_directory(reloco::string_view directory, unsigned source, void *state) noexcept {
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
  RELOCO_UNSAFE("state is the search_state search_path passed along with this function; the directory is "
                "NUL-terminated (the loader's path buffer)") {
    const auto *const visit = static_cast<const search_state *>(state);
    return visit->callback(directory.data(), flag, visit->data);
  }
}

int search_path(void *handle, search_callback callback, void *data) noexcept {
  const auto loader = active_registration();
  if (!loader.has_value() || callback == nullptr) {
    return -1;
  }
  RELOCO_UNSAFE("visit_directory reads the state back as a search_state, during this call only") {
    search_state state{.callback = callback, .data = data};
    return loader->table().search_path(loader->loader, std::bit_cast<unsigned long>(handle), &visit_directory,
                                       &state);
  }
}

long handle_namespace(void *handle) noexcept {
  const auto loader = active_registration();
  return !loader.has_value() ? -1L
                             : loader->table().handle_namespace(loader->loader, std::bit_cast<unsigned long>(handle));
}

int is_initial_namespace(const void *address) noexcept {
  const auto loader = active_registration();
  if (!loader.has_value()) {
    return 1;
  }
  // Code outside every loaded object (the program before it runs under the loader, a static libc) is initial.
  return loader->table().address_namespace(loader->loader, std::bit_cast<unsigned long>(address)) <= 0L ? 1 : 0;
}

// What set_startup_state recorded: addresses, so that the state is constant-initialized and needs no
// relocation. Written once at startup, before other threads exist; read-only afterwards.
RELOCO_UNSAFE("written once by set_startup_state, before other threads exist; read-only afterwards")
constinit unsigned long startup_auxv = 0;
RELOCO_UNSAFE("written once by set_startup_state, before other threads exist; read-only afterwards")
constinit std::size_t startup_auxv_words = 0;
RELOCO_UNSAFE("written once by set_startup_state, before other threads exist; read-only afterwards")
constinit unsigned long startup_name = 0;

/// The auxiliary vector set_startup_state recorded.
reloco::span<const unsigned long> startup_auxv_words_view() noexcept {
  RELOCO_UNSAFE("set_startup_state recorded the kernel's auxiliary vector of startup_auxv_words words, which lives "
                "as long as the process; read-only after startup") {
    const unsigned long address = startup_auxv; // a copy: bit_cast takes its argument by reference
    return {std::bit_cast<const unsigned long *>(address), startup_auxv_words};
  }
}

std::uintptr_t get_auxval(std::uintptr_t type, int *found) noexcept {
  const reloco::span<const unsigned long> auxv = startup_auxv_words_view();
  int present = 0;
  std::uintptr_t value = 0;
  for (std::size_t index = 0; index + 1U < auxv.size() && auxv[index] != 0U; index += 2U) {
    if (auxv[index] == type) {
      present = 1;
      value = auxv[index + 1U];
      break;
    }
  }
  if (found != nullptr) {
    RELOCO_UNSAFE("found is the caller's int, non-null (checked)") { *found = present; }
  }
  return value;
}

const char *program_name() noexcept {
  RELOCO_UNSAFE("set_startup_state recorded the address of the program's NUL-terminated name, which lives as long "
                "as the process; read-only after startup") {
    const unsigned long address = startup_name; // a copy: bit_cast takes its argument by reference
    return address != 0U ? std::bit_cast<const char *>(address) : "";
  }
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
  RELOCO_UNSAFE("set_startup_state's contract: called once at startup, before other threads exist, with the "
                "process's auxiliary vector and name, which live as long as the process") {
    startup_auxv = std::bit_cast<unsigned long>(auxv.unsafe_data());
    startup_name = std::bit_cast<unsigned long>(name.unsafe_data());
    startup_auxv_words = auxv.size();
  }
}

} // namespace microlinker::rtld

extern "C" RELOCO_UNSAFE_ATTR("the loader's versioned interface, exported under this name only here") MICROLINKER_RTLD_ABI const microlinker_rtld_ops *microlinker_rtld_interface(std::uint32_t version) {
  return version == MICROLINKER_RTLD_ABI_VERSION ? &interface_table : nullptr;
}

