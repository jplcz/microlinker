<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# jplcz_microlinker

`microlinker` is a dynamic ELF loader (the `ld.so` role) written in C++20 for GCC and Clang. It is built on
[`jplcz_reloco`](https://github.com/jplcz/reloco), [`jplcz_microfmt`](https://github.com/jplcz/microfmt) and
[`jplcz_structo`](https://github.com/jplcz/structo), and it targets two kinds of systems:

- **homebrew and RTOS kernels**, which supply a small porting layer and get a complete dynamic loader;
- **standard kernels such as Linux**, through a bundled backend.

It aims to implement the standard `ld.so` feature set: relocation processing, lazy binding, symbol lookup with
versioning, TLS, init/fini ordering, link-map namespaces, and the `_r_debug` debugger interface.

> **Status: early scaffold.** The build, the ELF parser, the architecture traits, the OS backend contract, the
> debugger rendezvous, static TLS layout, logging and fatal-error handling are in place and tested. Loading and
> linking images is not implemented yet; see [Roadmap](#roadmap).

## Design

### 1. The OS backend is the only way to reach the kernel

The loader never makes system calls, calls libc wrappers of them, or writes OS-owned registers. Every kernel
facility it needs goes through `microlinker::os::os_backend_traits<Tag>`: address space, page protection, files,
the thread pointer, diagnostics output, termination, and optional kernel hooks. New kernel needs become new
operations in this contract; core code never calls the OS directly.

The contract assumes no POSIX. It speaks in integer addresses, byte offsets and `reloco::result` errors, never in
file descriptors, `off_t` or `errno`. A kernel with POSIX-like calls can use them, and a port is equally free to
call optimized native RTOS APIs instead. The bundled Linux backend is one implementation, not the reference
model.

The backend uses reloco's provider pattern (empty tag, `*_traits<Tag>` specialization, `context_type` held by the
caller, see reloco `docs/extending.md`). It is checked at compile time by C++20 concepts:

| Operation | Required | Purpose |
|---|---|---|
| `page_size` | yes | Mapping granularity |
| `try_reserve` / `try_protect` / `release` | yes | Reserve address space for an image, set access, return it |
| `try_open` / `try_file_size` / `try_read` / `close` | yes | Read image files |
| `try_set_thread_pointer` | yes | Install a thread's TLS pointer (register write, `arch_prctl`, ...) |
| `debug_write` | yes | Diagnostics output (console, serial port, kernel log, or nowhere) |
| `terminate` | yes | End the process after a fatal error |
| `try_map_file` | no (`can_map_file`) | Map file pages into a reservation instead of copying them |
| `try_register_image` / `unregister_image` | no (`can_register_images`) | Tell the kernel about loaded images, as Haiku does |
| `preloaded_image_count` / `try_preloaded_image` | no (`can_query_preloaded_images`) | List images the kernel mapped before the loader ran |
| `try_attach_shared_relro` / `try_publish_shared_relro` | no (`can_share_relro`) | Share relocated RELRO pages between processes |

Optional operations are detected and left out when absent, never stubbed, so "unsupported" and "failed" stay
distinguishable. `<microlinker/os/backend_archetype.hpp>` is a declarations-only template of a complete port,
and `<microlinker/os/linux.hpp>` is a working one.

### 2. No dependency on libc

The loader loads libc, so linking against libc would be circular. The core library makes no libc calls and has no
global constructors. Linked with `-nostdlib`, it references only `memcpy` and `memset`, which GCC and Clang may
emit even in freestanding code. The final loader image will provide its own copies.

- reloco and microfmt are used in their freestanding configuration (`RELOCO_KERNEL`,
  `MICROFMT_DISABLE_ASSERT_STDIO`). Every assertion failure ends in `microlinker_panic`, which reports through the
  installed backend (`install_panic_backend<Tag>`) and calls its `terminate`. Before a backend is installed, it
  traps.
- libstdc++'s debug-mode assertions are off in the core because they call into the library; reloco's checks
  cover the same cases.
- Only header-only, freestanding-safe parts of the standard library are used (`<atomic>`, `<bit>`,
  `<concepts>`, ...).

### 3. Memory footprint first, where it matters

A loader's memory cost is paid by every process, so footprint wins over convenience, and over speed except on
measured hot paths. In practice:

- **Never copy what can be mapped or borrowed.** File-backed segments are mapped (`can_map_file`) rather than
  read into anonymous memory, kernel-mapped images are adopted in place, and parsed metadata (symbol, string,
  hash and version tables) stays a view into the mapped image. It is never duplicated into loader-owned
  structures.
- **Keep clean pages clean.** Fewer dirty pages means more pages the OS can share or discard. Lazy binding
  avoids touching GOT/PLT pages that are never called. RELRO sharing (`relro_mode::share`) lets processes share
  relocated data. Relocations write only the pages that need them.
- **Small, fixed per-image state.** One compact record per loaded image, with no per-symbol or per-relocation
  allocations. Lookups use the ELF hash tables already in the image instead of building indexes.
- **Caller-owned and bounded storage.** Fixed-capacity reloco containers and caller-provided buffers are
  preferred to growable heaps. Where the loader must allocate, it does so through the backend, in page-sized
  arenas it can release with the image.
- **Mind stack and code size.** Deep or large stack frames and per-architecture template bloat cost RAM on
  small targets. Prefer one shared out-of-line implementation over many instantiations, and size stack buffers
  for the job.
- **Measure before trading memory for speed.** A cache or precomputed table must earn its bytes on a measured
  hot path, and a port should be able to switch it off.

### 4. Link-map namespaces

Images live in **namespaces**: independent symbol scopes, each with its own load order and its own copy of any
library. A process can therefore run, for example, two libc instances side by side (the `dlmopen` model).
Namespace support is an OS capability: a kernel that cannot provide it still gets a single default namespace.
Debuggers see every namespace through the glibc-compatible `r_debug_extended` chain (`r_version` 2).

### 5. Images the kernel already mapped

The kernel may map images before the loader runs, and the loader asks the backend which ones
(`can_query_preloaded_images`). These can be:

- the application;
- the loader itself;
- shared objects the kernel preloaded;
- kernel-provided objects such as the Linux vDSO.

For each image the backend reports:

- its role;
- where its ELF header or program header table is;
- its entry point and path;
- whether the kernel already relocated it.

The loader reads the headers of these images from memory, never maps them a second time, and links them with
everything it loads itself. Without a program header table, the load bias comes from `PT_PHDR`. On Linux this
list comes from the auxiliary vector (`AT_PHDR`, `AT_BASE`, `AT_SYSINFO_EHDR`). A homebrew kernel can report as
many preloaded libraries as it likes, or none, in which case the loader opens everything itself.

### 6. RELRO, configurable

`loader_config::relro` selects what happens to `PT_GNU_RELRO` regions after relocation. The build default is
`JPLCZ_MICROLINKER_DEFAULT_RELRO`.

| Mode | Behaviour |
|---|---|
| `off` | Leave them writable; for kernels without page protection or when startup cost matters most |
| `protect` (default) | Make them read-only through the backend's `try_protect` once the image is relocated |
| `share` | `protect`, and reuse one relocated copy of the pages across processes |

`share` is the memory and startup optimization. Processes that load the same library at the same address, with
the same dependency addresses, can map one shared, read-only, already-relocated copy instead of each
relocating its own (Android does this). The key (`relro_key`) covers the image identity (GNU build ID), its
load bias and a digest of its resolved dependencies. The backend must compare contents before attaching, so a
stale or forged copy is never used. Without `can_share_relro`, `share` falls back to `protect`
(`effective_relro_mode`).

### 7. Untrusted input, validated once

The ELF parser is microlinker's own (`microlinker::elf::elf_file`), allocation-free, for ELF32 and ELF64 in
either byte order. It treats the file as hostile and validates everything later stages rely on before returning
a view:

- the identification, class, data encoding and versions;
- the bounds and entry sizes of the program header table;
- segment file ranges against the real file size;
- `p_filesz <= p_memsz`, wrap-free address ranges, power-of-two alignment;
- `p_vaddr ≡ p_offset (mod p_align)`;
- ascending, non-overlapping `PT_LOAD` segments.

It parses a header prefix (typically the first page) together with the file's full size, so segments can be
mapped straight from the file. Size and offset arithmetic uses reloco's checked operations inside
`RELOCO_SAFE_MATH` code.

### 8. Architectures as compile-time traits

`arch_traits<arch_id>` describes each target: `e_machine`, ELF class, REL or RELA, the dynamic relocation numbers
(including TLS, `IRELATIVE` and TLS descriptors), and the TLS layout. Relocation and TLS code is written once and
instantiated per architecture.

| Architecture | Class | Relocations | TLS variant | TCB before first block |
|---|---|---|---|---|
| x86 (i386) | ELF32 | REL | II | none |
| x86-64 | ELF64 | RELA | II | none |
| Arm | ELF32 | REL | I | 8 bytes |
| AArch64 | ELF64 | RELA | I | 16 bytes |
| RISC-V 32 | ELF32 | RELA | I | 0 bytes (DTP offset 0x800) |
| RISC-V 64 | ELF64 | RELA | I | 0 bytes (DTP offset 0x800) |

### 9. Debugger interface

`_r_debug`, `struct link_map`, `struct r_debug` and `_dl_debug_state` follow the System V / glibc ABI, so GDB and
LLDB work unchanged. The symbols are exported only from the final loader image (`MICROLINKER_BUILDING_RTLD`).
Elsewhere they stay hidden, so they never interpose on a host loader in tests or tools.

### 10. Diagnostics

`microlinker::log::logger<Tag>` formats each message with microfmt into a fixed line buffer and passes it to the
backend's `debug_write`. It needs no allocation, clock or locks, so it is usable from the first instruction after
self-relocation. microfmt's structured logger is not used because its timestamps read the host clock directly,
which would bypass the backend.

### 11. Safety standards

All code follows the [reloco safety coding standards](https://github.com/jplcz/reloco/blob/master/CODING_STANDARDS.md)
and must pass `reloco-tidy` with the **strict** profile and zero findings:

- reloco types instead of `std::` containers;
- every function `noexcept`, with failures returned as `reloco::result`;
- checked, `try_` and `unsafe_` access tiers;
- lifetime annotations on borrowing APIs;
- raw pointers only at C ABI boundaries, inside narrow and justified `RELOCO_BEGIN_UNSAFE_CODE` regions.

Clang builds also run `-Wunsafe-buffer-usage`, `-Wdangling*`, `-Wlifetime-safety` and `-Wconsumed` as errors.

## Building

Requirements: CMake 3.25+, Ninja (recommended), and GCC or Clang with C++20 support (tested with GCC 15 and
Clang 24).

```sh
cmake --preset gcc            # or: clang
cmake --build --preset gcc
ctest --preset gcc
```

reloco, microfmt and structo are taken from, in order:

1. targets a parent project already created;
2. local checkouts set with `-DJPLCZ_MICROLINKER_{RELOCO,MICROFMT,STRUCTO}_SOURCE_DIR=...` or the environment
   variables of the same names;
3. their GitHub repositories at `JPLCZ_MICROLINKER_*_GIT_TAG` (default `master`).

| Option | Default | Effect |
|---|---|---|
| `JPLCZ_MICROLINKER_OS` | `linux` on Linux, else `none` | Bundled backend to build (`none`: core only, for a custom port) |
| `JPLCZ_MICROLINKER_DEFAULT_RELRO` | `protect` | Default RELRO mode: `off`, `protect` or `share` |
| `JPLCZ_MICROLINKER_BUILD_TESTS` | top level | GoogleTest suite and the header check |
| `JPLCZ_MICROLINKER_BUILD_TIDY` | `OFF` | Add the `jplcz_microlinker_tidy` target |
| `JPLCZ_MICROLINKER_ENABLE_STRICT_WARNINGS` | top level | Strict GCC/Clang warnings (each one probed first) |
| `JPLCZ_MICROLINKER_ENABLE_UNSAFE_BUFFER_USAGE` | top level | Clang `-Wunsafe-buffer-usage` |
| `JPLCZ_MICROLINKER_ENABLE_WERROR` | top level | Warnings as errors |
| `JPLCZ_MICROLINKER_INSTALL` | top level | Install headers, libraries and the CMake package |

### Running reloco-tidy

Build the plugin from reloco with Clang. Its LLVM major version must match `clang-tidy`'s.

```sh
cmake -S <reloco>/tools/tidy -B <reloco>/build-tidy -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_COMPILER=clang++-24
ninja -C <reloco>/build-tidy

RELOCO_TIDY_PLUGIN=<reloco>/build-tidy/libreloco-tidy.so cmake --preset tidy
cmake --build --preset tidy
```

The target checks every library source plus `tools/header_check.cpp`, which includes every public header and
instantiates the templates, using the repository's `.clang-tidy`. That file is the strict profile, with the header
filter limited to this project.

### Integrating into another tree

`add_subdirectory()` or `FetchContent` the repository and link `jplcz_microlinker::microlinker`. Then specialize
`microlinker::os::os_backend_traits<your_tag>` for your kernel, starting from `backend_archetype.hpp`. Set
`JPLCZ_MICROLINKER_OS=none` to skip the bundled Linux backend.

Linking the core adds `RELOCO_KERNEL` and `MICROFMT_DISABLE_ASSERT_STDIO` to every consumer, and force-includes
`<microlinker/detail/reloco_port.hpp>`. Every translation unit that sees reloco's inline code must agree on them.

## Layout

```
include/microlinker/
  config.hpp               toolchain gate, version
  elf/                     ELF constants and the validating parser
  arch/                    per-architecture traits; host.hpp selects the build target
  os/                      backend contract, archetype, Linux backend
  tls/                     static TLS layout
  loader_config.hpp        run-time policy (RELRO mode)
  rtld/                    _r_debug / link_map debugger interface
  log.hpp, panic.hpp       diagnostics and fatal errors through the backend
  detail/reloco_port.hpp   routes reloco/microfmt assertions to microlinker_panic
src/                       out-of-line parts of the core and the Linux backend
tests/                     GoogleTest suite (host only)
tools/header_check.cpp     header and template coverage for the compiler and reloco-tidy
cmake/                     dependencies, warnings, tidy and install helpers
```

## Roadmap

- Loader core: adopt kernel-mapped images, map the rest through the backend, honour `PT_GNU_STACK`, resolve
  `DT_NEEDED` with search paths, self-relocate the loader at startup.
- RELRO: apply `protect` after relocation; implement `share` (build-ID based key, attach-or-publish after
  relocation) for backends that offer it.
- Relocations: `RELATIVE`/`RELR`, symbolic, `COPY`, `IRELATIVE`, per-architecture processing.
- Symbol lookup: GNU and SysV hash tables, symbol versioning, symbol scopes and namespaces (`dlmopen` model).
- Lazy binding: per-architecture PLT resolver trampolines, with `DT_BIND_NOW` / `DF_1_NOW` and a policy to force
  immediate binding.
- TLS: static TLS for initial modules, DTV, `__tls_get_addr`, TLS descriptors, dynamic TLS for `dlopen`ed
  modules.
- Initialization: `DT_PREINIT_ARRAY`, `DT_INIT`/`DT_INIT_ARRAY` and fini in dependency order.
- Public API: `dlopen`, `dlsym`, `dlclose`, `dladdr`, `dl_iterate_phdr`, `dlmopen`.
- Loader runtime: freestanding `memcpy`/`memset`/`memmove`/`memcmp` and the per-architecture entry stub, so the
  loader image links with `-nostdlib`.

### Known gaps

- The Linux backend still calls libc wrappers (`mmap`, `open`, `pread`, `getauxval`, ...). Before it can serve an
  `ld.so` it has to switch to raw per-architecture system calls and take the auxiliary vector from the loader's
  entry point.
- The Linux backend does not implement the thread pointer on 32-bit x86 yet (`set_thread_area` plus a `%gs`
  reload); it reports `error::unsupported_operation`.

## License

BSD 2-Clause; see [LICENSE](LICENSE).
