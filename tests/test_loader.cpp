// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Loading dependency trees through the Linux backend: breadth-first order, search paths, interposition, weak and
// strong undefined references, rollback, and publication to the debugger.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/search.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <unistd.h>

#include <bit>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

using microlinker::test::debugger;
using microlinker::test::names_in;
using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

class Loader : public ::testing::Test {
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

  reloco::unique_ptr<loader> make(rtld::loader_options options = {}) {
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      return microlinker::test::pinned_loader<tag>(context_, *heap_, options);
    }
  }

  template <typename Fn> static Fn function(loader &ld, reloco::string_view name) {
    auto address = ld.try_lookup(name);
    EXPECT_TRUE(address.has_value()) << str(name);
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      return address.has_value() ? std::bit_cast<Fn>(static_cast<std::uintptr_t>(*address)) : nullptr;
    }
  }

  static std::string name_of(const loader &ld, rtld::object_id id) {
    const auto state = ld.state();
    return str(rtld::file_name_of(state->object(id).path_view()));
  }

  static std::vector<std::string> scope_names(const loader &ld) {
    std::vector<std::string> names;
    const auto state = ld.state();
    for (const rtld::object_id id : state->scope()) {
      names.push_back(name_of(ld, id));
    }
    return names;
  }

  static std::string error_of(const loader &ld) { return str(ld.state()->last_error()); }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
};

TEST_F(Loader, LoadsADiamondBreadthFirstThroughRunpath) {
  auto ld = make();
  auto top = ld->try_load(MICROLINKER_FIXTURE_TOP);
  ASSERT_TRUE(top.has_value()) << error_of(*ld);
  EXPECT_EQ(*top, 0U);
  EXPECT_EQ(ld->object_count(), 3U); // dep_a is needed twice but loaded once
  EXPECT_EQ(scope_names(*ld), (std::vector<std::string>{"libmicrolinker_top.so", "libmicrolinker_dep_b.so",
                                                         "libmicrolinker_dep_a.so"}));
  // dep_b's own DT_NEEDED resolved to the dep_a that top's list had already loaded.
  ASSERT_EQ(ld->state()->object(1).needed.size(), 1U);
  EXPECT_EQ(ld->state()->object(1).needed[0], 2U);

  using unary = int (*)(int);
  using nullary = int (*)();
  EXPECT_EQ(function<unary>(*ld, "top_entry")(5), 2 * 5 + 1 + 7); // top -> dep_b -> dep_a, plus dep_a's data
  EXPECT_EQ(function<nullary>(*ld, "top_weak_is_null")(), 1);    // weak undefined binds to 0
}

TEST_F(Loader, FirstDefinitionInLoadOrderInterposesForEveryObject) {
  auto ld = make();
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_TOP).has_value()) << error_of(*ld);
  using nullary = int (*)();
  EXPECT_EQ(function<nullary>(*ld, "fixture_dup")(), 2); // dep_b's, which comes before dep_a in scope
  EXPECT_EQ(function<nullary>(*ld, "top_dup")(), 2);
  EXPECT_EQ(function<nullary>(*ld, "dep_a_dup")(), 2); // dep_a's call to its own function binds to dep_b's
}

TEST_F(Loader, SearchesTheLibraryPathAndReusesLoadedObjects) {
  auto ld = make(rtld::loader_options{.library_path = "/nonexistent:" MICROLINKER_FIXTURE_DEPS_DIR});
  auto dep_a = ld->try_load("libmicrolinker_dep_a.so");
  ASSERT_TRUE(dep_a.has_value()) << error_of(*ld);
  EXPECT_EQ(*dep_a, 0U);
  auto again = ld->try_load("libmicrolinker_dep_a.so");
  ASSERT_TRUE(again.has_value());
  EXPECT_EQ(*again, 0U);

  auto top = ld->try_load(MICROLINKER_FIXTURE_TOP);
  ASSERT_TRUE(top.has_value()) << error_of(*ld);
  EXPECT_EQ(*top, 1U);
  EXPECT_EQ(ld->object_count(), 3U);
  EXPECT_EQ(scope_names(*ld), (std::vector<std::string>{"libmicrolinker_dep_a.so", "libmicrolinker_top.so",
                                                         "libmicrolinker_dep_b.so"}));
  using unary = int (*)(int);
  using nullary = int (*)();
  EXPECT_EQ(function<unary>(*ld, "top_entry")(1), 2 + 1 + 7);
  // dep_a was loaded on its own first, so here its fixture_dup is the first in scope, and dep_a's own call (bound
  // when dep_a was relocated, before dep_b existed) stays with it.
  EXPECT_EQ(function<nullary>(*ld, "fixture_dup")(), 1);
  EXPECT_EQ(function<nullary>(*ld, "dep_a_dup")(), 1);
}

TEST_F(Loader, UndefinedStrongSymbolFailsAndNamesIt) {
  auto ld = make();
  auto loaded = ld->try_load(MICROLINKER_FIXTURE_UNDEFINED_STRONG);
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error(), reloco::error::not_found);
  EXPECT_NE(error_of(*ld).find("undefined symbol fixture_undefined_strong"), std::string::npos) << error_of(*ld);
  EXPECT_NE(error_of(*ld).find("libmicrolinker_undefined_strong.so"), std::string::npos) << error_of(*ld);
  EXPECT_EQ(ld->object_count(), 0U); // rolled back
}

