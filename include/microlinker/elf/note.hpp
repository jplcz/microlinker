// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file note.hpp
 * @brief ELF notes (`PT_NOTE`): finding the GNU build ID.
 *
 * A note is `namesz`, `descsz` and `type` (4-byte words in both classes), the name, then the descriptor, each
 * padded to the segment's alignment (4, or 8 for `p_align` 8). Every size is checked against the segment.
 */

#include <microlinker/elf/dynamic.hpp>

#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {

inline constexpr std::uint32_t nt_gnu_build_id = 3;

/**
 * @brief Where the GNU build ID descriptor is in the notes `notes`, which start at link-time address `vaddr`
 *        and are aligned to `align` (`p_align`).
 * @return Its link-time range; empty (`size == 0`) if there is none or the notes are malformed.
 */
[[nodiscard]] table_range find_gnu_build_id(reloco::span<const std::byte> notes, unsigned long vaddr,
                                            unsigned long align) noexcept;

} // namespace microlinker::elf
