// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// open_from: dlopen and dlmopen on behalf of a caller. A bare name is searched in the calling object's paths
// (DT_RUNPATH here), and MICROLINKER_NAMESPACE_CALLER is the caller's namespace.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld_abi.h>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <memory>
#include <string>

namespace {

using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

class OpenFrom : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
    reset_debugger();
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      ld_ = microlinker::test::pinned_loader<tag>(
          context_, *heap_, rtld::loader_options{.system_path = "/nonexistent", .publish_to_debugger = false});
    }
    ASSERT_TRUE(ld_->try_activate().has_value());
    ops_ = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
    ASSERT_TRUE(MICROLINKER_RTLD_HAS(ops_, open_from));
  }

  /// An address inside object `handle` (its program headers), as a return address into it would be.
  const void *inside(void *handle) const {
    RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                  "NUL-terminated names and buffers that outlive each call") {
      microlinker_phdr_info info{};
      ops_->handle_phdr(
          handle,
          [](microlinker_phdr_info *phdr, std::size_t, void *data) -> int {
            *static_cast<microlinker_phdr_info *>(data) = *phdr;
            return 0;
          },
          &info);
      return info.phdr;
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  reloco::unique_ptr<loader> ld_;
  const microlinker_rtld_ops *ops_ = nullptr;
  std::array<char, MICROLINKER_RTLD_ERROR_SIZE> error_{};
};

TEST_F(OpenFrom, ABareNameIsSearchedInTheCallersPaths) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                "NUL-terminated names and buffers that outlive each call") {
    void *const top = ops_->open(MICROLINKER_NAMESPACE_BASE, MICROLINKER_FIXTURE_TOP, 0, error_.data(), error_.size());
    ASSERT_NE(top, nullptr) << error_.data();
    // In a new namespace dep_a is not loaded yet: only top's DT_RUNPATH ($ORIGIN/deps) finds it.
    void *const found = ops_->open_from(MICROLINKER_NAMESPACE_NEW, "libmicrolinker_dep_a.so", 0, inside(top),
                                        error_.data(), error_.size());
    ASSERT_NE(found, nullptr) << error_.data();
    EXPECT_NE(ops_->handle_namespace(found), MICROLINKER_NAMESPACE_BASE);
    EXPECT_EQ(ops_->close(found, error_.data(), error_.size()), 0);
    // Without a caller (or with open) only the library and system paths are searched.
    EXPECT_EQ(
        ops_->open_from(MICROLINKER_NAMESPACE_NEW, "libmicrolinker_dep_a.so", 0, nullptr, error_.data(), error_.size()),
        nullptr);
    EXPECT_NE(std::string(error_.data()).find("libmicrolinker_dep_a.so"), std::string::npos) << error_.data();
    EXPECT_EQ(ops_->open(MICROLINKER_NAMESPACE_NEW, "libmicrolinker_dep_a.so", 0, error_.data(), error_.size()),
              nullptr);
    EXPECT_EQ(ops_->close(top, error_.data(), error_.size()), 0);
  }
}

TEST_F(OpenFrom, TheCallersNamespaceIsWhereTheCallerLives) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                "NUL-terminated names and buffers that outlive each call") {
    // top in a namespace of its own, as dlmopen(LM_ID_NEWLM) puts it.
    void *const top = ops_->open(MICROLINKER_NAMESPACE_NEW, MICROLINKER_FIXTURE_TOP, 0, error_.data(), error_.size());
    ASSERT_NE(top, nullptr) << error_.data();
    const long ns = ops_->handle_namespace(top);
    ASSERT_GT(ns, MICROLINKER_NAMESPACE_BASE);
    // dlopen from top: dep_a is top's dependency in that namespace, found by soname there.
    void *const dep = ops_->open_from(MICROLINKER_NAMESPACE_CALLER, "libmicrolinker_dep_a.so", 0, inside(top),
                                      error_.data(), error_.size());
    ASSERT_NE(dep, nullptr) << error_.data();
    EXPECT_EQ(ops_->handle_namespace(dep), ns);
    EXPECT_EQ(ops_->close(dep, error_.data(), error_.size()), 0);
    // A caller in no loaded object (this test) is in the base namespace, where dep_a is not loaded and not found.
    int local = 0;
    EXPECT_EQ(ops_->open_from(MICROLINKER_NAMESPACE_CALLER, "libmicrolinker_dep_a.so", 0, &local, error_.data(),
                              error_.size()),
              nullptr);
    EXPECT_EQ(ops_->close(top, error_.data(), error_.size()), 0);
  }
}

TEST_F(OpenFrom, TheCppApiTakesTheOpener) {
  auto top = ld_->try_open(MICROLINKER_FIXTURE_TOP, {});
  ASSERT_TRUE(top.has_value()) << str(ld_->state()->last_error());
  unsigned long phdr = 0;
  {
    const auto state = ld_->state();
    const rtld::loaded_object &object = state->object(*top);
    phdr = object.image.runtime(object.image.phdr);
  }
  auto opener = ld_->try_find_object(phdr);
  ASSERT_TRUE(opener.has_value());
  EXPECT_EQ(*opener, *top);
  auto dep = ld_->try_open("libmicrolinker_dep_a.so", {}, rtld::new_namespace, *opener);
  ASSERT_TRUE(dep.has_value()) << str(ld_->state()->last_error());
  EXPECT_TRUE(ld_->try_close(*dep).has_value());
  EXPECT_FALSE(ld_->try_open("libmicrolinker_dep_a.so", {}, rtld::new_namespace).has_value());
  // The opener's DT_RUNPATH finds the root only, as with glibc: dep_b's own dependency is searched in dep_b's
  // paths (it has none), so it is not found.
  EXPECT_FALSE(ld_->try_open("libmicrolinker_dep_b.so", {}, rtld::new_namespace, *opener).has_value());
  EXPECT_NE(str(ld_->state()->last_error()).find("cannot load libmicrolinker_dep_a.so (needed by"), std::string::npos)
      << str(ld_->state()->last_error());
  EXPECT_TRUE(ld_->try_close(*top).has_value());
}

} // namespace
