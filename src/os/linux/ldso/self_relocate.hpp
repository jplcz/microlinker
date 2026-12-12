// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

namespace microlinker::ldso {

/**
 * @brief Applies the loader's own relative relocations (RELA, REL, RELR). Must run before anything reads a
 *        pointer from the loader's data; traps on any other relocation.
 * @return The loader's load base (the run-time address of its ELF header).
 */
unsigned long self_relocate() noexcept;

} // namespace microlinker::ldso
