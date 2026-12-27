// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Secure mode (setuid programs): the library path is ignored and an object's own search paths count only where
// they are absolute and free of $ORIGIN; the system path still works.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/search.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>

namespace {

using microlinker::test::directory;
using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

class Secure : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
    reset_debugger();
  }

  /// A loader whose options refer to what outlives it.
  reloco::unique_ptr<loader> make(const rtld::loader_options &options) const {
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      return microlinker::test::pinned_loader<tag>(context_, *heap_, options);
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
};

TEST(SearchPaths, TrustedEntriesAreAbsoluteWithoutTokens) {
  EXPECT_TRUE(rtld::trusted_entry("/usr/lib"));
  EXPECT_FALSE(rtld::trusted_entry("$ORIGIN"));
  EXPECT_FALSE(rtld::trusted_entry("/opt/${ORIGIN}/lib"));
  EXPECT_FALSE(rtld::trusted_entry("lib"));
  EXPECT_FALSE(rtld::trusted_entry(""));
}

TEST_F(Secure, ATestProcessIsNotPrivileged) {
  const auto plain = make({});
  EXPECT_FALSE(plain->secure());
  const auto secure = make({.secure = true});
  EXPECT_TRUE(secure->secure());
}

TEST_F(Secure, TheLibraryPathIsIgnored) {
  const std::string fixtures = directory(MICROLINKER_FIXTURE_SCOPE_A);
  const reloco::string_view path(fixtures.c_str());
  {
    const auto ld = make({.library_path = path});
    EXPECT_TRUE(ld->try_open("libmicrolinker_scope_a.so", {}).has_value());
  }
  {
    const auto ld = make({.library_path = path, .secure = true});
    EXPECT_FALSE(ld->try_open("libmicrolinker_scope_a.so", {}).has_value());
  }
  const auto ld = make({.system_path = path, .secure = true});
  EXPECT_TRUE(ld->try_open("libmicrolinker_scope_a.so", {}).has_value()) << str(ld->state()->last_error());
}

TEST_F(Secure, OriginInAnObjectsSearchPathIsNotTrusted) {
  const std::string fixtures = directory(MICROLINKER_FIXTURE_SCOPE_A);
  {
    const auto ld = make({});
    EXPECT_TRUE(ld->try_open(MICROLINKER_FIXTURE_NEXT_TOP, {}).has_value()); // DT_RUNPATH $ORIGIN
  }
  {
    const auto ld = make({.secure = true});
    ASSERT_FALSE(ld->try_open(MICROLINKER_FIXTURE_NEXT_TOP, {}).has_value());
    EXPECT_NE(str(ld->state()->last_error()).find("libmicrolinker_scope_a.so"), std::string::npos);
  }
  const auto ld = make({.system_path = reloco::string_view(fixtures.c_str()), .secure = true});
  EXPECT_TRUE(ld->try_open(MICROLINKER_FIXTURE_NEXT_TOP, {}).has_value()) << str(ld->state()->last_error());
}

} // namespace
