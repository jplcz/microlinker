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

#include <gtest/gtest.h>

#include <memory>
#include <string>

namespace {

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

std::string str(reloco::string_view text) { return {text.begin(), text.end()}; }

std::string directory(const char *path) {
  const std::string text(path);
  return text.substr(0, text.rfind('/'));
}

class Secure : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    heap_ = std::make_unique<rtld::loader_heap<tag>>(reloco::value_ref(context_));
    rtld::debug_initialize(0);
    fixtures_ = directory(MICROLINKER_FIXTURE_SCOPE_A);
  }

  loader &make(rtld::loader_options options) {
    ld_.reset();
    ld_ = std::make_unique<loader>(reloco::value_ref(context_), heap_->ref(), options);
    return *ld_;
  }

  reloco::string_view fixtures() const { return {fixtures_.c_str()}; }

  backend::context_type context_{};
  std::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::string fixtures_;
  std::unique_ptr<loader> ld_;
};

TEST(SearchPaths, TrustedEntriesAreAbsoluteWithoutTokens) {
  EXPECT_TRUE(rtld::trusted_entry("/usr/lib"));
  EXPECT_FALSE(rtld::trusted_entry("$ORIGIN"));
  EXPECT_FALSE(rtld::trusted_entry("/opt/${ORIGIN}/lib"));
  EXPECT_FALSE(rtld::trusted_entry("lib"));
  EXPECT_FALSE(rtld::trusted_entry(""));
}

TEST_F(Secure, ATestProcessIsNotPrivileged) {
  EXPECT_FALSE(make({}).secure());
  EXPECT_TRUE(make({.secure = true}).secure());
}

TEST_F(Secure, TheLibraryPathIsIgnored) {
  EXPECT_TRUE(make({.library_path = fixtures()}).try_open("libmicrolinker_scope_a.so", {}).has_value());
  EXPECT_FALSE(make({.library_path = fixtures(), .secure = true}).try_open("libmicrolinker_scope_a.so", {}).has_value());
  auto system = make({.system_path = fixtures(), .secure = true}).try_open("libmicrolinker_scope_a.so", {});
  EXPECT_TRUE(system.has_value()) << str(ld_->state()->last_error());
}

TEST_F(Secure, OriginInAnObjectsSearchPathIsNotTrusted) {
  EXPECT_TRUE(make({}).try_open(MICROLINKER_FIXTURE_NEXT_TOP, {}).has_value()); // DT_RUNPATH $ORIGIN
  auto refused = make({.secure = true}).try_open(MICROLINKER_FIXTURE_NEXT_TOP, {});
  ASSERT_FALSE(refused.has_value());
  EXPECT_NE(str(ld_->state()->last_error()).find("libmicrolinker_scope_a.so"), std::string::npos);
  auto system = make({.system_path = fixtures(), .secure = true}).try_open(MICROLINKER_FIXTURE_NEXT_TOP, {});
  EXPECT_TRUE(system.has_value()) << str(ld_->state()->last_error());
}

} // namespace
