// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/elf/elf_file.hpp>
#include <microlinker/os/linux.hpp>

#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/span.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <utility>

namespace {

using backend = microlinker::os::os_backend_traits<microlinker::os::linux_backend_tag>;
using microlinker::os::address_range;
using microlinker::os::memory_protection;

constexpr std::size_t header_bytes = 4096;

/// The line of /proc/self/maps for the mapping starting at `base`, empty if there is none.
std::string maps_line(unsigned long base) {
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    if (std::stoul(line.substr(0, line.find('-')), nullptr, 16) == base) {
      return line;
    }
  }
  return {};
}

// AT_EXECFD (binfmt_misc's open-binary flag): handed over once; fd 0 counts.
TEST(OsLinux, HandsOverTheExecFileOnce) {
  RELOCO_UNSAFE("the vectors hold no addresses: the context keeps nothing they name") {
    constexpr unsigned long at_pagesz = 6;
    constexpr unsigned long at_execfd = 2;
    const reloco::array<unsigned long, 6> with{at_pagesz, 4096, at_execfd, 0, 0, 0};
    auto context = backend::try_create_context(reloco::span<const unsigned long>(with));
    ASSERT_TRUE(context.has_value());
    auto file = backend::try_take_exec_file(reloco::value_ref(*context));
    ASSERT_TRUE(file.has_value());
    EXPECT_EQ(file->fd, 0);
    auto again = backend::try_take_exec_file(reloco::value_ref(*context));
    ASSERT_FALSE(again.has_value());
    EXPECT_EQ(again.error(), reloco::error::not_found);

    const reloco::array<unsigned long, 4> without{at_pagesz, 4096, 0, 0};
    auto plain = backend::try_create_context(reloco::span<const unsigned long>(without));
    ASSERT_TRUE(plain.has_value());
    EXPECT_FALSE(backend::try_take_exec_file(reloco::value_ref(*plain)).has_value());
  }
}

TEST(OsLinux, AllocatesAlignedMemoryWithItsAccess) {
  RELOCO_UNSAFE("test code: the test frees only the read-write range it allocated, once, and accesses only its size "
                "bytes") {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    reloco::value_ref ctx(std::as_const(*context));
    const std::size_t page = backend::page_size(ctx);
    ASSERT_GE(page, 4096U);

    constexpr std::size_t alignment = 0x10000;
    auto range = backend::try_allocate(ctx, reloco::saturating_sum(page, page, page, 1U), alignment,
                                       memory_protection{.read = true, .write = true}, "microlinker test");
    ASSERT_TRUE(range.has_value());
    EXPECT_EQ(range->base % alignment, 0U);
    ASSERT_EQ(range->size, 4 * page);
    auto *const bytes = std::bit_cast<std::byte *>(range->base);
    EXPECT_EQ(bytes[range->size - 1], std::byte{0}); // zeroed
    bytes[0] = std::byte{0x5a};
    bytes[range->size - 1] = std::byte{0xa5};
    EXPECT_EQ(bytes[0], std::byte{0x5a});
    backend::release(ctx, *range);
  }
}

TEST(OsLinux, PlacesMemoryInsideAReservation) {
  RELOCO_UNSAFE("test code: the test places, writes and protects only a page inside the reservation it made, and "
                "unreserves it once") {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    reloco::value_ref ctx(std::as_const(*context));
    const std::size_t page = context->page_size;
    auto reservation = backend::try_reserve(ctx, reloco::saturating_product(page, 3U), page);
    ASSERT_TRUE(reservation.has_value());
    EXPECT_NE(maps_line(reservation->base).find("---p"), std::string::npos); // nothing accessible
    const address_range middle{.base = reservation->base + page, .size = page};
    ASSERT_TRUE(
        backend::try_allocate_at(ctx, middle, memory_protection{.read = true, .write = true}, "placed").has_value());
    *std::bit_cast<std::byte *>(middle.base) = std::byte{0x11};
    EXPECT_NE(maps_line(middle.base).find("rw-p"), std::string::npos);
    ASSERT_TRUE(backend::try_protect(ctx, middle, memory_protection{.read = true}).has_value());
    EXPECT_NE(maps_line(middle.base).find("r--p"), std::string::npos);
    backend::unreserve(ctx, *reservation);
    EXPECT_TRUE(maps_line(middle.base).empty()); // gone with the reservation
  }
}

