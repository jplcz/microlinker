// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// An audit library (LD_AUDIT) for ldso_program: it binds the program's ldso_dep_value to a function of its own, which
// returns 77 if the loader called everything it should have before, and else what is missing.

#include "fixture.hpp"

#include <microlinker/audit_abi.h>

#include <stddef.h>
#include <stdint.h>

struct link_map {
  uintptr_t l_addr;
  char *l_name;
  void *l_ld;
};

namespace {

enum : unsigned { version = 1, search = 2, adding = 4, program = 8, dependency = 16, consistent = 32, preinit = 64 };
unsigned seen = 0;
constexpr unsigned everything = 127;
constexpr uintptr_t program_cookie = 1234;

bool has(const char *text, const char *part) {
  RELOCO_UNSAFE("both strings end in NUL, and nothing is read past it") {
    for (; *text != '\0'; ++text) {
      size_t index = 0;
      while (part[index] != '\0' && text[index] == part[index]) {
        ++index;
      }
      if (part[index] == '\0') {
        return true;
      }
    }
    return false;
  }
}

int replacement() {
  RELOCO_UNSAFE("the program has one thread") { return seen == everything ? 77 : static_cast<int>(seen); }
}

} // namespace

extern "C" {

[[noreturn]] __attribute__((visibility("hidden"))) FIXTURE_SYMBOL void __stack_chk_fail() { __builtin_trap(); }

FIXTURE_SYMBOL unsigned la_version(unsigned offered) {
  RELOCO_UNSAFE("the program has one thread") { seen |= version; }
  return offered >= 1 ? 1U : 0U;
}

FIXTURE_SYMBOL const char *la_objsearch(const char *name RELOCO_LIFETIMEBOUND, uintptr_t *cookie, unsigned flag) {
  RELOCO_UNSAFE("the loader passes the program's cookie, which la_objopen set") {
    char copy[16] = {}; // an array, for the stack protector
    for (size_t index = 0; index + 1 < sizeof copy && name[index] != '\0'; ++index) {
      copy[index] = name[index];
    }
    // The program needs ldso_dep; it is opened after its dependencies were found, so there is no cookie yet.
    if (flag == MICROLINKER_LA_SER_ORIG && has(name, "ldso_dep") && *cookie == 0 && copy[0] == name[0]) {
      seen |= search;
    }
    return name;
  }
}

FIXTURE_SYMBOL void la_activity(uintptr_t *cookie, unsigned flag) {
  RELOCO_UNSAFE("the loader passes the program's cookie, or that of no object") {
    if (flag == MICROLINKER_LA_ACT_ADD) {
      seen |= adding;
    } else if (flag == MICROLINKER_LA_ACT_CONSISTENT && *cookie == program_cookie) {
      seen |= consistent;
    }
  }
}

FIXTURE_SYMBOL unsigned la_objopen(link_map *map, long lmid, uintptr_t *cookie) {
  RELOCO_UNSAFE("the loader passes a loaded object's link map and its cookie") {
    if (lmid == 0 && has(map->l_name, "ldso_program")) {
      seen |= program;
      *cookie = program_cookie;
    } else if (has(map->l_name, "ldso_dep") && *cookie == reinterpret_cast<uintptr_t>(map)) {
      seen |= dependency;
    }
    return MICROLINKER_LA_FLG_BINDTO | MICROLINKER_LA_FLG_BINDFROM;
  }
}

FIXTURE_SYMBOL void la_preinit(uintptr_t *cookie) {
  RELOCO_UNSAFE("the loader passes the program's cookie") {
    if (*cookie == program_cookie) {
      seen |= preinit;
    }
  }
}

// Elf32_Sym and Elf64_Sym: st_value is the second word, or the second eight bytes.
FIXTURE_SYMBOL uintptr_t la_symbind64(const uintptr_t *sym, unsigned ndx, uintptr_t *refcook, uintptr_t *defcook,
                                      unsigned *flags, const char *name) {
  RELOCO_UNSAFE("the loader passes a symbol, two objects' cookies and a NUL-terminated name") {
    static_cast<void>(ndx);
    static_cast<void>(defcook);
    if (*refcook == program_cookie && (*flags & MICROLINKER_LA_SYMB_DLSYM) == 0U && has(name, "ldso_dep_value")) {
      return reinterpret_cast<uintptr_t>(&replacement);
    }
    return sym[1];
  }
}
FIXTURE_SYMBOL uintptr_t la_symbind32(const uintptr_t *sym, unsigned ndx, uintptr_t *refcook, uintptr_t *defcook,
                                      unsigned *flags, const char *name) {
  RELOCO_UNSAFE("as la_symbind64") { return la_symbind64(sym, ndx, refcook, defcook, flags, name); }
}

} // extern "C"
