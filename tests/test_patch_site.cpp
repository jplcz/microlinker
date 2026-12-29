// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Patchable functions of every architecture, on any host. The instructions that are expected here are what llvm-mc
// makes of the assembly next to them.

#include <microlinker/arch/patch_site.hpp>

#include <reloco/span.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace {

using microlinker::arch::arch_id;
using microlinker::arch::patch_site;
using microlinker::arch::patch_state;
using bytes = std::vector<std::byte>;

constexpr unsigned long function = 0x401000;

/** @brief The room before the function filled with @p nop, and what is behind its beginning. */
template <arch_id Arch> bytes text(std::initializer_list<unsigned> nop, std::initializer_list<unsigned> after) {
  bytes out(microlinker::arch::patch_room_before<Arch>);
  for (std::size_t i = 0; i < out.size(); ++i) {
    const std::size_t from_end = (out.size() - i - 1) % nop.size();
    std::size_t k = 0;
    for (const unsigned b : nop) {
      if (nop.size() - 1 - k == from_end) {
        out.at(i) = static_cast<std::byte>(b);
      }
      ++k;
    }
  }
  for (const unsigned b : after) {
    out.push_back(static_cast<std::byte>(b));
  }
  out.resize(microlinker::arch::patch_room_before<Arch> + microlinker::arch::patch_room_after);
  return out;
}

/** @brief Does what the patcher does, and looks again. */
template <arch_id Arch> void patched(bytes in, unsigned long at, const patch_site &site) {
  const unsigned long base = (Arch == arch_id::arm ? at & ~1UL : at) - microlinker::arch::patch_room_before<Arch>;
  for (std::size_t i = 0; i < site.slot_size; ++i) {
    in.at(site.slot - base + i) = site.code[i];
  }
  const auto ready = microlinker::arch::find_patch_site<Arch>(at, in);
  ASSERT_TRUE(ready.has_value());
  EXPECT_TRUE(ready->slot_ready);
  for (std::size_t i = 0; i < site.entry_size; ++i) {
    in.at(site.entry - base + i) = static_cast<std::byte>(site.branch >> (8U * i) & 0xFFU);
  }
  const auto again = microlinker::arch::find_patch_site<Arch>(at, in);
  ASSERT_TRUE(again.has_value());
  EXPECT_EQ(again->state, patch_state::redirected);
  EXPECT_EQ(again->body, site.body);
  in.at(site.slot - base) ^= std::byte{1}; // a branch to something else
  EXPECT_FALSE(microlinker::arch::find_patch_site<Arch>(at, in).has_value());
}

template <arch_id Arch>
void check(const bytes &in, unsigned long at, unsigned long slot, unsigned long word, unsigned long entry,
           unsigned long body, std::uint32_t branch) {
  const auto r = microlinker::arch::find_patch_site<Arch>(at, in);
  ASSERT_TRUE(r.has_value());
  EXPECT_FALSE(r->slot_ready);
  EXPECT_EQ(r->slot, slot);
  EXPECT_EQ(r->word, word);
  EXPECT_EQ(r->entry, entry);
  EXPECT_EQ(r->body, body);
  EXPECT_EQ(r->branch, branch);
  EXPECT_EQ(r->word % microlinker::arch::arch_traits<Arch>::pointer_size, 0U);
  EXPECT_GE(r->slot, (Arch == arch_id::arm ? at & ~1UL : at) - microlinker::arch::patch_room_before<Arch>);
  patched<Arch>(in, at, *r);
}

TEST(PatchSite, X86) {
  // jmp 0x400ff2 at 0x401000
  const bytes one = text<arch_id::x86_64>({0x90}, {0x66, 0x90});
  check<arch_id::x86_64>(one, function, function - 14, function - 8, function, function + 2, 0xF0EBU);
  check<arch_id::x86_64>(one, function + 4, function - 14, function - 8, function + 4, function + 6, 0xECEBU);
  check<arch_id::x86_64>(one, function + 6, function - 14, function - 8, function + 6, function + 8, 0xEAEBU);
  // after endbr64: jmp 0x400ff2 at 0x401004
  const bytes pad = text<arch_id::x86_64>({0x90}, {0xF3, 0x0F, 0x1E, 0xFA, 0x90, 0x90});
  check<arch_id::x86_64>(pad, function, function - 14, function - 8, function + 4, function + 6, 0xECEBU);
  const auto two = microlinker::arch::find_patch_site<arch_id::x86_64>(function, pad);
  ASSERT_TRUE(two.has_value());
  EXPECT_EQ(two->state, patch_state::two_nops);
  EXPECT_FALSE(microlinker::arch::find_patch_site<arch_id::x86_64>(function + 1, one).has_value()); // not aligned

  const bytes narrow = text<arch_id::x86>({0x90}, {0x66, 0x90});
  check<arch_id::x86>(narrow, function, function - 10, function - 4, function, function + 2, 0xF4EBU);
  check<arch_id::x86>(narrow, function + 2, function - 10, function - 4, function + 2, function + 4, 0xF2EBU);
  const auto r = microlinker::arch::find_patch_site<arch_id::x86>(function, narrow);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->code[2], std::byte{0xFC}); // jmp *0x400ffc
  EXPECT_EQ(r->code[3], std::byte{0x0F});
  EXPECT_EQ(r->code[4], std::byte{0x40});
}

