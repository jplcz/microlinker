// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Saved symbol bindings: what is saved, when it is used, and that a damaged file does no harm.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/binding_cache.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"
#include "test_heap.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <utility>

namespace {

using microlinker::test::str;
namespace rtld = microlinker::rtld;
namespace os = microlinker::os;
namespace fs = std::filesystem;
using tag = os::linux_backend_tag;
using backend = os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

constexpr rtld::open_mode global{.global = true};

class BindingCache : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    std::string pattern = (fs::temp_directory_path() / "microlinker-bindings-XXXXXX").string();
    RELOCO_UNSAFE("pattern ends in NUL and is only changed in place") { ASSERT_NE(::mkdtemp(pattern.data()), nullptr); }
    directory_ = pattern;
    ASSERT_LT(directory_.size(), context_.bindings_directory.size());
    for (std::size_t index = 0; index < directory_.size(); ++index) {
      context_.bindings_directory[index] = directory_.at(index);
    }
  }
  void TearDown() override { fs::remove_all(directory_); }

  [[nodiscard]] std::size_t files() const {
    const fs::directory_iterator all(directory_);
    return static_cast<std::size_t>(std::distance(begin(all), end(all)));
  }
  /// The file of the bindings of scope_user, the only object here that refers to others.
  [[nodiscard]] fs::path saved() const {
    for (const auto &entry : fs::directory_iterator(directory_)) {
      if (entry.path().filename().string().find("scope_user") != std::string::npos) {
        return entry.path();
      }
    }
    return {};
  }

  struct outcome {
    int which = 0;          ///< What scope_user's reference to scope_which leads to.
    std::size_t reused = 0; ///< Its references bound as saved.
  };
  /// Opens `providers` globally, then scope_user, which refers to scope_which.
  template <std::size_t N>
  [[nodiscard]] outcome run(const reloco::array<reloco::string_view, N> &providers,
                            rtld::loader_options options = {}) const {
    options.publish_to_debugger = false;
    const rtld::loader_heap<tag> heap{reloco::value_ref(std::as_const(context_))};
    loader ld(reloco::value_ref(std::as_const(context_)), heap.ref(), options);
    for (const reloco::string_view provider : providers) {
      EXPECT_TRUE(ld.try_open(provider, global).has_value()) << str(ld.state()->last_error());
    }
    const std::size_t before = ld.state()->bindings_reused(); // the providers' own
    auto user = ld.try_open(MICROLINKER_FIXTURE_SCOPE_USER, {});
    EXPECT_TRUE(user.has_value()) << str(ld.state()->last_error());
    if (!user.has_value()) {
      return {};
    }
    auto call = ld.try_lookup_in(*user, "scope_user_call");
    EXPECT_TRUE(call.has_value());
    outcome result{.which = 0, .reused = ld.state()->bindings_reused() - before};
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      result.which = std::bit_cast<int (*)()>(*call)();
    }
    return result;
  }

  backend::context_type context_{};
  std::string directory_;
  static constexpr reloco::array<reloco::string_view, 1> a{MICROLINKER_FIXTURE_SCOPE_A};
  static constexpr reloco::array<reloco::string_view, 1> b{MICROLINKER_FIXTURE_SCOPE_B};
  static constexpr reloco::array<reloco::string_view, 2> b_then_a{MICROLINKER_FIXTURE_SCOPE_B,
                                                                  MICROLINKER_FIXTURE_SCOPE_A};
};

