// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The auditor (rtld/audit.hpp): what it is told, in which order, and what it can change.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/audit.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/cell.hpp>
#include <reloco/optional.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace {

using microlinker::test::str;
namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

[[nodiscard]] bool contains(const std::vector<std::string> &all, const std::string &event) {
  for (const std::string &one : all) {
    if (one == event) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] std::string last(const std::vector<std::string> &all) {
  return all.empty() ? std::string() : all.at(all.size() - 1U);
}

int own_which() { return 40; }

std::string file(reloco::string_view path) {
  const std::string text = str(path);
  const std::size_t slash = text.rfind('/');
  return slash == std::string::npos ? text : text.substr(slash + std::size_t{1});
}

/// Writes down what it is told, and changes what a test asks for.
class recorder final : public rtld::auditor {
public:
  [[nodiscard]] reloco::string_view
  search(reloco::string_view name RELOCO_LIFETIMEBOUND, rtld::audit_search kind,
         const rtld::audit_object &requester) const noexcept RELOCO_LIFETIMEBOUND override {
    const std::string how = kind == rtld::audit_search::name ? std::string("search ") : std::string("try ");
    add(how + file(name) + " for " + file(requester.path));
    if (file(name) == file(from_)) {
      return to_;
    }
    return name;
  }
  void activity(rtld::namespace_id ns, rtld::audit_activity what) const noexcept override {
    add(what == rtld::audit_activity::adding     ? std::string("adding")
        : what == rtld::audit_activity::removing ? std::string("removing")
                                                 : std::string("consistent"));
    EXPECT_EQ(ns, rtld::base_namespace);
  }
  [[nodiscard]] rtld::audit_interest opened(const rtld::audit_object &object) const noexcept override {
    add("opened " + file(object.path));
    EXPECT_NE(object.link_map, 0U);
    EXPECT_EQ(object.cookie, 0U);
    return {.from = interested_, .to = interested_, .cookie = object.id + 100UL};
  }
  void closed(const rtld::audit_object &object) const noexcept override {
    add("closed " + file(object.path));
    EXPECT_EQ(object.cookie, object.id + 100UL);
  }
  void preinit(const rtld::audit_object &program) const noexcept override { add("preinit " + file(program.path)); }
  [[nodiscard]] unsigned long bound(const rtld::audit_binding &binding) const noexcept override {
    add("bound " + str(binding.name) + " of " + file(binding.from.path) + " to " + file(binding.to.path));
    EXPECT_NE(binding.address, 0U);
    if (loader_.get() != 0U) {
      RELOCO_UNSAFE("the loader that is calling: it is alive") {
        loader_error_.set(std::bit_cast<const loader *>(loader_.get())->try_open("libother.so", {}).error());
      }
    }
    return binding.name == replaced_ ? std::bit_cast<unsigned long>(&own_which) : binding.address;
  }

  [[nodiscard]] std::vector<std::string> take() const { return events_.replace({}); }
  [[nodiscard]] bool has(const std::string &event) const { return contains(*events_.borrow(), event); }

  bool interested_ = true;
  reloco::string_view replaced_{}; ///< Symbol to bind to own_which.
  reloco::string_view from_{"-"};  ///< Name to search `to_` for.
  reloco::string_view to_{};
  reloco::cell<reloco::error> loader_error_{reloco::error::not_found};

  /// From now on, calls `ld` while it is at work.
  void call_back(const loader &ld) const noexcept { loader_.set(std::bit_cast<unsigned long>(&ld)); }

private:
  reloco::cell<unsigned long> loader_{0};
  void add(std::string event) const noexcept { events_.borrow_mut()->push_back(std::move(event)); }
  reloco::ref_cell<std::vector<std::string>> events_;
};

class RELOCO_OWNER Audit : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
  }
  /// The loader `audit_` watches; made after the test has set `audit_` up.
  [[nodiscard]] const loader &watched() RELOCO_LIFETIMEBOUND {
    rtld::loader_options options{.publish_to_debugger = false};
    options.audit = reloco::optional<const rtld::auditor &>(audit_);
    RELOCO_UNSAFE("the loader is declared last, and goes before all it refers to") {
      ld_ = microlinker::test::pinned_loader<tag>(context_, *heap_, options);
    }
    return *ld_;
  }
  [[nodiscard]] static int call(const loader &ld, rtld::object_id id, reloco::string_view name) {
    auto address = ld.try_lookup_in(id, name);
    EXPECT_TRUE(address.has_value());
    RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
      return address.has_value() ? std::bit_cast<int (*)()>(*address)() : 0;
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  recorder audit_;
  reloco::unique_ptr<loader> ld_;
};

TEST_F(Audit, HearsOfEveryStepInOrder) {
  const loader &ld = watched();
  auto id = ld.try_open(MICROLINKER_FIXTURE_DEEP_USER, {});
  ASSERT_TRUE(id.has_value()) << str(ld.state()->last_error());
  const std::string user = file(MICROLINKER_FIXTURE_DEEP_USER);
  const std::string b = file(MICROLINKER_FIXTURE_SCOPE_B);
  std::vector<std::string> events = audit_.take();
  ASSERT_GE(events.size(), 7U);
  const std::vector<std::string> first{"adding",
                                       "search " + user + " for ",
                                       "search " + b + " for " + user,
                                       "try " + b + " for " + user,
                                       "opened " + user,
                                       "opened " + b};
  for (std::size_t at = 0; at < first.size(); ++at) {
    EXPECT_EQ(events.at(at), first.at(at));
  }
  EXPECT_EQ(last(events), "consistent");
  EXPECT_TRUE(contains(events, "bound scope_which of " + user + " to " + b));

  // Opening it again loads nothing, and closing it once is not the last time.
  ASSERT_TRUE(ld.try_open(MICROLINKER_FIXTURE_DEEP_USER, {}).has_value());
  ASSERT_TRUE(ld.try_close(*id).has_value());
  EXPECT_TRUE(audit_.take().empty());
  ASSERT_TRUE(ld.try_close(*id).has_value());
  events = audit_.take();
  ASSERT_EQ(events.size(), 4U);
  EXPECT_EQ(events.at(0), "removing");
  EXPECT_EQ(last(events), "consistent");
  EXPECT_TRUE(contains(events, "closed " + user));
  EXPECT_TRUE(contains(events, "closed " + b));
}

