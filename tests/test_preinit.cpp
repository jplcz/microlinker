// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// DT_PREINIT_ARRAY: the program's preinit array runs before every initializer; a shared object's never does.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld_abi.h>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <fcntl.h>

#include <array>
#include <bit>
#include <memory>
#include <string>

namespace {

using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

class Preinit : public ::testing::Test {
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
      ld_ = microlinker::test::pinned_loader<tag>(context_, *heap_, rtld::loader_options{.publish_to_debugger = false});
    }
  }

  /// What preinit_lib recorded, in order.
  std::string log() {
    RELOCO_UNSAFE("preinit_log is a char[8] of preinit_lib, which stays loaded and leaves its last byte NUL") {
      auto address = ld_->try_lookup("preinit_log");
      EXPECT_TRUE(address.has_value());
      return address.has_value() ? std::string(std::bit_cast<const char *>(static_cast<std::uintptr_t>(*address)))
                                 : std::string();
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  reloco::unique_ptr<loader> ld_;
};

TEST_F(Preinit, TheProgramsPreinitArrayRunsBeforeEveryInitializer) {
  EXPECT_EQ(ld_->program(), rtld::no_object);
  auto program = ld_->try_load_program(MICROLINKER_FIXTURE_PREINIT_EXE);
  ASSERT_TRUE(program.has_value()) << str(ld_->state()->last_error());
  EXPECT_EQ(ld_->program(), *program);
  EXPECT_EQ(log(), "pli"); // preinit, then the dependency's initializer, then the program's
}

TEST_F(Preinit, OnlyOneProgram) {
  ASSERT_TRUE(ld_->try_load_program(MICROLINKER_FIXTURE_PREINIT_EXE).has_value());
  auto again = ld_->try_load_program(MICROLINKER_FIXTURE_PREINIT_EXE);
  ASSERT_FALSE(again.has_value());
  EXPECT_EQ(again.error(), reloco::error::invalid_argument);
}

// The AT_EXECFD route: the program comes in as a file the caller opened; the loader maps it and closes it.
TEST_F(Preinit, TheProgramCanComeFromAnOpenFile) {
  auto file = backend::try_open(reloco::value_ref(context_), MICROLINKER_FIXTURE_PREINIT_EXE);
  ASSERT_TRUE(file.has_value());
  const int fd = file->fd;
  auto program = ld_->try_load_program_file(*file, MICROLINKER_FIXTURE_PREINIT_EXE); // $ORIGIN comes from it
  ASSERT_TRUE(program.has_value()) << str(ld_->state()->last_error());
  EXPECT_EQ(ld_->program(), *program);
  EXPECT_EQ(str(ld_->state()->object(*program).path_view()), MICROLINKER_FIXTURE_PREINIT_EXE);
  EXPECT_EQ(log(), "pli");
  EXPECT_EQ(::fcntl(fd, F_GETFD), -1); // closed
}

TEST_F(Preinit, AProgramFileIsClosedEvenWhenItIsRefused) {
  ASSERT_TRUE(ld_->try_load_program(MICROLINKER_FIXTURE_PREINIT_EXE).has_value());
  auto file = backend::try_open(reloco::value_ref(context_), MICROLINKER_FIXTURE_PREINIT_EXE);
  ASSERT_TRUE(file.has_value());
  const int fd = file->fd;
  EXPECT_FALSE(ld_->try_load_program_file(*file, "again").has_value());
  EXPECT_EQ(::fcntl(fd, F_GETFD), -1);
}

TEST_F(Preinit, AnOpenedExecutableRunsNoPreinitArray) {
  ASSERT_TRUE(ld_->try_open(MICROLINKER_FIXTURE_PREINIT_EXE, {.global = true}).has_value());
  EXPECT_EQ(ld_->program(), rtld::no_object);
  EXPECT_EQ(log(), "li");
}

} // namespace

// dlopen(NULL) through the libc interface: the program, whose handle searches the global scope; messages fit
// MICROLINKER_RTLD_ERROR_SIZE, and a success leaves an empty message.
TEST_F(Preinit, LibcOpensTheProgramItself) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it, with handles it gave out, "
                "NUL-terminated names and buffers that outlive each call") {
    ASSERT_TRUE(ld_->try_activate().has_value());
    const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
    ASSERT_NE(ops, nullptr);
    std::array<char, MICROLINKER_RTLD_ERROR_SIZE> error{};

    EXPECT_EQ(ops->open(MICROLINKER_NAMESPACE_BASE, nullptr, 0, error.data(), error.size()), nullptr);
    EXPECT_STREQ(error.data(), "no program: the loader did not start this process");

    auto program = ld_->try_load_program(MICROLINKER_FIXTURE_PREINIT_EXE);
    ASSERT_TRUE(program.has_value()) << str(ld_->state()->last_error());
    void *const self = ops->open(MICROLINKER_NAMESPACE_BASE, nullptr, 0, error.data(), error.size());
    ASSERT_NE(self, nullptr) << error.data();
    EXPECT_STREQ(error.data(), "");
    EXPECT_EQ(self, static_cast<const void *>(&ld_->state()->object(*program).debug));
    EXPECT_EQ(ops->open(MICROLINKER_NAMESPACE_BASE, "", 0, error.data(), error.size()), self); // "" too

    // A library opened RTLD_GLOBAL later is not among the program's dependencies, yet its handle finds it.
    void *const global = ops->open(MICROLINKER_NAMESPACE_BASE, MICROLINKER_FIXTURE_FILTER_AUX, MICROLINKER_OPEN_GLOBAL,
                                   error.data(), error.size());
    ASSERT_NE(global, nullptr) << error.data();
    EXPECT_NE(ops->symbol(self, "filter_own", nullptr, nullptr, error.data(), error.size()), nullptr) << error.data();
    EXPECT_NE(ops->symbol(self, "preinit_log", nullptr, nullptr, error.data(), error.size()), nullptr);
    EXPECT_EQ(ops->symbol(self, "no_such_symbol", nullptr, nullptr, error.data(), error.size()), nullptr);
    EXPECT_STREQ(error.data(), "undefined symbol no_such_symbol");

    EXPECT_EQ(ops->close(global, error.data(), error.size()), 0);
    EXPECT_EQ(ops->close(self, error.data(), error.size()), 0);
    EXPECT_EQ(ops->close(self, error.data(), error.size()), 0);
    EXPECT_EQ(ld_->program(), *program); // still loaded: the program is never unloaded
  }
}
