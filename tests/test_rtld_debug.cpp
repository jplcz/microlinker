// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/rtld/debug.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

namespace {

// The layout debuggers read; checked on the host's pointer size.
static_assert(offsetof(r_debug, r_version) == 0);
static_assert(offsetof(r_debug, r_map) == sizeof(void *));
static_assert(offsetof(r_debug, r_brk) == 2 * sizeof(void *));
static_assert(offsetof(r_debug, r_state) == 3 * sizeof(void *));
static_assert(offsetof(r_debug, r_ldbase) == 4 * sizeof(void *));
static_assert(sizeof(link_map) == 5 * sizeof(void *));
static_assert(offsetof(r_debug_extended, r_next) == sizeof(r_debug));

TEST(RtldDebug, InitializeFillsRendezvous) {
  microlinker::rtld::debug_initialize(0x7f000000U); // fits a 32-bit address space too
  EXPECT_EQ(_r_debug.r_version, 1);
  EXPECT_EQ(_r_debug.r_map, nullptr);
  EXPECT_NE(_r_debug.r_brk, 0U);
  EXPECT_EQ(_r_debug.r_state, RT_CONSISTENT);
  EXPECT_EQ(_r_debug.r_ldbase, 0x7f000000U);
}

TEST(RtldDebug, BeginAndEndUpdateState) {
  microlinker::rtld::debug_initialize(0);
  microlinker::rtld::debug_begin(RT_ADD);
  EXPECT_EQ(_r_debug.r_state, RT_ADD);
  microlinker::rtld::debug_end();
  EXPECT_EQ(_r_debug.r_state, RT_CONSISTENT);
}

} // namespace
