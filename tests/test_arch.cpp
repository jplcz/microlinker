// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "elf_builder.hpp"

#include <microlinker/arch/arch.hpp>
#include <microlinker/arch/host.hpp>
#include <microlinker/elf/constants.hpp>

#include <reloco/span.hpp>

#include <gtest/gtest.h>

#include <cstddef>

namespace {

using microlinker::arch::arch_id;
using microlinker::arch::arch_traits;
using microlinker::arch::tls_variant;
namespace elf = microlinker::elf;

static_assert(arch_traits<arch_id::x86>::machine == elf::em_386);
static_assert(arch_traits<arch_id::x86_64>::machine == elf::em_x86_64);
static_assert(arch_traits<arch_id::arm>::machine == elf::em_arm);
static_assert(arch_traits<arch_id::aarch64>::machine == elf::em_aarch64);
static_assert(arch_traits<arch_id::riscv32>::machine == elf::em_riscv);
static_assert(arch_traits<arch_id::riscv64>::machine == elf::em_riscv);

static_assert(arch_traits<arch_id::x86>::tls == tls_variant::variant_2);
static_assert(arch_traits<arch_id::x86_64>::tls == tls_variant::variant_2);
static_assert(arch_traits<arch_id::arm>::tls == tls_variant::variant_1);
static_assert(arch_traits<arch_id::aarch64>::tls == tls_variant::variant_1);
static_assert(arch_traits<arch_id::riscv64>::tls == tls_variant::variant_1);

static_assert(!arch_traits<arch_id::x86>::uses_rela && !arch_traits<arch_id::arm>::uses_rela);
static_assert(arch_traits<arch_id::x86_64>::uses_rela && arch_traits<arch_id::aarch64>::uses_rela);

static_assert(arch_traits<arch_id::x86_64>::relocations.relative == 8);
static_assert(arch_traits<arch_id::aarch64>::relocations.relative == 1027);
static_assert(arch_traits<arch_id::riscv64>::relocations.relative == 3);
static_assert(arch_traits<arch_id::arm>::relocations.relative == 23);
static_assert(arch_traits<arch_id::x86>::relocations.relative == 8);

static_assert(microlinker::arch::host_traits::pointer_size == sizeof(void *));

TEST(Arch, MatchesMachineAndClass) {
  microlinker::test::image_buffer buffer{};
  ASSERT_TRUE(microlinker::test::build(
      buffer, microlinker::test::test_image{.machine = elf::em_aarch64}, {}));
  auto file = elf::elf_file::try_parse(reloco::span<const std::byte>(buffer));
  ASSERT_TRUE(file.has_value());
  EXPECT_TRUE(microlinker::arch::matches<arch_id::aarch64>(*file));
  EXPECT_FALSE(microlinker::arch::matches<arch_id::x86_64>(*file));
  EXPECT_FALSE(microlinker::arch::matches<arch_id::arm>(*file));
}

} // namespace