TEST_F(BindingCache, TheSecondStartUsesWhatTheFirstOneSaved) {
  const outcome first = run(a);
  EXPECT_EQ(first.which, 1);
  EXPECT_EQ(first.reused, 0U);
  const std::size_t kept = files();
  EXPECT_FALSE(saved().empty());
  EXPECT_EQ(fs::status(saved()).permissions(), fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
  const outcome second = run(a);
  EXPECT_EQ(second.which, 1);
  EXPECT_GE(second.reused, 1U);
  EXPECT_EQ(files(), kept); // nothing new to save
}

TEST_F(BindingCache, AnotherScopeIsAnotherKey) {
  EXPECT_EQ(run(a).which, 1);
  const outcome other = run(b);
  EXPECT_EQ(other.which, 2);
  EXPECT_EQ(other.reused, 0U);
  EXPECT_EQ(run(b_then_a).which, 2);
  EXPECT_EQ(run(a).which, 1);
  const outcome again = run(b_then_a);
  EXPECT_EQ(again.which, 2);
  EXPECT_GE(again.reused, 1U);
}

TEST_F(BindingCache, IsOffWithoutADirectoryAndWhenNotWanted) {
  EXPECT_EQ(run(a, {.cache_bindings = false}).which, 1);
  EXPECT_EQ(run(a, {.secure = true}).which, 1);
  EXPECT_EQ(files(), 0U);
  context_.bindings_directory[0] = '\0';
  EXPECT_EQ(run(a).which, 1);
  EXPECT_EQ(run(a).reused, 0U);
}

TEST_F(BindingCache, ADamagedFileDoesNoHarm) {
  EXPECT_EQ(run(a).which, 1);
  const fs::path file = saved();
  std::string good;
  {
    std::ifstream in(file, std::ios::binary);
    std::ostringstream all;
    all << in.rdbuf();
    good = all.str();
  }
  constexpr std::size_t header = rtld::binding_table::header_entries * sizeof(rtld::cached_binding);
  ASSERT_GT(good.size(), header);
  const auto replace = [&file](const std::string &bytes) {
    fs::remove(file);
    std::ofstream(file, std::ios::binary) << bytes;
    fs::permissions(file, fs::perms::owner_read);
  };
  // Every small number in both halves of every entry: other objects, other symbols, places that do not exist.
  for (const char object : {'\0', '\1', '\2', '\3', '\4', '\x7f', '\xff'}) {
    for (const char symbol : {'\0', '\1', '\2', '\3', '\4', '\5', '\x7f', '\xff'}) {
      std::string bad = good;
      for (std::size_t at = header; at + 8U <= bad.size(); at += 8U) {
        for (std::size_t byte = 0; byte < 8U; ++byte) {
          const char value = byte < 4U ? object : symbol;
          const bool low = std::endian::native == std::endian::little ? byte % 4U == 0U : byte % 4U == 3U;
          bad.at(at + byte) = low || value == '\xff' ? value : '\0';
        }
      }
      replace(bad);
      EXPECT_EQ(run(a).which, 1) << int{object} << ' ' << int{symbol};
    }
  }
  // Another key's contents, a wrong size, and nothing at all.
  std::string other_key = good;
  other_key.at(sizeof(rtld::cached_binding)) = static_cast<char>(other_key.at(sizeof(rtld::cached_binding)) ^ 1);
  for (const std::string &bad : {other_key, good.substr(0, good.size() - 1U), good + "x", std::string()}) {
    replace(bad);
    const outcome result = run(a);
    EXPECT_EQ(result.which, 1);
    EXPECT_EQ(result.reused, 0U);
  }
  replace(good);
  EXPECT_GE(run(a).reused, 1U);
}

TEST_F(BindingCache, FilesThatOthersCanWriteAreNotRead) {
  EXPECT_EQ(run(a).which, 1);
  fs::permissions(saved(), fs::perms::owner_read | fs::perms::group_write);
  EXPECT_EQ(run(a).reused, 0U);
}

TEST(BindingTable, HoldsItsSizeAndKey) {
  rtld::binding_table table(microlinker::test::test_heap());
  EXPECT_FALSE(table.valid(0, 0));
  ASSERT_TRUE(table.try_reset(0x123456789abcdef0U, 3).has_value());
  EXPECT_TRUE(table.valid(0x123456789abcdef0U, 3));
  EXPECT_FALSE(table.valid(0x123456789abcdef0U, 2));
  EXPECT_FALSE(table.valid(0x123456789abcdef1U, 3));
  table.set(2, {.object = 5, .symbol = 6});
  table.set(3, {.object = 7, .symbol = 8}); // beyond the end: ignored
  EXPECT_EQ(table.get(2).symbol, 6U);
  EXPECT_EQ(table.get(3).object, rtld::binding_unknown);
  EXPECT_EQ(table.get(std::size_t{0} - 1U).object, rtld::binding_unknown);
  EXPECT_EQ(table.bytes().size(), 40U);
  EXPECT_FALSE(table.try_reset(1, rtld::binding_table::max_entries + 1U).has_value());
}

} // namespace
