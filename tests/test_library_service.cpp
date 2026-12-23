// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// A library service (os::can_provide_libraries): asked first for roots and dependencies, unknown names falling
// through to the path search, handles released when objects are unmapped (also after a failed open), and the
// forked child told which instances it holds. The service is a test backend: the Linux one plus a table mapping
// names to fixture files.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/search.hpp>
#include <microlinker/rtld/tls.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

struct service_tag {};

/// What the test service knows and what it was told.
struct service_state {
  std::map<std::string, std::string> files; ///< name -> path the service opens
  int next_handle = 1;
  std::vector<int> released;
  std::vector<std::pair<int, std::string>> forked; ///< what the last fork notification listed
  int forks = 0;
};

service_state &service() {
  static service_state state;
  return state;
}

std::string str(reloco::string_view text) { return {text.begin(), text.end()}; }

} // namespace

namespace microlinker::os {

template <> struct os_backend_traits<service_tag> : os_backend_traits<linux_backend_tag> {
  struct library_handle_type {
    int id = 0;
  };

  static reloco::result<provided_library<file_type, library_handle_type>>
  try_provide_library(reloco::value_ref<const context_type> ctx, reloco::string_view name) noexcept {
    const auto known = service().files.find(str(name));
    if (known == service().files.end()) {
      return reloco::unexpected(reloco::error::not_found);
    }
    const file_type file = RELOCO_TRY(try_open(ctx, reloco::string_view(known->second.c_str())));
    return provided_library<file_type, library_handle_type>{.file = file,
                                                            .handle = {.id = service().next_handle++}};
  }

  static void release_library(reloco::value_ref<const context_type>, library_handle_type handle) noexcept {
    service().released.push_back(handle.id);
  }

  static void library_service_forked(reloco::value_ref<const context_type>,
                                     const loaded_libraries<library_handle_type> &libraries) noexcept {
    ++service().forks;
    service().forked.clear();
    for (const loaded_library<library_handle_type> library : libraries) {
      service().forked.emplace_back(library.handle.id, str(library.name));
    }
  }
};

static_assert(can_provide_libraries<service_tag>);

} // namespace microlinker::os

namespace {

namespace rtld = microlinker::rtld;
using backend = microlinker::os::os_backend_traits<service_tag>;
using loader = rtld::loader<service_tag>;
using int_function = int (*)();

std::string directory(const char *path) {
  const std::string text(path);
  return text.substr(0, text.rfind('/'));
}

class LibraryService : public ::testing::Test {
protected:
  void SetUp() override {
    service() = service_state{};
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    heap_ = std::make_unique<rtld::loader_heap<service_tag>>(reloco::value_ref(context_));
    rtld::debug_initialize(0);
    fixtures_ = directory(MICROLINKER_FIXTURE_SCOPE_B);
    ld_ = std::make_unique<loader>(reloco::value_ref(context_), heap_->ref(),
                                   rtld::loader_options{.library_path = reloco::string_view(fixtures_.c_str())});
  }

  backend::context_type context_{};
  std::unique_ptr<rtld::loader_heap<service_tag>> heap_;
  std::string fixtures_;
  std::unique_ptr<loader> ld_;
};

TEST_F(LibraryService, ProvidesRootsAndDependenciesAndGetsTheHandlesBack) {
  service().files["provided_top"] = MICROLINKER_FIXTURE_NEXT_TOP;
  service().files["libmicrolinker_scope_a.so"] = MICROLINKER_FIXTURE_SCOPE_A;
  auto top = ld_->try_open("provided_top", {});
  ASSERT_TRUE(top.has_value()) << str(ld_->state()->last_error());
  EXPECT_EQ(ld_->object_count(), 3U); // scope_b, which the service does not have, came from the library path
  EXPECT_EQ(str(ld_->state()->object(*top).path_view()), "provided_top");
  auto which = ld_->try_lookup_in(*top, "scope_which");
  ASSERT_TRUE(which.has_value());
  EXPECT_EQ(std::bit_cast<int_function>(*which)(), 1);
  EXPECT_EQ(service().next_handle, 3); // two instances handed out
  EXPECT_TRUE(service().released.empty());
  ASSERT_TRUE(ld_->try_close(*top).has_value());
  std::vector<int> released = service().released;
  std::sort(released.begin(), released.end());
  EXPECT_EQ(released, (std::vector<int>{1, 2}));
}

TEST_F(LibraryService, UnknownNamesAreSearchedAsUsual) {
  auto a = ld_->try_open(MICROLINKER_FIXTURE_SCOPE_A, {});
  ASSERT_TRUE(a.has_value()) << str(ld_->state()->last_error());
  EXPECT_EQ(service().next_handle, 1);
  ld_.reset();
  EXPECT_TRUE(service().released.empty());
}

TEST_F(LibraryService, AFailedOpenReleasesTheInstanceAndDoesNotSearchOn) {
  service().files["libmicrolinker_scope_a.so"] = "/dev/null"; // not an ELF file
  auto opened = ld_->try_open("libmicrolinker_scope_a.so", {});
  ASSERT_FALSE(opened.has_value()); // the copy on the library path is not tried
  EXPECT_EQ(service().released, (std::vector<int>{1}));
  EXPECT_EQ(ld_->object_count(), 0U);
}

TEST_F(LibraryService, TheLoaderReleasesWhatIsStillLoadedWhenDestroyed) {
  service().files["provided_a"] = MICROLINKER_FIXTURE_SCOPE_A;
  ASSERT_TRUE(ld_->try_open("provided_a", {}).has_value());
  ld_.reset();
  EXPECT_EQ(service().released, (std::vector<int>{1}));
}

TEST_F(LibraryService, AForkedChildListsTheInstancesItHolds) {
  service().files["provided_top"] = MICROLINKER_FIXTURE_NEXT_TOP;
  service().files["libmicrolinker_scope_a.so"] = MICROLINKER_FIXTURE_SCOPE_A;
  ASSERT_TRUE(ld_->try_open("provided_top", {}).has_value());
  ASSERT_TRUE(ld_->try_activate().has_value());
  // What libc does around fork, run in this process: the hooks behave as in the child.
  const rtld::active_loader *const active = rtld::active_loader_slot().load();
  ASSERT_NE(active, nullptr);
  active->hooks->fork_prepare(active->loader);
  active->hooks->fork_child(active->loader);
  EXPECT_EQ(service().forks, 1);
  std::vector<std::pair<int, std::string>> forked = service().forked;
  std::sort(forked.begin(), forked.end());
  EXPECT_EQ(forked, (std::vector<std::pair<int, std::string>>{{1, "provided_top"}, {2, "libmicrolinker_scope_a.so"}}));
}

} // namespace
