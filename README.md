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

> **Status: early.** What works is listed under [Features](#features), tested on Linux with GCC and Clang on
> x86-64, and with Clang under qemu-user on i686, aarch64, armv7 and riscv64. `microlinker-ld.so` starts programs
> as their interpreter (`PT_INTERP`) or when run directly; it serves a libc ported to the contract of design
> point 14 and programs without libc, not glibc or musl binaries.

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
| `try_allocate` / `release` | yes | Zeroed memory anywhere, created with its access (Haiku `create_area(B_ANY_ADDRESS)`, `mmap`) |
| `try_reserve` / `try_allocate_at` / `unreserve` | yes | Keep an address range free for one image, place memory at exact addresses inside it (`B_EXACT_ADDRESS`, `MAP_FIXED`), give the range back with everything in it |
| `try_open` / `try_file_size` / `try_read` / `close` | yes | Read image files |
| `try_set_thread_pointer` | yes | Install a thread's TLS pointer (register write, `arch_prctl`, ...) |
| `debug_write` | yes | Diagnostics output (console, serial port, kernel log, or nowhere) |
| `terminate` | yes | End the process after a fatal error |
| `wait` / `wake_one` / `wake_all` | yes | Block and wake threads on a 32-bit word (futex-style); the loader builds its own locks on these |
| `current_thread` | yes | A non-zero id unique among live threads (it may change in a forked child) |
| `block_signals` / `restore_signals` | no (`can_mask_signals`) | Defer asynchronous signals while the loader lock is held |
| `try_map_file` | no (`can_map_file`) | Map file pages at exact addresses inside a reservation instead of copying them |
| `try_protect` | no (`can_change_protection`) | Change the access of memory already placed: RELRO, text relocations, copied read-only segments |
| `try_provide_library` / `release_library` / `library_service_forked` | no (`can_provide_libraries`) | A service that supplies libraries on demand (IPC, flash, network): asked first for every name, its handles released on unload, told about forks with the instances the child holds |
| `try_register_image` / `unregister_image` | no (`can_register_images`) | Tell the kernel about loaded images, as Haiku does |
| `preloaded_image_count` / `try_preloaded_image` | no (`can_query_preloaded_images`) | List images the kernel mapped before the loader ran |
| `try_attach_shared_relro` / `try_publish_shared_relro` | no (`can_share_relro`) | Share relocated RELRO pages between processes |
| `try_read_bindings` / `try_write_bindings` | no (`can_cache_bindings`) | Keep what symbol references were bound to, so a program starts faster the next time |
| `try_open_code` / `close_code` / `synchronize_code` | no (`can_patch_code`) | Change code that other threads or CPUs may be executing: make its pages writable, and make every CPU see the change |
| `try_file_identity` | no (`can_identify_files`) | Which file an open file is (device, inode), so a file reached by two names loads once |

Memory follows kernels whose only calls are "create an area" and "map a file" (Haiku): memory is created with
its access, and a reservation holds no memory. The loader only places memory inside a reservation at exact
addresses and never changes the reservation's own access. Pages it must write before use (copied segments, a
zeroed `.bss` tail) are created readable and writable without execute access, then given their final access.
Without `can_change_protection`, RELRO stays writable, objects with text relocations are refused, and read-only
segments must be mapped from the file.

