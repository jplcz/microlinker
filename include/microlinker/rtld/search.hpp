// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file search.hpp
 * @brief Library search paths: colon-separated lists, `$ORIGIN` expansion, candidate path construction.
 *
 * The loader resolves a `DT_NEEDED` name that contains no `/` by trying, in order:
 *
 * 1. the requesting object's `DT_RPATH`, only if it has no `DT_RUNPATH`;
 * 2. the library path given to the loader (the `LD_LIBRARY_PATH` role; the loader never reads the environment
 *    itself, the caller hands it the list);
 * 3. the requesting object's `DT_RUNPATH`;
 * 4. the system directories given to the loader.
 *
 * This is the glibc and FreeBSD order without `ld.so.cache` and hardware-capability subdirectories. `$ORIGIN` and
 * `${ORIGIN}` expand to the directory of the requesting object. Other dynamic string tokens (`$LIB`, `$PLATFORM`)
 * are not supported; an entry using one is skipped. Empty entries mean the current directory, as with glibc.
 *
 * In secure mode (a setuid program, `loader_options::secure`) the library path is ignored and only trusted
 * entries of `DT_RPATH` / `DT_RUNPATH` count (`trusted_entry`): absolute directories without `$` tokens, so an
 * unprivileged user cannot steer the program to libraries of their choice through `$ORIGIN` or relative paths.
 *
 * Paths are built in a fixed buffer (`path_buffer`), so searching never allocates.
 */

#include <microlinker/config.hpp>

#include <reloco/error.hpp>
#include <reloco/inline_string.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>

namespace microlinker::rtld {

/** @brief Longest path the loader builds or opens, terminator excluded. */
inline constexpr std::size_t max_path_length = 1023;

/** @brief Storage for one candidate path (the string keeps room for the terminator itself). */
using path_buffer = reloco::inline_string<max_path_length>;

/** @brief Directory part of `path`: `"/a/b/libc.so"` gives `"/a/b"`, `"/libc.so"` gives `"/"`, `"libc.so"` gives `"."`. */
[[nodiscard]] reloco::string_view directory_of(reloco::string_view path RELOCO_LIFETIMEBOUND) noexcept;

/** @brief File name part of `path`: `"/a/b/libc.so"` gives `"libc.so"`. */
[[nodiscard]] reloco::string_view file_name_of(reloco::string_view path RELOCO_LIFETIMEBOUND) noexcept;

/**
 * @brief Takes the next entry of a colon-separated list.
 *
 * Start with `more = !list.empty()`. Each call stores the text before the next `:` in `entry` and drops it (and the
 * `:`) from `list`. `"a::b"` yields `"a"`, `""`, `"b"`.
 *
 * @return false once the list is exhausted.
 */
[[nodiscard]] bool next_path_entry(reloco::string_view &list, reloco::string_view &entry, bool &more) noexcept;

/** @brief Whether a search list entry may be used in secure mode: an absolute directory without `$` tokens. */
[[nodiscard]] bool trusted_entry(reloco::string_view entry) noexcept;

/**
 * @brief Builds `<entry>/<name>` in `out`, expanding `$ORIGIN` / `${ORIGIN}` in `entry` to `origin`.
 * @return `error::unsupported_operation` for any other `$` token, `error::capacity_exceeded` if the result is
 *         longer than `max_path_length`.
 */
[[nodiscard]] reloco::result<void> try_build_candidate(reloco::string_view entry,
                                                       reloco::string_view origin,
                                                       reloco::string_view name,
                                                       path_buffer &out) noexcept;

} // namespace microlinker::rtld
