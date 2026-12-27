// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// GNU symbol versioning: reading the version tables, version-aware lookup, binding references to the version they
// were linked against, and refusing objects whose required versions are missing.

#include <microlinker/elf/symbols.hpp>
#include <microlinker/elf/versions.hpp>
#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace elf = microlinker::elf;
namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;
using nullary = int (*)();

class Versions : public ::testing::Test {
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
      loader_ =
          microlinker::test::pinned_loader<tag>(context_, *heap_, rtld::loader_options{.publish_to_debugger = false});
    }
  }

  rtld::object_id load(reloco::string_view path) {
    auto id = loader_->try_load(path);
    EXPECT_TRUE(id.has_value()) << str(loader_->state()->last_error());
    return id.has_value() ? *id : 0U;
  }

  int call(reloco::string_view symbol) {
    auto address = loader_->try_lookup(symbol);
    EXPECT_TRUE(address.has_value()) << str(symbol);
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      return address.has_value() ? std::bit_cast<nullary>(static_cast<std::uintptr_t>(*address))() : -1;
    }
  }

  int call(reloco::string_view symbol, reloco::string_view version) {
    auto address = loader_->try_lookup(symbol, version);
    EXPECT_TRUE(address.has_value()) << str(symbol) << "@" << str(version);
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      return address.has_value() ? std::bit_cast<nullary>(static_cast<std::uintptr_t>(*address))() : -1;
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  reloco::unique_ptr<loader> loader_;
};

TEST_F(Versions, ReadsDefinitionsAndRequirements) {
  const rtld::object_id lib = load(MICROLINKER_FIXTURE_VER_LIB);
  {
    const auto state = loader_->state();
    const rtld::loaded_object &object = state->object(lib);
    std::vector<std::string> defined;
    auto collect = [&defined](const elf::version_definition &definition) noexcept -> reloco::result<bool> {
      EXPECT_EQ(definition.hash, elf::sysv_hash(definition.name));
      defined.push_back(str(definition.name) + ((definition.flags & elf::ver_flg_base) != 0U ? "(base)" : ""));
      return true;
    };
    ASSERT_TRUE(elf::try_for_each_version_definition(object.view(), object.dynamic, collect).has_value());
    EXPECT_EQ(defined, (std::vector<std::string>{"libmicrolinker_ver_lib.so(base)", "VER_1", "VER_2"}));

    auto by_name = elf::try_find_version_definition(object.view(), object.dynamic, "VER_2", elf::sysv_hash("VER_2"));
    ASSERT_TRUE(by_name.has_value());
    auto by_index = elf::try_find_version_definition(object.view(), object.dynamic, by_name->index);
    ASSERT_TRUE(by_index.has_value());
    EXPECT_EQ(str(by_index->name), "VER_2");
    EXPECT_FALSE(
        elf::try_find_version_definition(object.view(), object.dynamic, "VER_9", elf::sysv_hash("VER_9")).has_value());
  }

  const rtld::object_id user = load(MICROLINKER_FIXTURE_VER_USER);
  const auto state = loader_->state();
  const rtld::loaded_object &user_object = state->object(user);
  std::vector<std::string> required;
  auto needs = [&required](const elf::version_requirement &requirement) noexcept -> reloco::result<bool> {
    required.push_back(str(requirement.file) + ":" + str(requirement.name));
    return true;
  };
  ASSERT_TRUE(elf::try_for_each_version_requirement(user_object.view(), user_object.dynamic, needs).has_value());
  EXPECT_EQ(required, std::vector<std::string>{"libmicrolinker_ver_lib.so:VER_2"});
}

TEST_F(Versions, LookupPicksTheDefaultOrTheRequestedVersion) {
  load(MICROLINKER_FIXTURE_VER_LIB);
  EXPECT_EQ(call("ver_func"), 2); // the default, never the hidden VER_1 entry
  EXPECT_EQ(call("ver_func", "VER_1"), 1);
  EXPECT_EQ(call("ver_func", "VER_2"), 2);
  EXPECT_EQ(call("ver_only_v1", "VER_1"), 10);
  EXPECT_FALSE(loader_->try_lookup("ver_func", "VER_9").has_value());
  EXPECT_FALSE(loader_->try_lookup("ver_only_v1", "VER_2").has_value()); // defined in VER_1 only
}

TEST_F(Versions, ReferencesBindToTheVersionTheyWereLinkedAgainst) {
  // ver_other comes first in scope and defines ver_func in OTHER_1. Unversioned lookups find it, but ver_user's
  // reference asks for ver_func@VER_2 and must skip it for ver_lib's definition.
  load(MICROLINKER_FIXTURE_VER_OTHER);
  load(MICROLINKER_FIXTURE_VER_USER);
  EXPECT_EQ(call("ver_func"), 99);
  EXPECT_EQ(call("ver_user_call"), 2);
}

TEST_F(Versions, AnUnversionedDefinitionSatisfiesAVersionedReference) {
  // dep_a has no version table at all: a request for any version accepts its definitions, as glibc does.
  load(MICROLINKER_FIXTURE_TOP);
  auto unversioned = loader_->try_lookup("dep_a_twice");
  auto versioned = loader_->try_lookup("dep_a_twice", "VER_1");
  ASSERT_TRUE(unversioned.has_value());
  ASSERT_TRUE(versioned.has_value());
  EXPECT_EQ(*versioned, *unversioned);
}

TEST_F(Versions, MissingRequiredVersionFailsTheLoad) {
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_VER_NEEDS_NEW);
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error(), reloco::error::not_found);
  EXPECT_EQ(
      str(loader_->state()->last_error()).find("libmicrolinker_ver_lib.so: version VER_3 not found (required by "), 0U)
      << str(loader_->state()->last_error());
  EXPECT_EQ(loader_->object_count(), 0U);
}

} // namespace
