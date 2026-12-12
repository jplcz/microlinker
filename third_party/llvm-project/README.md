<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# compiler-rt builtins

The integer compiler support routines the loader may need: functions GCC and Clang call instead of inlining an
operation. Examples are `__popcountdi2` where the CPU has no population count instruction, 64-bit division on
32-bit targets, and the ARM EABI `__aeabi_*` helpers. The loader links these from here instead of libgcc or the
toolchain's compiler-rt, so its build is self-contained and identical across toolchains.

Upstream: llvm-project, `compiler-rt/lib/builtins`. Files are copied byte for
byte, keeping their upstream paths. Do not edit them here. `cmake/MicrolinkerRuntime.cmake`
(`jplcz_microlinker_builtins_sources`) lists what is built for each architecture.

## What is included

- Generic C, every architecture: population count, leading and trailing zeros, find-first-set, byte swap, 64- and
  128-bit shifts, multiplication, multiplication with overflow, division and modulo, and comparison and negation
  (`*si2`, `*di3`, `*ti3`, ...). The 128-bit routines compile to nothing on 32-bit targets.
- ARM: `arm/aeabi_{i,ui,l,ul}divmod.S` and `arm/aeabi_mem{cpy,move,set,cmp}.S`. The remaining EABI names
  (`__aeabi_idiv`, `__aeabi_llsl`, `__aeabi_lmul`, ...) are aliases defined in the generic C files.
- `int_util.c`, whose freestanding abort path is `__builtin_trap()`.

## What is deliberately left out

- **Floating point** (`*sf*`, `*df*`, `*tf*`, `*xf*`, conversions, `fp_mode.c`): the loader is built without FP or
  vector registers and has no floating-point code.
- **Architecture-specific assembly** other than the ARM EABI entry points: the generic C versions are enough for
  the loader's few calls, and they keep the no-SIMD property easy to check.
- **Atomics libcalls** (`__sync_*`, `atomic.c`): every supported target has native atomics at the ISA levels the
  loader supports.

## Licence

Apache License v2.0 with LLVM Exceptions (`compiler-rt/LICENSE.TXT`). The LLVM exception waives the attribution
requirement for binaries produced by compiling these sources, so the loader image carries no obligation from them.
Source redistributions keep `LICENSE.TXT`.
