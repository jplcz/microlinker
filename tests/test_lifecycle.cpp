// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Object lifecycle around relocation: RELRO protection, the PT_GNU_STACK policy, and initializer / finalizer order.

#include <microlinker/loader_config.hpp>
#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstddef>
#include <fstream>
#include <sstream>
#include <memory>
#include <string>

namespace {

namespace rtld = microlinker::rtld;
using microlinker::relro_mode;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

std::string str(reloco::string_view text) { return {text.begin(), text.end()}; }

/// Permissions ("r--p", "rw-p", ...) of the mapping holding `address`, from /proc/self/maps.
std::string permissions_at(std::uintptr_t address) {
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    std::istringstream fields(line);
    std::string range;
    std::string perms;
    fields >> range >> perms;
    const std::size_t dash = range.find('-');
    if (dash == std::string::npos) {
      continue;
    }
    const unsigned long long low = std::stoull(range.substr(0, dash), nullptr, 16);
    const unsigned long long high = std::stoull(range.substr(dash + 1), nullptr, 16);
    const unsigned long long at = address;
    if (at >= low && at < high) {
      return perms;
    }
  }
  return "<unmapped>";
}

class Lifecycle : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    heap_ = std::make_unique<rtld::loader_heap<tag>>(reloco::value_ref(context_));
    rtld::debug_initialize(0);
  }

  std::unique_ptr<loader> make(rtld::loader_options options) {
    options.publish_to_debugger = false;
    return std::make_unique<loader>(reloco::value_ref(context_), heap_->ref(), options);
  }

  /// Options whose initializers get `log_` as argv[1] (see fixtures/init_base.cpp).
  rtld::loader_options logging() {
    argv_[0] = program_;
    argv_[1] = log_;
    return rtld::loader_options{.arguments = {.argc = 2, .argv = argv_, .envp = nullptr}};
  }

  /// Start of the RELRO page of `id`, or 0 if the object has no whole RELRO page.
  static std::uintptr_t relro_page(loader &ld, rtld::object_id id) {
    const auto state = ld.state();
    const rtld::mapped_image &image = state->object(id).image;
    const unsigned long page = 4096;
    const unsigned long start = image.relro.vaddr & ~(page - 1U);
    const unsigned long end = (image.relro.vaddr + image.relro.size) & ~(page - 1U);
    return end > start ? image.runtime(start) : 0U;
  }

  backend::context_type context_{};
  std::unique_ptr<rtld::loader_heap<tag>> heap_;
  char program_[8] = "test";
  char log_[32] = {};
  char *argv_[3] = {nullptr, nullptr, nullptr};
};

TEST_F(Lifecycle, RelroIsReadOnlyOnceRelocated) {
  auto ld = make(rtld::loader_options{});
  auto top = ld->try_load(MICROLINKER_FIXTURE_TOP);
  ASSERT_TRUE(top.has_value()) << str(ld->state()->last_error());
  for (rtld::object_id id = 0; id < ld->object_count(); ++id) {
    const std::uintptr_t page = relro_page(*ld, id);
    ASSERT_NE(page, 0U) << str(ld->state()->object(id).path_view());
    EXPECT_EQ(permissions_at(page), "r--p") << str(ld->state()->object(id).path_view());
    // The loader's own view refuses writes there too.
    const auto state = ld->state();
    const rtld::loaded_object &object = state->object(id);
    auto write = object.view().try_write_word(object.image.relro.vaddr, 0);
    ASSERT_FALSE(write.has_value());
    EXPECT_EQ(write.error(), reloco::error::permission_denied);
  }
  using unary = int (*)(int);
  auto entry = ld->try_lookup("top_entry");
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(reinterpret_cast<unary>(static_cast<std::uintptr_t>(*entry))(1), 2 + 1 + 7); // still works
}

TEST_F(Lifecycle, RelroOffLeavesThePagesWritable) {
  auto ld = make(rtld::loader_options{.relro = relro_mode::off});
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_TOP).has_value()) << str(ld->state()->last_error());
  const std::uintptr_t page = relro_page(*ld, 0);
  ASSERT_NE(page, 0U);
  EXPECT_EQ(permissions_at(page), "rw-p");
}

TEST_F(Lifecycle, ExecutableStackIsRefused) {
  auto ld = make(rtld::loader_options{});
  auto loaded = ld->try_load(MICROLINKER_FIXTURE_EXECSTACK);
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error(), reloco::error::security_violation);
  EXPECT_NE(str(ld->state()->last_error()).find("requires an executable stack"), std::string::npos)
      << str(ld->state()->last_error());
  EXPECT_EQ(ld->object_count(), 0U);
}

TEST_F(Lifecycle, InitializersRunDependenciesFirstAndFinalizersInReverse) {
  auto ld = make(logging());
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_INIT_TOP).has_value()) << str(ld->state()->last_error());
  EXPECT_STREQ(log_, "bmtu"); // base, mid, then top's two constructors in DT_INIT_ARRAY order
  ld.reset();
  EXPECT_STREQ(log_, "bmtuUTMB"); // top's destructors (DT_FINI_ARRAY reversed), mid, base
}

TEST_F(Lifecycle, ObjectsAlreadyInitializedAreNotInitializedAgain) {
  auto ld = make(logging());
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_INIT_BASE).has_value()) << str(ld->state()->last_error());
  EXPECT_STREQ(log_, "b");
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_INIT_TOP).has_value()) << str(ld->state()->last_error());
  EXPECT_STREQ(log_, "bmtu");
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_INIT_TOP).has_value());
  EXPECT_STREQ(log_, "bmtu");
  ld.reset();
  EXPECT_STREQ(log_, "bmtuUTMB");
}

} // namespace
