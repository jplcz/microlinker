// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The dlinfo members of the libc interface: handle_phdr (RTLD_DI_PHDR, RTLD_DI_TLS_MODID), origin
// (RTLD_DI_ORIGIN) and search_path (RTLD_DI_SERINFO), and their C++ counterparts.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/tls.hpp>
#include <microlinker/rtld_abi.h>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using microlinker::test::directory;
using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

/// What the TLS fixtures need from the loader (as test_tls.cpp provides it).
std::vector<rtld::builtin_symbol> tls_builtins() {
  std::vector<rtld::builtin_symbol> builtins{
      rtld::builtin_symbol{"__tls_get_addr", std::bit_cast<std::uintptr_t>(&microlinker_tls_get_addr)}};
#if defined(__i386__)
  builtins.push_back(
      rtld::builtin_symbol{"___tls_get_addr", std::bit_cast<std::uintptr_t>(&microlinker_i386_tls_get_addr)});
#endif
#if defined(__arm__)
  builtins.push_back(
      rtld::builtin_symbol{"__aeabi_read_tp", std::bit_cast<std::uintptr_t>(&microlinker_aeabi_read_tp)});
#endif
  return builtins;
}

class Dlinfo : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
    reset_debugger();
    builtins_ = tls_builtins();
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      ld_ = microlinker::test::pinned_loader<tag>(
          context_, *heap_,
          rtld::loader_options{.library_path = "/lp1::/lp2",
                               .system_path = "/sys",
                               .publish_to_debugger = false,
                               .builtins =
                                   reloco::span<const rtld::builtin_symbol>(builtins_.data(), builtins_.size())});
    }
    ASSERT_TRUE(ld_->try_activate().has_value());
    ops_ = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
    ASSERT_TRUE(MICROLINKER_RTLD_HAS(ops_, search_path));
  }

  /// The handle of the fixture `top`, which has a DT_RUNPATH ($ORIGIN/deps).
  void *open_top() const {
    RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                  "NUL-terminated names and buffers that outlive each call") {
      std::array<char, MICROLINKER_RTLD_ERROR_SIZE> error{};
      void *const handle =
          ops_->open(MICROLINKER_NAMESPACE_BASE, MICROLINKER_FIXTURE_TOP, 0, error.data(), error.size());
      EXPECT_NE(handle, nullptr) << error.data();
      return handle;
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::vector<rtld::builtin_symbol> builtins_;
  reloco::unique_ptr<loader> ld_;
  const microlinker_rtld_ops *ops_ = nullptr;
};

TEST_F(Dlinfo, SearchPathListsTheDirectoriesInSearchOrder) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                "NUL-terminated names and buffers that outlive each call") {
    void *const top = open_top(); // DT_RUNPATH $ORIGIN/deps
    ASSERT_NE(top, nullptr);
    std::vector<std::pair<std::string, unsigned>> seen;
    const auto collect = [](const char *dir, unsigned source, void *data) -> int {
      static_cast<std::vector<std::pair<std::string, unsigned>> *>(data)->emplace_back(dir, source);
      return 0;
    };
    ASSERT_EQ(ops_->search_path(top, collect, &seen), 0);
    const std::vector<std::pair<std::string, unsigned>> expected{
        {"/lp1", MICROLINKER_SEARCH_LIBPATH},
        {".", MICROLINKER_SEARCH_LIBPATH}, // the empty entry
        {"/lp2", MICROLINKER_SEARCH_LIBPATH},
        {directory(MICROLINKER_FIXTURE_TOP) + "/deps", MICROLINKER_SEARCH_RUNPATH},
        {"/sys", MICROLINKER_SEARCH_DEFAULT},
    };
    EXPECT_EQ(seen, expected);

    // A callback's non-zero result stops the walk and comes back.
    const auto stop = [](const char *, unsigned, void *) -> int { return 7; };
    EXPECT_EQ(ops_->search_path(top, stop, nullptr), 7);
    int not_a_handle = 0;
    EXPECT_EQ(ops_->search_path(&not_a_handle, collect, &seen), -1);
  }
}

TEST_F(Dlinfo, OriginIsTheLoadDirectory) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                "NUL-terminated names and buffers that outlive each call") {
    void *const top = open_top();
    ASSERT_NE(top, nullptr);
    const std::string expected = directory(MICROLINKER_FIXTURE_TOP);
    std::array<char, 1024> buffer{};
    EXPECT_EQ(ops_->origin(top, buffer.data(), buffer.size()), static_cast<long>(expected.size()));
    EXPECT_EQ(std::string(buffer.data()), expected);
    std::array<char, 4> small{};
    EXPECT_EQ(ops_->origin(top, small.data(), small.size()), static_cast<long>(expected.size())); // the full length
    EXPECT_EQ(std::string(small.data()), expected.substr(0, 3));
    int not_a_handle = 0;
    EXPECT_EQ(ops_->origin(&not_a_handle, buffer.data(), buffer.size()), -1L);
  }
}

TEST_F(Dlinfo, HandlePhdrDescribesTheObject) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                "NUL-terminated names and buffers that outlive each call") {
    void *const top = open_top();
    ASSERT_NE(top, nullptr);
    struct seen_info {
      const void *phdr = nullptr;
      unsigned phnum = 0;
      std::size_t modid = 99;
      std::string name;
    } seen;
    const auto record = [](microlinker_phdr_info *info, std::size_t size, void *data) -> int {
      EXPECT_EQ(size, sizeof *info);
      auto *const out = static_cast<seen_info *>(data);
      out->phdr = info->phdr;
      out->phnum = info->phnum;
      out->modid = info->tls_modid;
      out->name = info->name;
      return 5;
    };
    EXPECT_EQ(ops_->handle_phdr(top, record, &seen), 5);
    auto id = ld_->try_open(MICROLINKER_FIXTURE_TOP, {.noload = true});
    ASSERT_TRUE(id.has_value());
    const auto state = ld_->state();
    const rtld::loaded_object &object = state->object(*id);
    EXPECT_EQ(seen.phdr, reinterpret_cast<const void *>(object.image.runtime(object.image.phdr)));
    EXPECT_EQ(seen.phnum, object.image.phnum);
    EXPECT_EQ(seen.modid, 0U); // no PT_TLS
    EXPECT_EQ(seen.name, MICROLINKER_FIXTURE_TOP);
    int not_a_handle = 0;
    EXPECT_EQ(ops_->handle_phdr(&not_a_handle, record, &seen), -1);
  }
}

TEST_F(Dlinfo, TlsObjectsReportTheirModule) {
  auto tls = ld_->try_open(MICROLINKER_FIXTURE_TLS_LIB, {});
  ASSERT_TRUE(tls.has_value()) << str(ld_->state()->last_error());
  EXPECT_EQ(ld_->state()->describe(*tls).tls_module, ld_->state()->object(*tls).tls_module);
  EXPECT_NE(ld_->state()->describe(*tls).tls_module, 0U);
  EXPECT_EQ(str(ld_->state()->origin(*tls)), directory(MICROLINKER_FIXTURE_TLS_LIB));
}

} // namespace
