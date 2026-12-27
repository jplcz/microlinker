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
#include <microlinker/rtld_abi.h>

#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <linux/futex.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/wait.h>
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

using microlinker::test::reset_debugger;
using microlinker::test::str;

namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;
using nullary = int (*)();

/// Functions to call on the TLS thread, and their results.
struct job {
  std::array<nullary, 16> calls{};
  std::array<int, 16> results{};
  std::size_t count = 0;
  unsigned long thread_pointer = 0;
  backend::context_type *context = nullptr;
  bool thread_pointer_set = false;
  const microlinker_rtld_ops *exit_through = nullptr; ///< If set, the thread ends with its thread_exit().
};

// Runs on the clone()d thread: no glibc, no gtest, only calls through the job. Like a libc's thread start, it
// first installs its thread pointer, through the backend. No stack protector: the canary is read through the
// thread pointer, which changes between this function's prologue and epilogue.
__attribute__((no_stack_protector)) int run_job(void *argument) {
  RELOCO_UNSAFE("argument is the job the test handed clone(), alive until this thread ends; its context and "
                "thread pointer are the ones the test set up for this thread, which has no other") {
    auto *const work = static_cast<job *>(argument);
    work->thread_pointer_set =
        backend::try_set_thread_pointer(reloco::value_ref(*work->context), work->thread_pointer).has_value();
    if (!work->thread_pointer_set) {
      return 1;
    }
    for (std::size_t index = 0; index < work->count; ++index) {
      work->results[index] = work->calls[index]();
    }
    if (work->exit_through != nullptr) {
      work->exit_through->thread_exit();
    }
    return 0;
  }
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
  int created = -1;
  RELOCO_UNSAFE("the stack, work and both ids stay in place until child_tid says the thread has exited, below; the "
                "kernel writes child_tid as the pid_t its lock-free atomic consists of") {
    void *const stack_top = stack.data() + stack.size();
    created = ::clone(&run_job, stack_top, flags, &work, &parent_tid, nullptr, std::bit_cast<pid_t *>(&child_tid));
  }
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
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
    reset_debugger();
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
    make_loader(rtld::loader_options{}.static_tls_surplus);
  }

  void make_loader(std::size_t surplus) {
    RELOCO_UNSAFE("the loader goes before context_ and heap_, which stay as they are") {
      loader_ = microlinker::test::pinned_loader<tag>(
          context_, *heap_,
          rtld::loader_options{.publish_to_debugger = false,
                               .builtins = reloco::span<const rtld::builtin_symbol>(builtins_.data(), builtins_.size()),
                               .static_tls_surplus = surplus});
    }
  }

  void TearDown() override {
    for (const std::uintptr_t tp : threads_) {
      loader_->free_thread_tls(tp);
    }
  }

  void load(reloco::string_view path) {
    auto id = loader_->try_load(path);
    ASSERT_TRUE(id.has_value()) << str(loader_->state()->last_error());
  }

  std::uintptr_t new_thread() {
    // Glibc's stack protector reads its canary from the TCB on x86-64 (%fs:0x28): give it room.
    auto tp = loader_->try_allocate_thread_tls(tcb_size, 64);
    EXPECT_TRUE(tp.has_value());
    if (!tp.has_value()) {
      return 0;
    }
    fill_libc_tcb(*tp);
    threads_.push_back(*tp);
    return *tp;
  }

  static constexpr std::size_t tcb_size = 256;

  /// Fills what libc would in a new TCB. The fields beyond the self and DTV pointers are libc's: glibc's i386
  /// system call stubs call through its sysinfo word (%gs:0x10, the vDSO entry), and a clone()d thread exits
  /// through one of them.
  static void fill_libc_tcb(unsigned long tp) {
#if defined(__i386__)
    unsigned long sysinfo = 0;
    RELOCO_UNSAFE("tp is a new TCB with tcb_size bytes for libc, nobody's yet; %gs:0x10 is this thread's own word") {
      __asm__("movl %%gs:0x10, %0" : "=r"(sysinfo));
      *std::bit_cast<unsigned long *>(tp + 0x10U) = sysinfo;
    }
#else
    static_cast<void>(tp);
#endif
  }

  /// Start of libc's `tcb_size` bytes of the TCB of thread `tp` (see loader::try_allocate_thread_tls).
  static unsigned long libc_tcb(unsigned long tp) {
    using traits = microlinker::arch::arch_traits<microlinker::arch::host_arch>;
    if constexpr (traits::tls == microlinker::arch::tls_variant::variant_2) {
      return tp;
    } else {
      const unsigned long dtv_below = traits::tls_dtv_slot < 0 ? sizeof(unsigned long) : 0U;
      return tp - dtv_below - tcb_size;
    }
  }

  /// The DTV pointer of thread `tp`.
  static unsigned long dtv_of(unsigned long tp) {
    using traits = microlinker::arch::arch_traits<microlinker::arch::host_arch>;
    RELOCO_UNSAFE("tp is a live thread's thread pointer, which has the DTV pointer at this offset") {
      return *std::bit_cast<const unsigned long *>(tp + static_cast<unsigned long>(traits::tls_dtv_slot));
    }
  }

  /// Results of calling `names` in order on the thread with thread pointer `tp`; with `exit_through`, the thread
  /// then calls its thread_exit().
  std::vector<int> run(std::uintptr_t tp, const std::vector<const char *> &names,
                       const microlinker_rtld_ops *exit_through = nullptr) {
    RELOCO_UNSAFE("the fixtures define names as int(), and stay loaded; context_ and work outlive the thread") {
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
      work.exit_through = exit_through;
      run_on_thread(work);
      return {work.results.begin(), work.results.begin() + static_cast<std::ptrdiff_t>(work.count)};
    }
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  std::vector<rtld::builtin_symbol> builtins_;
  reloco::unique_ptr<loader> loader_;
  std::vector<std::uintptr_t> threads_;
};

