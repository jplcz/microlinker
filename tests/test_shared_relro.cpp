// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Shared RELRO (relro_mode::share): the Linux backend's files, and the loader publishing and attaching them.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/map.hpp>

#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>

#include <sys/stat.h>

namespace {

namespace rtld = microlinker::rtld;
namespace os = microlinker::os;
using tag = os::linux_backend_tag;
using backend = os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

std::string str(reloco::string_view text) { return {text.begin(), text.end()}; }

/// The /proc/self/maps line covering `address`, empty if none.
std::string maps_line_of(unsigned long address) {
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    const std::size_t dash = line.find('-');
    const unsigned long start = std::stoul(line.substr(0, dash), nullptr, 16);
    const unsigned long end = std::stoul(line.substr(dash + 1), nullptr, 16);
    if (address >= start && address < end) {
      return line;
    }
  }
  return {};
}

class SharedRelro : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    std::string pattern = (std::filesystem::temp_directory_path() / "microlinker-relro-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    directory_ = pattern;
    ASSERT_LT(directory_.size(), context_.relro_directory.size());
    for (std::size_t index = 0; index < directory_.size(); ++index) {
      context_.relro_directory[index] = directory_[index];
    }
    context_.relro_directory[directory_.size()] = '\0';
    page_ = context_.page_size;
  }

  void TearDown() override { std::filesystem::remove_all(directory_); }

  [[nodiscard]] std::size_t files() const {
    std::size_t count = 0;
    for (const auto &entry : std::filesystem::directory_iterator(directory_)) {
      static_cast<void>(entry);
      ++count;
    }
    return count;
  }

  /// Three read-write pages; page `index` holds the byte `fill + index`.
  [[nodiscard]] os::address_range pages(unsigned char fill) const {
    auto range = backend::try_allocate(reloco::value_ref(std::as_const(context_)), 3 * page_, page_,
                                       os::memory_protection{.read = true, .write = true}, "relro test");
    EXPECT_TRUE(range.has_value());
    RELOCO_UNSAFE("test code: range was just allocated read-write, and the test writes only its size bytes") {
      auto *const bytes = std::bit_cast<unsigned char *>(range->base);
      for (std::size_t index = 0; index < range->size; ++index) {
        bytes[index] = static_cast<unsigned char>(fill + index / page_);
      }
    }
    return *range;
  }

  backend::context_type context_{};
  std::string directory_;
  std::size_t page_ = 0;
  static constexpr std::array<std::byte, 4> build_id{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
  os::relro_key key_{.soname = "libtest.so",
                     .identity = reloco::span<const std::byte>(build_id.data(), build_id.size()),
                     .load_bias = 0x1000,
                     .dependencies = 42};
};

TEST_F(SharedRelro, AttachesOnlyIdenticalPagesOfAPublishedCopy) {
  RELOCO_UNSAFE("test code: the ranges are the test's own fresh read-write pages, attached over, read and written only "
                "within their three pages, and freed once") {
    reloco::value_ref ctx(std::as_const(context_));
    const os::address_range first = pages(10);
    auto missing = backend::try_attach_shared_relro(ctx, key_, first);
    ASSERT_TRUE(missing.has_value());
    EXPECT_FALSE(*missing);
    ASSERT_TRUE(backend::try_publish_shared_relro(ctx, key_, first).has_value());
    ASSERT_EQ(files(), 1U); // the temporary file is gone
    struct stat status{};
    ASSERT_EQ(::stat(std::filesystem::directory_iterator(directory_)->path().c_str(), &status), 0);
    EXPECT_EQ(status.st_mode & 0777U, 0444U);

    // Pages 0 and 2 equal the published ones; page 1 does not.
    const os::address_range second = pages(10);
    std::bit_cast<unsigned char *>(second.base)[page_] = 99;
    auto attached = backend::try_attach_shared_relro(ctx, key_, second);
    ASSERT_TRUE(attached.has_value());
    EXPECT_TRUE(*attached);
    EXPECT_NE(maps_line_of(second.base).find(directory_), std::string::npos) << maps_line_of(second.base);
    EXPECT_EQ(maps_line_of(second.base + page_).find(directory_), std::string::npos);
    EXPECT_NE(maps_line_of(second.base + 2 * page_).find(directory_), std::string::npos);
    const auto *const bytes = std::bit_cast<const unsigned char *>(second.base);
    EXPECT_EQ(bytes[0], 10);
    EXPECT_EQ(bytes[page_], 99);
    EXPECT_EQ(bytes[2 * page_ + 5], 12);
    backend::release(ctx, first);
    backend::release(ctx, second);
  }
}

