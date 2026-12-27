// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// GNU indirect functions: ifunc_value is an exported STT_GNU_IFUNC symbol; local_value is a hidden one, which the
// linker turns into an IRELATIVE relocation. The resolver records its calls and first argument (the hwcap word
// on Arm, AArch64 and RISC-V) in hidden data, reached PC-relatively: a resolver must not rely on relocations.

#include "fixture.hpp"

extern "C" {

using int_function = int (*)();

FIXTURE_SYMBOL __attribute__((visibility("hidden"))) int resolver_calls = 0;
FIXTURE_SYMBOL __attribute__((visibility("hidden"))) unsigned long resolver_argument = 0;

static int answer() { return 42; }

FIXTURE_SYMBOL __attribute__((visibility("hidden"))) void *resolver_probe = nullptr;

#if defined(__riscv)
FIXTURE_SYMBOL int_function ifunc_pick(unsigned long hwcap, void *probe RELOCO_REQUIRE_STATIC, void *) {
  RELOCO_UNSAFE("one thread at a time uses the fixture") { resolver_probe = probe; } // __riscv_hwprobe
#else
FIXTURE_SYMBOL int_function ifunc_pick(unsigned long hwcap) {
#endif
  RELOCO_UNSAFE("one thread at a time uses the fixture") {
    ++resolver_calls;
    resolver_argument = hwcap;
  }
  return &answer;
}

FIXTURE_SYMBOL int ifunc_value() __attribute__((ifunc("ifunc_pick")));
FIXTURE_SYMBOL __attribute__((visibility("hidden"))) int local_value() __attribute__((ifunc("ifunc_pick")));

FIXTURE_SYMBOL int ifunc_call_local() { return local_value(); }
FIXTURE_SYMBOL int ifunc_resolver_calls() {
  RELOCO_UNSAFE("one thread at a time uses the fixture") { return resolver_calls; }
}
FIXTURE_SYMBOL unsigned long ifunc_resolver_argument() {
  RELOCO_UNSAFE("one thread at a time uses the fixture") { return resolver_argument; }
}
FIXTURE_SYMBOL void *ifunc_resolver_probe() {
  RELOCO_UNSAFE("one thread at a time uses the fixture") { return resolver_probe; }
}

} // extern "C"