TEST_F(Tls, ObjectsLoadedBeforeThreadsGetStaticBlocks) {
  load(MICROLINKER_FIXTURE_TLS_USER);
  ASSERT_EQ(loader_->object_count(), 2U);
  {
    const auto state = loader_->state();
    const rtld::loaded_object &user = state->object(0);
    const rtld::loaded_object &lib = state->object(1);
    EXPECT_EQ(user.tls_module, 1U);
    EXPECT_EQ(lib.tls_module, 2U);
    EXPECT_TRUE(user.tls_static);
    EXPECT_TRUE(lib.tls_static);
    EXPECT_NE(user.tls_offset, lib.tls_offset);
  }
  // A TLS variable has no thread-free address: only lookups through the libc interface answer (with the caller's).
  EXPECT_FALSE(loader_->try_lookup("tls_counter").has_value());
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
  ASSERT_TRUE(loaded.has_value()) << str(loader_->state()->last_error());
  EXPECT_FALSE(loader_->state()->object(*loaded).tls_static);
  EXPECT_EQ(run(tp, {"tls_dyn_get", "tls_dyn_bump", "tls_dyn_get", "tls_dyn_big_sum", "tls_dyn_live"}),
            (std::vector<int>{11, 12, 12, 0, 72}));
  EXPECT_EQ(run(tp, {"tls_dyn_get"}), std::vector<int>{12}); // the block stays allocated
  const std::uintptr_t other = new_thread();
  ASSERT_NE(other, 0U);
  EXPECT_EQ(run(other, {"tls_dyn_get"}), std::vector<int>{11});
}

// --- The libc interface (rtld_abi.h) -----------------------------------------------------------------------------

// Run on a loader thread: TLS lookups through the libc interface answer with the calling thread's copy.
int dlsym_tls_dyn_value() {
  const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
  std::array<char, 128> error{};
  RELOCO_UNSAFE("tls_dyn_value is an int of the calling thread's block; ops and error outlive the call") {
    const auto *const value =
        static_cast<const int *>(ops->symbol(nullptr, "tls_dyn_value", nullptr, nullptr, error.data(), error.size()));
    return value == nullptr ? -1 : *value;
  }
}

