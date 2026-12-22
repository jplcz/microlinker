// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/rtld/ifunc.hpp>

#include <bit>

namespace microlinker::rtld {

#if defined(__aarch64__)
namespace {

/// glibc's `__ifunc_arg_t`: `size` first, so a resolver knows which fields exist.
struct ifunc_arg {
  unsigned long size = sizeof(ifunc_arg);
  unsigned long hwcap = 0;
  unsigned long hwcap2 = 0;
};

/// Set in the first argument when the second is an `__ifunc_arg_t`.
inline constexpr unsigned long ifunc_arg_hwcap = 1UL << 62U;

} // namespace
#endif

unsigned long call_ifunc_resolver(unsigned long resolver, const os::cpu_features &cpu) noexcept {
  RELOCO_UNSAFE("Running the resolver is what binding to an IFUNC symbol means: its address comes from the relocated image.") {
  #if defined(__x86_64__) || defined(__i386__)
    static_cast<void>(cpu);
    return std::bit_cast<unsigned long (*)()>(resolver)();
  #elif defined(__aarch64__)
    const ifunc_arg argument{.hwcap = cpu.hwcap, .hwcap2 = cpu.hwcap2};
    return std::bit_cast<unsigned long (*)(unsigned long, const ifunc_arg *)>(resolver)(cpu.hwcap | ifunc_arg_hwcap,
                                                                                         &argument);
  #elif defined(__arm__)
    return std::bit_cast<unsigned long (*)(unsigned long)>(resolver)(cpu.hwcap);
  #elif defined(__riscv)
    // glibc's riscv resolvers: (hwcap, __riscv_hwprobe, unused).
    return std::bit_cast<unsigned long (*)(unsigned long, void *, void *)>(resolver)(
        cpu.hwcap, std::bit_cast<void *>(cpu.riscv_hwprobe), nullptr);
  #else
  #error "call_ifunc_resolver: unsupported architecture"
  #endif
  }
}

} // namespace microlinker::rtld
