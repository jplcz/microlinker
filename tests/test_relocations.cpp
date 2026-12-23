// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// IFUNC symbols, IRELATIVE and COPY relocations, on real fixtures loaded by the loader.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <sys/auxv.h>

#include <array>
#include <bit>
#include <cstdio>
#include <memory>
#include <string>

namespace {

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;

std::string str(reloco::string_view text) { return {text.begin(), text.end()}; }

class Relocations : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    heap_ = std::make_unique<rtld::loader_heap<tag>>(reloco::value_ref(context_));
    rtld::debug_initialize(0);
    loader_ = std::make_unique<loader>(reloco::value_ref(context_), heap_->ref(),
                                       rtld::loader_options{.publish_to_debugger = false});
  }

  void load(reloco::string_view path) {
    auto id = loader_->try_load(path);
    ASSERT_TRUE(id.has_value()) << str(loader_->state()->last_error());
  }

  template <typename Fn> Fn function(reloco::string_view name) {
    auto address = loader_->try_lookup(name);
    EXPECT_TRUE(address.has_value()) << str(name);
    return address.has_value() ? std::bit_cast<Fn>(*address) : nullptr;
  }

  backend::context_type context_{};
  std::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::unique_ptr<loader> loader_;
};

using int_function = int (*)();
using argument_function = unsigned long (*)();

TEST_F(Relocations, IfuncReferencesBindToWhatTheResolverPicks) {
  load(MICROLINKER_FIXTURE_IFUNC_USER); // -> ifunc_lib
  const auto calls = function<int_function>("ifunc_resolver_calls");
  ASSERT_NE(calls, nullptr);
  // Loading ran the resolver twice: for ifunc_lib's own IRELATIVE and once for its exported IFUNC, whose result
  // is kept (ifunc_user's reference uses it).
  EXPECT_EQ(calls(), 2);
  const auto local = function<int_function>("ifunc_call_local");
  const auto user = function<int_function>("ifunc_user_call");
  ASSERT_NE(local, nullptr);
  ASSERT_NE(user, nullptr);
  EXPECT_EQ(local(), 42); // through the IRELATIVE slot
  EXPECT_EQ(user(), 43);  // through another object's reference
  // A lookup of an IFUNC symbol returns the implementation, as dlsym does, from the same kept result.
  const auto value = function<int_function>("ifunc_value");
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value(), 42);
  EXPECT_EQ(calls(), 2);
}

TEST_F(Relocations, IfuncResolversGetTheCpuFeatures) {
  load(MICROLINKER_FIXTURE_IFUNC_LIB);
  const auto argument = function<argument_function>("ifunc_resolver_argument");
  ASSERT_NE(argument, nullptr);
#if defined(__aarch64__)
  constexpr unsigned long ifunc_arg_hwcap = 1UL << 62U; // and a pointer to __ifunc_arg_t follows
  EXPECT_EQ(argument(), ::getauxval(AT_HWCAP) | ifunc_arg_hwcap);
#elif defined(__arm__)
  EXPECT_EQ(argument(), ::getauxval(AT_HWCAP));
#elif defined(__riscv)
  EXPECT_EQ(argument(), ::getauxval(AT_HWCAP));
  // The second argument is __riscv_hwprobe: base behaviour (key 3) reports the IMA base (bit 0).
  struct hwprobe_pair {
    std::int64_t key;
    std::uint64_t value;
  };
  using hwprobe_function = int (*)(hwprobe_pair *, std::size_t, std::size_t, unsigned long *, unsigned);
  const auto probe_of = function<void *(*)()>("ifunc_resolver_probe");
  ASSERT_NE(probe_of, nullptr);
  const auto probe = std::bit_cast<hwprobe_function>(probe_of());
  ASSERT_NE(probe, nullptr);
  hwprobe_pair pair{.key = 3, .value = 0};
  ASSERT_EQ(probe(&pair, 1, 0, nullptr, 0), 0);
  EXPECT_EQ(pair.key, 3);
  EXPECT_NE(pair.value & 1U, 0U);
#else
  GTEST_SKIP() << "x86 resolvers take no arguments";
#endif
}

/// The access `/proc/self/maps` lists for the mapping holding `address` ("r-xp", ...), empty if none does.
std::string access_of(unsigned long address) {
  std::FILE *maps = std::fopen("/proc/self/maps", "r");
  if (maps == nullptr) {
    return {};
  }
  std::string found;
  unsigned long low = 0;
  unsigned long high = 0;
  std::array<char, 5> access{};
  int skipped = 0;
  while (std::fscanf(maps, "%lx-%lx %4s", &low, &high, access.data()) == 3) {
    if (address >= low && address < high) {
      found = access.data();
      break;
    }
    while ((skipped = std::fgetc(maps)) != EOF && skipped != '\n') {
    }
  }
  std::fclose(maps);
  return found;
}

TEST_F(Relocations, TextRelocationsWriteIntoTheTextAndLeaveItReadOnly) {
  load(MICROLINKER_FIXTURE_TEXTREL);
  EXPECT_EQ(function<int_function>("textrel_read")(), 1234);
  using slot_function = const int *const *(*)();
  const unsigned long slot = std::bit_cast<unsigned long>(function<slot_function>("textrel_slot_address")());
  const std::string access = access_of(slot);
  ASSERT_EQ(access.size(), 4U);
  EXPECT_EQ(access[1], '-'); // written while relocating, read-only again
  EXPECT_EQ(access[2], 'x');
}

TEST_F(Relocations, CopyRelocationsGiveTheExecutableTheDataAndShareIt) {
  load(MICROLINKER_FIXTURE_COPY_EXE); // a PIE, -> copy_lib
  const auto exe_read = function<int (*)(int)>("copy_exe_read");
  const auto exe_write = function<void (*)(int, int)>("copy_exe_write");
  const auto lib_read = function<int (*)(int)>("copy_lib_read");
  ASSERT_NE(exe_read, nullptr);
  ASSERT_NE(exe_write, nullptr);
  ASSERT_NE(lib_read, nullptr);
  // The executable's copy got the library's initial data.
  EXPECT_EQ(exe_read(0), 1);
  EXPECT_EQ(exe_read(3), 4);
  // The scope's definition is the executable's copy (it comes first), so the library's own references reach it.
  auto data = loader_->try_lookup("copy_data");
  ASSERT_TRUE(data.has_value());
  EXPECT_EQ(std::bit_cast<const int *>(*data)[1], 2);
  exe_write(2, 30);
  EXPECT_EQ(lib_read(2), 30);
  EXPECT_EQ(exe_read(2), 30);
}

} // namespace
