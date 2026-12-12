/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/**
 * @file rtld_abi.h
 * @brief The C ABI between microlinker and a C library (README design point 14).
 *
 * A libc ported to microlinker calls `microlinker_rtld_interface()` once at startup and keeps the returned table.
 * Everything else it needs from the loader goes through that table, or through the names the psABI requires the
 * loader to export (`__tls_get_addr`). libc implements `dlopen`, `dlsym`, `dlvsym`, `dlclose`, `dlerror`,
 * `dladdr` and `dl_iterate_phdr` itself on top of the table's dynamic-loading members, as glibc 2.34 and later do:
 * it owns `dlerror`'s per-thread state and its own `RTLD_*` values. (microlinker-ld.so also exports the `dl*`
 * functions itself, symbol version `MICROLINKER_1.1`, for programs and libcs that bind to those instead: built on
 * this table, with glibc's `<dlfcn.h>` values.) Nothing goes the other way except
 * `rtld_fini`, which the loader passes to the program's entry point in the ABI register, for libc's `exit` to
 * call.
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
 * Stability: version 1 is frozen. Its members, their order and their meaning do not change; later members are
 * appended, and `MICROLINKER_RTLD_HAS` tells a libc whether the loader it runs on has them. The exported names
 * carry the symbol version `MICROLINKER_1.0` (microlinker-ld.so); a later export gets a new version node.
 *
 * The loader implements every member. `getauxval` and `program_name` answer once a loader started the process
 * (the `ld.so` entry point), and report nothing (0, "") when the loader is a library inside an already running
 * program. At the program's entry the loader passes `rtld_fini` (in the psABI's register: `%rdx`, `%edx`, `x0`,
 * `r0`, `a0`); libc's `exit` calls it after its own `atexit` handlers to run the loaded objects' finalizers,
 * latest initialized first, each at most once.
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

/** Size of an error buffer that never truncates: the loader's messages are at most
 *  `MICROLINKER_RTLD_ERROR_SIZE - 1` bytes. A libc keeps one per thread for `dlerror`. */
#define MICROLINKER_RTLD_ERROR_SIZE 257u

/** `search_path` sources, with the values of glibc's `LA_SER_*` flags (`Dl_serpath::dls_flags`). */
#define MICROLINKER_SEARCH_LIBPATH 0x02u /* LA_SER_LIBPATH: LD_LIBRARY_PATH */
#define MICROLINKER_SEARCH_RUNPATH 0x04u /* LA_SER_RUNPATH: the object's DT_RPATH or DT_RUNPATH */
#define MICROLINKER_SEARCH_DEFAULT 0x40u /* LA_SER_DEFAULT: the system directories */

/** True when the loader's table `ops` is long enough to contain `member`. */
#define MICROLINKER_RTLD_HAS(ops, member)                                                                              \
  ((ops) != NULL && (ops)->size >= offsetof(struct microlinker_rtld_ops, member) + sizeof((ops)->member))

/** `open` mode bits; libc translates its `RTLD_*` flags. Without `MICROLINKER_OPEN_LAZY` binding is immediate
 *  (`RTLD_NOW`). */
#define MICROLINKER_OPEN_GLOBAL 0x1u   /* RTLD_GLOBAL */
#define MICROLINKER_OPEN_NODELETE 0x2u /* RTLD_NODELETE */
#define MICROLINKER_OPEN_NOLOAD 0x4u   /* RTLD_NOLOAD */
#define MICROLINKER_OPEN_DEEPBIND 0x8u /* RTLD_DEEPBIND */
#define MICROLINKER_OPEN_LAZY 0x10u    /* RTLD_LAZY */

/** `open` namespaces: the program's (`LM_ID_BASE`) and a fresh one (`LM_ID_NEWLM`); others are what
 *  `handle_namespace` returned. */
#define MICROLINKER_NAMESPACE_BASE 0L
#define MICROLINKER_NAMESPACE_NEW (-1L)
/** `open_from` only: the namespace of the object holding `caller` (glibc's `__LM_ID_CALLER`, what `dlopen`
 *  uses); the base namespace when no loaded object holds it. */
#define MICROLINKER_NAMESPACE_CALLER (-2L)

/** `symbol` pseudo-handles: the global scope (`RTLD_DEFAULT`), and the next definition after the caller
 *  (`RTLD_NEXT`). */
#ifdef __cplusplus
#define MICROLINKER_HANDLE_DEFAULT (static_cast<void *>(nullptr))
#define MICROLINKER_HANDLE_NEXT (reinterpret_cast<void *>(~static_cast<uintptr_t>(0)))
#else
#define MICROLINKER_HANDLE_DEFAULT ((void *)0)
#define MICROLINKER_HANDLE_NEXT ((void *)-1)
#endif

/** What `address` reports; the layout of `Dl_info`. The strings live as long as the object stays loaded. */
struct microlinker_symbol_info {
  const char *file;   /* path the object was opened from */
  void *base;         /* lowest mapped address of the object */
  const char *symbol; /* symbol whose extent holds the address, or NULL */
  void *address;      /* that symbol's address, or NULL */
};

