// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Object lifetime and scopes: open counts, unloading what nothing keeps loaded (with its finalizers), bindings
// outside DT_NEEDED keeping their target loaded, RTLD_LOCAL / GLOBAL / NOLOAD / NODELETE / DEEPBIND, DF_1_NOOPEN,
// handle and RTLD_NEXT lookups, dladdr and dl_iterate_phdr.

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

#include <elf.h>

#include <array>
#include <bit>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using microlinker::test::debugger;
using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;
using int_function = int (*)();
using watch_function = void (*)(int *);
using program_header = std::conditional_t<sizeof(void *) == 8, Elf64_Phdr, Elf32_Phdr>;

class Lifetime : public ::testing::Test {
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

  rtld::object_id open(reloco::string_view path, rtld::open_mode mode = {}) {
    auto id = ld_->try_open(path, mode);
    EXPECT_TRUE(id.has_value()) << str(ld_->state()->last_error());
    return id.has_value() ? *id : rtld::no_object;
  }

  void close(rtld::object_id id) {
    auto closed = ld_->try_close(id);
    EXPECT_TRUE(closed.has_value()) << str(ld_->state()->last_error());
  }

  static unsigned long address(reloco::result<unsigned long> found) {
    EXPECT_TRUE(found.has_value());
    return found.has_value() ? *found : 0UL;
  }

  template <typename Fn> static Fn as(reloco::result<unsigned long> address) {
    EXPECT_TRUE(address.has_value());
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      return address.has_value() ? std::bit_cast<Fn>(*address) : nullptr;
    }
  }

  std::string file_of(rtld::object_id id) { return str(rtld::file_name_of(ld_->state()->object(id).path_view())); }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  reloco::unique_ptr<loader> ld_;
};

TEST_F(Lifetime, LocalGroupsStayOutOfTheGlobalScope) {
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A);
  const rtld::object_id b = open(MICROLINKER_FIXTURE_SCOPE_B);
  EXPECT_TRUE(ld_->state()->scope().empty());
  EXPECT_EQ(ld_->try_lookup("scope_which").error(), reloco::error::not_found);
  EXPECT_EQ(as<int_function>(ld_->try_lookup_in(a, "scope_which"))(), 1);
  EXPECT_EQ(as<int_function>(ld_->try_lookup_in(b, "scope_which"))(), 2);
  // Neither group is visible to an object loaded on its own.
  auto user = ld_->try_open(MICROLINKER_FIXTURE_SCOPE_USER, {});
  ASSERT_FALSE(user.has_value());
  EXPECT_NE(str(ld_->state()->last_error()).find("undefined symbol scope_which"), std::string::npos);
  EXPECT_EQ(ld_->object_count(), 2U);
}

TEST_F(Lifetime, OpeningAgainAsGlobalPromotesTheGroupAndCountsTheOpen) {
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A);
  EXPECT_EQ(open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true}), a);
  EXPECT_EQ(as<int_function>(ld_->try_lookup("scope_which"))(), 1);
  close(a);
  EXPECT_TRUE(ld_->is_loaded(a)); // one open left
  close(a);
  EXPECT_FALSE(ld_->is_loaded(a));
  EXPECT_TRUE(ld_->state()->scope().empty());
}

TEST_F(Lifetime, ClosingRunsFinalizersUnpublishesAndReusesTheSlot) {
  int finalized = 0;
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A);
  as<watch_function>(ld_->try_lookup_in(a, "scope_a_watch"))(&finalized);
  ASSERT_NE(debugger().r_map, nullptr);
  close(a);
  EXPECT_EQ(finalized, 1);
  EXPECT_EQ(ld_->object_count(), 0U);
  EXPECT_EQ(debugger().r_map, nullptr);
  EXPECT_EQ(ld_->try_close(a).error(), reloco::error::invalid_argument);
  EXPECT_EQ(open(MICROLINKER_FIXTURE_SCOPE_B), a); // the freed slot
  EXPECT_EQ(file_of(a), "libmicrolinker_scope_b.so");
}

