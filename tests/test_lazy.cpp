// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Lazy binding: PLT slots bound on first call through the per-architecture trampoline, with every argument
// register intact; immediate binding when lazy binding is not asked for or not allowed; an undefined function
// failing only when called; first calls from an initializer (loader lock held) and from several threads; a binding
// outside the dependencies recorded on the way.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/plt.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"
#include "scoped_threads.hpp"

#include <gtest/gtest.h>

#include <atomic>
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
using int_function = int (*)();
using long_function = long (*)();
using watch_function = void (*)(int *);

class Lazy : public ::testing::Test {
protected:
  void SetUp() override {
    if constexpr (!rtld::has_lazy_binding) {
      GTEST_SKIP() << "no lazy-binding trampoline on this architecture";
    }
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
    reset_debugger();
    make_loader({});
  }

  void make_loader(rtld::loader_options options) {
    ld_.reset();
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      ld_ = microlinker::test::pinned_loader<tag>(context_, *heap_, options);
    }
  }

  rtld::object_id open(reloco::string_view path, rtld::open_mode mode) {
    auto id = ld_->try_open(path, mode);
    EXPECT_TRUE(id.has_value()) << str(ld_->state()->last_error());
    return id.has_value() ? *id : rtld::no_object;
  }

  template <typename Fn> Fn function(rtld::object_id id, reloco::string_view name) {
    auto address = ld_->try_lookup_in(id, name);
    EXPECT_TRUE(address.has_value());
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      return address.has_value() ? std::bit_cast<Fn>(*address) : nullptr;
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  reloco::unique_ptr<loader> ld_;
};

TEST_F(Lazy, SlotsAreBoundOnTheFirstCallWithTheArgumentsIntact) {
  const rtld::object_id user = open(MICROLINKER_FIXTURE_LAZY_USER, {.global = true, .lazy = true});
  EXPECT_GT(ld_->state()->object(user).lazy_slots, 0U);
  EXPECT_EQ(function<int_function>(user, "lazy_user_initial")(), 7); // bound from the initializer, lock held
  EXPECT_EQ(function<int_function>(user, "lazy_user_call")(), 8);
  EXPECT_EQ(function<int_function>(user, "lazy_user_call")(), 8); // bound now
  EXPECT_EQ(function<long_function>(user, "lazy_user_sum")(), 204);
}

TEST_F(Lazy, ImmediateBindingUnlessAskedAndAllowed) {
  // lazy_user references functions nothing defines: binding them at once fails the open.
  auto eager = ld_->try_open(MICROLINKER_FIXTURE_LAZY_USER, {});
  ASSERT_FALSE(eager.has_value());
  EXPECT_NE(str(ld_->state()->last_error()).find("undefined symbol"), std::string::npos);
  make_loader({.allow_lazy = false}); // LD_BIND_NOW
  auto refused = ld_->try_open(MICROLINKER_FIXTURE_LAZY_USER, {.lazy = true});
  ASSERT_FALSE(refused.has_value());
  EXPECT_NE(str(ld_->state()->last_error()).find("undefined symbol"), std::string::npos);
  // What it needs binds lazily or at once alike.
  const rtld::object_id lib = open(MICROLINKER_FIXTURE_SCOPE_A, {.lazy = true});
  EXPECT_EQ(ld_->state()->object(lib).lazy_slots, 0U);
}

TEST_F(Lazy, AnUndefinedFunctionFailsOnlyWhenCalled) {
  const rtld::object_id user = open(MICROLINKER_FIXTURE_LAZY_USER, {.lazy = true});
  EXPECT_EQ(function<int_function>(user, "lazy_user_call")(), 8);
  const int_function missing = function<int_function>(user, "lazy_user_missing");
  EXPECT_EXIT(missing(), ::testing::ExitedWithCode(127), "undefined symbol: lazy_nowhere");
}

TEST_F(Lazy, ABindingOutsideTheDependenciesIsRecorded) {
  int finalized = 0;
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true});
  function<watch_function>(a, "scope_a_watch")(&finalized);
  const rtld::object_id user = open(MICROLINKER_FIXTURE_LAZY_USER, {.lazy = true});
  EXPECT_EQ(function<int_function>(user, "lazy_user_scope")(), 1); // binds under the lock: records the reldep
  ASSERT_TRUE(ld_->try_close(a).has_value());
  EXPECT_TRUE(ld_->is_loaded(a));
  EXPECT_EQ(finalized, 0);
  ASSERT_TRUE(ld_->try_close(user).has_value());
  EXPECT_FALSE(ld_->is_loaded(a));
  EXPECT_EQ(finalized, 1);
}

TEST_F(Lazy, ThreadsBindConcurrently) {
  const rtld::object_id user = open(MICROLINKER_FIXTURE_LAZY_USER, {.global = true, .lazy = true});
  const int_function call = function<int_function>(user, "lazy_user_call");
  const long_function sum = function<long_function>(user, "lazy_user_sum");
  std::atomic<bool> go{false};
  std::atomic<int> wrong{0};
  rtld::object_id other = rtld::no_object;
  with_threads([&](scoped_threads &threads) {
    for (std::size_t index = 0; index < 8U; ++index) {
      threads.spawn([&go, &wrong, call, sum, index]() noexcept {
        while (!go.load()) {
        }
        const bool right = index % 2U == 0U ? call() == 8 : sum() == 204;
        wrong.fetch_add(right ? 0 : 1);
      });
    }
    go.store(true);
    // Meanwhile, change the lookup structures the binders read.
    other = open(MICROLINKER_FIXTURE_SCOPE_B, {.global = true});
  });
  EXPECT_EQ(wrong.load(), 0);
  ASSERT_TRUE(ld_->try_close(other).has_value());
}

} // namespace