int phdr_tls_data_seen() {
  const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
  int seen = 0;
  RELOCO_UNSAFE("data is seen, below; a module's tls_data is the calling thread's block, tls_dyn_value first") {
    ops->iterate_phdr(
        [](microlinker_phdr_info *info, std::size_t, void *data) {
          if (info->tls_modid != 0U && info->tls_data != nullptr) {
            *static_cast<int *>(data) += *static_cast<const int *>(info->tls_data); // tls_dyn_value is first
          }
          return 0;
        },
        &seen);
  }
  return seen;
}

TEST_F(Tls, LibcLookupsOfTlsSymbolsAnswerWithTheCallersCopy) {
  RELOCO_UNSAFE("work and context_ outlive the threads run_on_thread starts, which it waits for") {
    ASSERT_TRUE(loader_->try_activate().has_value());
    const std::uintptr_t tp = new_thread();
    ASSERT_NE(tp, 0U);
    load(MICROLINKER_FIXTURE_TLS_DYN);
    job work{};
    work.calls[0] = &phdr_tls_data_seen;  // no block yet
    work.calls[1] = &dlsym_tls_dyn_value; // allocates it
    work.calls[2] = &phdr_tls_data_seen;  // reported now
    work.count = 3;
    work.thread_pointer = tp;
    work.context = &context_;
    run_on_thread(work);
    EXPECT_EQ(work.results[0], 0);
    EXPECT_EQ(work.results[1], 11);
    EXPECT_EQ(work.results[2], 11);
    EXPECT_EQ(run(tp, {"tls_dyn_bump"}), std::vector<int>{12});
    work.count = 2;
    run_on_thread(work);
    EXPECT_EQ(work.results[1], 12); // the same block the code uses
  }
}

TEST_F(Tls, LibcInterfaceOffersThreadAndForkMembers) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it: ops is its table, and every pointer "
                "passed outlives the call") {
    const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
    ASSERT_NE(ops, nullptr);
    EXPECT_EQ(ops->version, MICROLINKER_RTLD_ABI_VERSION);
    EXPECT_EQ(microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION + 1U), nullptr);
    EXPECT_TRUE(MICROLINKER_RTLD_HAS(ops, allocate_tls));
    EXPECT_TRUE(MICROLINKER_RTLD_HAS(ops, fork_child));
    EXPECT_TRUE(MICROLINKER_RTLD_HAS(ops, is_initial_namespace));
    EXPECT_TRUE(MICROLINKER_RTLD_HAS(ops, program_name));
    // No loader started this process: nothing was recorded.
    int found = 1;
    EXPECT_EQ(ops->getauxval(6 /* AT_PAGESZ */, &found), 0U);
    EXPECT_EQ(found, 0);
    EXPECT_STREQ(ops->program_name(), "");
    EXPECT_EQ(ops->is_initial_namespace(&ops), 1);
    // No active loader: nothing to allocate from.
    EXPECT_EQ(ops->allocate_tls(nullptr, tcb_size, 64), nullptr);
  }
}

TEST_F(Tls, OnlyOneLoaderIsActive) {
  ASSERT_TRUE(loader_->try_activate().has_value());
  EXPECT_TRUE(loader_->try_activate().has_value()); // already active: fine
  loader other{reloco::value_ref(context_), heap_->ref(), rtld::loader_options{.publish_to_debugger = false}};
  auto activated = other.try_activate();
  ASSERT_FALSE(activated.has_value());
  EXPECT_EQ(activated.error(), reloco::error::already_exists);
  auto tp = other.try_allocate_thread_tls(tcb_size, 64); // its TLS could not be reached through __tls_get_addr
  ASSERT_FALSE(tp.has_value());
  EXPECT_EQ(tp.error(), reloco::error::already_exists);
}

