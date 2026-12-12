// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Thread-local storage. The fixtures' TLS code runs for real: on a thread created with clone(CLONE_SETTLS) whose
// thread pointer is one the loader allocated. That thread runs only freestanding fixture code (and the test's
// small job loop), never glibc, whose own TLS it does not have.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/debug.hpp>
#include <microlinker/rtld/loader.hpp>
#include <microlinker/rtld/tls.hpp>

#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <linux/futex.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;
using nullary = int (*)();

std::string str(reloco::string_view text) { return {text.begin(), text.end()}; }

/// Functions to call on the TLS thread, and their results.
struct job {
  std::array<nullary, 16> calls{};
  std::array<int, 16> results{};
  std::size_t count = 0;
  unsigned long thread_pointer = 0;
  backend::context_type *context = nullptr;
  bool thread_pointer_set = false;
};

// Runs on the clone()d thread: no glibc, no gtest, only calls through the job. Like a libc's thread start, it
// first installs its thread pointer, through the backend. No stack protector: the canary is read through the
// thread pointer, which changes between this function's prologue and epilogue.
__attribute__((no_stack_protector)) int run_job(void *argument) {
  auto *const work = static_cast<job *>(argument);
  work->thread_pointer_set =
      backend::try_set_thread_pointer(reloco::value_ref(*work->context), work->thread_pointer).has_value();
  if (!work->thread_pointer_set) {
    return 1;
  }
  for (std::size_t index = 0; index < work->count; ++index) {
    work->results[index] = work->calls[index]();
  }
  return 0;
}

/// Runs `work` on a new thread, which sets its thread pointer to `work.thread_pointer`, and waits for it.
void run_on_thread(job &work) {
  constexpr std::size_t stack_size = 256 * 1024;
  std::vector<std::byte> stack(stack_size);
  std::atomic<pid_t> child_tid{1};
  pid_t parent_tid = 0;
  // pthread_create's flags (qemu-user only runs a clone as a thread with these), minus CLONE_SETTLS: the thread
  // installs its own thread pointer, so the backend's implementation is what gets tested.
  const int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
                    CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
  void *const stack_top = stack.data() + stack.size();
  const int created =
      ::clone(&run_job, stack_top, flags, &work, &parent_tid, nullptr, std::bit_cast<pid_t *>(&child_tid));
  ASSERT_GT(created, 0);
  // CLONE_CHILD_CLEARTID zeroes child_tid and wakes it once the thread has exited.
  for (pid_t seen = child_tid.load(); seen != 0; seen = child_tid.load()) {
    ::syscall(SYS_futex, &child_tid, FUTEX_WAIT, seen, nullptr, nullptr, 0);
  }
  ASSERT_TRUE(work.thread_pointer_set) << "the backend could not install the thread pointer";
}

class Tls : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    heap_ = std::make_unique<rtld::loader_heap<tag>>(reloco::value_ref(context_));
    rtld::debug_initialize(0);
    builtins_.push_back(
        rtld::builtin_symbol{"__tls_get_addr", std::bit_cast<std::uintptr_t>(&microlinker_tls_get_addr)});
#if defined(__i386__)
    builtins_.push_back(
        rtld::builtin_symbol{"___tls_get_addr", std::bit_cast<std::uintptr_t>(&microlinker_i386_tls_get_addr)});
#endif
#if defined(__arm__)
    builtins_.push_back(
        rtld::builtin_symbol{"__aeabi_read_tp", std::bit_cast<std::uintptr_t>(&microlinker_aeabi_read_tp)});
#endif
    loader_ = std::make_unique<loader>(
        reloco::value_ref(context_), heap_->ref(),
        rtld::loader_options{.publish_to_debugger = false,
                             .builtins = reloco::span<const rtld::builtin_symbol>(builtins_.data(), builtins_.size())});
  }

  void TearDown() override {
    for (const std::uintptr_t tp : threads_) {
      loader_->free_thread_tls(tp);
    }
  }

  void load(reloco::string_view path) {
    auto id = loader_->try_load(path);
    ASSERT_TRUE(id.has_value()) << str(loader_->last_error());
  }

  std::uintptr_t new_thread() {
    // Glibc's stack protector reads its canary from the TCB on x86-64 (%fs:0x28): give it room.
    auto tp = loader_->try_allocate_thread_tls(256, 64);
    EXPECT_TRUE(tp.has_value());
    if (!tp.has_value()) {
      return 0;
    }
#if defined(__i386__)
    // The TCB's fields beyond the self and DTV pointers are libc's to fill. glibc's i386 system call stubs call
    // through its sysinfo word (%gs:0x10, the vDSO entry), and the clone()d thread exits through one of them.
    unsigned long sysinfo = 0;
    __asm__("movl %%gs:0x10, %0" : "=r"(sysinfo));
    *std::bit_cast<unsigned long *>(*tp + 0x10U) = sysinfo;
#endif
    threads_.push_back(*tp);
    return *tp;
  }

  /// Results of calling `names` in order on the thread with thread pointer `tp`.
  std::vector<int> run(std::uintptr_t tp, const std::vector<const char *> &names) {
    job work{};
    for (const char *name : names) {
      auto address = loader_->try_lookup(name);
      EXPECT_TRUE(address.has_value()) << name;
      if (!address.has_value()) {
        return {};
      }
      work.calls[work.count] = std::bit_cast<nullary>(static_cast<std::uintptr_t>(*address));
      ++work.count;
    }
    work.thread_pointer = tp;
    work.context = &context_;
    run_on_thread(work);
    return {work.results.begin(), work.results.begin() + static_cast<std::ptrdiff_t>(work.count)};
  }

  backend::context_type context_{};
  std::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::vector<rtld::builtin_symbol> builtins_;
  std::unique_ptr<loader> loader_;
  std::vector<std::uintptr_t> threads_;
};