TEST_F(Lifetime, ABindingOutsideTheDependenciesKeepsItsTargetLoaded) {
  int finalized = 0;
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true});
  as<watch_function>(ld_->try_lookup_in(a, "scope_a_watch"))(&finalized);
  const rtld::object_id user = open(MICROLINKER_FIXTURE_SCOPE_USER); // binds scope_which to A
  EXPECT_EQ(as<int_function>(ld_->try_lookup_in(user, "scope_user_call"))(), 1);
  close(a);
  EXPECT_TRUE(ld_->is_loaded(a)); // still bound by user
  EXPECT_EQ(finalized, 0);
  EXPECT_EQ(as<int_function>(ld_->try_lookup_in(user, "scope_user_call"))(), 1);
  close(user);
  EXPECT_EQ(ld_->object_count(), 0U);
  EXPECT_EQ(finalized, 1);
}

TEST_F(Lifetime, DependenciesGoWithTheLastObjectNeedingThem) {
  int finalized_a = 0;
  int finalized_b = 0;
  const rtld::object_id top = open(MICROLINKER_FIXTURE_NEXT_TOP);
  as<watch_function>(ld_->try_lookup_in(top, "scope_a_watch"))(&finalized_a);
  as<watch_function>(ld_->try_lookup_in(top, "scope_b_watch"))(&finalized_b);
  const rtld::object_id b = open(MICROLINKER_FIXTURE_SCOPE_B); // a second reason for B to stay
  close(top);
  EXPECT_EQ(ld_->object_count(), 1U);
  EXPECT_EQ(finalized_a, 1);
  EXPECT_EQ(finalized_b, 0);
  EXPECT_EQ(as<int_function>(ld_->try_lookup_in(b, "scope_which"))(), 2);
  close(b);
  EXPECT_EQ(finalized_b, 1);
  EXPECT_EQ(ld_->object_count(), 0U);
}

TEST_F(Lifetime, NodeleteObjectsAreNeverUnloaded) {
  const rtld::object_id flagged = open(MICROLINKER_FIXTURE_NODELETE); // DF_1_NODELETE
  close(flagged);
  EXPECT_TRUE(ld_->is_loaded(flagged));
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A, {.nodelete = true});
  close(a);
  EXPECT_TRUE(ld_->is_loaded(a));
  EXPECT_EQ(ld_->try_close(a).error(), reloco::error::invalid_argument); // no open left
}

TEST_F(Lifetime, NoloadOnlyReopens) {
  auto missing = ld_->try_open(MICROLINKER_FIXTURE_SCOPE_A, {.noload = true});
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error(), reloco::error::not_found);
  EXPECT_TRUE(ld_->state()->last_error().empty());
  EXPECT_EQ(ld_->object_count(), 0U);
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A);
  EXPECT_EQ(open("libmicrolinker_scope_a.so", {.noload = true}), a); // by soname
  close(a);
  close(a);
  EXPECT_EQ(ld_->object_count(), 0U);
}

TEST_F(Lifetime, NoopenObjectsCannotBeOpened) {
  auto opened = ld_->try_open(MICROLINKER_FIXTURE_NOOPEN, {});
  ASSERT_FALSE(opened.has_value());
  EXPECT_EQ(opened.error(), reloco::error::permission_denied);
  EXPECT_NE(str(ld_->state()->last_error()).find("DF_1_NOOPEN"), std::string::npos);
  EXPECT_EQ(ld_->object_count(), 0U);
}

TEST_F(Lifetime, DeepbindSearchesTheOwnGroupFirst) {
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true});
  const rtld::object_id plain = open(MICROLINKER_FIXTURE_DEEP_USER);
  EXPECT_EQ(as<int_function>(ld_->try_lookup_in(plain, "deep_call"))(), 1); // A, from the global scope
  close(plain);
  EXPECT_EQ(ld_->object_count(), 1U); // deep_user and scope_b are gone
  const rtld::object_id deep = open(MICROLINKER_FIXTURE_DEEP_USER, {.deepbind = true});
  EXPECT_EQ(as<int_function>(ld_->try_lookup_in(deep, "deep_call"))(), 2); // B, from its own group
  close(deep);
  close(a);
}