TEST_F(Tls, ThreadsAllocatedThroughTheLibcInterfaceRunTlsCode) {
  RELOCO_UNSAFE("test code: the loader's C interface, called as libc calls it: ops is its table, and every pointer "
                "passed outlives the call; a thread pointer it gave out is live, with tcb_size bytes of libc's below "
                "or above it, until free_tls") {
    const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
    ASSERT_TRUE(loader_->try_activate().has_value());
    load(MICROLINKER_FIXTURE_TLS_USER);
    void *const first = ops->allocate_tls(nullptr, tcb_size, 64);
    ASSERT_NE(first, nullptr);
    const auto first_tp = std::bit_cast<unsigned long>(first);
    fill_libc_tcb(first_tp);
    *std::bit_cast<unsigned long *>(libc_tcb(first_tp) + 0x40U) = 0x5ca1ab1eUL; // a libc field
    EXPECT_EQ(run(first_tp, {"tls_get_counter", "tls_bump_counter", "tls_user_read"}), (std::vector<int>{5, 6, 6}));

    // A copy carries libc's fields over, but gets its own DTV and fresh TLS blocks.
    void *const second = ops->allocate_tls(first, tcb_size, 64);
    ASSERT_NE(second, nullptr);
    const auto second_tp = std::bit_cast<unsigned long>(second);
    EXPECT_EQ(*std::bit_cast<const unsigned long *>(libc_tcb(second_tp) + 0x40U), 0x5ca1ab1eUL);
    EXPECT_NE(dtv_of(second_tp), dtv_of(first_tp));
    EXPECT_EQ(run(second_tp, {"tls_get_counter", "tls_user_read"}), (std::vector<int>{5, 5}));

    ops->free_tls(second, tcb_size, 64);
    ops->free_tls(first, tcb_size, 64);
  }
}

TEST_F(Tls, ThreadExitReleasesDynamicBlocks) {
  const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
  const std::uintptr_t tp = new_thread();
  ASSERT_NE(tp, 0U);
  load(MICROLINKER_FIXTURE_TLS_DYN); // after the first thread: a dynamic block, allocated on first use
  EXPECT_EQ(run(tp, {"tls_dyn_bump", "tls_dyn_get"}, ops), (std::vector<int>{12, 12}));
  // thread_exit freed the block, so the next access allocates a fresh one from the initialization image.
  EXPECT_EQ(run(tp, {"tls_dyn_get"}), std::vector<int>{11});
}

TEST_F(Tls, ClosingAModuleFreesItsIdAndThreadsDropItsBlocks) {
  const std::uintptr_t tp = new_thread();
  ASSERT_NE(tp, 0U);
  auto first = loader_->try_load(MICROLINKER_FIXTURE_TLS_DYN);
  ASSERT_TRUE(first.has_value()) << str(loader_->state()->last_error());
  const unsigned long module = loader_->state()->object(*first).tls_module;
  EXPECT_EQ(run(tp, {"tls_dyn_bump", "tls_dyn_bump"}), (std::vector<int>{12, 13}));
  ASSERT_TRUE(loader_->try_close(*first).has_value());
  auto second = loader_->try_load(MICROLINKER_FIXTURE_TLS_DYN);
  ASSERT_TRUE(second.has_value()) << str(loader_->state()->last_error());
  EXPECT_EQ(loader_->state()->object(*second).tls_module, module); // the freed id, reused
  // The thread still held the closed module's block in that slot; it starts over from the initialization image.
  EXPECT_EQ(run(tp, {"tls_dyn_get"}), std::vector<int>{11});
}

TEST_F(Tls, ForkHooksLeaveTheLoaderUsableInParentAndChild) {
  const microlinker_rtld_ops *const ops = microlinker_rtld_interface(MICROLINKER_RTLD_ABI_VERSION);
  ASSERT_TRUE(loader_->try_activate().has_value());
  RELOCO_UNSAFE("the loader is active, and its hooks run in the order libc runs them") { ops->fork_prepare(); }
  const pid_t child = ::fork();
  if (child == 0) {
    RELOCO_UNSAFE("as above, in the child") { ops->fork_child(); }
    ::alarm(10); // a lock fork_child failed to reset would hang here
    const bool usable = loader_->try_load(MICROLINKER_FIXTURE_TLS_DYN).has_value();
    ::_exit(usable ? 0 : 1);
  }
  RELOCO_UNSAFE("as above, in the parent") { ops->fork_parent(); }
  ASSERT_GT(child, 0);
  int status = 0;
  RELOCO_UNSAFE("status outlives the call") { ASSERT_EQ(::waitpid(child, &status, 0), child); }
  ASSERT_TRUE(WIFEXITED(status)) << "child status " << status;
  EXPECT_EQ(WEXITSTATUS(status), 0);
  load(MICROLINKER_FIXTURE_TLS_DYN);
}