TEST_F(Loader, MissingDependencyRollsBackEverythingThisLoadMapped) {
  auto ld = make();
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_TOP).has_value()) << error_of(*ld);
  ASSERT_EQ(ld->object_count(), 3U);
  auto loaded = ld->try_load(MICROLINKER_FIXTURE_NEEDS_MISSING);
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error(), reloco::error::not_found);
  EXPECT_NE(error_of(*ld).find("cannot load libmicrolinker_missing_stub.so"), std::string::npos) << error_of(*ld);
  EXPECT_EQ(ld->object_count(), 3U); // the earlier load is untouched
  EXPECT_EQ(ld->state()->scope().size(), 3U);
  using unary = int (*)(int);
  EXPECT_EQ(function<unary>(*ld, "top_entry")(2), 4 + 1 + 7);
}

TEST_F(Loader, NonexistentPathFails) {
  auto ld = make();
  auto loaded = ld->try_load("/nonexistent/libnothing.so");
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(ld->object_count(), 0U);
  EXPECT_NE(error_of(*ld).find("cannot load /nonexistent/libnothing.so"), std::string::npos);
}

TEST_F(Loader, PublishesObjectsToTheDebuggerAndRemovesThemOnUnload) {
  {
    auto ld = make();
    ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_TOP).has_value()) << error_of(*ld);
    EXPECT_EQ(names_in(debugger()), (std::vector<std::string>{"libmicrolinker_top.so", "libmicrolinker_dep_b.so",
                                                              "libmicrolinker_dep_a.so"}));
    EXPECT_EQ(debugger().r_state, RT_CONSISTENT);
    const link_map *first = debugger().r_map;
    ASSERT_NE(first, nullptr);
    RELOCO_UNSAFE("the list links the live objects' link maps, and nothing changes it meanwhile") {
      EXPECT_EQ(first->l_addr, static_cast<std::uintptr_t>(ld->state()->object(0).image.load_bias));
      EXPECT_EQ(first->l_prev, nullptr);
      ASSERT_NE(first->l_next, nullptr);
      EXPECT_EQ(first->l_next->l_prev, first);
    }
  }
  EXPECT_TRUE(names_in(debugger()).empty());
  EXPECT_EQ(debugger().r_state, RT_CONSISTENT);
}

TEST_F(Loader, FailedLoadsAreNeverPublished) {
  auto ld = make();
  ASSERT_FALSE(ld->try_load(MICROLINKER_FIXTURE_NEEDS_MISSING).has_value());
  EXPECT_TRUE(names_in(debugger()).empty());
}

// One file under several names (symlink, hard link): loaded once per namespace, by file identity. The links sit
// next to the fixture, so that the hard link is on the same file system.
class FileIdentity : public Loader {
protected:
  void SetUp() override {
    Loader::SetUp();
    const std::filesystem::path original(MICROLINKER_FIXTURE_GNU);
    dir_ = original.parent_path() / ("identity_links_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directory(dir_);
    std::filesystem::create_symlink(original, dir_ / "alias.so");
    std::filesystem::create_hard_link(original, dir_ / "hard.so");
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::string link(const char *name) const { return (dir_ / name).string(); }

  std::filesystem::path dir_;
};

TEST_F(FileIdentity, OneFileUnderOtherNamesIsLoadedOnce) {
  auto ld = make();
  auto original = ld->try_open(MICROLINKER_FIXTURE_GNU, {});
  ASSERT_TRUE(original.has_value()) << error_of(*ld);
  const std::string alias = link("alias.so");
  const std::string hard = link("hard.so");
  auto via_symlink = ld->try_open(reloco::string_view(alias.c_str()), {});
  auto via_hard_link = ld->try_open(reloco::string_view(hard.c_str()), {});
  ASSERT_TRUE(via_symlink.has_value());
  ASSERT_TRUE(via_hard_link.has_value());
  EXPECT_EQ(*via_symlink, *original);
  EXPECT_EQ(*via_hard_link, *original);
  EXPECT_EQ(ld->state()->object(*original).open_count, 3U); // every open counted, so every close balances one
  EXPECT_TRUE(ld->try_close(*original).has_value());
  EXPECT_TRUE(ld->try_close(*original).has_value());
  EXPECT_TRUE(ld->try_close(*original).has_value());
  EXPECT_FALSE(ld->try_close(*original).has_value()); // unloaded with the last close
}

TEST_F(FileIdentity, NoLoadFindsALoadedFileUnderAnotherPath) {
  auto ld = make();
  const std::string alias = link("alias.so");
  EXPECT_FALSE(ld->try_open(reloco::string_view(alias.c_str()), {.noload = true}).has_value());
  auto original = ld->try_open(MICROLINKER_FIXTURE_GNU, {});
  ASSERT_TRUE(original.has_value());
  auto found = ld->try_open(reloco::string_view(alias.c_str()), {.noload = true});
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(*found, *original);
}

TEST_F(FileIdentity, EachNamespaceStillLoadsItsOwnCopy) {
  auto ld = make();
  auto base = ld->try_open(MICROLINKER_FIXTURE_GNU, {});
  ASSERT_TRUE(base.has_value());
  const std::string alias = link("alias.so");
  auto other = ld->try_open(reloco::string_view(alias.c_str()), {}, rtld::new_namespace);
  ASSERT_TRUE(other.has_value()) << error_of(*ld);
  EXPECT_NE(*other, *base);
  EXPECT_NE(ld->state()->object(*other).image.load_bias, ld->state()->object(*base).image.load_bias);
}

} // namespace