TEST_F(Lifetime, NextSearchesAfterTheCallerInItsRootsList) {
  const rtld::object_id top = open(MICROLINKER_FIXTURE_NEXT_TOP); // next_top, scope_a, scope_b
  const unsigned long in_top = address(ld_->try_lookup_in(top, "next_top_fn"));
  const unsigned long in_a = address(ld_->try_lookup_in(top, "scope_a_only"));
  const unsigned long in_b = address(ld_->try_lookup_in(top, "scope_b_only"));
  EXPECT_EQ(as<int_function>(ld_->try_lookup_next(in_top, "scope_which"))(), 1);
  EXPECT_EQ(as<int_function>(ld_->try_lookup_next(in_a, "scope_which"))(), 2);
  EXPECT_EQ(ld_->try_lookup_next(in_b, "scope_which").error(), reloco::error::not_found);
  int outside = 0;
  EXPECT_EQ(ld_->try_lookup_next(std::bit_cast<unsigned long>(&outside), "scope_which").error(),
            reloco::error::not_found);
  close(top);
}

TEST_F(Lifetime, FindAddressNamesTheObjectAndTheSymbol) {
  const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A);
  const unsigned long function = address(ld_->try_lookup_in(a, "scope_a_only"));
  for (const unsigned long address : {function, function + 1U}) {
    const auto state = ld_->state();
    auto info = state->try_find_address(address);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->object, a);
    EXPECT_EQ(str(rtld::file_name_of(info->path)), "libmicrolinker_scope_a.so");
    EXPECT_LE(info->base, address);
    EXPECT_EQ(str(info->symbol), "scope_a_only");
    EXPECT_EQ(info->symbol_address, function);
  }
  int outside = 0;
  EXPECT_EQ(ld_->state()->try_find_address(std::bit_cast<unsigned long>(&outside)).error(), reloco::error::not_found);
  close(a);
}

TEST_F(Lifetime, ForEachPhdrReportsObjectsInLoadOrder) {
  RELOCO_UNSAFE(
      "info.phdr is the address of the phnum program headers of an object that stays loaded for the iteration") {
    const rtld::object_id top = open(MICROLINKER_FIXTURE_NEXT_TOP);
    std::vector<std::string> names;
    std::uint64_t adds = 0;
    std::uint64_t subs = 0;
    bool all_have_load_and_dynamic = true;
    const int result = ld_->for_each_phdr([&](const rtld::phdr_info &info) noexcept {
      names.push_back(str(rtld::file_name_of(info.name)));
      adds = info.adds;
      subs = info.subs;
      bool load = false;
      bool dynamic = false;
      for (std::size_t index = 0; index < info.phnum; ++index) {
        const auto *const phdr = std::bit_cast<const program_header *>(info.phdr) + index;
        load = load || phdr->p_type == PT_LOAD;
        dynamic = dynamic || phdr->p_type == PT_DYNAMIC;
      }
      all_have_load_and_dynamic = all_have_load_and_dynamic && info.phdr != 0U && load && dynamic;
      return 0;
    });
    EXPECT_EQ(result, 0);
    EXPECT_EQ(names, (std::vector<std::string>{"libmicrolinker_next_top.so", "libmicrolinker_scope_a.so",
                                               "libmicrolinker_scope_b.so"}));
    EXPECT_TRUE(all_have_load_and_dynamic);
    EXPECT_EQ(adds, 3U);
    EXPECT_EQ(subs, 0U);
    int calls = 0;
    EXPECT_EQ(ld_->for_each_phdr([&calls](const rtld::phdr_info &) noexcept { return ++calls == 1 ? 7 : 0; }), 7);
    EXPECT_EQ(calls, 1);
    close(top);
    const rtld::object_id a = open(MICROLINKER_FIXTURE_SCOPE_A);
    ld_->for_each_phdr([&](const rtld::phdr_info &info) noexcept {
      adds = info.adds;
      subs = info.subs;
      return 0;
    });
    EXPECT_EQ(adds, 4U);
    EXPECT_EQ(subs, 3U);
    close(a);
  }
}

