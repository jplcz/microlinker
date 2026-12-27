// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "elf_builder.hpp"

#include <microlinker/elf/constants.hpp>
#include <microlinker/elf/elf_file.hpp>

#include <reloco/array.hpp>
#include <reloco/span.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

namespace {

namespace elf = microlinker::elf;
using microlinker::test::build;
using microlinker::test::image_buffer;
using microlinker::test::test_image;

constexpr elf::program_header load_segment(std::uint32_t flags, unsigned long offset, unsigned long vaddr,
                                           unsigned long filesz, unsigned long memsz,
                                           unsigned long align = 0x1000) noexcept {
  return elf::program_header{.type = elf::pt_load,
                             .flags = flags,
                             .offset = offset,
                             .vaddr = vaddr,
                             .paddr = vaddr,
                             .filesz = filesz,
                             .memsz = memsz,
                             .align = align};
}

reloco::result<elf::elf_file> parse(const image_buffer &buffer RELOCO_LIFETIMEBOUND) noexcept {
  return elf::elf_file::try_parse(reloco::span<const std::byte>(buffer));
}

TEST(ElfFile, ParsesElf64LittleEndian) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 3> segments{
      load_segment(elf::pf_r | elf::pf_x, 0, 0, 0x200, 0x200),
      load_segment(elf::pf_r | elf::pf_w, 0x200, 0x1200, 0x100, 0x400),
      elf::program_header{.type = elf::pt_tls, .flags = elf::pf_r, .offset = 0x200, .vaddr = 0x1200,
                          .paddr = 0x1200, .filesz = 0x10, .memsz = 0x20, .align = 16},
  };
  ASSERT_TRUE(build(buffer, test_image{.entry = 0x40}, reloco::span<const elf::program_header>(segments)));

  auto file = parse(buffer);
  ASSERT_TRUE(file.has_value());
  EXPECT_TRUE(file->is_64bit());
  EXPECT_EQ(file->order(), reloco::byte_order::little);
  EXPECT_EQ(file->header().type, elf::et_dyn);
  EXPECT_EQ(file->header().machine, elf::em_x86_64);
  EXPECT_EQ(file->header().entry, 0x40U);
  ASSERT_EQ(file->program_header_count(), 3U);

  const elf::program_header data = file->program_header_at(1);
  EXPECT_EQ(data.type, elf::pt_load);
  EXPECT_EQ(data.flags, elf::pf_r | elf::pf_w);
  EXPECT_EQ(data.vaddr, 0x1200U);
  EXPECT_EQ(data.filesz, 0x100U);
  EXPECT_EQ(data.memsz, 0x400U);

  const elf::program_header tls = file->program_header_at(2);
  EXPECT_EQ(tls.type, elf::pt_tls);
  EXPECT_EQ(tls.align, 16U);

  auto bytes = file->try_segment_bytes(data);
  ASSERT_TRUE(bytes.has_value());
  EXPECT_EQ(bytes->size(), 0x100U);
}

TEST(ElfFile, ParsesElf32BigEndian) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 1> segments{
      load_segment(elf::pf_r | elf::pf_x, 0, 0x8000, 0x100, 0x100),
  };
  ASSERT_TRUE(build(buffer,
                    test_image{.file_class = elf::elf_class::elf32,
                               .order = reloco::byte_order::big,
                               .type = elf::et_exec,
                               .machine = elf::em_arm,
                               .entry = 0x8000},
                    reloco::span<const elf::program_header>(segments)));

  auto file = parse(buffer);
  ASSERT_TRUE(file.has_value());
  EXPECT_FALSE(file->is_64bit());
  EXPECT_EQ(file->order(), reloco::byte_order::big);
  EXPECT_EQ(file->header().machine, elf::em_arm);
  EXPECT_EQ(file->header().entry, 0x8000U);
  ASSERT_EQ(file->program_header_count(), 1U);
  EXPECT_EQ(file->program_header_at(0).vaddr, 0x8000U);
  EXPECT_EQ(file->program_header_at(0).flags, elf::pf_r | elf::pf_x);
}

TEST(ElfFile, RejectsBadMagic) {
  image_buffer buffer{};
  ASSERT_TRUE(build(buffer, test_image{}, {}));
  buffer[1] = std::byte{'X'};
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::invalid_argument);
}

