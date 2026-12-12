// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// GNU indirect functions: ifunc_value is an exported STT_GNU_IFUNC symbol; local_value is a hidden one, which the
// linker turns into an IRELATIVE relocation. The resolver records its calls and first argument (the hwcap word
// on Arm, AArch64 and RISC-V) in hidden data, reached PC-relatively: a resolver must not rely on relocations.

extern "C" {

using int_function = int (*)();

__attribute__((visibility("hidden"))) int resolver_calls = 0;
__attribute__((visibility("hidden"))) unsigned long resolver_argument = 0;

static int answer() { return 42; }

__attribute__((visibility("hidden"))) void *resolver_probe = nullptr;

#if defined(__riscv)
int_function ifunc_pick(unsigned long hwcap, void *probe, void *) {
  resolver_probe = probe; // __riscv_hwprobe
#else
int_function ifunc_pick(unsigned long hwcap) {
#endif
  ++resolver_calls;
  resolver_argument = hwcap;
  return &answer;
}

int ifunc_value() __attribute__((ifunc("ifunc_pick")));
__attribute__((visibility("hidden"))) int local_value() __attribute__((ifunc("ifunc_pick")));

int ifunc_call_local() { return local_value(); }
int ifunc_resolver_calls() { return resolver_calls; }
unsigned long ifunc_resolver_argument() { return resolver_argument; }
void *ifunc_resolver_probe() { return resolver_probe; }

} // extern "C"
