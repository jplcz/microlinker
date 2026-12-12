// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/loader_config.hpp>
#include <microlinker/os/backend_archetype.hpp>

#include <gtest/gtest.h>

#if defined(__linux__)
#include <microlinker/os/linux.hpp>
#endif

namespace {

using microlinker::relro_mode;
using microlinker::os::archetype_backend_tag;

// The archetype offers RELRO sharing, so every mode is kept.
static_assert(microlinker::effective_relro_mode<archetype_backend_tag>(relro_mode::off) == relro_mode::off);
static_assert(microlinker::effective_relro_mode<archetype_backend_tag>(relro_mode::protect) == relro_mode::protect);
static_assert(microlinker::effective_relro_mode<archetype_backend_tag>(relro_mode::share) == relro_mode::share);

#if defined(__linux__)
// Linux has no RELRO sharing: share degrades to protect.
static_assert(microlinker::effective_relro_mode<microlinker::os::linux_backend_tag>(relro_mode::share) ==
              relro_mode::protect);
#endif

TEST(LoaderConfig, DefaultsToProtect) {
  const microlinker::loader_config config{};
  EXPECT_EQ(config.relro, relro_mode::protect);
}

} // namespace
