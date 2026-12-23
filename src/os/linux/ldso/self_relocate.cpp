// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The loader relocating itself, the first thing its entry point does. Until it returns, no code may read a
// pointer stored in the loader's data: only PC-relative addresses and calls are usable. Hence a plain loop over
// the relocation tables, no jump tables (the build passes -fno-jump-tables), no calls but to hidden functions.
//
// The loader has no constructors or destructors either: its globals are constant-initialized, because loader
// code runs (and reads them) long before anything could run an initializer, and the loader outlives every
// finalizer. A DT_INIT / DT_INIT_ARRAY / DT_FINI / DT_FINI_ARRAY / DT_PREINIT_ARRAY entry is a build error too.
//
// The loader is linked with -Bsymbolic and every symbol it defines is hidden or bound locally, so its only
// relocations are relative ones (RELA, REL or RELR). Anything else is a build error the loader reports by
// exiting, as it cannot print yet.

#include "self_relocate.hpp"

#include <microlinker/arch/arch.hpp>
#include <microlinker/arch/host.hpp>
#include <microlinker/elf/constants.hpp>

#include <cstddef>
#include <cstdint>

// Linker-defined: the loader's dynamic section and ELF header, reached PC-relative (hidden), so their addresses
// are run-time addresses before any relocation.
extern "C" __attribute__((visibility("hidden"))) const unsigned long _DYNAMIC[];  // NOLINT(reloco-*)
extern "C" __attribute__((visibility("hidden"))) const char __ehdr_start;        // NOLINT(reloco-*)

namespace microlinker::ldso {

namespace {


constexpr unsigned long relative_type = arch::arch_traits<arch::host_arch>::relocations.relative;

/// The relocation type of an `r_info` word.
[[nodiscard]] constexpr unsigned long type_of(unsigned long info) noexcept {
  return sizeof(unsigned long) == 8U ? (info & 0xffffffffUL) : (info & 0xffUL);
}

[[noreturn]] void give_up() noexcept { __builtin_trap(); }

} // namespace

unsigned long self_relocate() noexcept {
  RELOCO_UNSAFE("this function's contract; _DYNAMIC and the relocation tables are the loader's own, as the "
                "linker wrote them: every word they name lies in the loader's writable image") {
    const auto base = reinterpret_cast<unsigned long>(&__ehdr_start); // linked at 0
    unsigned long rela = 0;
    unsigned long rela_size = 0;
    unsigned long rel = 0;
    unsigned long rel_size = 0;
    unsigned long relr = 0;
    unsigned long relr_size = 0;
    for (const unsigned long *entry = _DYNAMIC; entry[0] != 0U; entry += 2) {
      const unsigned long tag = entry[0];
      const unsigned long value = entry[1];
      if (tag == static_cast<unsigned long>(elf::dt_rela)) {
        rela = value;
      } else if (tag == static_cast<unsigned long>(elf::dt_relasz)) {
        rela_size = value;
      } else if (tag == static_cast<unsigned long>(elf::dt_rel)) {
        rel = value;
      } else if (tag == static_cast<unsigned long>(elf::dt_relsz)) {
        rel_size = value;
      } else if (tag == static_cast<unsigned long>(elf::dt_relr)) {
        relr = value;
      } else if (tag == static_cast<unsigned long>(elf::dt_relrsz)) {
        relr_size = value;
      } else if (tag == static_cast<unsigned long>(elf::dt_jmprel) ||
                 tag == static_cast<unsigned long>(elf::dt_textrel)) {
        give_up(); // PLT slots or text relocations: the loader was not linked as it must be
      } else if (tag == static_cast<unsigned long>(elf::dt_init) || tag == static_cast<unsigned long>(elf::dt_fini) ||
                 tag == static_cast<unsigned long>(elf::dt_init_array) ||
                 tag == static_cast<unsigned long>(elf::dt_fini_array) ||
                 tag == static_cast<unsigned long>(elf::dt_preinit_array)) {
        give_up(); // constructors or destructors: nothing would run them in time (every global must be constinit)
      }
    }
    constexpr unsigned long word = sizeof(unsigned long);
    for (unsigned long at = 0; at + (3U * word) <= rela_size; at += 3U * word) {
      const auto *const record = reinterpret_cast<const unsigned long *>(base + rela + at);
      if (type_of(record[1]) != relative_type) {
        give_up();
      }
      *reinterpret_cast<unsigned long *>(base + record[0]) = base + record[2];
    }
    for (unsigned long at = 0; at + (2U * word) <= rel_size; at += 2U * word) {
      const auto *const record = reinterpret_cast<const unsigned long *>(base + rel + at);
      if (type_of(record[1]) != relative_type) {
        give_up();
      }
      *reinterpret_cast<unsigned long *>(base + record[0]) += base;
    }
    // RELR: an address entry relocates one word and sets where the next bitmap starts; a bitmap entry (low bit
    // set) relocates the words its other bits select.
    unsigned long *where = nullptr;
    for (unsigned long at = 0; at + word <= relr_size; at += word) {
      const unsigned long entry = *reinterpret_cast<const unsigned long *>(base + relr + at);
      if ((entry & 1U) == 0U) {
        where = reinterpret_cast<unsigned long *>(base + entry);
        *where += base;
        ++where;
      } else {
        unsigned long bits = entry >> 1U;
        for (unsigned long index = 0; bits != 0U; ++index, bits >>= 1U) {
          if ((bits & 1U) != 0U) {
            where[index] += base;
          }
        }
        where += (8U * word) - 1U;
      }
    }
    return base;
  }
}


} // namespace microlinker::ldso
