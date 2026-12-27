// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Link-map namespaces (dlmopen): separate copies and scopes per namespace, dependencies resolved inside the
// namespace, a namespace ending with its last object, the backend's limit, the debugger's r_debug_extended
// chain, and the libc interface's namespace members.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/search.hpp>
#include <microlinker/rtld_abi.h>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <memory>
#include <string>
#include <vector>

namespace {

using microlinker::test::debugger;
using microlinker::test::debugger_extended;
using microlinker::test::names_in;
using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;
using int_function = int (*)();

class Namespaces : public ::testing::Test {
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
      ld_ = microlinker::test::pinned_loader<tag>(context_, *heap_, rtld::loader_options{});
    }
  }

  rtld::object_id open(reloco::string_view path, rtld::open_mode mode, rtld::namespace_id ns) {
    auto id = ld_->try_open(path, mode, ns);
    EXPECT_TRUE(id.has_value()) << str(ld_->state()->last_error());
    return id.has_value() ? *id : rtld::no_object;
  }

  static unsigned long address(reloco::result<unsigned long> found) {
    EXPECT_TRUE(found.has_value());
    return found.has_value() ? *found : 0UL;
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  reloco::unique_ptr<loader> ld_;
};

TEST_F(Namespaces, EachNamespaceLoadsItsOwnCopyWithItsOwnScope) {
  const rtld::object_id base = open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true}, rtld::base_namespace);
  const rtld::object_id other = open(MICROLINKER_FIXTURE_SCOPE_A, {}, rtld::new_namespace);
  ASSERT_NE(other, base); // a second copy, not the base namespace's
  const rtld::namespace_id ns = ld_->namespace_of(other);
  EXPECT_NE(ns, rtld::base_namespace);
  EXPECT_NE(ld_->state()->object(other).image.load_bias, ld_->state()->object(base).image.load_bias);
  // The new copy is local in its namespace; the base namespace's global scope does not reach it.
  EXPECT_EQ(ld_->try_lookup("scope_which", {}, ns).error(), reloco::error::not_found);
  const unsigned long in_base = address(ld_->try_lookup("scope_which"));
  EXPECT_EQ(open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true}, ns), other); // a reopen in that namespace
  const unsigned long in_other = address(ld_->try_lookup("scope_which", {}, ns));
  EXPECT_NE(in_base, in_other);
  RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
    EXPECT_EQ(std::bit_cast<int_function>(in_other)(), 1);
  }
  EXPECT_EQ(ld_->state()->scope(ns).size(), 1U);
  EXPECT_EQ(ld_->state()->scope().size(), 1U);
}

TEST_F(Namespaces, DependenciesAreResolvedInsideTheNamespace) {
  open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true}, rtld::base_namespace);
  const rtld::object_id top = open(MICROLINKER_FIXTURE_NEXT_TOP, {}, rtld::new_namespace);
  EXPECT_EQ(ld_->object_count(), 4U); // next_top with its own scope_a and scope_b
  const auto state = ld_->state();
  for (const rtld::object_id id : state->object(top).needed) {
    EXPECT_EQ(ld_->namespace_of(id), ld_->namespace_of(top));
  }
}

TEST_F(Namespaces, ANamespaceEndsWithItsLastObjectAndItsIdIsReused) {
  const rtld::object_id first = open(MICROLINKER_FIXTURE_SCOPE_A, {}, rtld::new_namespace);
  const rtld::namespace_id ns = ld_->namespace_of(first);
  ASSERT_TRUE(ld_->try_close(first).has_value());
  EXPECT_EQ(ld_->try_open(MICROLINKER_FIXTURE_SCOPE_A, {}, ns).error(), reloco::error::invalid_argument);
  const rtld::object_id second = open(MICROLINKER_FIXTURE_SCOPE_B, {}, rtld::new_namespace);
  EXPECT_EQ(ld_->namespace_of(second), ns);
}

TEST_F(Namespaces, AFailedOpenLeavesNoNamespaceBehind) {
  ASSERT_FALSE(ld_->try_open(MICROLINKER_FIXTURE_SCOPE_USER, {}, rtld::new_namespace).has_value()); // undefined
  EXPECT_EQ(debugger_extended().r_next, nullptr);
  const rtld::object_id next = open(MICROLINKER_FIXTURE_SCOPE_A, {}, rtld::new_namespace);
  EXPECT_EQ(ld_->namespace_of(next), 1U);
}

TEST_F(Namespaces, TheBackendLimitsHowManyExist) {
  constexpr std::size_t limit = microlinker::os::namespace_limit<tag>();
  static_assert(limit == 16U);
  for (std::size_t made = 1; made < limit; ++made) {
    open(MICROLINKER_FIXTURE_SCOPE_A, {}, rtld::new_namespace);
  }
  auto over = ld_->try_open(MICROLINKER_FIXTURE_SCOPE_A, {}, rtld::new_namespace);
  ASSERT_FALSE(over.has_value());
  EXPECT_EQ(over.error(), reloco::error::resource_exhausted);
  EXPECT_EQ(ld_->object_count(), limit - 1U);
}

