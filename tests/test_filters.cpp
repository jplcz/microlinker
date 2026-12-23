// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Filters: DT_FILTER takes the filter's definitions from its filtee and fails without it; DT_AUXILIARY prefers the
// filtee and falls back to the filter's own definitions, also when the filtee is missing. References made through
// a filter bind to the filtee, and the filtee lives as long as its filter.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <bit>
#include <memory>
#include <string>

namespace {

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;
using int_function = int (*)();

std::string str(reloco::string_view text) { return {text.begin(), text.end()}; }

class Filters : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    heap_ = std::make_unique<rtld::loader_heap<tag>>(reloco::value_ref(context_));
    rtld::debug_initialize(0);
    ld_ = std::make_unique<loader>(reloco::value_ref(context_), heap_->ref(), rtld::loader_options{});
  }

  rtld::object_id open(reloco::string_view path) {
    auto id = ld_->try_open(path, {});
    EXPECT_TRUE(id.has_value()) << str(ld_->state()->last_error());
    return id.has_value() ? *id : rtld::no_object;
  }

  int call(rtld::object_id id, reloco::string_view name) {
    auto address = ld_->try_lookup_in(id, name);
    EXPECT_TRUE(address.has_value()) << str(name);
    return address.has_value() ? std::bit_cast<int_function>(*address)() : -1;
  }

  backend::context_type context_{};
  std::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::unique_ptr<loader> ld_;
};

TEST_F(Filters, AStandardFilterTakesItsDefinitionsFromTheFiltee) {
  const rtld::object_id filter = open(MICROLINKER_FIXTURE_FILTER_STD);
  EXPECT_EQ(ld_->object_count(), 2U); // with its filtee
  EXPECT_EQ(call(filter, "filter_answer"), 2);
  // The filtee does not define it, so the standard filter does not either.
  EXPECT_EQ(ld_->try_lookup_in(filter, "filter_own").error(), reloco::error::not_found);
  ASSERT_TRUE(ld_->try_close(filter).has_value());
  EXPECT_EQ(ld_->object_count(), 0U); // the filtee goes with its filter
}

TEST_F(Filters, AnAuxiliaryFilterFallsBackToItsOwnDefinitions) {
  const rtld::object_id filter = open(MICROLINKER_FIXTURE_FILTER_AUX);
  EXPECT_EQ(call(filter, "filter_answer"), 2);
  EXPECT_EQ(call(filter, "filter_own"), 10);
}

TEST_F(Filters, AMissingAuxiliaryFilteeIsLeftOut) {
  const rtld::object_id filter = open(MICROLINKER_FIXTURE_FILTER_AUX_MISSING);
  EXPECT_EQ(ld_->object_count(), 1U);
  EXPECT_TRUE(ld_->state()->last_error().empty());
  EXPECT_EQ(call(filter, "filter_answer"), 1);
}

TEST_F(Filters, AMissingStandardFilteeFailsTheLoad) {
  auto filter = ld_->try_open(MICROLINKER_FIXTURE_FILTER_STD_MISSING, {});
  ASSERT_FALSE(filter.has_value());
  EXPECT_NE(str(ld_->state()->last_error()).find("cannot load filtee libmicrolinker_nowhere.so"), std::string::npos)
      << str(ld_->state()->last_error());
  EXPECT_EQ(ld_->object_count(), 0U);
}

TEST_F(Filters, ReferencesThroughAFilterBindToTheFiltee) {
  const rtld::object_id user = open(MICROLINKER_FIXTURE_FILTER_USER);
  EXPECT_EQ(call(user, "filter_user_call"), 200);
}

} // namespace
