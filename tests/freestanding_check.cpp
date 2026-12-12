// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Intentionally empty. jplcz_microlinker_freestanding_check links the whole core library and the loader runtime
// into a shared object with -nostdlib -Wl,--no-undefined: if any part of the core reaches for libc, libstdc++ or
// libgcc instead of the backend and the vendored runtime, the build fails with the missing symbol.