TEST_F(Audit, ChoosesAnotherFile) {
  audit_.from_ = MICROLINKER_FIXTURE_SCOPE_A;
  audit_.to_ = MICROLINKER_FIXTURE_SCOPE_B;
  const loader &ld = watched();
  auto id = ld.try_open(MICROLINKER_FIXTURE_SCOPE_A, {});
  ASSERT_TRUE(id.has_value());
  EXPECT_EQ(call(ld, *id, "scope_which"), 2);
}

TEST_F(Audit, RefusesAFile) {
  audit_.from_ = MICROLINKER_FIXTURE_SCOPE_B; // to nothing
  const loader &ld = watched();
  auto direct = ld.try_open(MICROLINKER_FIXTURE_SCOPE_B, {});
  ASSERT_FALSE(direct.has_value());
  EXPECT_EQ(direct.error(), reloco::error::not_found);
  auto needed = ld.try_open(MICROLINKER_FIXTURE_DEEP_USER, {});
  ASSERT_FALSE(needed.has_value());
  EXPECT_EQ(needed.error(), reloco::error::not_found);
  EXPECT_FALSE(audit_.has("opened " + file(MICROLINKER_FIXTURE_DEEP_USER)));
  EXPECT_EQ(last(audit_.take()), "consistent");
}

TEST_F(Audit, ObjectsThatCannotBeLinkedAreClosed) {
  const loader &ld = watched();
  EXPECT_FALSE(ld.try_open(MICROLINKER_FIXTURE_SCOPE_USER, {}).has_value()); // nobody defines scope_which
  EXPECT_TRUE(audit_.has("opened " + file(MICROLINKER_FIXTURE_SCOPE_USER)));
  EXPECT_TRUE(audit_.has("closed " + file(MICROLINKER_FIXTURE_SCOPE_USER)));
  EXPECT_EQ(last(audit_.take()), "consistent");
}

TEST_F(Audit, BindsASymbolElsewhere) {
  audit_.replaced_ = "scope_which";
  const loader &ld = watched();
  ASSERT_TRUE(ld.try_open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true}).has_value());
  auto user = ld.try_open(MICROLINKER_FIXTURE_SCOPE_USER, {});
  ASSERT_TRUE(user.has_value());
  EXPECT_EQ(call(ld, *user, "scope_user_call"), 40);
}

TEST_F(Audit, HearsNoBindingsOfObjectsItHasNoInterestIn) {
  audit_.replaced_ = "scope_which";
  audit_.interested_ = false;
  const loader &ld = watched();
  auto id = ld.try_open(MICROLINKER_FIXTURE_DEEP_USER, {});
  ASSERT_TRUE(id.has_value());
  for (const std::string &event : audit_.take()) {
    EXPECT_NE(event.rfind("bound", 0), 0U) << event;
  }
}

TEST_F(Audit, SeesFirstCallsThroughLazySlots) {
  if constexpr (!rtld::has_lazy_binding) {
    GTEST_SKIP() << "no lazy-binding trampoline on this architecture";
  }
  audit_.replaced_ = "scope_which";
  const loader &ld = watched();
  ASSERT_TRUE(ld.try_open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true}).has_value());
  auto user = ld.try_open(MICROLINKER_FIXTURE_LAZY_USER, {.lazy = true});
  ASSERT_TRUE(user.has_value()) << str(ld.state()->last_error()); // lazy_nowhere is not defined, nor called
  static_cast<void>(audit_.take());
  EXPECT_EQ(call(ld, *user, "lazy_user_scope"), 40);
  const std::vector<std::string> events = audit_.take();
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events.at(0),
            "bound scope_which of " + file(MICROLINKER_FIXTURE_LAZY_USER) + " to " + file(MICROLINKER_FIXTURE_SCOPE_A));
  EXPECT_EQ(call(ld, *user, "lazy_user_scope"), 40);
  EXPECT_TRUE(audit_.take().empty()); // bound once
}

TEST_F(Audit, HearsOfTheProgramBeforeItsInitializers) {
  const loader &ld = watched();
  ASSERT_TRUE(ld.try_load_program(MICROLINKER_FIXTURE_DEEP_USER).has_value());
  const std::vector<std::string> events = audit_.take();
  EXPECT_EQ(last(events), "preinit " + file(MICROLINKER_FIXTURE_DEEP_USER));
}

TEST_F(Audit, TheLoaderIsBusyWhileItIsAtWork) {
  const loader &ld = watched();
  auto opened = ld.try_open(MICROLINKER_FIXTURE_SCOPE_A, {.global = true});
  ASSERT_TRUE(opened.has_value());
  audit_.call_back(ld);
  ASSERT_TRUE(ld.try_open(MICROLINKER_FIXTURE_SCOPE_USER, {}).has_value());
  EXPECT_EQ(audit_.loader_error_.get(), reloco::error::busy);
}

} // namespace