/** One object as `iterate_phdr` reports it; the layout of `struct dl_phdr_info`. */
struct microlinker_phdr_info {
  uintptr_t addr;          /* load bias */
  const char *name;        /* path the object was opened from */
  const void *phdr;        /* its program headers (ElfW(Phdr)), or NULL if they are not mapped */
  uint16_t phnum;
  unsigned long long adds; /* objects ever loaded */
  unsigned long long subs; /* objects ever unloaded */
  size_t tls_modid;        /* TLS module id, 0 if none */
  void *tls_data;          /* the calling thread's TLS block of the module if allocated, else NULL */
};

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

  /* --- Dynamic loading ----------------------------------------------------------------------------------- */

  /*
   * `dlerror` is libc's: these members keep no error state. Each one that can fail writes the reason to `error`
   * (NUL-terminated, truncated to `error_size` bytes, which may be 0; `MICROLINKER_RTLD_ERROR_SIZE` bytes never
   * truncate), or an empty string when it succeeds or has nothing to report (an `RTLD_NOLOAD` miss). libc copies a
   * failure's message into the calling thread's `dlerror` state. Each takes the loader lock, so the message
   * belongs to the call that failed even when threads race.
   */

  /**
   * Opens `name` (a path, or a file name to search for) in namespace `lmid` with `mode` (`MICROLINKER_OPEN_*`) and
   * returns its handle, the object's `struct link_map`, or NULL. `dlopen` passes `MICROLINKER_NAMESPACE_BASE`,
   * `dlmopen` its `lmid`; `MICROLINKER_NAMESPACE_NEW` starts a namespace (not with `MICROLINKER_OPEN_GLOBAL`),
   * which lasts until its last object is unloaded. Runs the initializers of objects it loads. Every successful
   * call is matched by one `close`. A NULL or empty `name` opens the program itself, as `dlopen(NULL)` does: its
   * handle's lookups search the global scope. That fails when the loader did not start the program (it is a
   * library inside a running process).
   */
  void *(*open)(long lmid, const char *name, unsigned mode, char *error, size_t error_size);

  /** Drops one open of `handle`, unloading what nothing keeps loaded any more. Returns 0, or -1. */
  int (*close)(void *handle, char *error, size_t error_size);

  /**
   * The address of `name` in the version `version` (NULL: the default version), or NULL. `handle` is one `open`
   * returned (its search list), `MICROLINKER_HANDLE_DEFAULT` (the global scope of the caller's namespace) or
   * `MICROLINKER_HANDLE_NEXT`; `caller` is an address in the object calling libc's `dlsym` (its return address).
   */
  void *(*symbol)(void *handle, const char *name, const char *version, const void *caller, char *error,
                  size_t error_size);

  /** Describes the object and symbol holding `address`. Returns 1, or 0 if no loaded object holds it. */
  int (*address)(const void *address, struct microlinker_symbol_info *info);

  /**
   * Calls `callback(info, sizeof *info, data)` for each loaded object in load order until it returns non-zero, and
   * returns that value (0 if it never does). It does not take the loader lock, and the callback may open and
   * close objects: one opened meanwhile is reported if it comes later in load order, one unloaded meanwhile is
   * not reported any more, and what `info` points to stays valid until the call returns.
   */
  int (*iterate_phdr)(int (*callback)(struct microlinker_phdr_info *info, size_t size, void *data), void *data);

  /** The namespace of `handle` (`dlinfo(RTLD_DI_LMID)`), or -1 if it is not a handle. The other `dlinfo`
   *  requests are at the end of the table. */
  long (*handle_namespace)(void *handle);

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

  /* --- dlinfo -------------------------------------------------------------------------------------------- */

  /**
   * Calls `callback(info, sizeof *info, data)` once for `handle`, filled as `iterate_phdr` fills it, and returns its
   * value; -1 if `handle` is not a handle. Behind `dlinfo` `RTLD_DI_PHDR`, `RTLD_DI_TLS_MODID` and
   * `RTLD_DI_TLS_DATA` (`tls_data` is the calling thread's block, NULL until the thread first touches it).
   */
  int (*handle_phdr)(void *handle, int (*callback)(struct microlinker_phdr_info *info, size_t size, void *data),
                     void *data);

  /**
   * Writes the directory `$ORIGIN` stands for in `handle`'s search paths (`dlinfo` `RTLD_DI_ORIGIN`) to `buffer`,
   * NUL-terminated and truncated to `size` bytes, and returns its length without the terminator; -1 if `handle`
   * is not a handle. It is the directory of the path the object was loaded by, relative if that path was.
   */
  long (*origin)(void *handle, char *buffer, size_t size);

  /**
   * Calls `callback(directory, source, data)` for each directory searched, in order, for a dependency of `handle`
   * named without a `/` (`dlinfo` `RTLD_DI_SERINFO` / `RTLD_DI_SERINFOSIZE`, which libc builds with two walks):
   * `$ORIGIN` expanded, entries secure mode rules out left out. `source` is a `MICROLINKER_SEARCH_*` value;
   * `directory` is NUL-terminated and lives for the call. Returns 0, the first non-zero (positive) value of
   * `callback`, or -1 if `handle` is not a handle. The callback runs with the loader lock held.
   */
  int (*search_path)(void *handle, int (*callback)(const char *directory, unsigned source, void *data), void *data);

  /* --- Opening on behalf of a caller --------------------------------------------------------------------- */

  /**
   * `open` as glibc's `dlopen` and `dlmopen` behave: `caller` is an address in the object calling them (their
   * return address). A `name` without a `/` is searched as one of that object's dependencies would be: its
   * `DT_RPATH` if it has no `DT_RUNPATH`, `LD_LIBRARY_PATH`, its `DT_RUNPATH`, then the system directories
   * (`open` searches only the last two). `lmid` may also be `MICROLINKER_NAMESPACE_CALLER`, which `dlopen` passes:
   * the caller's namespace. A NULL `caller`, or one in no loaded object, makes this `open`, with
   * `MICROLINKER_NAMESPACE_CALLER` as the base namespace.
   */
  void *(*open_from)(long lmid, const char *name, unsigned mode, const void *caller, char *error,
                     size_t error_size);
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