TEST_F(Namespaces, ANewNamespaceCannotBeOpenedGlobal) {
  EXPECT_EQ(ld_->try_open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true}, rtld::new_namespace).error(),
            reloco::error::invalid_argument);
  EXPECT_EQ(ld_->object_count(), 0U);
}

TEST_F(Namespaces, DebuggersSeeEveryNamespaceThroughTheExtendedChain) {
  RELOCO_UNSAFE("the chain links the live namespaces, and no thread changes it meanwhile") {
    open(MICROLINKER_FIXTURE_SCOPE_A, {}, rtld::base_namespace);
    EXPECT_EQ(debugger().r_version, 1);
    const rtld::object_id top = open(MICROLINKER_FIXTURE_NEXT_TOP, {}, rtld::new_namespace);
    EXPECT_EQ(debugger().r_version, 2);
    EXPECT_EQ(names_in(debugger()), std::vector<std::string>{"libmicrolinker_scope_a.so"});
    const r_debug_extended *const second = debugger_extended().r_next;
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->base.r_version, 2);
    EXPECT_EQ(second->base.r_brk, debugger().r_brk);
    EXPECT_EQ(second->base.r_state, RT_CONSISTENT);
    EXPECT_EQ(names_in(second->base),
              (std::vector<std::string>{"libmicrolinker_next_top.so", "libmicrolinker_scope_a.so",
                                        "libmicrolinker_scope_b.so"}));
    EXPECT_EQ(second->r_next, nullptr);
    ASSERT_TRUE(ld_->try_close(top).has_value());
    EXPECT_EQ(debugger_extended().r_next, nullptr); // the namespace ended
  }
}

TEST_F(Namespaces, ForEachPhdrCoversEveryNamespace) {
  open(MICROLINKER_FIXTURE_SCOPE_A, {}, rtld::base_namespace);
  open(MICROLINKER_FIXTURE_SCOPE_B, {}, rtld::new_namespace);
  std::vector<std::string> names;
  ld_->for_each_phdr([&names](const rtld::phdr_info &info) noexcept {
    names.push_back(str(rtld::file_name_of(info.name)));
    return 0;
  });
  EXPECT_EQ(names, (std::vector<std::string>{"libmicrolinker_scope_a.so", "libmicrolinker_scope_b.so"}));
}

TEST_F(Namespaces, LibcInterfaceOpensInNamespacesAndTellsThemApart) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                "NUL-terminated names and buffers that outlive each call") {
    ASSERT_TRUE(ld_->try_activate().has_value());
    const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
    ASSERT_TRUE(MICROLINKER_RTLD_HAS(ops, handle_namespace));
    std::array<char, 128> error{};
    void *const base = ops->open(MICROLINKER_NAMESPACE_BASE, MICROLINKER_FIXTURE_SCOPE_A, MICROLINKER_OPEN_GLOBAL,
                                 error.data(), error.size());
    ASSERT_NE(base, nullptr) << error.data();
    void *const other =
        ops->open(MICROLINKER_NAMESPACE_NEW, MICROLINKER_FIXTURE_SCOPE_A, 0, error.data(), error.size());
    ASSERT_NE(other, nullptr) << error.data();
    EXPECT_EQ(ops->handle_namespace(base), 0L);
    const long lmid = ops->handle_namespace(other);
    EXPECT_GT(lmid, 0L);
    EXPECT_EQ(ops->handle_namespace(error.data()), -1L);
    EXPECT_EQ(ops->open(lmid, MICROLINKER_FIXTURE_SCOPE_A, MICROLINKER_OPEN_GLOBAL, error.data(), error.size()), other);

    void *const in_base = ops->symbol(base, "scope_a_only", nullptr, nullptr, error.data(), error.size());
    void *const in_other = ops->symbol(other, "scope_a_only", nullptr, nullptr, error.data(), error.size());
    ASSERT_NE(in_base, nullptr);
    ASSERT_NE(in_other, nullptr);
    EXPECT_EQ(ops->is_initial_namespace(in_base), 1);
    EXPECT_EQ(ops->is_initial_namespace(in_other), 0);
    EXPECT_EQ(ops->is_initial_namespace(error.data()), 1); // outside every loaded object
    // RTLD_DEFAULT searches the caller's namespace.
    EXPECT_EQ(ops->symbol(MICROLINKER_HANDLE_DEFAULT, "scope_a_only", nullptr, in_other, error.data(), error.size()),
              in_other);
    EXPECT_EQ(ops->symbol(MICROLINKER_HANDLE_DEFAULT, "scope_a_only", nullptr, in_base, error.data(), error.size()),
              in_base);
    EXPECT_EQ(ops->open(7L, MICROLINKER_FIXTURE_SCOPE_A, 0, error.data(), error.size()), nullptr);
    EXPECT_STREQ(error.data(), "invalid namespace");
    EXPECT_EQ(ops->close(other, error.data(), error.size()), 0);
    EXPECT_EQ(ops->close(other, error.data(), error.size()), 0);
    EXPECT_EQ(ops->close(base, error.data(), error.size()), 0);
    EXPECT_EQ(ld_->object_count(), 0U);
  }
}

} // namespace