`try_allocate`, `try_allocate_at` and `try_map_file` take a region name, for systems that list named memory
(Haiku areas, Linux `[anon:...]`). Segments are called `<file>_seg<N>ro` / `rw` / `rx`, as in Haiku's
runtime_loader, and the heap is "microlinker heap". A backend states its kernel's length limit as
`region_name_length` (Haiku's `B_OS_NAME_LENGTH` allows 31 characters, Linux 79); longer names lose the end of the
file name, never the segment suffix. Without the constant names are kept to 31 characters, and a backend may
ignore names.

Optional operations are detected and left out when absent, never stubbed, so "unsupported" and "failed" stay
distinguishable. `<microlinker/os/backend_archetype.hpp>` is a declarations-only template of a complete port,
and `<microlinker/os/linux.hpp>` is a working one.

### 2. No dependency on libc

The loader loads libc, so linking against libc would be circular. The core library makes no libc calls and has no
global constructors. Everything it would otherwise link from libc or libgcc comes from the **loader runtime**
(`jplcz_microlinker_runtime`), which is built from vendored sources:

- **String functions** from FreeBSD libc (`third_party/freebsd`). These are the `mem*` functions compilers emit
  calls to, plus the C string functions the C ABI entry points need. Generic C is used everywhere except where
  scalar assembly exists (x86, x86-64, riscv64).
- **Integer builtins** from compiler-rt (`third_party/llvm-project`), such as `__popcountdi2`, 64-bit division on
  32-bit targets, and the ARM EABI helpers.

All runtime symbols are hidden, so the loader never interposes the libc it loads. The build checks the whole
property: `jplcz_microlinker_freestanding_check` links the core and the runtime into a shared object with
`-nostdlib -Wl,--no-undefined`, so any new libc, libstdc++ or libgcc reference fails the build.

**Build requirement:** the target's C and C++ standard *headers* (libc and libstdc++/libc++). The C++ code uses
header-only parts of the standard library, and the vendored C code includes `<string.h>` and `<limits.h>`.
Nothing from those libraries is linked. Only FreeBSD-specific names come from `third_party/freebsd/compat`.

Other rules:

- reloco and microfmt are used in their freestanding configuration (`RELOCO_KERNEL`,
  `MICROFMT_DISABLE_ASSERT_STDIO`). Every assertion failure ends in `microlinker_panic`, which reports through the
  installed backend (`install_panic_backend<Tag>`) and calls its `terminate`. Before a backend is installed, it
  traps.
- libstdc++'s debug-mode assertions are off in the core because they call into the library; reloco's checks
  cover the same cases.
- reloco's default allocator is never libc's `malloc` (`RELOCO_DEFAULT_ALLOCATOR_CUSTOM`, set in the port header):
  it is the allocator installed with `rtld::install_default_allocator` (the `ld.so` installs its loader heap), and
  refuses every request before one is. Loader code still names its allocator everywhere, so several loaders can
  live in one process.
- No global constructors or destructors: the loader runs before anything could call them. Clang enforces it on
  the loader targets (`-Wglobal-constructors`, `-Wexit-time-destructors`), and the `ld.so` refuses to start with
  its own `DT_INIT_ARRAY` / `DT_FINI_ARRAY`.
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
- **Allocate through the backend, in shared pages.** The loader never uses `reloco::default_allocator()`, which
  would reach libc's heap. Containers take an explicit `reloco::allocator_ref` from the `loader_heap`
  (`rtld/allocator.hpp`), which has two layers:
  - small size classes (16 to 512 bytes) in a `reloco::bucket_allocator` whose slabs are single pages;
  - whole pages from the backend (`try_allocate`, readable and writable), released with `release`.
- **Inline first.** Per-image lists that are almost always short use `reloco::sso_vector` with a small inline
  capacity; the `PT_LOAD` segment list keeps five inline. Only the rare large image spills to the heap, and there
  is no arbitrary fixed limit.
- **Mind stack and code size.** Deep or large stack frames and per-architecture template bloat cost RAM on
  small targets. Prefer one shared out-of-line implementation over many instantiations, and size stack buffers
  for the job.
- **Measure before trading memory for speed.** A cache or precomputed table must earn its bytes on a measured
  hot path, and a port should be able to switch it off.

### 4. Link-map namespaces

Images live in **namespaces**: independent symbol scopes, each with its own load order and its own copy of any
library. A process can therefore run, for example, two libc instances side by side (the `dlmopen` model).
Namespace support is an OS capability (`os::can_isolate_namespaces`: the backend's `namespace_limit`, 16 on
Linux as in glibc): a kernel that cannot provide it, for example one that tracks images by name, still gets a
single default namespace. Names, dependencies and the global scope are all per namespace; `dlmopen(LM_ID_NEWLM)`
starts one, and it ends when its last object is unloaded. Debuggers see every namespace through the
glibc-compatible `r_debug_extended` chain (`r_version` 2).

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
| `protect` (default) | Make them read-only through the backend's `try_protect` once the image is relocated (left writable without `can_change_protection`) |
| `share` | `protect`, and reuse one relocated copy of the pages across processes |

`share` is the memory optimization. Processes that load the same library at the same address, with the same
dependency addresses, map one shared, read-only, relocated copy instead of each keeping its own dirty pages
(Android does this). The key (`relro_key`) covers the image identity (GNU build ID), its load bias and a digest of
its dependencies' load biases. Each process still relocates, and the backend replaces only the pages whose
contents match, so a stale or forged copy is never used; saving the relocation work too would need a trusted
publisher (Android's zygote). Without `can_share_relro`, `share` falls back to `protect`
(`effective_relro_mode`).

**Saved symbol bindings** make the next start faster (`loader_options::cache_bindings`, on by default where the backend
has `can_cache_bindings`). Most of the time of starting a large program goes into looking up symbols in one object after
another. The same files in the same order give the same answers, so the loader saves, for each symbol an object refers
to, which object of the scope has it and where.

- The key is a digest of the GNU build IDs of every object in the scope, in order. A changed library, another preload or
  another order is another key. If an object has no build ID, or is a filter, nothing is saved.
- A saved binding is only a hint: it is used if that object really has a definition of that name there, and looked up
  otherwise. Addresses are not saved, so the objects may be loaded anywhere, and IFUNCs choose as always.
- The Linux backend keeps files in `context_type::bindings_directory`, none by default. It reads only files of the same
  user that nobody else may write, and trusts them as much as that user's `LD_PRELOAD`: who can write them can choose
  among definitions of the same name. Off in secure mode.
- Measured on x86-64, a library with 24,000 references to 60 others: opened in 22 ms instead of 113 ms, for a file of
  192 KB, which is read into memory only while the objects are relocated.
- `microlinker-ld.so` takes the directory from `MICROLINKER_BINDINGS_DIR` (at most 63 characters). Old files are not
  removed: empty the directory now and then.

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

Everything read later (the dynamic section, symbol and hash tables, versions, notes, relocations) goes through an
`image_view` that checks each access against the image's segments. All of it is fuzzed together
(`fuzz/fuzz_elf.cpp`): see *Fuzzing* under Building.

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
- raw pointers only at C ABI boundaries, inside narrow and justified `RELOCO_UNSAFE("reason")` blocks.

Clang builds also run `-Wunsafe-buffer-usage`, `-Wdangling*` and `-Wlifetime-safety` as errors.

### 12. No vector or floating-point registers

All loader code, including the core, the bundled backend and the runtime, is compiled to stay off vector and FP
registers:

- `-mgeneral-regs-only` where it works with the target's standard headers;
- `-mno-sse -mno-mmx` for Clang on x86, where `-mgeneral-regs-only` would also remove x87 and break libstdc++'s
  `long double` overloads;
- `-mno-implicit-float` where available.

The lazy-binding trampoline (`rtld/plt.hpp`) therefore saves only general registers. On x86-64 the vector
registers carry FP arguments, which is why glibc's `_dl_runtime_resolve` does an `xsave`. The one piece of user code
a binding could run, an IFUNC resolver, runs when its object is loaded instead: each exported IFUNC is resolved once
and the result kept, so later references and lookups reuse it. It also keeps the loader usable on
systems that leave the FPU off until a thread first uses it. The SIMD variants of the vendored string functions
are not used for the same reason.

Loader code is also built with `-fno-stack-protector`. The stack protector's canary lives in the thread control
block, which does not exist until the loader has installed the thread pointer.

### 13. Threads, signals and fork

All changes to loader state (loading, relocation, initializers, unloading, TLS bookkeeping) happen under one
`loader_lock` (`rtld/lock.hpp`). It is built from atomics in loader memory plus the backend's `wait`/`wake`, so it
works before any threading library exists. FreeBSD's rtld, by contrast, has to borrow libthr's locks through
`_rtld_thread_init`. The lock is:

- **recursive**, because an initializer may call `dlopen`;
- **signal-safe**: the outermost acquisition blocks asynchronous signals through the backend
  (`can_mask_signals`), and the outermost release restores the saved mask. Synchronous fault signals stay
  unblocked, so a fault inside the loader is still reported.
- **fork-aware**: `fork_prepare()` acquires the lock before `fork`, so the child never inherits a half-updated
  loader. `fork_parent()` releases it in the parent. `fork_child()` reinitializes it for the child's single
  thread, whose identity differs from the forking thread's.

The lock guards a `loader_state`, Rust's `ReentrantMutex<RefCell<State>>` (`loader_mutex`): every operation of the
`loader` is `const` and borrows the state exclusively for one phase at a time. Initializers and finalizers run
between phases, with the lock still held, so one that calls `dlopen` nests its own operation instead of aliasing a
borrow in progress. Code that runs inside a phase (an IFUNC resolver) and calls back into the loader fails the
borrow check and asserts. `loader::state()` lends the state for reading, with the lock held while it lives: the
loaded objects, `last_error`, the scopes, and what `dladdr` and `dlinfo` report.

Lazy binding does not take the lock. It reads the scopes through a `lookup_gate` (`rtld/lock.hpp`): readers
register, and a writer, already holding the lock, brackets each change to what readers see with a short window
that waits for registered readers to leave and holds new ones back. The windows run no user code and nothing that
waits for a reader, so a first call on one thread cannot deadlock against an initializer that joins it, which
taking the loader lock could. A first call made while the thread already holds the lock (from an initializer)
skips the gate. A binding that must record a new dependency (`reldeps`) binds again under the lock, as glibc does.
An unresolvable lazy reference prints glibc's `symbol lookup error` line and exits with status 127.

`dl_iterate_phdr` does not take the lock either, so an unwinder walking the objects for an exception thrown on a
thread that an initializer joins does not deadlock. It copies one object's information at a time through the
gate and calls its callback outside it, so the callback may `dlopen` and `dlclose`; it resumes after the last
object it reported by a load serial, so objects opened meanwhile are reported if they come later in load order.
Unloading does not unmap what an iteration under way may still be using: while one is, the unloaded objects go to
a retired list (intrusive, so retiring cannot fail for lack of memory), and the next open or close after the last
iteration has finished unmaps them.

Not yet: a signal handler that makes a first call while its own thread is inside a lazy binding, at the moment a
writer is waiting, deadlocks. Symbol lookup and first TLS access still take the lock. The loader heap is used
only under the lock.

### 14. The libc contract

Loader and libc each own state the other needs, so they talk through a small, versioned C ABI declared in
`<microlinker/rtld_abi.h>`. libc asks for one table at startup instead of binding to many loose symbols, so a
libc built against an older version of the table keeps working with a newer loader. Version 1 of the table is
frozen (members are only appended). The `ld.so`'s exports are versioned:
- `MICROLINKER_1.0`: the table, the TLS entry points and the debugger rendezvous;
- `MICROLINKER_1.1`: the `dl*` functions themselves.

| Direction | What | Why |
|---|---|---|
| libc → loader | `allocate_tls` / `free_tls` | Only the loader knows the static TLS layout, the TCB shape and the DTV; `pthread_create` cannot build a thread without it |
| libc → loader | `thread_exit` | Free the exiting thread's dynamic TLS blocks |
| libc → loader | `fork_prepare` / `fork_parent` / `fork_child` | Called around the `fork` system call (design point 13) |
| libc → loader | `open_from` / `close` / `symbol` / `address` / `iterate_phdr` | Behind libc's `dlopen` / `dlmopen`, `dlclose`, `dlsym` / `dlvsym`, `dladdr` and `dl_iterate_phdr`. `open_from` and `symbol` take the caller's address: the caller's namespace (`MICROLINKER_NAMESPACE_CALLER`, glibc's `__LM_ID_CALLER`), its `DT_RPATH` / `DT_RUNPATH` for a bare name, and `RTLD_NEXT`. `open` is `open_from` without a caller |
| libc → loader | `handle_namespace` / `handle_phdr` / `origin` / `search_path` | Behind `dlinfo` (`RTLD_DI_LINKMAP` needs nothing: handles are `link_map`s) |
| libc → loader | `is_initial_namespace` | With namespaces there can be several libc instances; only the initial one owns process-wide state (`brk`, `environ`, the main thread, `atexit` at exit) |
| libc → loader | `getauxval` / `program_name` | Startup facts the loader already parsed (the auxiliary vector, `AT_RANDOM` included) |
| loader → libc | `rtld_fini` in the ABI register at entry | libc's `exit` calls it to run finalizers in order |

Under `MICROLINKER_1.0` the loader exports `microlinker_rtld_interface`, the debugger rendezvous and what the
psABI requires of it: `__tls_get_addr`, and `___tls_get_addr` on i386. TLS descriptor resolvers are reached
through relocations.

As in glibc 2.34 and later, libc can own the `dl*` functions: it keeps `dlerror`'s per-thread message and its own
`RTLD_*` values, and forwards to the table. The table writes each failure's message into a buffer the caller
passes (`MICROLINKER_RTLD_ERROR_SIZE` bytes never truncate) and leaves it empty on success. Handles are the
objects' `struct link_map`s, as with glibc.

The `ld.so` also exports them itself under `MICROLINKER_1.1`, as FreeBSD's `rtld` does, for programs without libc
and for a libc that would rather bind to them:
- `dlopen`, `dlmopen`, `dlclose`, `dlsym`, `dlvsym`, `dlerror`, `dladdr`, `dlinfo` and `dl_iterate_phdr`;
- glibc's `<dlfcn.h>` values and structures, so its header declares them;
- written on the same table (`src/rtld/dlfcn.cpp`);
- the caller is found by return address, so `RTLD_NEXT` and `dlopen`'s caller rules work when they are called
  directly.

Their `dlerror` message lives in a sixth DTV header word of each thread the loader set up, allocated on the
thread's first error and freed with its TLS. Threads the loader did not set up share one message. A libc that
defines these functions comes first in lookup order and wins.

The contract leaves several things out on purpose:

- **Lock injection:** the loader's locks come from the backend (design point 13).
- **Allocator coupling:** the loader never calls libc's `malloc`, which rules out the classic deadlock between
  `malloc` and the loader lock across `fork`.
- **errno:** the loader never touches libc's `errno`.

Because of this, microlinker is not a drop-in for glibc or musl binaries. glibc depends on ld.so's private
`GLIBC_PRIVATE` ABI, and musl builds its loader into libc. It serves a libc ported to this contract (a homebrew
libc, picolibc, newlib, an adapted musl) and freestanding programs that use no libc at all. For those, the
contract is optional, and the exported `dl*` functions are there without one.

## Building

Requirements: CMake 3.25+, Ninja (recommended), GCC or Clang with C++20 support (tested with GCC 15 and
Clang 24), and the target's C and C++ standard headers (design point 2).

```sh
cmake --preset gcc            # or: clang
cmake --build --preset gcc
ctest --preset gcc
```

On Linux the build also produces `microlinker-ld.so`, the program interpreter. Link a program with
`-Wl,--dynamic-linker=/path/to/microlinker-ld.so`, or run `microlinker-ld.so PROGRAM ARGS...`. Its last-resort
search path is `JPLCZ_MICROLINKER_LDSO_SYSTEM_PATH` (default `/lib:/usr/lib`); it reads `LD_LIBRARY_PATH`,
`LD_PRELOAD` and `LD_BIND_NOW`, the first two ignored in secure mode.

### Other architectures

The `cross-*` presets build with Clang and lld for another architecture and run the whole suite under qemu-user
(`CMAKE_CROSSCOMPILING_EMULATOR`). The suite covers the fixture loads, relocations, the lock and fork tests, and
the vendored runtime. The toolchain files in `cmake/toolchains/` expect a Debian-style cross root
`/usr/<triple>` with the target's libc and libstdc++ headers. On Debian or Ubuntu that is `libc6-dev-<arch>-cross`
and `libstdc++-<n>-dev-<arch>-cross`, plus `qemu-user`.

| Preset | Target | Relocation format |
|---|---|---|
| `cross-i686` | `i686-linux-gnu` | REL |
| `cross-aarch64` | `aarch64-linux-gnu` | RELA |
| `cross-arm` | `arm-linux-gnueabihf` (armv7, hard float) | REL |
| `cross-riscv64` | `riscv64-linux-gnu` | RELA |

```sh
cmake --preset cross-aarch64 && cmake --build --preset cross-aarch64 && ctest --preset cross-aarch64
```

Every configuration also runs `jplcz_microlinker_no_simd`. It disassembles the loader's archives and fails on any
vector or FP register (design point 12), because compiler flags alone cannot guarantee that on arm hard-float or
riscv. It also runs the freestanding link check.

reloco, microfmt and structo are taken from, in order:

1. targets a parent project already created;
2. local checkouts set with `-DJPLCZ_MICROLINKER_{RELOCO,MICROFMT,STRUCTO}_SOURCE_DIR=...` or the environment
   variables of the same names;
3. their GitHub repositories at `JPLCZ_MICROLINKER_*_GIT_TAG` (default: the releases this version was
   tested with; also read from the environment).

| Option | Default | Effect |
|---|---|---|
| `JPLCZ_MICROLINKER_OS` | `linux` on Linux, else `none` | Bundled backend to build (`none`: core only, for a custom port) |
| `JPLCZ_MICROLINKER_DEFAULT_RELRO` | `protect` | Default RELRO mode: `off`, `protect` or `share` |
| `JPLCZ_MICROLINKER_BUILD_TESTS` | top level | GoogleTest suite and the header check |
| `JPLCZ_MICROLINKER_BUILD_TIDY` | `OFF` | Add the `jplcz_microlinker_tidy` target |
| `JPLCZ_MICROLINKER_ENABLE_STRICT_WARNINGS` | top level | Strict GCC/Clang warnings (each one probed first) |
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

### Fuzzing

`fuzz/fuzz_elf.cpp` is a libFuzzer target over everything the loader reads from a file:
- the headers;
- with the `PT_LOAD` segments laid out in a buffer, `PT_DYNAMIC`, the symbol and hash tables (every name looked
  up), symbol versions and notes;
- for images of the host's architecture, the relocation engine itself.

It skips images with `IRELATIVE`, which would call into the file, and refuses `COPY` lookups.

`fuzz/fuzz_names.cpp` covers what is around the files: search paths, and signatures at their end (seeds in
`fuzz/corpus/names`).

```sh
cmake --preset fuzz && cmake --build build-fuzz --target jplcz_microlinker_fuzz_elf
mkdir -p corpus && cp build-clang/tests/*.so corpus/   # seeds: any ELF files
build-fuzz/jplcz_microlinker_fuzz_elf -max_total_time=600 -max_len=65536 corpus
```

The preset instruments the core library with libFuzzer's coverage, AddressSanitizer and
UndefinedBehaviorSanitizer. Every other configuration builds the same targets as a replay
(`fuzz/fuzz_replay.cpp`). ctest runs them as `Fuzz.NamesReplay` over the seeds, and as `Fuzz.ElfReplay` over the
fixtures, the `ld.so` and 300 deterministic mutations of each (60 in cross builds, under the emulator), so the inputs
stay covered on every architecture.

### Continuous integration

`.github/workflows/ci.yml` runs on every push to `master` and every pull request:
- the `gcc` and `clang` suites;
- the four `cross-*` suites under qemu-user;
- reloco-tidy (strict), in reloco's own image (`ghcr.io/jplcz/reloco/tidy`). reloco pushes it from `master`
  whenever the plugin changes, once it passes its spec suite;
- five minutes of libFuzzer over the image's shared libraries, and one over search paths and signatures. A crashing input is kept as a workflow artifact.

reloco, microfmt and structo come from their GitHub `master`.

The jobs run in prebuilt Ubuntu 26.04 images, so they install nothing:

| Image | Contents | Jobs |
|---|---|---|
| `ci:base` | GCC 15, Clang 24 from apt.llvm.org (lld, the libFuzzer and sanitizer runtimes), CMake, Ninja | `gcc`, `clang`, fuzz |
| `ci:cross` | `base` plus the Debian-style cross roots and qemu-user | `cross-*` |

`ci/Dockerfile` defines them, with `ci/setup-ubuntu.sh` installing the packages. `.github/workflows/ci-image.yml`
builds them and pushes them to GHCR as `ghcr.io/<owner>/<repo>/ci:<image>`:
- when `ci/` changes on `master`;
- weekly, which also pins one Clang nightly for the week (the ISO week is a build argument, so the layer cache
  never serves stale packages);
- on demand.

Run it by hand once before the first CI run. To reproduce a job locally:

```sh
docker build --target cross -t microlinker-ci:cross ci/
docker run --rm -it -v "$PWD:/src" -w /src microlinker-ci:cross \
    sh -c 'cmake --preset cross-aarch64 && cmake --build build-cross-aarch64 && ctest --test-dir build-cross-aarch64'
```

The container runs as root, so the build directory it leaves in the tree is root's.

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
  elf/                     ELF constants, the validating parser, image views, dynamic section, symbols
  arch/                    per-architecture traits; host.hpp selects the build target
  os/                      backend contract, archetype, Linux backend
  tls/                     static TLS layout
  loader_config.hpp        run-time policy (RELRO mode)
  rtld/                    debugger interface (debug), mapping (map), relocation (relocate),
                           loader lock (lock), backend-fed allocator (allocator), address-to-memory (memory),
                           library search paths (search), dependency loading and symbol scope (loader),
                           replacing functions at run time (live_patch), from libraries made for it (patch_loader)
  patchable.hpp            marks functions that can be replaced at run time
  patch_bundle.hpp         what a library with replacements exports
  log.hpp, panic.hpp       diagnostics and fatal errors through the backend
  detail/reloco_port.hpp   routes reloco/microfmt assertions to microlinker_panic
src/                       out-of-line parts of the core and the Linux backend (raw system calls)
src/os/linux/ldso/         microlinker-ld.so: entry stubs, self-relocation, startup, export list
third_party/freebsd/       vendored FreeBSD libc string functions (loader runtime), with compat glue
third_party/llvm-project/  vendored compiler-rt integer builtins (loader runtime)
tests/                     GoogleTest suite (host only), fixture shared objects, freestanding link check
fuzz/                      libFuzzer target over the parsers and the relocation engine, and its replay driver
ci/, .github/workflows/    CI: package setup per job, and the GitHub Actions workflow
tools/header_check.cpp     header and template coverage for the compiler and reloco-tidy
cmake/                     dependencies, warnings, runtime, tidy and install helpers; toolchains/ for cross builds
```

## Features

### Starting programs (`microlinker-ld.so`)

- Entry stubs for x86-64, i386, aarch64, armv7 and riscv; self-relocation (RELA, REL, RELR) before any other
  code runs. The build keeps the loader to relative relocations only (`-Bsymbolic`, `-z now`), and the loader
  stops on PLT, text relocations or constructor tables in its own image.
- As the interpreter: adopts the program the kernel mapped (`AT_PHDR`, the ELF header found through `PT_PHDR`)
  and its own image (`try_adopt_program`, `try_adopt_loader`), never mapping either again.
- Run directly (`microlinker-ld.so PROGRAM ARGS...`): loads the program, removes its own `argv[0]` and rewrites
  `AT_PHDR`, `AT_PHNUM` and `AT_ENTRY` to describe the program. Under binfmt_misc's `O` flag it maps the file the
  kernel opened (`AT_EXECFD`, `try_load_program_file`), so execute-only programs work.
- `LD_LIBRARY_PATH`, `LD_PRELOAD` (loaded with the program, ahead of its dependencies) and `LD_BIND_NOW`;
  `MICROLINKER_BINDINGS_DIR` (saved symbol bindings, section 6); the kernel's `AT_SECURE` turns on secure mode.
- `LD_AUDIT`: up to four audit libraries, separated by colons, each in a namespace of its own, with glibc's `la_*`
  functions (`microlinker/audit_abi.h`); see [Auditing](#auditing). Ignored in secure mode.
- The main thread's TLS (with a libc TCB area) is in place before the preinit array runs, then every
  initializer runs, and the program starts with the stack the kernel built.
- Exports only the ABI names, versioned `MICROLINKER_1.0`, and the `dl*` functions under `MICROLINKER_1.1`
  (design point 14). The core is compiled into it with `MICROLINKER_BUILDING_RTLD`.
- Passes `rtld_fini` to the entry point: libc's `exit` runs every loaded object's finalizers through it (the
  program's included, latest initialized first, once).
- Tested end to end with a program without libc: as the interpreter, run directly, with a preload and with
  `LD_BIND_NOW` (arguments, init order, PLT calls, static and dynamic TLS, `getauxval`, `program_name`,
  `dlopen(NULL)`, the loader found by file identity, the exported `dl*` functions with a bare name found through
  the caller's `DT_RUNPATH`, `rtld_fini`, the version requirements).

### Auditing

- `loader_options::audit` (`rtld/audit.hpp`): an `auditor` hears of every name searched and every path tried, and may
  name another file or none; of objects opened and closed; and of what each symbol reference and each `dlsym` is bound
  to, and may bind it to something else. It says for each object whether its bindings are of interest.
- It is called with the loader lock held. Calling the loader from there fails with `error::busy`.
- Without an auditor it costs one test for each search and binding. With one, first calls through lazily bound slots
  take the loader lock.
- `LD_AUDIT` libraries: `la_version`, `la_objsearch`, `la_activity`, `la_objopen`, `la_objclose`, `la_preinit`,
  `la_symbind32` / `la_symbind64`. Unlike glibc: no `la_*_pltenter` / `la_*_pltexit`; `la_objopen` comes when all
  objects of an open are mapped, not one by one, and not for the loader itself; and thread-local variables of the
  library must not be used before `la_preinit`, as the program's thread-local storage does not exist yet.

### Signed libraries

- `loader_options::verifier` (`rtld/image_signature.hpp`): an `image_verifier` is given each file before anything of it
  is mapped, and refuses it or says how much of it is as it should be. A refused file fails the load with
  `error::security_violation`; the search does not go on in other directories.
- The loader brings no cryptography. `signed_by<Verifier>` checks a signature at the end of the file with a verifier of
  reloco's `signature.hpp`, which uses the crypto library you choose, or with one of your own. Without such a library,
  reloco's own code does it, which is **not meant for security**.
- What is loaded is what was checked: the file is read into memory once and loaded from there. This costs its pages for
  each process. Where files cannot change (a read-only file system, fs-verity), `verified_files_are_immutable` maps them
  as usual.
- To sign: `openssl pkeyutl -sign -rawin -inkey key.pem -in libx.so -out libx.sig`, then
  `scripts/append-signature.py libx.so libx.sig libx-signed.so`.
- Not covered: what the kernel mapped before the loader ran, and signed files under a wrong name or of an old version (a
  verifier gets the path, and can check more). `microlinker-ld.so` has no keys, so it does not use this.

### Loading and unloading

- Mapping a shared object through the backend, refusing objects whose `PT_GNU_STACK` asks for an executable
  stack (glibc 2.41's default).
- Library services (`can_provide_libraries`): a backend's service is asked first for every root and dependency
  name and hands over an open file and a handle; unknown names fall through to the path search. Handles are
  released when their objects are unmapped (unloading, a failed open, the loader's end), and a forked child tells
  the service which instances it now holds, by handle and name.
- Segments placed only by exact-address allocation and file mapping inside a reservation, created with their
  access (Haiku-style kernels), and named for the OS (`<file>_seg<N>rx`, Linux `[anon:...]`).
- Loading a `DT_NEEDED` tree breadth first through `DT_RPATH`, the library path, `DT_RUNPATH` and the system
  path, with `$ORIGIN`; rollback of everything a failed open added.
- One file under several names (symlinks, hard links, another search directory) is loaded once per namespace:
  objects remember the file they came from (`can_identify_files`, Linux device and inode), and opening another
  name for it reopens the loaded object. Kernel-mapped images get their identity from their path (the `ld.so`
  takes its own from the program's `PT_INTERP`).
- Image registration (`can_register_images`), as Haiku's runtime_loader does: every image the loader maps is
  registered right after mapping (path, soname, reservation, bias, dynamic section, entry, machine), before
  relocation, so faults in relocation, IFUNC resolvers or initializers are attributed to it. It is unregistered
  before it is unmapped (unloading, a failed open's rollback, the loader's end); a refusal fails the load. Images
  the kernel mapped are not registered again.
- Secure mode for programs more privileged than their invoker (`loader_options::secure`, or the backend's
  `os::can_query_security`, Linux `AT_SECURE`): the library path is ignored, and only absolute `DT_RPATH` /
  `DT_RUNPATH` entries without `$` count. The system path and library services still apply.
- The preload list (`try_preload`, the `LD_PRELOAD` role): names separated by colons or spaces, opened global and
  kept loaded, ahead of everything else in the base global scope. A name that cannot be loaded is reported and
  skipped; in secure mode paths are refused and bare names come only from the system path.
- Filters: a `DT_FILTER` object's definitions come from its filtees (a symbol they lack is undefined, and a
  missing filtee fails the load); a `DT_AUXILIARY` object prefers its filtees, falls back to its own definitions,
  and loads without them. Filtees are loaded with their filter and live as long as it does.
- Open counts and unloading. An object stays while it is open, `nodelete` (`DF_1_NODELETE`, `RTLD_NODELETE`), or
  reachable through `DT_NEEDED` or a symbol binding outside its dependencies (glibc's `l_reldeps`), found by a
  sweep that never allocates. Finalizers run before unloading, latest initialized first, and may open and close
  objects. Freed object slots are reused. `DF_1_NOOPEN` refuses `dlopen`.
- Initializers and finalizers: `DT_INIT` / `DT_INIT_ARRAY` with glibc's `(argc, argv, envp)`, dependencies first;
  `DT_FINI_ARRAY` / `DT_FINI` in reverse initialization order.
- RELRO `protect` mode, in memory and in the loader's own image views.
- RELRO `share` mode: after relocation an object's whole RELRO pages are replaced by a copy another process
  published under the same key (GNU build ID, load bias, the dependencies' load biases), or published for the
  next one. The backend replaces only pages whose contents match. The Linux backend keeps the copies as files in
  `/dev/shm` (`context_type::relro_directory`): written read-only, published atomically with `link`, and used only
  from regular files of the same user that nobody else may write. Off in secure mode.
- `DT_PREINIT_ARRAY`: `try_load_program` loads the executable and runs its preinit array before any initializer,
  its dependencies' included (`program()` names it afterwards).

### Relocations

- `RELATIVE`, `RELR`, the word relocation, `GLOB_DAT` and `JUMP_SLOT`, and the TLS relocations.
- `COPY`: the first definition after the executable, `min` of both sizes, as glibc. Tested on a PIE with a real
  `COPY` relocation.
- `IRELATIVE`, in a second pass after the object's other relocations. References to `STT_GNU_IFUNC` definitions,
  and lookups of them, bind to what the resolver returns; each exported IFUNC is resolved once at load and the
  result kept. Resolvers get glibc's arguments for each architecture, with `AT_HWCAP` / `AT_HWCAP2` from the
  backend (`os::can_query_cpu_features`), and on RISC-V `__riscv_hwprobe` (`cpu_features::riscv_hwprobe`; the
  Linux backend's makes the `riscv_hwprobe` system call).
- `DT_TEXTREL` / `DF_TEXTREL`: the read-only segments are made writable through the backend while the object is
  relocated and restored before RELRO, keeping execute access as FreeBSD's rtld does (a W^X backend refuses the
  object).

### Lazy binding

- `open_mode::lazy` / `MICROLINKER_OPEN_LAZY` (`RTLD_LAZY`), with `loader_options::allow_lazy` in the
  `LD_BIND_NOW` role. `DT_BIND_NOW` / `DF_1_NOW` objects, and objects whose lazy slots lie in RELRO, are bound
  immediately.
- Trampolines for x86-64, i386, AArch64 (BTI), Arm and RISC-V 64 that save only general registers (design
  point 12).
- First calls look symbols up without the loader lock, through `lookup_gate` (design point 13). An unresolvable
  call prints glibc's `symbol lookup error` line and exits with status 127.
- `dl_iterate_phdr` without the loader lock either: the callback may open and close objects, and what it was
  given stays mapped until the iteration ends. Tested with a callback that closes its own object and opens
  another, and with an initializer that waits for a thread that iterates.
- Tested on every built architecture with all argument registers, from an initializer, from eight threads while
  another object loads, with a binding that records a dependency, and with an undefined function that fails only
  when called.

### Symbol lookup

- GNU and SysV hash tables.
- The global scope with interposition, then the search lists of the groups an object was opened with
  (`RTLD_LOCAL`), the other way round with `RTLD_DEEPBIND`. `RTLD_GLOBAL` promotion, also of an object already
  loaded, and `DF_1_GLOBAL`.
- Local binding for hidden and protected symbols and `DF_SYMBOLIC`; weak undefined references.
- Symbol versioning (`DT_VERSYM` / `DT_VERDEF` / `DT_VERNEED`) with glibc's matching rules, `dlvsym`-style
  lookup, and the load-time check that every required version exists.
- Link-map namespaces (`dlmopen`), each with its own copies, global scope and debugger list in the
  `r_debug_extended` chain, up to the backend's limit.

### Thread-local storage

- Module ids, freed on unload and reused lowest first; each thread drops the old owner's block at its next DTV
  update.
- A static TLS area frozen at the first thread; per-thread TCB, DTV and blocks from the initialization images.
- `DTPMOD` / `DTPOFF` / `TPOFF` (and i386's `TLS_TPOFF32`), and `__tls_get_addr` (with i386's
  `___tls_get_addr`) with lazily allocated blocks for objects loaded later.
- A static TLS surplus (`loader_options::static_tls_surplus`, 1664 bytes, 64-byte aligned like glibc's): an
  object that needs static TLS (`DF_STATIC_TLS`) and loads once threads exist gets a block there, initialized in
  every thread the loader set up (a list threaded through the DTV headers) once the object is relocated.
- TLS descriptors for static and dynamic blocks on x86-64, i386, AArch64, Arm and RISC-V (64 and 32), REL ones
  included (Arm's `[argument][entry]` order, and GNU ld's lazy marker in its argument word). The dynamic
  descriptor packs module and offset into its argument word (16/48 bits, or 8/24 on 32-bit), so it allocates
  nothing.
- Through the libc interface, `dlsym` of a TLS symbol gives the calling thread's copy (allocating its block if
  needed), and `dl_iterate_phdr` reports the calling thread's block in `tls_data`.
- Tested on every built architecture by running the fixtures' TLS code on a `clone()`d thread that installs its
  thread pointer through the backend, including a check that the descriptor resolvers preserve registers. Clang
  has no Arm TLS descriptors, so the Arm build makes that fixture with GNU `arm-linux-gnueabihf-g++` when
  present. riscv32 is not built (see Known gaps), and no toolchain at hand emits `TLS_TPOFF32` (lld cannot link
  `@gottpoff`), so those two are untested.

### Live patching

`rtld::live_patcher` (`rtld/live_patch.hpp`) replaces a function while the program, or kernel, runs, without stopping
a thread or CPU. It needs only the backend, not the loader; the new function may come from a library just loaded.

```cpp
#include <microlinker/patchable.hpp>
#include <microlinker/rtld/live_patch.hpp>

MICROLINKER_PATCHABLE int checksum(const unsigned char *data, unsigned size);   // or -fpatchable-function-entry

rtld::live_patcher<os::linux_backend_tag> patcher(context);
patcher.replace(old_address, new_address);     // from now on, who calls the old one gets the new one
patcher.original(old_address);                 // the old function, also for the new one to call
patcher.restore(old_address);
```

- The compiler leaves room before the function for a jump to the new one, which costs 20 to 28 bytes for each, and a
  NOP at its beginning. Only that NOP changes while others may execute it, in one aligned write.
- Calls that are running go on in the old function. Several functions change one after the other.
- What was a replacement must stay loaded until no thread can be in it.
- Programs compiled by GCC for x86 call `prepare` for each such function before other threads can call it.
- Tested on x86-64, and on i686, armv7 (Arm and Thumb), aarch64 and riscv64 under qemu-user, which has no caches that
  could be out of date. The encodings for riscv32 are tested too.
- On Linux the code is writable for a moment (`mprotect`), which SELinux and similar policies may refuse; and the
  kernel needs `membarrier` with `SYNC_CORE` (4.16 and newer).

`rtld::patch_loader` (`rtld/patch_loader.hpp`) does that with a **bundle**: a shared library that says which functions
of which library it replaces, and for which build ID it was made.

```cpp
#include <microlinker/patch_bundle.hpp>       // in the bundle

static int (*checksum_before)(const unsigned char *, unsigned);
static int fixed_checksum(const unsigned char *data, unsigned size) { return size == 0 ? 0 : checksum_before(data, size); }
static reloco::array functions{microlinker::replace_function("checksum", fixed_checksum, &checksum_before)};
MICROLINKER_PATCH_BUNDLE("checksum-of-nothing", "libnet.so.1", "8f3ac0d21be4…", functions);
```

```cpp
rtld::patch_loader<os::linux_backend_tag> patches(loader, context);       // in the program
auto fix = patches.apply("/usr/lib/patches/checksum-of-nothing.so");      // checks everything, then replaces
patches.undo(*fix);
```

- Nothing changes unless the build ID matches and every function is there and patchable. Functions without a dynamic
  symbol are given by their link-time address (`replace_function_at`).
- Bundles for the same function stack, and are undone in reverse order. The patched library stays loaded meanwhile.
- There is no signature: apply only files that you trust.

### Public API and the libc contract

- In C++: `try_open` (with an optional opener, `dlopen`'s caller: its paths are searched for a bare name) /
  `try_close` / `try_lookup` / `try_lookup_in` / `try_lookup_next` / `try_find_object` / `for_each_phdr`, and
  through `state()`, `try_find_address`, `object`, `scope` and `last_error`.
- The `ld.so`'s own `dl*` exports (`MICROLINKER_1.1`, design point 14), with a per-thread `dlerror`.
- `microlinker_rtld_interface` (`<microlinker/rtld_abi.h>`), all through the one active loader
  (`loader::try_activate`):
  - `open` / `close` / `symbol` / `address` / `iterate_phdr` / `handle_namespace`, behind libc's `dlopen` /
    `dlmopen`, `dlclose`, `dlsym` / `dlvsym` (`RTLD_DEFAULT` in the caller's namespace, `RTLD_NEXT`, handles),
    `dladdr`, `dl_iterate_phdr` and `dlinfo(RTLD_DI_LMID)`;
  - `allocate_tls` (with `copy_from`), `free_tls`, and `thread_exit`, which frees the exiting thread's dynamic
    blocks;
  - the fork hooks, tested with a real `fork`;
  - `is_initial_namespace`, answered per object;
  - `open(NULL)` (`dlopen(NULL)`): the program, whose handle searches the global scope;
  - `getauxval` and `program_name`, from what the `ld.so` received at startup;
  - the rest of `dlinfo`: `handle_phdr` (`RTLD_DI_PHDR`, `RTLD_DI_TLS_MODID`, `RTLD_DI_TLS_DATA`), `origin`
    (`RTLD_DI_ORIGIN`) and `search_path` (`RTLD_DI_SERINFO` / `RTLD_DI_SERINFOSIZE`, the directories in search
    order with glibc's `LA_SER_*` flags, as secure mode and `$ORIGIN` leave them). In C++, through `state()`:
    `describe`, `origin`, `for_each_search_directory`;
  - `open_from`: `dlopen` and `dlmopen` on behalf of a caller (its namespace, its `DT_RPATH` / `DT_RUNPATH`),
    as glibc does.

### Infrastructure

- The ELF and dynamic-section parsers, validating untrusted input once (design point 7), fuzzed with the
  relocation engine (libFuzzer and sanitizers; a deterministic replay in ctest everywhere).
- The loader lock (threads, signals, fork), the backend-fed allocator, and the freestanding runtime.
- The debugger rendezvous, static TLS layout, logging and fatal-error handling.

## Roadmap

- Lazy binding: riscv32; readers that are safe in signal handlers (design point 13).

### Known gaps

- Run directly or through binfmt_misc, the program's `$ORIGIN` comes from the path it was named by, and
  binfmt_misc's `P` flag (an extra original `argv[0]`) is not told apart from a real argument, as with glibc.
- The `ld.so` does not adopt the vDSO yet; libc finds it through `AT_SYSINFO_EHDR` itself.
- riscv32 is not built or tested: there is no glibc cross root for it. A freestanding riscv32 test setup (for
  example picolibc headers) is still to do.
- glibc's i386 system call stubs call through the TCB's `sysinfo` word (`%gs:0x10`). The loader's own calls do
  not (raw `int $0x80`), but glibc code running on a thread whose TCB the loader allocated needs that word filled
  in by libc (the TLS tests copy it).

## License

BSD 2-Clause; see [LICENSE](LICENSE).

Vendored code keeps its own licence: `third_party/freebsd` (BSD-2-Clause, BSD-3-Clause, MIT, ISC; no
advertising-clause files) and `third_party/llvm-project` (Apache-2.0 WITH LLVM-exception). Each directory has a
README listing the upstream commit, the files and their licences. Binary distributions of the loader must
reproduce the FreeBSD notices; the LLVM exception waives that for compiler-rt.
