// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Live patch bundles (fixtures/patch_bundle.cpp) for a loaded library (fixtures/patch_target.cpp).

#include "loader_support.hpp"
#include "scoped_threads.hpp"
#include "text.hpp"

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/patch_loader.hpp>

#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/string_view.hpp>
#include <reloco/unique_ptr.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>

namespace {

namespace rtld = microlinker::rtld;
using reloco::error;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using patches = rtld::patch_loader<tag>;
using function = int (*)(int);

int call(unsigned long at, int v) noexcept {
  RELOCO_UNSAFE("tests pass functions of the fixture, which have this type") { return std::bit_cast<function>(at)(v); }
}

class PatchLoader : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ and heap_ are declared before what borrows them, and are set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
      microlinker::test::reset_debugger();
      loader_ = microlinker::test::pinned_loader<tag>(context_, *heap_);
    }
    const auto target = loader_->try_load(MICROLINKER_FIXTURE_PATCH_TARGET);
    ASSERT_TRUE(target.has_value());
    target_ = *target;
  }

  unsigned long address(reloco::string_view name) const { return loader_->try_lookup(name).value(); }
  int compute(int v) const { return call(address("target_compute"), v); }

  static reloco::result<rtld::object_id> apply(patches &p, const char *bundle) {
    const std::string path = std::string(MICROLINKER_FIXTURE_PATCH_DIR) + bundle + ".so";
    RELOCO_UNSAFE("the fixtures are for this library, and no other thread calls its functions yet") {
      return p.apply(reloco::string_view(path), rtld::patch_options{.prepare = true});
    }
  }
  /// The bundle is refused, for this function if it is one, and nothing is different.
  void refused(patches &p, const char *bundle, error why, reloco::optional<std::size_t> which = {}) const {
    const std::size_t loaded = loader_->object_count();
    const auto r = apply(p, bundle);
    ASSERT_FALSE(r.has_value()) << bundle;
    EXPECT_EQ(r.error(), why) << bundle;
    EXPECT_EQ(p.failed_function().has_value(), which.has_value()) << bundle;
    EXPECT_EQ(p.failed_function().value_or(0), which.value_or(0)) << bundle;
    EXPECT_EQ(loader_->object_count(), loaded) << bundle;
    EXPECT_EQ(loader_->state()->object(target_).open_count, 1U) << bundle;
    EXPECT_EQ(compute(5), 11) << bundle;
  }
  static void unload(patches &p, rtld::object_id bundle) {
    RELOCO_UNSAFE("no thread is in it") { EXPECT_TRUE(p.unload(bundle).has_value()); }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  reloco::unique_ptr<rtld::loader<tag>> loader_;
  rtld::object_id target_ = rtld::no_object;
};

TEST_F(PatchLoader, AppliesUndoesAndAppliesAgain) {
  patches p{reloco::value_ref(*loader_), reloco::value_ref(context_)};
  EXPECT_EQ(compute(5), 11);
  const auto first = apply(p, "first");
  ASSERT_TRUE(first.has_value());
  EXPECT_TRUE(p.is_applied(*first));
  EXPECT_EQ(compute(5), 120); // (5 * 2 + 100) + 10: the new one has called the old one
  EXPECT_EQ(apply(p, "first").error(), error::already_exists);
  EXPECT_TRUE(p.is_applied(*first));
  RELOCO_UNSAFE("it is refused") { EXPECT_EQ(p.unload(*first).error(), error::busy); }

  ASSERT_TRUE(p.undo(*first).has_value());
  EXPECT_FALSE(p.is_applied(*first));
  EXPECT_EQ(compute(5), 11);
  EXPECT_EQ(p.undo(*first).error(), error::invalid_state);
  EXPECT_EQ(p.undo(target_).error(), error::invalid_argument);

  EXPECT_EQ(apply(p, "first").value(), *first);
  EXPECT_EQ(compute(5), 120);
  ASSERT_TRUE(p.undo(*first).has_value());
  unload(p, *first);
  EXPECT_FALSE(loader_->is_loaded(*first));
  EXPECT_EQ(compute(5), 11);
}

TEST_F(PatchLoader, BundlesStack) {
  patches p{reloco::value_ref(*loader_), reloco::value_ref(context_)};
  const auto first = apply(p, "first"), second = apply(p, "second");
  ASSERT_TRUE(first.has_value() && second.has_value());
  EXPECT_EQ(compute(5), 220);
  EXPECT_EQ(p.undo(*first).error(), error::busy);
  EXPECT_EQ(p.failed_function().value_or(9), 0U);
  EXPECT_TRUE(p.is_applied(*first));
  EXPECT_EQ(compute(5), 220);
  ASSERT_TRUE(p.undo(*second).has_value());
  EXPECT_EQ(compute(5), 120);
  ASSERT_TRUE(p.undo(*first).has_value());
  EXPECT_EQ(compute(5), 11);
}

