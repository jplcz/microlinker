// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// End to end on the host: open a fixture shared object through the Linux backend, map it, parse its dynamic
// section, relocate it (resolving its own exported symbols), look symbols up and call them.

#include <microlinker/arch/host.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/elf_file.hpp>
#include <microlinker/elf/symbols.hpp>
#include <microlinker/os/backend_archetype.hpp>
#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/map.hpp>
#include <microlinker/rtld/relocate.hpp>

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <optional>
#include <utility>

namespace {

using microlinker::test::str;

namespace elf = microlinker::elf;
namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;

constexpr std::size_t header_bytes = 4096;

struct loaded {
  explicit loaded(rtld::mapped_image mapped) noexcept : image(std::move(mapped)) {}
  rtld::mapped_image image;
  elf::dynamic_info dynamic{};
  rtld::relocation_stats stats{};
};

reloco::result<elf::elf_file> read_headers(reloco::value_ref<const backend::context_type> ctx, backend::file_type file,
                                           reloco::span<std::byte> header RELOCO_LIFETIMEBOUND) noexcept {
  const std::uint64_t size = RELOCO_TRY(backend::try_file_size(ctx, file));
  const std::size_t prefix = size < header.size() ? static_cast<std::size_t>(size) : header.size();
  const std::size_t read = RELOCO_TRY(backend::try_read(ctx, file, 0, header.first(prefix)));
  return elf::elf_file::try_parse(reloco::span<const std::byte>(header).first(read), size);
}

reloco::result<rtld::mapped_image> map(reloco::value_ref<const backend::context_type> ctx, reloco::string_view path,
                                       reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept {
  const backend::file_type file = RELOCO_TRY(backend::try_open(ctx, path));
  reloco::array<std::byte, header_bytes> header{};
  auto parsed = read_headers(ctx, file, reloco::span<std::byte>(header));
  if (!parsed.has_value()) {
    backend::close(ctx, file);
    return reloco::unexpected(parsed.error());
  }
  auto mapped = rtld::try_map_image<tag>(ctx, file, *parsed, alloc);
  backend::close(ctx, file); // the mapping keeps the pages; the descriptor is no longer needed
  return mapped;
}

elf::image_view view_of(const rtld::mapped_image &image RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_UNSAFE("test code: callers pass images that stay mapped while the view is used") {
    return rtld::unsafe_image_view(image);
  }
}

class LoadFixture : public ::testing::TestWithParam<reloco::string_view> {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
  }

  reloco::result<loaded> load(reloco::string_view path) noexcept {
    reloco::value_ref ctx(context_);
    loaded result(RELOCO_TRY(map(ctx, path, heap_->ref())));
    const elf::image_view view = view_of(result.image);
    auto dynamic = elf::dynamic_info::try_parse(view, result.image.dynamic.vaddr, result.image.dynamic.size);
    if (!dynamic.has_value()) {
      rtld::unmap_image<tag>(ctx, result.image);
      return reloco::unexpected(dynamic.error());
    }
    result.dynamic = *dynamic;
    // Scope: the image itself (the fixtures have no dependencies).
    auto resolve = [&view, &result](std::uint32_t, const elf::symbol &sym, rtld::symbol_lookup) noexcept
        -> reloco::result<rtld::symbol_binding> {
      const reloco::string_view name = RELOCO_TRY(elf::try_symbol_name(view, result.dynamic, sym));
      const elf::symbol_match match = RELOCO_TRY(elf::try_find_symbol(view, result.dynamic, name));
      return rtld::symbol_binding{.address = result.image.runtime(match.sym.value), .value = match.sym.value};
    };
    auto stats = rtld::try_relocate<microlinker::arch::host_arch>(view, result.dynamic, result.image.load_bias, resolve);
    if (!stats.has_value()) {
      rtld::unmap_image<tag>(ctx, result.image);
      return reloco::unexpected(stats.error());
    }
    result.stats = *stats;
    return reloco::result<loaded>(std::move(result));
  }

  template <typename Fn> Fn function(const loaded &lib, reloco::string_view name) {
    auto match = elf::try_find_symbol(view_of(lib.image), lib.dynamic, name);
    EXPECT_TRUE(match.has_value());
    if (!match.has_value()) {
      return nullptr;
    }
    EXPECT_EQ(match->sym.type(), elf::stt_func);
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      return std::bit_cast<Fn>(static_cast<std::uintptr_t>(lib.image.runtime(match->sym.value)));
    }
  }

