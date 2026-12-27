// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// dl_iterate_phdr without the loader lock: the callback may close what it was given and open more; what it was
// given stays mapped until the iteration ends; an initializer (loader lock held) waiting for a thread that
// iterates does not deadlock.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"
#include "scoped_threads.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

/// Whether `path` (a fixture) is mapped in this process.
bool mapped(const char *path) {
  const std::string real = std::filesystem::canonical(path).string();
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    if (line.size() >= real.size() && line.compare(line.size() - real.size(), real.size(), real) == 0) {
      return true;
    }
  }
  return false;
}

int count_objects(const loader &ld) {
  int objects = 0;
  ld.for_each_phdr([&objects](const rtld::phdr_info &) noexcept {
    ++objects;
    return 0;
  });
  return objects;
}

std::atomic<const loader *> g_loader{nullptr};
std::atomic<int> g_holder_count{-1};
std::atomic<int> g_other_count{-1};

/// The init_hook fixture's initializer: runs with the loader lock held, and waits for a thread that iterates.
void initializer_waits_for_an_iterating_thread() {
  RELOCO_UNSAFE("the test sets g_loader to its loader, which is running this initializer") {
    const loader &ld = *g_loader.load();
    g_holder_count = count_objects(ld); // the lock holder iterates too
    with_threads([&ld](scoped_threads &threads) {
      threads.spawn([&ld]() noexcept { g_other_count = count_objects(ld); });
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (g_other_count.load() < 0) {
        if (std::chrono::steady_clock::now() > deadline) {
          std::abort(); // dl_iterate_phdr from another thread deadlocked against the initializer
        }
        std::this_thread::yield();
      }
    });
  }
}

class PhdrReaders : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
    reset_debugger();
    builtins_.push_back(rtld::builtin_symbol{
        "microlinker_test_init_hook", std::bit_cast<std::uintptr_t>(&initializer_waits_for_an_iterating_thread)});
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      ld_ = microlinker::test::pinned_loader<tag>(
          context_, *heap_,
          rtld::loader_options{.publish_to_debugger = false,
                               .builtins =
                                   reloco::span<const rtld::builtin_symbol>(builtins_.data(), builtins_.size())});
    }
  }

  rtld::object_id open(reloco::string_view path) const {
    auto id = ld_->try_open(path, {});
    EXPECT_TRUE(id.has_value()) << str(ld_->state()->last_error());
    return id.has_value() ? *id : rtld::no_object;
  }

  void close(rtld::object_id id) const {
    auto closed = ld_->try_close(id);
    EXPECT_TRUE(closed.has_value()) << str(ld_->state()->last_error());
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::vector<rtld::builtin_symbol> builtins_;
  reloco::unique_ptr<loader> ld_;
};

TEST_F(PhdrReaders, TheCallbackMayCloseWhatItWasGivenAndOpenMore) {
  const rtld::object_id top = open(MICROLINKER_FIXTURE_NEXT_TOP); // with scope_a and scope_b
  std::vector<std::string> names;
  rtld::object_id opened = rtld::no_object;
  bool kept_mapped = false;
  std::uint32_t first_type = 0;
  std::uint64_t subs = 0;
  std::as_const(ld_)->for_each_phdr([&](const rtld::phdr_info &info) noexcept {
    names.push_back(str(rtld::file_name_of(info.name)));
    subs = info.subs;
    if (names.size() == 1U) {
      close(top); // unloads all three
      // What the iteration was given stays readable: the name, the program headers, the mapping.
      names.at(0) += "|" + str(rtld::file_name_of(info.name));
      RELOCO_UNSAFE("info.phdr is the address of the object's program headers, which stay mapped for the iteration") {
        first_type = *std::bit_cast<const std::uint32_t *>(info.phdr); // p_type: first in Elf32_Phdr and Elf64_Phdr
      }
      kept_mapped = mapped(MICROLINKER_FIXTURE_NEXT_TOP);
      opened = open(MICROLINKER_FIXTURE_SCOPE_A); // later in load order: reported
    }
    return 0;
  });
  EXPECT_EQ(names, (std::vector<std::string>{"libmicrolinker_next_top.so|libmicrolinker_next_top.so",
                                              "libmicrolinker_scope_a.so"}));
  EXPECT_TRUE(kept_mapped);
  EXPECT_NE(first_type, 0U); // PT_PHDR or PT_LOAD: something mapped and readable
  EXPECT_EQ(subs, 3U);
  EXPECT_TRUE(mapped(MICROLINKER_FIXTURE_NEXT_TOP)); // freed by the next change, not by the reader
  close(opened);
  EXPECT_FALSE(mapped(MICROLINKER_FIXTURE_NEXT_TOP));
  EXPECT_EQ(count_objects(*ld_), 0);
}

TEST_F(PhdrReaders, AnInitializerWaitingForAThreadThatIteratesDoesNotDeadlock) {
  g_loader = ld_.get();
  const rtld::object_id hooked = open(MICROLINKER_FIXTURE_INIT_HOOK);
  EXPECT_GE(g_holder_count.load(), 1); // the object whose initializer runs is reported
  EXPECT_EQ(g_other_count.load(), g_holder_count.load());
  close(hooked);
  g_loader = nullptr;
}

} // namespace
