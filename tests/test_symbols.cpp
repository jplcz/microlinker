// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Symbol lookup in damaged hash tables.

#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/elf/symbols.hpp>

#include <reloco/array.hpp>
#include <reloco/endian.hpp>
#include <reloco/error.hpp>
#include <reloco/span.hpp>

#include "elf_builder.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

namespace {

namespace elf = microlinker::elf;
using reloco::error;

/// A DT_HASH table of one bucket, which starts the chain at symbol 1, for symbols that are all undefined.
class SysvChain : public ::testing::Test {
protected:
  static constexpr unsigned long symbols = 512;
  static constexpr unsigned long strings = 1000;

  /// What a lookup says if symbol `i` is followed by `chain[i]` and the file claims `nchain` symbols.
  template <std::size_t N> error look_up(const reloco::array<std::uint32_t, N> &chain, std::uint32_t nchain) {
    microlinker::test::image_buffer image{};
    microlinker::test::writer out(image.as_span(), reloco::byte_order::little, elf::elf_class::elf64);
    out.put<std::uint32_t>(1); // nbucket
    out.put<std::uint32_t>(nchain);
    out.put<std::uint32_t>(1); // the bucket
    for (const std::uint32_t next : chain) {
      out.put<std::uint32_t>(next);
    }
    EXPECT_TRUE(out.ok());
    elf::dynamic_info dynamic{};
    dynamic.hash = base;
    dynamic.symtab = base + symbols;
    dynamic.strtab.vaddr = base + strings;
    dynamic.strtab.size = 8;
    const elf::image_view view(image.as_span(), base, elf::elf_class::elf64, reloco::byte_order::little);
    const auto found = elf::try_find_symbol(view, dynamic, "name");
    return found.has_value() ? error{} : found.error();
  }

private:
  static constexpr unsigned long base = 0x1000;
};

TEST_F(SysvChain, Ends) {
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 6>{{0, 2, 3, 4, 5, 0}}, 6), error::not_found);
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 6>{{0, 5, 0, 2, 3, 4}}, 6), error::not_found);
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 2>{{0, 0}}, 2), error::not_found);
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 2>{{0, 2}}, 2), error::invalid_argument); // no such symbol
}

// The number of symbols is what the file says, so it must not be how long a loop is followed.
TEST_F(SysvChain, LoopsAreFoundAtOnce) {
  constexpr std::uint32_t many = 0xffffffffU;
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 2>{{0, 1}}, many), error::invalid_argument);
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 3>{{0, 2, 1}}, many), error::invalid_argument);
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 8>{{0, 2, 3, 4, 5, 6, 7, 1}}, many), error::invalid_argument);
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 8>{{0, 2, 3, 4, 5, 6, 7, 5}}, many), error::invalid_argument); // late
  EXPECT_EQ(look_up(reloco::array<std::uint32_t, 8>{{0, 2, 3, 4, 5, 6, 7, 7}}, many), error::invalid_argument);
}

} // namespace
