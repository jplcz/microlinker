/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/**
 * @file audit_abi.h
 * @brief What a library named in `LD_AUDIT` exports for `microlinker-ld.so`: glibc's `rtld-audit(7)` interface.
 *
 * For audit libraries that cannot include glibc's `<link.h>`: the values and prototypes are the same. Only `la_version`
 * is required; the library exports the others it wants, with C linkage. `struct link_map` begins with `l_addr`,
 * `l_name` (NUL-terminated) and `l_ld`, as everywhere.
 *
 * Not called: `la_*_gnu_pltenter` and `la_*_gnu_pltexit`. Calls through the PLT are not intercepted; bind a function to
 * one of your own with `la_symbind64` / `la_symbind32` instead.
 *
 * This header is plain C.
 */

#ifndef MICROLINKER_AUDIT_ABI_H
#define MICROLINKER_AUDIT_ABI_H

#include <stdint.h>

/* NOLINTBEGIN(reloco-*): a C ABI. Raw pointers are the contract. */

#ifdef __cplusplus
extern "C" {
#endif

/** The version of the interface: `la_version` is passed this, and returns the one it wants (1 or 2), or 0 for none. */
#define MICROLINKER_LAV_CURRENT 2u

/** `la_objsearch`: where the name comes from. */
#define MICROLINKER_LA_SER_ORIG 0x01u    /* as it was asked for */
#define MICROLINKER_LA_SER_LIBPATH 0x02u /* LD_LIBRARY_PATH */
#define MICROLINKER_LA_SER_RUNPATH 0x04u /* DT_RPATH or DT_RUNPATH */
#define MICROLINKER_LA_SER_DEFAULT 0x40u /* a system directory */

/** `la_activity`. */
#define MICROLINKER_LA_ACT_CONSISTENT 0u
#define MICROLINKER_LA_ACT_ADD 1u
#define MICROLINKER_LA_ACT_DELETE 2u

/** `la_objopen` returns which bindings to hear about: to this object, from this object. */
#define MICROLINKER_LA_FLG_BINDTO 0x01u
#define MICROLINKER_LA_FLG_BINDFROM 0x02u

/** `*flags` of `la_symbind64` / `la_symbind32`. */
#define MICROLINKER_LA_SYMB_DLSYM 0x08u    /* looked up with dlsym */
#define MICROLINKER_LA_SYMB_ALTVALUE 0x10u /* another audit library changed the address */

#ifdef __cplusplus
}
#endif

/* NOLINTEND(reloco-*) */

#endif /* MICROLINKER_AUDIT_ABI_H */