TEST_F(Tls, ObjectsLoadedBeforeThreadsGetStaticBlocks) {
  load(MICROLINKER_FIXTURE_TLS_USER);
  ASSERT_EQ(loader_->object_count(), 2U);
  const rtld::loaded_object &user = loader_->object(0);
  const rtld::loaded_object &lib = loader_->object(1);
  EXPECT_EQ(user.tls_module, 1U);
  EXPECT_EQ(lib.tls_module, 2U);
  EXPECT_TRUE(user.tls_static);
  EXPECT_TRUE(lib.tls_static);
  EXPECT_NE(user.tls_offset, lib.tls_offset);
  EXPECT_FALSE(loader_->try_lookup("tls_counter").has_value()); // a TLS variable has no thread-free address
}

TEST_F(Tls, EveryAccessModelSeesTheThreadsOwnInitializedBlocks) {
  load(MICROLINKER_FIXTURE_TLS_USER);
  const std::uintptr_t first = new_thread();
  ASSERT_NE(first, 0U);
  EXPECT_EQ(run(first, {"tls_get_counter", "tls_bump_counter", "tls_get_counter", "tls_user_read", "tls_get_ie",
                        "tls_bump_ie", "tls_get_local", "tls_zero_sum", "tls_zero_sum", "tls_user_own_get"}),
            (std::vector<int>{5, 6, 6, 6, 7, 8, 9, 0, 1, 3}));

  // A second thread starts from the initialization images, whatever the first one changed.
  const std::uintptr_t second = new_thread();
  ASSERT_NE(second, 0U);
  EXPECT_EQ(run(second, {"tls_get_counter", "tls_get_ie", "tls_zero_sum", "tls_user_read"}),
            (std::vector<int>{5, 7, 0, 5}));

  // And the first thread's blocks kept their values.
  EXPECT_EQ(run(first, {"tls_get_counter", "tls_get_ie", "tls_zero_sum"}), (std::vector<int>{6, 8, 1}));
}

TEST_F(Tls, ObjectsLoadedAfterThreadsGetBlocksOnFirstUse) {
  const std::uintptr_t tp = new_thread(); // freezes the static TLS area
  ASSERT_NE(tp, 0U);
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_TLS_DYN);
  ASSERT_TRUE(loaded.has_value()) << str(loader_->last_error());
  EXPECT_FALSE(loader_->object(*loaded).tls_static);
  EXPECT_EQ(run(tp, {"tls_dyn_get", "tls_dyn_bump", "tls_dyn_get", "tls_dyn_big_sum", "tls_dyn_live"}),
            (std::vector<int>{11, 12, 12, 0, 72}));
  EXPECT_EQ(run(tp, {"tls_dyn_get"}), std::vector<int>{12}); // the block stays allocated
  const std::uintptr_t other = new_thread();
  ASSERT_NE(other, 0U);
  EXPECT_EQ(run(other, {"tls_dyn_get"}), std::vector<int>{11});
}

#if defined(MICROLINKER_FIXTURE_TLS_DYN_DESC)
// tls_dyn through TLS descriptors: the static resolver while the static area is open, the dynamic one (block
// allocated on first use, registers preserved) once it is frozen.
TEST_F(Tls, DescriptorsReachStaticBlocks) {
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_TLS_DYN_DESC);
  ASSERT_TRUE(loaded.has_value()) << str(loader_->last_error());
  EXPECT_TRUE(loader_->object(*loaded).tls_static);
  const std::uintptr_t tp = new_thread();
  ASSERT_NE(tp, 0U);
  EXPECT_EQ(run(tp, {"tls_dyn_get", "tls_dyn_bump", "tls_dyn_live", "tls_dyn_big_sum"}),
            (std::vector<int>{11, 12, 72, 0}));
}

TEST_F(Tls, DescriptorsReachBlocksAllocatedOnFirstUse) {
  const std::uintptr_t tp = new_thread();
  ASSERT_NE(tp, 0U);
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_TLS_DYN_DESC);
  ASSERT_TRUE(loaded.has_value()) << str(loader_->last_error());
  EXPECT_FALSE(loader_->object(*loaded).tls_static);
  EXPECT_EQ(run(tp, {"tls_dyn_live", "tls_dyn_get", "tls_dyn_bump", "tls_dyn_live", "tls_dyn_big_sum"}),
            (std::vector<int>{72, 11, 12, 72, 0}));
  const std::uintptr_t other = new_thread();
  ASSERT_NE(other, 0U);
  EXPECT_EQ(run(other, {"tls_dyn_get"}), std::vector<int>{11});
}
#endif

TEST_F(Tls, StaticTlsObjectsCannotBeLoadedOnceThreadsExist) {
  ASSERT_NE(new_thread(), 0U);
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_TLS_LIB); // initial-exec: DF_STATIC_TLS
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error(), reloco::error::resource_exhausted);
  EXPECT_NE(str(loader_->last_error()).find("needs static TLS, but threads already exist"), std::string::npos)
      << str(loader_->last_error());
  EXPECT_EQ(loader_->object_count(), 0U);
}

} // namespace