TEST(PatchSite, AArch64) {
  const bytes plain = text<arch_id::aarch64>({0x1F, 0x20, 0x03, 0xD5}, {0x1F, 0x20, 0x03, 0xD5});
  check<arch_id::aarch64>(plain, function, function - 16, function - 8, function, function + 4, 0x17FFFFFCU);
  check<arch_id::aarch64>(plain, function + 4, function - 16, function - 8, function + 4, function + 8, 0x17FFFFFBU);
  const bytes bti = text<arch_id::aarch64>({0x1F, 0x20, 0x03, 0xD5}, {0x5F, 0x24, 0x03, 0xD5, 0x1F, 0x20, 0x03, 0xD5});
  check<arch_id::aarch64>(bti, function, function - 16, function - 8, function + 4, function + 8, 0x17FFFFFBU);
}

TEST(PatchSite, Arm) {
  const bytes arm = text<arch_id::arm>({0x00, 0xF0, 0x20, 0xE3}, {0x00, 0xF0, 0x20, 0xE3});
  check<arch_id::arm>(arm, function, function - 8, function - 4, function, function + 4, 0xEAFFFFFCU);
  const bytes old = text<arch_id::arm>({0x00, 0x00, 0xA0, 0xE1}, {0x00, 0x00, 0xA0, 0xE1}); // mov r0, r0
  check<arch_id::arm>(old, function, function - 8, function - 4, function, function + 4, 0xEAFFFFFCU);
  // Thumb, with NOPs of two bytes, and with those of Arm that GCC puts there.
  for (const bytes &thumb :
       {text<arch_id::arm>({0x00, 0xBF}, {0x00, 0xBF}), text<arch_id::arm>({0x00, 0xF0, 0x20, 0xE3}, {0x00, 0xBF})}) {
    check<arch_id::arm>(thumb, function + 1, function - 8, function - 4, function, function + 3, 0xE7FAU);
    check<arch_id::arm>(thumb, function + 3, function - 8, function - 4, function + 2, function + 5, 0xE7F9U);
  }
}

TEST(PatchSite, RiscV) {
  const bytes small = text<arch_id::riscv64>({0x01, 0x00}, {0x01, 0x00});
  check<arch_id::riscv64>(small, function, function - 20, function - 8, function, function + 2, 0xB7F5U);
  check<arch_id::riscv64>(small, function + 6, function - 20, function - 8, function + 6, function + 8, 0xB7DDU);
  const bytes large = text<arch_id::riscv64>({0x13, 0x00, 0x00, 0x00}, {0x13, 0x00, 0x00, 0x00});
  check<arch_id::riscv64>(large, function, function - 20, function - 8, function, function + 4, 0xFEDFF06FU);
  EXPECT_FALSE(microlinker::arch::find_patch_site<arch_id::riscv64>(function + 2, large).has_value()); // two writes
  const bytes narrow = text<arch_id::riscv32>({0x01, 0x00}, {0x01, 0x00});
  check<arch_id::riscv32>(narrow, function, function - 16, function - 4, function, function + 2, 0xBFC5U);
  const bytes pad = text<arch_id::riscv32>({0x01, 0x00}, {0x17, 0x00, 0x00, 0x00, 0x01, 0x00}); // lpad 0
  check<arch_id::riscv32>(pad, function, function - 16, function - 4, function + 4, function + 6, 0xB7F5U);
}

TEST(PatchSite, RefusesWhatIsNotPatchable) {
  const auto none = [](const bytes &in) {
    const auto r = microlinker::arch::find_patch_site<arch_id::x86_64>(function, in);
    return !r.has_value() && r.error() == reloco::error::unsupported_operation;
  };
  bytes in = text<arch_id::x86_64>({0x90}, {0x66, 0x90});
  EXPECT_FALSE(none(in));
  in.at(8) = std::byte{0xC3}; // the end of another function where the slot would be
  EXPECT_TRUE(none(in));
  EXPECT_TRUE(none(text<arch_id::x86_64>({0x90}, {0x55, 0x48})));
  EXPECT_TRUE(none(text<arch_id::x86_64>({0x90}, {0xEB, 0x10}))); // a jump of somebody else
  EXPECT_TRUE(none(text<arch_id::x86_64>({0xCC}, {0x66, 0x90})));
  EXPECT_TRUE(none(bytes(5)));
}

} // namespace
