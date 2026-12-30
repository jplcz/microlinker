// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "scoped_threads.hpp"

#include <microlinker/arch/patch_site.hpp>
#include <microlinker/os/linux.hpp>
#include <microlinker/patchable.hpp>
#include <microlinker/rtld/live_patch.hpp>

#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <bit>
#include <cstddef>
#include <vector>

namespace {

using backend = microlinker::os::os_backend_traits<microlinker::os::linux_backend_tag>;
using patcher = microlinker::rtld::live_patcher<microlinker::os::linux_backend_tag>;
using function = int (*)(int);

unsigned long address(function f) noexcept { return std::bit_cast<unsigned long>(f); }

/** @brief Calls what is at @p at, without the compiler knowing. */
int call(unsigned long at, int v) noexcept {
  RELOCO_UNSAFE("tests pass functions of this type; the assembly changes nothing") {
    __asm__ volatile("" : "+r"(at));
    return std::bit_cast<function>(at)(v);
  }
}

// Each test has functions of its own: they share the program, and x86 prepares them before threads are there.
#if MICROLINKER_HAS_PATCHABLE
MICROLINKER_PATCHABLE int times_three(int v) { return v * 3; }
MICROLINKER_PATCHABLE int busy(int v) { return v + 1; }
#else
extern "C" int microlinker_test_arm_patchable(int v) noexcept;
extern "C" int microlinker_test_thumb_patchable(int v) noexcept;
const function times_three = &microlinker_test_arm_patchable;
const function busy = &microlinker_test_thumb_patchable;
// Clang has no patchable_function_entry for 32-bit Arm.
__asm__(".text\n.p2align 2\n.arm\n"
        "nop\nnop\n"
        ".globl microlinker_test_arm_patchable\n.type microlinker_test_arm_patchable, %function\n"
        "microlinker_test_arm_patchable:\n"
        "nop\nadd r0, r0, r0, lsl #1\nbx lr\n"
        ".thumb\nnop\nnop\nnop\nnop\nnop\nnop\nnop\n" // so that the function is not aligned to four bytes
        ".globl microlinker_test_thumb_patchable\n.type microlinker_test_thumb_patchable, %function\n"
        ".thumb_func\nmicrolinker_test_thumb_patchable:\n"
        "nop\nadds r0, r0, #1\nbx lr\n");
#endif
__attribute__((noinline)) int times_five(int v) { return v * 5; }
__attribute__((noinline)) int times_seven(int v) { return v * 7; }
__attribute__((noinline)) int not_patchable(int v) { return v * 11 + 4; }

unsigned long original_of_times_three = 0;
__attribute__((noinline)) int wrapper(int v) {
  RELOCO_UNSAFE("only the test's thread sets and reads it") { return call(original_of_times_three, v) + 1000; }
}

TEST(LivePatch, ReplacesAndRestores) {
  const auto context = backend::try_create_context();
  ASSERT_TRUE(context.has_value());
  patcher p{reloco::value_ref(*context)};
  RELOCO_UNSAFE("all of these functions have the same type, and stay; no other thread calls them") {
    const unsigned long f = address(times_three);
    const auto needs = p.needs_preparation(f);
    ASSERT_TRUE(needs.has_value());
    if (*needs) {
      const auto early = p.replace(f, address(times_five));
      ASSERT_FALSE(early.has_value());
      EXPECT_EQ(early.error(), reloco::error::invalid_state);
    }
    ASSERT_TRUE(p.prepare(f).has_value());
    ASSERT_TRUE(p.prepare(f).has_value());
    EXPECT_FALSE(p.needs_preparation(f).value_or(true));
    EXPECT_EQ(call(f, 10), 30);
    EXPECT_FALSE(p.replacement(f).value().has_value());
    ASSERT_TRUE(p.restore(f).has_value()); // nothing to do

    ASSERT_TRUE(p.replace(f, address(times_five)).has_value());
    EXPECT_EQ(call(f, 10), 50);
    EXPECT_EQ(p.replacement(f).value().value_or(0), address(times_five));
    ASSERT_TRUE(p.replace(f, address(times_seven)).has_value());
    EXPECT_EQ(call(f, 10), 70);
    const auto original = p.original(f);
    ASSERT_TRUE(original.has_value());
    EXPECT_EQ(call(*original, 10), 30);

    original_of_times_three = *original;
    ASSERT_TRUE(p.replace(f, address(wrapper)).has_value());
    EXPECT_EQ(call(f, 10), 1030);

    ASSERT_TRUE(p.restore(f).has_value());
    EXPECT_EQ(call(f, 10), 30);
    EXPECT_FALSE(p.replacement(f).value().has_value());
    ASSERT_TRUE(p.replace(f, address(times_five)).has_value()); // the slot is there already
    EXPECT_EQ(call(f, 10), 50);
    ASSERT_TRUE(p.restore(f).has_value());
  }
}

TEST(LivePatch, RefusesOtherFunctions) {
  const auto context = backend::try_create_context();
  ASSERT_TRUE(context.has_value());
  patcher p{reloco::value_ref(*context)};
  RELOCO_UNSAFE("a function of the program, which is refused before anything changes") {
    const auto r = p.replace(address(not_patchable), address(times_five));
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), reloco::error::unsupported_operation);
    EXPECT_FALSE(p.original(address(not_patchable)).has_value());
    EXPECT_FALSE(p.replace(0, address(times_five)).has_value());
  }
  EXPECT_EQ(call(address(not_patchable), 1), 15);
}

