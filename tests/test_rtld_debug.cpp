// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/rtld/debug.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

namespace {

using microlinker::test::debugger;
using microlinker::test::reset_debugger;

// The layout debuggers read; checked on the host's pointer size.
static_assert(offsetof(r_debug, r_version) == 0);
static_assert(offsetof(r_debug, r_map) == sizeof(void *));
static_assert(offsetof(r_debug, r_brk) == 2 * sizeof(void *));
static_assert(offsetof(r_debug, r_state) == 3 * sizeof(void *));
static_assert(offsetof(r_debug, r_ldbase) == 4 * sizeof(void *));
static_assert(sizeof(link_map) == 5 * sizeof(void *));
static_assert(offsetof(r_debug_extended, r_next) == sizeof(r_debug));

TEST(RtldDebug, InitializeFillsRendezvous) {
  reset_debugger(0x7f000000U); // fits a 32-bit address space too
  EXPECT_EQ(debugger().r_version, 1);
  EXPECT_EQ(debugger().r_map, nullptr);
  EXPECT_NE(debugger().r_brk, 0U);
  EXPECT_EQ(debugger().r_state, RT_CONSISTENT);
  EXPECT_EQ(debugger().r_ldbase, 0x7f000000U);
}

TEST(RtldDebug, BeginAndEndUpdateState) {
  reset_debugger(0);
  RELOCO_UNSAFE("the test's own thread is the only one, and no loader is running") {
    microlinker::rtld::debug_begin(RT_ADD);
  }
  EXPECT_EQ(debugger().r_state, RT_ADD);
  RELOCO_UNSAFE("the test's own thread is the only one, and no loader is running") { microlinker::rtld::debug_end(); }
  EXPECT_EQ(debugger().r_state, RT_CONSISTENT);
}

} // namespace