TEST(OsLinux, NamesAllocations) {
  RELOCO_UNSAFE("test code: the test frees only the range it allocated, once") {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    reloco::value_ref ctx(std::as_const(*context));
    const std::size_t page = context->page_size;
    auto range = backend::try_allocate(ctx, page, page, memory_protection{.read = true}, "microlinker [named] test");
    ASSERT_TRUE(range.has_value());
    const std::string found = maps_line(range->base);
    backend::release(ctx, *range);
    ASSERT_FALSE(found.empty());
    if (found.find("[anon:") == std::string::npos) {
      GTEST_SKIP() << "the kernel (or qemu-user) does not name anonymous mappings";
    }
    EXPECT_NE(found.find("[anon:microlinker _named_ test]"), std::string::npos) << found; // brackets refused
  }
}

TEST(OsLinux, RejectsBadArguments) {
  RELOCO_UNSAFE("test code: every range named is refused before anything is mapped") {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    reloco::value_ref ctx(std::as_const(*context));
    EXPECT_FALSE(backend::try_reserve(ctx, 0, 4096).has_value());
    EXPECT_FALSE(backend::try_reserve(ctx, 4096, 3000).has_value());
    EXPECT_FALSE(backend::try_allocate(ctx, 0, 4096, memory_protection{.read = true}, {}).has_value());
    EXPECT_FALSE(
        backend::try_allocate_at(ctx, address_range{.base = 1, .size = 4096}, memory_protection{.read = true}, {})
            .has_value());
  }
}

TEST(OsLinux, ReadsAndMapsOwnExecutable) {
  RELOCO_UNSAFE("test code: the test maps the file only over the reservation it made, reads 64 of its bytes, and "
                "unreserves it once") {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    reloco::value_ref ctx(std::as_const(*context));

    auto file = backend::try_open(ctx, "/proc/self/exe");
    ASSERT_TRUE(file.has_value());
    auto size = backend::try_file_size(ctx, *file);
    ASSERT_TRUE(size.has_value());
    ASSERT_GE(*size, header_bytes);

    reloco::array<std::byte, header_bytes> header{};
    auto count = backend::try_read(ctx, *file, 0, reloco::span<std::byte>(header));
    ASSERT_TRUE(count.has_value());
    ASSERT_EQ(*count, header_bytes);

    auto parsed = microlinker::elf::elf_file::try_parse(reloco::span<const std::byte>(header), *size);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_GT(parsed->program_header_count(), 0U);

    const std::size_t page = context->page_size;
    auto range = backend::try_reserve(ctx, page, page);
    ASSERT_TRUE(range.has_value());
    ASSERT_TRUE(backend::try_map_file(ctx, *file, 0, *range, memory_protection{.read = true}, {}).has_value());
    const auto *const mapped = std::bit_cast<const std::byte *>(range->base);
    for (std::size_t i = 0; i < 64; ++i) {
      EXPECT_EQ(mapped[i], header[i]);
    }
    backend::unreserve(ctx, *range);
    backend::close(ctx, *file);
  }
}

TEST(OsLinux, ReportsKernelMappedImages) {
  auto context = backend::try_create_context();
  ASSERT_TRUE(context.has_value());
  const reloco::value_ref<const backend::context_type> cctx(*context);
  const std::size_t count = backend::preloaded_image_count(cctx);
  ASSERT_GE(count, 1U);

  bool saw_executable = false;
  for (std::size_t i = 0; i < count; ++i) {
    auto image = backend::try_preloaded_image(cctx, i);
    ASSERT_TRUE(image.has_value());
    EXPECT_TRUE(image->header != 0U || image->phdr != 0U);
    if (image->role == microlinker::os::image_role::main_executable) {
      saw_executable = true;
      EXPECT_GT(image->phnum, 0U);
      EXPECT_NE(image->entry, 0U);
      EXPECT_FALSE(image->path.empty());
    }
  }
  EXPECT_TRUE(saw_executable);
  EXPECT_FALSE(backend::try_preloaded_image(cctx, count).has_value());
}

TEST(OsLinux, OpenReportsMissingFile) {
  auto context = backend::try_create_context();
  ASSERT_TRUE(context.has_value());
  reloco::value_ref ctx(std::as_const(*context));
  auto file = backend::try_open(ctx, "/nonexistent/microlinker-test");
  ASSERT_FALSE(file.has_value());
}

} // namespace
