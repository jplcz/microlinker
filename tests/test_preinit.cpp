// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// DT_PREINIT_ARRAY: the program's preinit array runs before every initializer; a shared object's never does.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <fcntl.h>

#include <bit>
#include <memory>
#include <string>

namespace {

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

std::string str(reloco::string_view text) { return {text.begin(), text.end()}; }

class Preinit : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    heap_ = std::make_unique<rtld::loader_heap<tag>>(reloco::value_ref(context_));
    rtld::debug_initialize(0);
    ld_ = std::make_unique<loader>(reloco::value_ref(context_), heap_->ref(),
                                   rtld::loader_options{.publish_to_debugger = false});
  }

  /// What preinit_lib recorded, in order.
  std::string log() {
    auto address = ld_->try_lookup("preinit_log");
    EXPECT_TRUE(address.has_value());
    return address.has_value() ? std::string(std::bit_cast<const char *>(static_cast<std::uintptr_t>(*address)))
                               : std::string();
  }

  backend::context_type context_{};
  std::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::unique_ptr<loader> ld_;
};

TEST_F(Preinit, TheProgramsPreinitArrayRunsBeforeEveryInitializer) {
  EXPECT_EQ(ld_->program(), rtld::no_object);
  auto program = ld_->try_load_program(MICROLINKER_FIXTURE_PREINIT_EXE);
  ASSERT_TRUE(program.has_value()) << str(ld_->last_error());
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
  ASSERT_TRUE(program.has_value()) << str(ld_->last_error());
  EXPECT_EQ(ld_->program(), *program);
  EXPECT_EQ(str(ld_->object(*program).path_view()), MICROLINKER_FIXTURE_PREINIT_EXE);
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
