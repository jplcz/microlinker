// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include <reloco/lifetime.hpp>

namespace microlinker::ldso {

/**
 * @brief Applies the loader's own relative relocations (RELA, REL, RELR). Must run before anything reads a
 *        pointer from the loader's data; traps on any other relocation.
 *        Unsafe: it writes the words the loader's relocation tables name.
 * @return The loader's load base (the run-time address of its ELF header).
 */
RELOCO_UNSAFE("called once, first thing at the loader's entry, before anything reads a pointer from its data")
unsigned long self_relocate() noexcept;

} // namespace microlinker::ldso