TEST_F(Lifetime, LibcInterfaceOpensLooksUpDescribesAndCloses) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                "NUL-terminated names and buffers that outlive each call") {
    ASSERT_TRUE(ld_->try_activate().has_value());
    const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
    ASSERT_TRUE(MICROLINKER_RTLD_HAS(ops, iterate_phdr));
    std::array<char, 128> error{};

    void *const handle = ops->open(MICROLINKER_NAMESPACE_BASE, MICROLINKER_FIXTURE_NEXT_TOP, MICROLINKER_OPEN_GLOBAL,
                                   error.data(), error.size());
    ASSERT_NE(handle, nullptr) << error.data();
    EXPECT_STREQ(static_cast<link_map *>(handle)->l_name, MICROLINKER_FIXTURE_NEXT_TOP); // the handle is the link_map

    void *const which =
        ops->symbol(MICROLINKER_HANDLE_DEFAULT, "scope_which", nullptr, nullptr, error.data(), error.size());
    ASSERT_NE(which, nullptr) << error.data();
    EXPECT_EQ(std::bit_cast<int_function>(which)(), 1);
    void *const in_a = ops->symbol(handle, "scope_a_only", nullptr, nullptr, error.data(), error.size());
    ASSERT_NE(in_a, nullptr) << error.data();
    void *const next = ops->symbol(MICROLINKER_HANDLE_NEXT, "scope_which", nullptr, in_a, error.data(), error.size());
    ASSERT_NE(next, nullptr) << error.data();
    EXPECT_EQ(std::bit_cast<int_function>(next)(), 2);
    EXPECT_EQ(ops->symbol(handle, "no_such_symbol", nullptr, nullptr, error.data(), error.size()), nullptr);
    EXPECT_STREQ(error.data(), "undefined symbol no_such_symbol");

    microlinker_symbol_info info{};
    ASSERT_EQ(ops->address(in_a, &info), 1);
    EXPECT_STREQ(info.symbol, "scope_a_only");
    EXPECT_EQ(info.address, in_a);
    EXPECT_NE(std::string(info.file).find("libmicrolinker_scope_a.so"), std::string::npos);

    int objects = 0;
    const auto count = [](microlinker_phdr_info *object, std::size_t size, void *data) -> int {
      EXPECT_EQ(size, sizeof *object);
      EXPECT_NE(object->phdr, nullptr);
      ++*static_cast<int *>(data);
      return 0;
    };
    EXPECT_EQ(ops->iterate_phdr(count, &objects), 0);
    EXPECT_EQ(objects, 3);

    EXPECT_EQ(ops->close(handle, error.data(), error.size()), 0) << error.data();
    EXPECT_EQ(ld_->object_count(), 0U);
    EXPECT_EQ(ops->close(handle, error.data(), error.size()), -1);
    EXPECT_STREQ(error.data(), "invalid handle");
    EXPECT_EQ(ops->open(MICROLINKER_NAMESPACE_BASE, "libmicrolinker_scope_a.so", MICROLINKER_OPEN_NOLOAD, error.data(),
                        error.size()),
              nullptr);
    EXPECT_STREQ(error.data(), ""); // an RTLD_NOLOAD miss is not an error
    EXPECT_EQ(ops->open(MICROLINKER_NAMESPACE_BASE, "/nonexistent/libnothing.so", 0, error.data(), error.size()),
              nullptr);
    EXPECT_NE(std::string(error.data()).find("cannot load"), std::string::npos);
  }
}

} // namespace
