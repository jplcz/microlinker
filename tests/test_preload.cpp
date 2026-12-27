// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The preload list: preloaded objects go to the front of the global scope and interpose objects loaded before
// them, stay loaded, and names that cannot be loaded are skipped (paths too, in secure mode).

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <memory>
#include <string>

namespace {

using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;
using int_function = int (*)();

class Preload : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
    reset_debugger();
    const std::string path(MICROLINKER_FIXTURE_SCOPE_A);
    fixtures_ = path.substr(0, path.rfind('/'));
    make({});
  }

  void make(rtld::loader_options options) {
    options.library_path = reloco::string_view(fixtures_.c_str());
    ld_.reset();
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      ld_ = microlinker::test::pinned_loader<tag>(context_, *heap_, options);
    }
  }

  std::size_t preload(reloco::string_view names) {
    auto loaded = ld_->try_preload(names);
    EXPECT_TRUE(loaded.has_value());
    return loaded.has_value() ? *loaded : 0U;
  }

  int which() {
    auto found = ld_->try_lookup("scope_which");
    EXPECT_TRUE(found.has_value());
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      return found.has_value() ? std::bit_cast<int_function>(*found)() : -1;
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::string fixtures_;
  reloco::unique_ptr<loader> ld_;
};

TEST_F(Preload, PreloadsInterposeWhatWasLoadedBefore) {
  ASSERT_TRUE(ld_->try_open(MICROLINKER_FIXTURE_SCOPE_B, {.global = true}).has_value());
  EXPECT_EQ(which(), 2);
  auto loaded = ld_->try_preload("libmicrolinker_scope_a.so");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(*loaded, 1U);
  EXPECT_EQ(which(), 1); // scope_a is first now
  const auto state = ld_->state();
  const auto scope = state->scope();
  ASSERT_FALSE(scope.empty());
  EXPECT_EQ(str(rtld::file_name_of(ld_->state()->object(scope[0]).path_view())), "libmicrolinker_scope_a.so");
}

TEST_F(Preload, NamesThatCannotBeLoadedAreSkipped) {
  auto loaded = ld_->try_preload(" libmicrolinker_nowhere.so:libmicrolinker_scope_a.so ");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(*loaded, 1U);
  EXPECT_EQ(ld_->object_count(), 1U);
}

TEST_F(Preload, PreloadsStayLoaded) {
  ASSERT_EQ(preload("libmicrolinker_scope_a.so"), 1U);
  auto again = ld_->try_open("libmicrolinker_scope_a.so", {});
  ASSERT_TRUE(again.has_value());
  ASSERT_TRUE(ld_->try_close(*again).has_value());
  ASSERT_TRUE(ld_->try_close(*again).has_value()); // the preload's own open too
  EXPECT_TRUE(ld_->is_loaded(*again));
}

TEST_F(Preload, SecureModeRefusesPaths) {
  make({.secure = true});
  EXPECT_EQ(preload(MICROLINKER_FIXTURE_SCOPE_A), 0U);
  EXPECT_EQ(preload("libmicrolinker_scope_a.so"), 0U); // the library path does not count either
  EXPECT_EQ(ld_->object_count(), 0U);
}

} // namespace
