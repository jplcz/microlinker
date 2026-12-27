// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/lock.hpp>

#include <reloco/sso_vector.hpp>
#include <reloco/value_ref.hpp>

#include "scoped_threads.hpp"
#include "test_global.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;

class RtldLock : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
  }
  backend::context_type context_{};
};

TEST_F(RtldLock, IsRecursive) {
  rtld::loader_lock<tag> lock{reloco::value_ref(context_)};
  lock.lock();
  EXPECT_TRUE(lock.held_by_current_thread());
  lock.lock(); // an initializer calling dlopen
  EXPECT_TRUE(lock.try_lock());
  lock.unlock();
  lock.unlock();
  EXPECT_TRUE(lock.held_by_current_thread());
  lock.unlock();
  EXPECT_FALSE(lock.held_by_current_thread());
}

TEST_F(RtldLock, ExcludesOtherThreads) {
  rtld::loader_lock<tag> lock{reloco::value_ref(context_)};
  constexpr int threads = 8;
  constexpr int rounds = 20000;
  const test_global<long> counter; // deliberately non-atomic: the lock is what protects it
  with_threads([&](scoped_threads &workers) {
    for (int t = 0; t < threads; ++t) {
      workers.spawn([&lock, &counter]() noexcept {
        for (int i = 0; i < rounds; ++i) {
          const rtld::loader_lock_guard<tag> guard(lock);
          RELOCO_UNSAFE("only the thread holding the lock gets here: what this test is about") {
            long &value = counter.get();
            value = value + 1;
          }
        }
      });
    }
  });
  RELOCO_UNSAFE("the threads are gone") { EXPECT_EQ(counter.get(), long{threads} * rounds); }
}

TEST_F(RtldLock, TryLockFailsWhileAnotherThreadHoldsIt) {
  rtld::loader_lock<tag> lock{reloco::value_ref(context_)};
  lock.lock();
  std::atomic<bool> acquired{true};
  with_threads([&](scoped_threads &threads) {
    threads.spawn([&lock, &acquired]() noexcept { acquired.store(lock.try_lock()); });
  });
  EXPECT_FALSE(acquired.load());
  lock.unlock();
}

/// Whether this thread blocks `signal`.
bool blocked(int signal) {
  sigset_t current{};
  RELOCO_UNSAFE("current outlives the calls, which only fill it and read it") {
    sigemptyset(&current);
    pthread_sigmask(SIG_SETMASK, nullptr, &current);
    return sigismember(&current, signal) == 1;
  }
}

bool sigusr1_blocked() { return blocked(SIGUSR1); }

bool sigsegv_blocked() { return blocked(SIGSEGV); }

TEST_F(RtldLock, BlocksAsynchronousSignalsWhileHeld) {
  rtld::loader_lock<tag> lock{reloco::value_ref(context_)};
  ASSERT_FALSE(sigusr1_blocked());
  lock.lock();
  EXPECT_TRUE(sigusr1_blocked());
  EXPECT_FALSE(sigsegv_blocked()); // faults inside the loader must still be reported
  lock.lock();
  lock.unlock();
  EXPECT_TRUE(sigusr1_blocked()); // still held: only the outermost release restores the mask
  lock.unlock();
  EXPECT_FALSE(sigusr1_blocked());
}

TEST_F(RtldLock, ChildCanTakeTheLockAfterFork) {
  rtld::loader_lock<tag> lock{reloco::value_ref(context_)};
  lock.fork_prepare();
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    lock.fork_child();
    // The child has a new thread id: without the reset this would deadlock or report a foreign owner.
    const bool ok = !lock.held_by_current_thread() && lock.try_lock() && lock.held_by_current_thread();
    lock.unlock();
    ::_exit(ok && !sigusr1_blocked() ? 0 : 1);
  }
  lock.fork_parent();
  EXPECT_FALSE(lock.held_by_current_thread());
  EXPECT_FALSE(sigusr1_blocked());
  int status = 0;
  RELOCO_UNSAFE("status outlives the call") { ASSERT_EQ(::waitpid(pid, &status, 0), pid); }
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

// Write windows of the lookup gate need the writer, which only the loader's locked state makes.
static_assert(!std::is_constructible_v<rtld::lookup_writer<tag>, const rtld::lookup_gate<tag> &>);
static_assert(!std::is_constructible_v<rtld::lookup_write_guard<tag>, const rtld::lookup_gate<tag> &>);
static_assert(!std::is_copy_constructible_v<rtld::lookup_writer<tag>> &&
              !std::is_move_constructible_v<rtld::lookup_writer<tag>>);

TEST_F(RtldLock, HeapServesSmallAndLargeBlocksFromTheBackend) {
  rtld::loader_heap<tag> heap{reloco::value_ref(context_)};
  auto small = reloco::sso_vector<std::uint64_t, 2>(heap.ref());
  for (std::uint64_t i = 0; i < 1000; ++i) { // spills from inline storage, through the buckets, to whole pages
    ASSERT_TRUE(small.try_push_back(i).has_value());
  }
  std::uint64_t sum = 0;
  for (const std::uint64_t value : small) {
    sum += value;
  }
  EXPECT_EQ(sum, 999U * 1000U / 2U);

  const reloco::allocator_ref pages = heap.pages();
  RELOCO_UNSAFE("the block is freed once, below, with the size it came with") {
    auto block = pages.allocate(10, 1);
    ASSERT_TRUE(block.has_value());
    EXPECT_EQ(block->size, backend::page_size(reloco::value_ref(std::as_const(context_))));
    pages.deallocate(block->ptr, block->size);
  }
}

} // namespace