TEST(ElfFile, RejectsTruncatedHeader) {
  image_buffer buffer{};
  ASSERT_TRUE(build(buffer, test_image{}, {}));
  auto file = elf::elf_file::try_parse(reloco::span<const std::byte>(buffer).first(40));
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::out_of_bounds);
}

TEST(ElfFile, RejectsProgramHeaderTableOutsideFile) {
  image_buffer buffer{};
  ASSERT_TRUE(build(buffer, test_image{.phnum_override = 40}, {}));
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::out_of_bounds);
}

TEST(ElfFile, RejectsExtendedProgramHeaderCount) {
  image_buffer buffer{};
  ASSERT_TRUE(build(buffer, test_image{.phnum_override = 0xffff}, {}));
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::unsupported_operation);
}

TEST(ElfFile, RejectsSegmentOutsideFile) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 1> segments{load_segment(elf::pf_r, 0, 0, 0x2000, 0x2000)};
  ASSERT_TRUE(build(buffer, test_image{}, reloco::span<const elf::program_header>(segments)));
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::out_of_bounds);
}

TEST(ElfFile, AcceptsHeaderPrefixOfLargerFile) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 1> segments{load_segment(elf::pf_r, 0x1000, 0x1000, 0x2000, 0x2000)};
  ASSERT_TRUE(build(buffer, test_image{}, reloco::span<const elf::program_header>(segments)));
  const reloco::span<const std::byte> prefix(buffer);
  EXPECT_FALSE(elf::elf_file::try_parse(prefix).has_value());

  auto file = elf::elf_file::try_parse(prefix, 0x3000);
  ASSERT_TRUE(file.has_value());
  auto bytes = file->try_segment_bytes(file->program_header_at(0));
  ASSERT_FALSE(bytes.has_value()); // outside the parsed prefix
  EXPECT_EQ(bytes.error(), reloco::error::out_of_bounds);

  EXPECT_FALSE(elf::elf_file::try_parse(prefix, 0x2fff).has_value());
  EXPECT_FALSE(elf::elf_file::try_parse(prefix, 10).has_value()); // smaller than the parsed bytes
}

TEST(ElfFile, RejectsFileSizeAboveMemorySize) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 1> segments{load_segment(elf::pf_r, 0, 0, 0x200, 0x100)};
  ASSERT_TRUE(build(buffer, test_image{}, reloco::span<const elf::program_header>(segments)));
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::invalid_argument);
}

TEST(ElfFile, RejectsIncongruentLoadSegment) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 1> segments{load_segment(elf::pf_r, 0x10, 0x1000, 0x10, 0x10)};
  ASSERT_TRUE(build(buffer, test_image{}, reloco::span<const elf::program_header>(segments)));
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::invalid_argument);
}

TEST(ElfFile, RejectsNonPowerOfTwoAlignment) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 1> segments{load_segment(elf::pf_r, 0, 0, 0x10, 0x10, 0x3000)};
  ASSERT_TRUE(build(buffer, test_image{}, reloco::span<const elf::program_header>(segments)));
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::invalid_argument);
}

TEST(ElfFile, RejectsOverlappingLoadSegments) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 2> segments{
      load_segment(elf::pf_r, 0, 0x1000, 0x100, 0x2000),
      load_segment(elf::pf_r, 0x100, 0x2100, 0x100, 0x100),
  };
  ASSERT_TRUE(build(buffer, test_image{}, reloco::span<const elf::program_header>(segments)));
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::invalid_argument);
}

TEST(ElfFile, RejectsElf32SegmentPastAddressSpace) {
  image_buffer buffer{};
  const reloco::array<elf::program_header, 1> segments{
      load_segment(elf::pf_r, 0, 0xfffff000, 0x10, 0x2000),
  };
  ASSERT_TRUE(build(buffer, test_image{.file_class = elf::elf_class::elf32, .machine = elf::em_386},
                    reloco::span<const elf::program_header>(segments)));
  auto file = parse(buffer);
  ASSERT_FALSE(file.has_value());
  EXPECT_EQ(file.error(), reloco::error::integer_overflow);
}

TEST(ElfFile, ProgramHeaderIndexIsChecked) {
  image_buffer buffer{};
  ASSERT_TRUE(build(buffer, test_image{}, {}));
  auto file = parse(buffer);
  ASSERT_TRUE(file.has_value());
  auto phdr = file->try_program_header(0);
  ASSERT_FALSE(phdr.has_value());
  EXPECT_EQ(phdr.error(), reloco::error::out_of_bounds);
}

} // namespace
