/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/**
 * @file rtld_abi.h
 * @brief DRAFT: the C ABI between microlinker and a C library (README design point 14).
 *
 * A libc ported to microlinker calls `microlinker_rtld_interface()` once at startup and keeps the returned table.
 * Everything else it needs from the loader goes through that table, or through the standard names the ABI
 * requires the loader to export (`__tls_get_addr`, `dlopen`, `dlsym`, `dlclose`, `dladdr`, `dlinfo`, `dlmopen`,
 * `dl_iterate_phdr`). Nothing goes the other way except `rtld_fini`, which the loader passes to the program's entry
 * point in the ABI register, for libc's `exit` to call.
 *
 * Versioning: `MICROLINKER_RTLD_ABI_VERSION` is the table layout this header describes. The loader returns a
 * table for any version it supports, or NULL. New members are only ever appended. A libc reads a member only when
 * `size` shows the loader's table is long enough to contain it (`MICROLINKER_RTLD_HAS(ops, member)`), so a libc
 * built against an older header keeps working with a newer loader, and the other way round.
 *
 * Signal safety: members marked AS-safe may be called from a signal handler. The others take the loader lock.
 *
 * This header is plain C so that any libc can include it; it depends only on <stddef.h> and <stdint.h>.
 *
 * Status: draft. The layout may still change until the first release. The loader implements the thread and fork
 * members and `is_initial_namespace`; `getauxval` and `program_name` are not offered yet (`size` ends before them).
 */

#ifndef MICROLINKER_RTLD_ABI_H
#define MICROLINKER_RTLD_ABI_H

#include <stddef.h>
#include <stdint.h>

/* NOLINTBEGIN(reloco-*): a C ABI shared with libc. Raw pointers and function pointers are the contract. */

#ifdef __cplusplus
extern "C" {
#endif

/** Table layout described by this header. */
#define MICROLINKER_RTLD_ABI_VERSION 1u

/** True when the loader's table `ops` is long enough to contain `member`. */
#define MICROLINKER_RTLD_HAS(ops, member)                                                                              \
  ((ops) != NULL && (ops)->size >= offsetof(struct microlinker_rtld_ops, member) + sizeof((ops)->member))

/** Services the loader offers to the C library. */
struct microlinker_rtld_ops {
  /** Version of the layout the loader filled in. */
  uint32_t version;
  /** Size in bytes of the loader's table; see `MICROLINKER_RTLD_HAS`. */
  uint32_t size;

  /* --- Threads ------------------------------------------------------------------------------------------- */

  /**
   * Allocates the static TLS blocks and the thread control block for a new thread.
   *
   * `tcb_size` and `tcb_align` describe the libc's thread structure, which begins with (variant I) or ends at
   * (variant II) the ABI-defined TCB. The loader places it according to the architecture's TLS variant,
   * initializes every static TLS block from its image and sets up the DTV. The return value is the thread
   * pointer to install for the new thread (for example through `clone`'s TLS argument), or NULL if memory is
   * exhausted.
   *
   * `copy_from` may name an existing thread pointer whose libc thread structure is copied into the new one, or be
   * NULL.
   */
  void *(*allocate_tls)(void *copy_from, size_t tcb_size, size_t tcb_align);

  /** Frees what `allocate_tls` returned, once the thread has exited and nothing runs on its stack any more. */
  void (*free_tls)(void *thread_pointer, size_t tcb_size, size_t tcb_align);

  /**
   * Called by the exiting thread itself, after its TLS destructors have run. Releases the dynamic TLS blocks of
   * modules loaded with `dlopen`.
   */
  void (*thread_exit)(void);

  /* --- fork ---------------------------------------------------------------------------------------------- */

  /** Called by libc's `fork` just before the system call: the loader takes its lock. */
  void (*fork_prepare)(void);
  /** Called in the parent after the system call, whether it succeeded or not. */
  void (*fork_parent)(void);
  /** Called in the child after the system call: the loader reinitializes its lock for the child's only thread. */
  void (*fork_child)(void);

  /* --- Process facts ------------------------------------------------------------------------------------- */

  /**
   * Whether the object containing `address` (any address inside the calling libc) belongs to the initial
   * namespace. With link-map namespaces a process may hold several libc instances; only the initial one owns
   * process-wide state: the program break, `environ`, the main thread, and running `atexit` handlers at exit.
   * AS-safe.
   */
  int (*is_initial_namespace)(const void *address);

  /**
   * The auxiliary-vector entry `type`, as the loader received it at startup. Stores 1 in `*found` when the entry
   * exists, otherwise 0, and returns its value or 0. `found` may be NULL. AS-safe.
   */
  uintptr_t (*getauxval)(uintptr_t type, int *found);

  /** The program's name as the loader resolved it (`AT_EXECFN` or `argv[0]`), NUL-terminated. AS-safe. */
  const char *(*program_name)(void);
};

/**
 * The loader's services, in the layout of `version` (normally `MICROLINKER_RTLD_ABI_VERSION`), or NULL if this
 * loader does not support that version. The table is immutable and lives as long as the process. AS-safe.
 */
const struct microlinker_rtld_ops *microlinker_rtld_interface(uint32_t version);

#ifdef __cplusplus
} /* extern "C" */
#endif

/* NOLINTEND(reloco-*) */

#endif /* MICROLINKER_RTLD_ABI_H */
