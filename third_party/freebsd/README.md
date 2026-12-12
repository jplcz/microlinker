<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# FreeBSD libc string routines

String functions for the loader runtime (`jplcz_microlinker_runtime`). It needs `memcpy`, `memmove`, `memset` and
`memcmp`, which compilers emit calls to even in freestanding code. It also needs the C string functions its C ABI
entry points use (`strlen`, `strcmp`, `strchr`, `strlcpy`, ...). It cannot take any of them from the libc it loads
(README design point 2).

Upstream: FreeBSD `src`, commit `d34baf1b5ca0` (2026-11-23). Files are copied byte for byte, keeping their
upstream paths and licence notices. Do not edit them here.

They compile against the target's own C headers, which are a build requirement anyway (nothing from the target's
libc is linked). `compat/` supplies only the FreeBSD-specific names other libcs lack:

- `<machine/asm.h>` (`ENTRY`/`END`, with hidden symbols; it also hides the weak alias the build names in
  `MICROLINKER_HIDDEN_ALIAS`, for upstream files that define one outside `ENTRY`);
- `<sys/limits.h>` (`LONG_BIT`);
- `freebsd_compat.h`, force-included into the C files: `__weak_reference`, `LONG_BIT`, and `<stdint.h>` for
  `uintptr_t`, which FreeBSD's `<sys/types.h>` provides.

## What is used where

Functions: `memcpy`, `memmove`, `memset`, `memcmp`, `memchr`, `strlen`, `strnlen`, `strcmp`, `strncmp`, `strchr`,
`strchrnul`, `strrchr`, `strlcpy`, `strlcat`, `strspn`, `strcspn`. Each is the generic C version from
`lib/libc/string` (word-at-a-time where upstream does that), except where scalar assembly replaces it:

| Architecture | Scalar assembly used |
|---|---|
| x86-64 | `amd64/string/memcpy.S`, `memmove.S` (`rep movsq`), `memset.S` |
| x86 | `i386/string/memcpy.S`, `memmove.S` (via `bcopy.S`, `rep movsl`) |
| riscv64 | `riscv/string/memcpy.S`, `memset.S`, `memchr.S`, `strlen.S`, `strchrnul.S`, `strrchr.S` (RV64 with the M extension) |
| arm, aarch64, riscv32 | none |

## What is deliberately left out

- **SIMD versions** (amd64 `memcmp.S`, `memchr.S`, `strlen.S`, `strcmp.S`, ... with their baseline/x86-64-v2
  dispatch; every aarch64 routine, which comes from Arm optimized-routines and uses Advanced SIMD): the loader does not use vector or FP registers, so lazy-binding trampolines never have to save
  them, and loader code is safe to run where the FPU is off.
- **ifunc resolvers** (aarch64 `*_resolver.c`, amd64 `ARCHFUNCS`): the routines must work before the loader has
  relocated itself, when no IRELATIVE relocation can have run yet.
- **riscv `strnlen.S`** (upstream commit `5a52f0704435`): its unrolled loop loads the next word before checking the
  current one for the terminator. When the NUL ends in the last word of a page, the extra load touches the next
  page, which may be unmapped, so `strnlen(s, SIZE_MAX)` on a valid string can fault. The generic C version is used
  instead. `tests/test_runtime.cpp` (`StringLengthNeverReadsPastTheTerminatorsPage`) catches this under
  qemu-riscv64. This is worth reporting upstream.
- **Files under the four-clause (advertising) BSD licence**: arm `memcpy.S`, `memmove.S`, `memset.S`, `memcmp.S`
  (Wasabi Systems / NetBSD Foundation), and i386 `memset.S`, `memcmp.S`, `strcmp.S`, `strncmp.S`, `strchr.S`,
  `strrchr.S`. Their advertising
  clause does not fit a BSD-2-Clause project; the generic C versions take their place.

## Licences

| Files | Licence |
|---|---|
| `lib/libc/string/{bcopy,memset,memcmp,strcmp,strncmp,strrchr}.c`, `lib/libc/i386/string/bcopy.S` | BSD-3-Clause, The Regents of the University of California |
| `lib/libc/string/{strlen,strnlen,strspn,strcspn}.c` | BSD-2-Clause |
| `lib/libc/string/{memchr,strchr,strchrnul}.c` | MIT |
| `lib/libc/string/{strlcpy,strlcat}.c` | ISC, Todd C. Miller |
| `lib/libc/amd64/string/memmove.S`, `memset.S` | BSD-2-Clause, The FreeBSD Foundation |
| `lib/libc/riscv/string/*.S` | BSD-2-Clause, Strahinja Stanisic |
| one-line wrappers (`memcpy.c`, `memmove.c`, `amd64/memcpy.S`, `i386/memcpy.S`, `i386/memmove.S`) | as the file they include |

Binary redistributions of the loader must reproduce these notices along with microlinker's own `LICENSE`.
