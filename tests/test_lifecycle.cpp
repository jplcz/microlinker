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

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

namespace {

using microlinker::test::permissions_at;
using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using microlinker::relro_mode;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

/// The arguments the initializers get, whose argv[1] is a log they write to (see fixtures/init_base.cpp).
class RELOCO_OWNER init_arguments {
public:
  init_arguments() {
    RELOCO_UNSAFE("program_ and log_ stay beside argv_: the object does not move") {
      argv_.at(0) = program_.data();
      argv_.at(1) = log_.data();
    }
  }
  init_arguments(const init_arguments &) = delete;
  init_arguments &operator=(const init_arguments &) = delete;

  [[nodiscard]] rtld::loader_options options() noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("argv_ holds two arguments and the null pointer after them") {
      return rtld::loader_options{.arguments = {.argc = 2, .argv = argv_.data(), .envp = nullptr}};
    }
  }

  /// What was written so far. The log ends in NUL: the initializers leave its last byte alone.
  [[nodiscard]] std::string log() const {
    std::string text;
    for (const char letter : log_) {
      if (letter == '\0') {
        break;
      }
      text.push_back(letter);
    }
    return text;
  }

private:
  std::array<char, 8> program_{'t', 'e', 's', 't'};
  std::array<char, 32> log_{};
  std::array<char *, 3> argv_{};
};

class Lifecycle : public ::testing::Test {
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

  reloco::unique_ptr<loader> make(rtld::loader_options options) const {
    options.publish_to_debugger = false;
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      return microlinker::test::pinned_loader<tag>(context_, *heap_, options);
    }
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
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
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
  init_arguments arguments;
  auto ld = make(arguments.options());
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_INIT_TOP).has_value()) << str(ld->state()->last_error());
  EXPECT_EQ(arguments.log(), "bmtu"); // base, mid, then top's two constructors in DT_INIT_ARRAY order
  ld.reset();
  EXPECT_EQ(arguments.log(), "bmtuUTMB"); // top's destructors (DT_FINI_ARRAY reversed), mid, base
}

TEST_F(Lifecycle, ObjectsAlreadyInitializedAreNotInitializedAgain) {
  init_arguments arguments;
  auto ld = make(arguments.options());
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_INIT_BASE).has_value()) << str(ld->state()->last_error());
  EXPECT_EQ(arguments.log(), "b");
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_INIT_TOP).has_value()) << str(ld->state()->last_error());
  EXPECT_EQ(arguments.log(), "bmtu");
  ASSERT_TRUE(ld->try_load(MICROLINKER_FIXTURE_INIT_TOP).has_value());
  EXPECT_EQ(arguments.log(), "bmtu");
  ld.reset();
  EXPECT_EQ(arguments.log(), "bmtuUTMB");
}

} // namespace