// Threads that call the function all the time get one of the results, and the right one once it was replaced.
TEST(LivePatch, WhileThreadsCallIt) {
  const auto context = backend::try_create_context();
  ASSERT_TRUE(context.has_value());
  patcher p{reloco::value_ref(*context)};
  const unsigned long f = address(busy);
  RELOCO_UNSAFE("no thread calls it yet") { ASSERT_TRUE(p.prepare(f).has_value()); }

  constexpr std::size_t callers = 4;
  constexpr unsigned rounds = 600;
  std::atomic<bool> stop{false};
  std::atomic<unsigned> round{0};    // the even ones have the function itself
  std::atomic<unsigned> changing{0}; // differs from round while it is being changed
  std::atomic<unsigned long> calls{0};
  std::atomic<unsigned long> wrong{0};
  with_threads([&](scoped_threads &threads) {
    for (std::size_t i = 0; i < callers; ++i) {
      threads.spawn([&stop, &round, &changing, &calls, &wrong, f]() noexcept {
        while (!stop.load(std::memory_order_relaxed)) {
          const unsigned before = round.load(std::memory_order_acquire);
          const int v = call(f, 100);
          const bool stable = changing.load(std::memory_order_acquire) == before;
          const int want = before % 2U == 0U ? 101 : before % 4U == 1U ? 500 : 700;
          if ((v != 101 && v != 500 && v != 700) || (stable && v != want)) {
            wrong.fetch_add(1, std::memory_order_relaxed);
          }
          calls.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    for (unsigned n = 1; n <= rounds; ++n) {
      changing.store(n, std::memory_order_seq_cst);
      RELOCO_UNSAFE("the functions have the same type, and stay") {
        const auto r = n % 2U == 0U ? p.restore(f) : p.replace(f, address(n % 4U == 1U ? times_five : times_seven));
        EXPECT_TRUE(r.has_value());
      }
      round.store(n, std::memory_order_release);
      const unsigned long seen = calls.load(std::memory_order_relaxed);
      while (calls.load(std::memory_order_relaxed) < reloco::saturating_sum(seen, callers)) {
      }
    }
    stop.store(true, std::memory_order_relaxed);
  });
  EXPECT_EQ(wrong.load(), 0U);
  EXPECT_EQ(call(f, 100), 101);
}

} // namespace
