// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/arch/arch.hpp>
#include <microlinker/tls/static_tls.hpp>

#include <gtest/gtest.h>

namespace {

using microlinker::arch::arch_id;
using microlinker::tls::static_tls_layout;

TEST(StaticTls, VariantOneStartsAfterTcb) {
  static_tls_layout<arch_id::aarch64> layout;
  EXPECT_EQ(layout.try_add(0x20, 16).value(), 16U); // AArch64 TCB is two words
  EXPECT_EQ(layout.try_add(8, 8).value(), 48U);
  EXPECT_EQ(layout.extent(), 56U);

  static_tls_layout<arch_id::arm> arm;
  EXPECT_EQ(arm.try_add(4, 4).value(), 8U);

  static_tls_layout<arch_id::riscv64> riscv;
  EXPECT_EQ(riscv.try_add(16, 8).value(), 0U); // RISC-V tp points at the first block
}

TEST(StaticTls, VariantTwoGrowsDownFromThreadPointer) {
  static_tls_layout<arch_id::x86_64> layout;
  EXPECT_EQ(layout.try_add(0x20, 16).value(), 0x20U);
  EXPECT_EQ(layout.try_add(8, 8).value(), 0x28U);
  EXPECT_EQ(layout.try_add(4, 64).value(), 0x40U);
  EXPECT_EQ(layout.extent(), 0x40U);
}

TEST(StaticTls, ZeroAlignmentMeansOne) {
  static_tls_layout<arch_id::x86> layout;
  EXPECT_EQ(layout.try_add(3, 0).value(), 3U);
}

TEST(StaticTls, RejectsBadAlignment) {
  static_tls_layout<arch_id::x86_64> layout;
  auto offset = layout.try_add(8, 24);
  ASSERT_FALSE(offset.has_value());
  EXPECT_EQ(offset.error(), reloco::error::invalid_argument);
}

TEST(StaticTls, ReportsOverflow) {
  static_tls_layout<arch_id::x86_64> layout;
  auto offset = layout.try_add(static_cast<std::size_t>(-1), 16);
  ASSERT_FALSE(offset.has_value());
  EXPECT_EQ(offset.error(), reloco::error::integer_overflow);
}

} // namespace
