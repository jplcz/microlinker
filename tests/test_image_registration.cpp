// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Image registration (`os::can_register_images`): a backend whose kernel tracks images, as Haiku's does, is told
// about every image the loader maps, before relocation, and about its removal before it is unmapped. The backend
// here is the Linux one plus a recording registry.

#include <microlinker/arch/arch.hpp>
#include <microlinker/arch/host.hpp>
#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"
#include "test_global.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

using microlinker::test::reset_debugger;
using microlinker::test::str;

struct registry_tag {};

struct registered {
  std::string path;
  std::string soname;
  microlinker::os::address_range mapping{};
  unsigned long load_bias = 0;
  unsigned long dynamic = 0;
  std::uint16_t machine = 0;
};

struct registry_state {
  std::map<int, registered> live; ///< handle -> what was registered
  std::vector<int> unregistered;
  int next = 1;
  std::string refuse; ///< file name whose registration fails
};

registry_state &registry() {
  static const test_global<registry_state> state;
  RELOCO_UNSAFE("the test's own thread is the only one, and keeps no reference across a call that changes it") {
    return state.get();
  }
}

std::string file_name(const std::string &path) {
  const std::size_t slash = path.rfind('/');
  return slash == std::string::npos ? path : path.substr(slash + 1U);
}

} // namespace

namespace microlinker::os {

template <> struct os_backend_traits<registry_tag> : os_backend_traits<linux_backend_tag> {
  struct image_handle_type {
    int id = 0;
  };

  static reloco::result<image_handle_type> try_register_image(reloco::value_ref<const context_type>,
                                                              const image_info &info) noexcept {
    const std::string path = str(info.path);
    if (!registry().refuse.empty() && file_name(path) == registry().refuse) {
      return reloco::unexpected(reloco::error::permission_denied);
    }
    const int id = registry().next++;
    registry().live[id] = registered{.path = path,
                                     .soname = str(info.soname),
                                     .mapping = info.mapping,
                                     .load_bias = info.load_bias,
                                     .dynamic = info.dynamic,
                                     .machine = info.machine};
    return image_handle_type{.id = id};
  }

  static void unregister_image(reloco::value_ref<const context_type>, image_handle_type handle) noexcept {
    registry().live.erase(handle.id);
    registry().unregistered.push_back(handle.id);
  }
};

static_assert(can_register_images<registry_tag>);

} // namespace microlinker::os

namespace {

namespace rtld = microlinker::rtld;
using backend = microlinker::os::os_backend_traits<registry_tag>;
using loader = rtld::loader<registry_tag>;

class ImageRegistration : public ::testing::Test {
protected:
  void SetUp() override {
    registry() = registry_state{};
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<registry_tag>(context_);
    }
    reset_debugger();
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      ld_ = microlinker::test::pinned_loader<registry_tag>(context_, *heap_, rtld::loader_options{});
    }
  }

  /// The registered file names, sorted.
  static std::vector<std::string> names() {
    std::vector<std::string> result;
    for (const auto &[id, image] : registry().live) {
      result.push_back(file_name(image.path));
    }
    std::sort(result.begin(), result.end());
    return result;
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<registry_tag>> heap_;
  reloco::unique_ptr<loader> ld_;
};

TEST_F(ImageRegistration, EveryMappedImageIsRegisteredAsItIsMapped) {
  auto top = ld_->try_open(MICROLINKER_FIXTURE_TOP, {});
  ASSERT_TRUE(top.has_value()) << str(ld_->state()->last_error());
  EXPECT_EQ(names(), (std::vector<std::string>{"libmicrolinker_dep_a.so", "libmicrolinker_dep_b.so",
                                               "libmicrolinker_top.so"}));
  for (const auto &[id, image] : registry().live) {
    if (file_name(image.path) != "libmicrolinker_top.so") {
      continue;
    }
    const auto state = ld_->state();
    const rtld::loaded_object &object = state->object(*top);
    EXPECT_EQ(image.path, MICROLINKER_FIXTURE_TOP);
    EXPECT_EQ(image.soname, "libmicrolinker_top.so");
    EXPECT_EQ(image.mapping.base, object.image.pages.range().base);
    EXPECT_EQ(image.mapping.size, object.image.pages.range().size);
    EXPECT_EQ(image.load_bias, object.image.load_bias);
    EXPECT_EQ(image.dynamic, object.image.runtime(object.image.dynamic.vaddr));
    EXPECT_EQ(image.machine, microlinker::arch::arch_traits<microlinker::arch::host_arch>::machine);
  }
}

TEST_F(ImageRegistration, ReopeningRegistersNothingAndUnloadingUnregistersEverything) {
  auto top = ld_->try_open(MICROLINKER_FIXTURE_TOP, {});
  ASSERT_TRUE(top.has_value()) << str(ld_->state()->last_error());
  ASSERT_TRUE(ld_->try_open(MICROLINKER_FIXTURE_TOP, {}).has_value());
  EXPECT_EQ(registry().live.size(), 3U);
  ASSERT_TRUE(ld_->try_close(*top).has_value());
  EXPECT_EQ(registry().live.size(), 3U); // still open once
  ASSERT_TRUE(ld_->try_close(*top).has_value());
  EXPECT_TRUE(registry().live.empty());
  EXPECT_EQ(registry().unregistered.size(), 3U);
}

TEST_F(ImageRegistration, ARefusalFailsTheLoadAndLeavesNothingRegistered) {
  registry().refuse = "libmicrolinker_dep_a.so"; // the last of the three to be mapped
  EXPECT_FALSE(ld_->try_open(MICROLINKER_FIXTURE_TOP, {}).has_value());
  EXPECT_NE(str(ld_->state()->last_error()).find("the kernel refused to register the image"), std::string::npos)
      << str(ld_->state()->last_error());
  EXPECT_TRUE(registry().live.empty()); // the two registered before the refusal were unregistered in the rollback
  EXPECT_EQ(registry().unregistered.size(), 2U);
}

TEST_F(ImageRegistration, TheLoadersEndUnregistersWhatIsStillLoaded) {
  ASSERT_TRUE(ld_->try_open(MICROLINKER_FIXTURE_TOP, {}).has_value());
  ld_.reset();
  EXPECT_TRUE(registry().live.empty());
}

} // namespace