#if defined(MICROLINKER_FIXTURE_TLS_DYN_DESC)
// tls_dyn through TLS descriptors: the static resolver while the static area is open, the dynamic one (block
// allocated on first use, registers preserved) once it is frozen.
TEST_F(Tls, DescriptorsReachStaticBlocks) {
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_TLS_DYN_DESC);
  ASSERT_TRUE(loaded.has_value()) << str(loader_->state()->last_error());
  EXPECT_TRUE(loader_->state()->object(*loaded).tls_static);
  const std::uintptr_t tp = new_thread();
  ASSERT_NE(tp, 0U);
  EXPECT_EQ(run(tp, {"tls_dyn_get", "tls_dyn_bump", "tls_dyn_live", "tls_dyn_big_sum"}),
            (std::vector<int>{11, 12, 72, 0}));
}

TEST_F(Tls, DescriptorsReachBlocksAllocatedOnFirstUse) {
  const std::uintptr_t tp = new_thread();
  ASSERT_NE(tp, 0U);
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_TLS_DYN_DESC);
  ASSERT_TRUE(loaded.has_value()) << str(loader_->state()->last_error());
  EXPECT_FALSE(loader_->state()->object(*loaded).tls_static);
  EXPECT_EQ(run(tp, {"tls_dyn_live", "tls_dyn_get", "tls_dyn_bump", "tls_dyn_live", "tls_dyn_big_sum"}),
            (std::vector<int>{72, 11, 12, 72, 0}));
  const std::uintptr_t other = new_thread();
  ASSERT_NE(other, 0U);
  EXPECT_EQ(run(other, {"tls_dyn_get"}), std::vector<int>{11});
}
#endif

TEST_F(Tls, StaticTlsObjectsLoadedOnceThreadsExistTakeTheSurplus) {
  const std::uintptr_t before = new_thread();
  ASSERT_NE(before, 0U);
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_TLS_LIB); // initial-exec: DF_STATIC_TLS
  ASSERT_TRUE(loaded.has_value()) << str(loader_->state()->last_error());
  EXPECT_TRUE(loader_->state()->object(*loaded).tls_static);
  const std::uintptr_t after = new_thread();
  ASSERT_NE(after, 0U);
  // Initial-exec and __tls_get_addr accesses reach the same, initialized, block in either thread.
  EXPECT_EQ(run(before, {"tls_get_ie", "tls_bump_ie", "tls_get_counter", "tls_bump_counter", "tls_zero_sum",
                         "tls_get_ie", "tls_get_counter"}),
            (std::vector<int>{7, 8, 5, 6, 0, 8, 6}));
  EXPECT_EQ(run(after, {"tls_get_ie", "tls_get_counter", "tls_zero_sum"}), (std::vector<int>{7, 5, 0}));
}

TEST_F(Tls, StaticTlsObjectsCannotBeLoadedOnceTheSurplusIsUsedUp) {
  make_loader(0);
  ASSERT_NE(new_thread(), 0U);
  auto loaded = loader_->try_load(MICROLINKER_FIXTURE_TLS_LIB);
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error(), reloco::error::resource_exhausted);
  EXPECT_NE(str(loader_->state()->last_error())
                .find("needs static TLS, but threads already exist and the surplus has no room"),
            std::string::npos)
      << str(loader_->state()->last_error());
  EXPECT_EQ(loader_->object_count(), 0U);
}

} // namespace
