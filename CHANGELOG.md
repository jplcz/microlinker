# Changelog

## Unreleased

## v0.2.0

Needs reloco 0.15.0, microfmt 0.11.0 and structo 0.12.0 or newer.

- `rtld/live_patch.hpp` and `patchable.hpp`: replace functions while the program or kernel runs, without stopping any CPU.
- `rtld/patch_loader.hpp` and `patch_bundle.hpp`: live patches from a shared library, with a check of the build ID, and
  undo.
- Saved symbol bindings (`rtld/binding_cache.hpp`, `os::can_cache_bindings`): programs start faster the next time.
  `microlinker-ld.so` keeps them in `MICROLINKER_BINDINGS_DIR`.
- `rtld/audit.hpp`: a tool watches what is loaded and bound, and may change it. `microlinker-ld.so` runs the libraries of
  `LD_AUDIT` (`audit_abi.h`, as glibc's `rtld-audit(7)`).
- `rtld/image_signature.hpp`: load only libraries with a valid signature, checked by the crypto library of your choice.
  `scripts/append-signature.py` puts a signature behind a library.

## v0.1.2

- Looking up a symbol in a damaged library with a `DT_HASH` table could take minutes: its chains may be endless loops.

## v0.1.1

- Needs reloco 0.12.0, microfmt 0.10.0 and structo 0.9.0 or newer.
- `rtld/loader.hpp`: a lifetime hint for mapped images that the loader keeps.

## v0.1.0

First release: a dynamic ELF loader (the `ld.so` role) for homebrew and RTOS kernels and for Linux, on reloco, microfmt
and structo. Needs reloco 0.11.0, microfmt 0.9.0 and structo 0.8.0 or newer, and GCC or Clang with C++20.

- Architectures: x86-64, i686, aarch64, armv7 and riscv64.
- Loading: dependency trees with search paths, symbol versions, lazy binding, IFUNCs, copy relocations, text
  relocations, link-map namespaces, initializers and finalizers in order.
- TLS: static and dynamic, with TLS descriptors.
- RELRO: protected, or shared between processes.
- `microlinker-ld.so` starts Linux programs as their interpreter or when run directly. It serves programs without libc,
  or with a libc ported to its interface (`microlinker/rtld_abi.h`); it does not run glibc or musl binaries.
- Porting: one `os_backend_traits` specialization, checked by concepts. No libc and no POSIX is assumed.
- The loader is safe to use from several threads and across `fork`. Its parsers are fuzzed, and the code is checked with
  reloco-tidy.