  void unload(loaded &lib) {
    rtld::unmap_image<tag>(reloco::value_ref(std::as_const(context_)), lib.image);
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
};

TEST(SegmentNames, KeepTheSuffixWithinTheBackendsLimit) {
  using microlinker::os::archetype_backend_tag;
  using microlinker::os::linux_backend_tag;
  using microlinker::os::memory_protection;
  // Haiku-sized (31 characters): the file name gives way, "_seg2rx" stays.
  const microlinker::rtld::detail::segment_name<archetype_backend_tag> haiku(
      "libmicrolinker_rather_long_name.so", 2, memory_protection{.read = true, .execute = true});
  EXPECT_EQ(str(haiku.view()), "libmicrolinker_rather_lo_seg2rx");
  const microlinker::rtld::detail::segment_name<linux_backend_tag> linux_name(
      "libmicrolinker_rather_long_name.so", 0, memory_protection{.read = true, .write = true});
  EXPECT_EQ(str(linux_name.view()), "libmicrolinker_rather_long_name.so_seg0rw");
  const microlinker::rtld::detail::segment_name<linux_backend_tag> short_name("a.so", 1,
                                                                              memory_protection{.read = true});
  EXPECT_EQ(str(short_name.view()), "a.so_seg1ro");
}

TEST_P(LoadFixture, MapsRelocatesAndRuns) {
  auto lib = load(GetParam());
  ASSERT_TRUE(lib.has_value()) << static_cast<int>(lib.error());

  EXPECT_EQ(lib->dynamic.needed_count, 0U);
  EXPECT_GT(lib->stats.relative, 0U);
  EXPECT_GT(lib->stats.symbolic, 0U);
  EXPECT_NE(lib->image.load_bias, 0U);
  EXPECT_GE(lib->image.segments.size(), 2U);

  using binary_fn = int (*)(int, int);
  using nullary_fn = int (*)();
  using message_fn = const char *(*)(int);

  const auto add = function<binary_fn>(*lib, "fixture_add");
  const auto call_add = function<binary_fn>(*lib, "fixture_call_add");
  const auto through_table = function<binary_fn>(*lib, "fixture_call_through_table");
  const auto increment = function<nullary_fn>(*lib, "fixture_increment");
  const auto message = function<message_fn>(*lib, "fixture_message");
  ASSERT_NE(add, nullptr);
  ASSERT_NE(call_add, nullptr);
  ASSERT_NE(through_table, nullptr);
  ASSERT_NE(increment, nullptr);
  ASSERT_NE(message, nullptr);

  EXPECT_EQ(add(2, 3), 5);
  EXPECT_EQ(call_add(2, 3), 10);     // JUMP_SLOT
  EXPECT_EQ(through_table(4, 5), 9); // word relocation against fixture_add
  EXPECT_EQ(increment(), 41);        // GLOB_DAT for fixture_value; the .bss counter starts at zero
  EXPECT_EQ(increment(), 42);
  RELOCO_UNSAFE("fixture_message returns NUL-terminated strings of the library, which is still loaded") {
    EXPECT_EQ(message(0)[0], 'h'); // RELATIVE / RELR pointers to internal data
    EXPECT_EQ(message(1)[0], 'e');
  }

  unload(*lib);
}

TEST_P(LoadFixture, ReportsSonameAndMissingSymbols) {
  auto lib = load(GetParam());
  ASSERT_TRUE(lib.has_value());
  const elf::image_view view = view_of(lib->image);
  auto soname = lib->dynamic.try_soname(view);
  ASSERT_TRUE(soname.has_value());
  EXPECT_TRUE(soname->starts_with("libmicrolinker_fixture_"));

  auto missing = elf::try_find_symbol(view, lib->dynamic, "no_such_symbol");
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error(), reloco::error::not_found);

  auto data = elf::try_find_symbol(view, lib->dynamic, "fixture_value");
  ASSERT_TRUE(data.has_value());
  EXPECT_EQ(data->sym.type(), elf::stt_object);
  unload(*lib);
}

TEST_P(LoadFixture, RefusesWritesOutsideWritableSegments) {
  auto lib = load(GetParam());
  ASSERT_TRUE(lib.has_value());
  const elf::image_view view = view_of(lib->image);
  auto add = elf::try_find_symbol(view, lib->dynamic, "fixture_add");
  ASSERT_TRUE(add.has_value());
  // Code is in a read-only segment: a relocation aimed at it must be rejected, not applied.
  auto write = view.try_write_word(add->sym.value, 0);
  ASSERT_FALSE(write.has_value());
  EXPECT_EQ(write.error(), reloco::error::permission_denied);
  unload(*lib);
}

INSTANTIATE_TEST_SUITE_P(HashStyles, LoadFixture, ::testing::Values(MICROLINKER_FIXTURE_GNU, MICROLINKER_FIXTURE_SYSV));

TEST(LoadFixtureLayout, HashTablesAndRelrMatchTheLinkOptions) {
  auto context = backend::try_create_context();
  ASSERT_TRUE(context.has_value());
  reloco::value_ref ctx(std::as_const(*context));
  rtld::loader_heap<tag> heap(ctx);

  auto gnu = map(ctx, MICROLINKER_FIXTURE_GNU, heap.ref());
  ASSERT_TRUE(gnu.has_value());
  auto gnu_dynamic = elf::dynamic_info::try_parse(view_of(*gnu), gnu->dynamic.vaddr, gnu->dynamic.size);
  ASSERT_TRUE(gnu_dynamic.has_value());
  EXPECT_NE(gnu_dynamic->gnu_hash, 0U);
  EXPECT_EQ(gnu_dynamic->hash, 0U);
#if defined(MICROLINKER_FIXTURE_HAS_RELR)
  EXPECT_TRUE(gnu_dynamic->relr.present()); // RELATIVE relocations packed as DT_RELR
#endif
  rtld::unmap_image<tag>(ctx, *gnu);

  auto sysv = map(ctx, MICROLINKER_FIXTURE_SYSV, heap.ref());
  ASSERT_TRUE(sysv.has_value());
  auto sysv_dynamic = elf::dynamic_info::try_parse(view_of(*sysv), sysv->dynamic.vaddr, sysv->dynamic.size);
  ASSERT_TRUE(sysv_dynamic.has_value());
  EXPECT_EQ(sysv_dynamic->gnu_hash, 0U);
  EXPECT_NE(sysv_dynamic->hash, 0U);
  EXPECT_FALSE(sysv_dynamic->relr.present());
  rtld::unmap_image<tag>(ctx, *sysv);
}

} // namespace