TEST_F(PatchLoader, RefusesWhatDoesNotFit) {
  patches p{reloco::value_ref(*loader_), reloco::value_ref(context_)};
  refused(p, "other_version", error::executable_format_error);
  refused(p, "no_object", error::not_found);
  refused(p, "no_table", error::invalid_argument);
  refused(p, "no_function", error::not_found, 1);
  refused(p, "not_patchable", error::unsupported_operation, 1);
  refused(p, "twice", error::already_exists, 1);
  refused(p, "nothing_like_that", error::not_found);
  const auto any = apply(p, "any");
  ASSERT_TRUE(any.has_value());
  EXPECT_EQ(compute(5), 20);
}

TEST_F(PatchLoader, KeepsThePatchedLibrary) {
  patches p{reloco::value_ref(*loader_), reloco::value_ref(context_)};
  const unsigned long f = address("target_compute");
  const auto first = apply(p, "first");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(loader_->try_close(target_).has_value());
  EXPECT_TRUE(loader_->is_loaded(target_));
  EXPECT_EQ(call(f, 5), 120);
  ASSERT_TRUE(p.undo(*first).has_value());
  EXPECT_FALSE(loader_->is_loaded(target_));
  unload(p, *first);
  EXPECT_EQ(loader_->object_count(), 0U);
}

// A function without a symbol. The fixture cannot know its address: the test writes it into the table, as a build
// step would.
TEST_F(PatchLoader, FindsFunctionsByAddress) {
  patches p{reloco::value_ref(*loader_), reloco::value_ref(context_)};
  refused(p, "static_function", error::unsupported_operation, 1);
  const std::string path = std::string(MICROLINKER_FIXTURE_PATCH_DIR) + "static_function.so";
  const auto id = loader_->try_open(reloco::string_view(path), {});
  ASSERT_TRUE(id.has_value());
  unsigned long hidden = 0;
  RELOCO_UNSAFE("the fixtures define these, and stay loaded") {
    hidden = *std::bit_cast<const unsigned long *>(address("target_hidden"));
    auto &table =
        *std::bit_cast<microlinker::patch_bundle *>(loader_->try_lookup_in(*id, "microlinker_patch_bundle").value());
    table.functions[1].address = hidden - loader_->state()->object(target_).image.load_bias;
  }
  EXPECT_EQ(call(hidden, 50), 49);
  const auto applied = apply(p, "static_function");
  ASSERT_TRUE(applied.has_value());
  EXPECT_EQ(call(hidden, 50), 43);
  ASSERT_TRUE(p.undo(*applied).has_value());
  EXPECT_EQ(call(hidden, 50), 49);
}

TEST_F(PatchLoader, WhileThreadsCallTheLibrary) {
  patches p{reloco::value_ref(*loader_), reloco::value_ref(context_)};
  const auto first = apply(p, "first"); // prepares the functions
  ASSERT_TRUE(first.has_value());
  const unsigned long f = address("target_compute");
  std::atomic<bool> stop{false};
  std::atomic<unsigned long> calls{0};
  std::atomic<unsigned long> wrong{0};
  with_threads([&](scoped_threads &threads) {
    for (int i = 0; i < 3; ++i) {
      threads.spawn([&stop, &calls, &wrong, f]() noexcept {
        while (!stop.load(std::memory_order_relaxed)) {
          const int v = call(f, 5);
          // Both old, both new, or one of each.
          if (v != 11 && v != 120 && v != 111 && v != 20) {
            wrong.fetch_add(1, std::memory_order_relaxed);
          }
          calls.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    for (int round = 0; round < 200; ++round) {
      EXPECT_TRUE(p.undo(*first).has_value());
      EXPECT_TRUE(apply(p, "first").has_value());
      const unsigned long seen = calls.load(std::memory_order_relaxed);
      while (calls.load(std::memory_order_relaxed) < reloco::saturating_sum(seen, 3U)) {
      }
    }
    stop.store(true, std::memory_order_relaxed);
  });
  EXPECT_EQ(wrong.load(), 0U);
  EXPECT_GT(calls.load(), 0U);
  EXPECT_EQ(call(f, 5), 120);
}

} // namespace