TEST_F(SharedRelro, IgnoresCopiesOthersCanWrite) {
  RELOCO_UNSAFE("test code: the ranges are the test's own fresh pages, attached over and freed once") {
    reloco::value_ref ctx(std::as_const(context_));
    const os::address_range first = pages(1);
    ASSERT_TRUE(backend::try_publish_shared_relro(ctx, key_, first).has_value());
    const std::filesystem::path file = std::filesystem::directory_iterator(directory_)->path();
    ASSERT_EQ(::chmod(file.c_str(), 0666), 0);
    const os::address_range second = pages(1);
    auto attached = backend::try_attach_shared_relro(ctx, key_, second);
    ASSERT_TRUE(attached.has_value());
    EXPECT_TRUE(*attached);                                                   // a copy exists...
    EXPECT_EQ(maps_line_of(second.base).find(directory_), std::string::npos); // ...but is not used
    backend::release(ctx, first);
    backend::release(ctx, second);
  }
}

TEST_F(SharedRelro, TheLoaderPublishesAndReattachesRelocatedRelro) {
  rtld::debug_initialize(0);
  auto heap = std::make_unique<rtld::loader_heap<tag>>(reloco::value_ref(std::as_const(context_)));
  const rtld::loader_options options{.publish_to_debugger = false, .relro = microlinker::relro_mode::share};
  unsigned long first_bias = 0;
  {
    loader ld(reloco::value_ref<const backend::context_type>(context_), heap->ref(), options);
    auto id = ld.try_open(MICROLINKER_FIXTURE_RELRO_BIG, {});
    ASSERT_TRUE(id.has_value()) << str(ld.state()->last_error());
    EXPECT_NE(ld.state()->object(*id).image.build_id.size, 0U);
    EXPECT_EQ(files(), 1U);
    first_bias = ld.state()->object(*id).image.load_bias;
    auto read = ld.try_lookup_in(*id, "relro_read");
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(std::bit_cast<int (*)(int)>(*read)(4000), 7);
  }
  // Loaded again: at the same address (usual, as the hole is reused) the published pages are attached.
  loader ld(reloco::value_ref<const backend::context_type>(context_), heap->ref(), options);
  auto id = ld.try_open(MICROLINKER_FIXTURE_RELRO_BIG, {});
  ASSERT_TRUE(id.has_value()) << str(ld.state()->last_error());
  os::address_range relro{};
  unsigned long load_bias = 0;
  {
    const auto state = ld.state();
    const rtld::mapped_image &image = state->object(*id).image;
    relro = rtld::relro_pages(image, page_);
    load_bias = image.load_bias;
  }
  ASSERT_NE(relro.size, 0U);
  if (load_bias == first_bias) {
    EXPECT_EQ(files(), 1U);
    EXPECT_NE(maps_line_of(relro.base).find(directory_), std::string::npos) << maps_line_of(relro.base);
  } else {
    EXPECT_EQ(files(), 2U);
  }
  EXPECT_EQ(maps_line_of(relro.base).substr(maps_line_of(relro.base).find(' ') + 1, 4), "r--p");
  auto read = ld.try_lookup_in(*id, "relro_read");
  ASSERT_TRUE(read.has_value());
  EXPECT_EQ(std::bit_cast<int (*)(int)>(*read)(4000), 7);
}

} // namespace
