// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file lock.hpp
 * @brief The loader lock: recursive, signal-safe and fork-aware, built on the backend's wait/wake.
 *
 * Every change to the loader's state (loading, relocating, running initializers, unloading, growing the static
 * TLS bookkeeping) happens under one `loader_lock`. It is:
 *
 * - **Recursive**: an initializer may call `dlopen`, which takes the lock again on the same thread.
 * - **Signal-safe**: the outermost acquisition blocks asynchronous signals through the backend
 *   (`can_mask_signals`) and the outermost release restores them, so a signal handler never runs on a thread that
 *   holds the lock half-way through a change. Readers that must work from signal handlers (lazy binding, symbol
 *   lookup, `dl_iterate_phdr`) do not take this lock at all: they walk lists that writers publish with release
 *   stores and never modify in place.
 * - **Fork-aware**: the porting layer calls `fork_prepare()` before `fork`, then `fork_parent()` in the parent and
 *   `fork_child()` in the child. The lock is held across the fork, so the child never inherits a half-updated
 *   loader state, and `fork_child()` reinitializes the lock for the child's single thread, whose identity is
 *   different from the forking thread's.
 *
 * The lock itself is a three-state futex mutex (unlocked, locked, locked with waiters) on a `wait_word`; the
 * backend only blocks and wakes (README design point 1). It satisfies reloco's `lock()` / `unlock()` /
 * `try_lock()` surface.
 */

#include <microlinker/config.hpp>
#include <microlinker/os/backend.hpp>

#include <reloco/detail/assert.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/send_sync.hpp>
#include <reloco/value_ref.hpp>

#include <atomic>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace microlinker::rtld {

namespace detail {

/// Placeholder for the saved signal mask when the backend cannot mask signals.
struct no_signal_mask {};

template <typename Tag> struct saved_signals {
  using type = no_signal_mask;
};

template <typename Tag>
  requires os::can_mask_signals<Tag>
struct saved_signals<Tag> {
  using type = typename os::os_backend_traits<Tag>::signal_mask_type;
};

} // namespace detail

/**
 * @brief The recursive, signal-masking, fork-aware loader lock. Shared (`const`) like Rust's lock types: every
 *        operation goes through `&self`, the owner-only bookkeeping through owner-only cells.
 */
template <typename Tag>
  requires os::os_backend<Tag>
class RELOCO_POINTER RELOCO_CAPABILITY("mutex") loader_lock {
public:
  using traits = os::os_backend_traits<Tag>;
  using context_type = typename traits::context_type;

  explicit loader_lock(reloco::value_ref<const context_type> ctx RELOCO_LIFETIMEBOUND) noexcept : ctx_(ctx) {}
  loader_lock(const loader_lock &) = delete;
  loader_lock(loader_lock &&) = delete;
  loader_lock &operator=(const loader_lock &) = delete;
  loader_lock &operator=(loader_lock &&) = delete;
  ~loader_lock() = default;

  void lock() const noexcept RELOCO_ACQUIRE() {
    const unsigned long self = current_thread();
    if (owner_.load(std::memory_order_relaxed) == self) {
      ++depth_; // only the owner reads or writes depth_
      return;
    }
    const saved_type saved = block_signals();
    std::uint32_t observed = unlocked;
    if (!state_.compare_exchange_strong(observed, locked, std::memory_order_acquire, std::memory_order_relaxed)) {
      if (observed != contended) {
        observed = state_.exchange(contended, std::memory_order_acquire);
      }
      while (observed != unlocked) {
        traits::wait(ctx_, state_, contended);
        observed = state_.exchange(contended, std::memory_order_acquire);
      }
    }
    enter(self, saved);
  }

  [[nodiscard]] bool try_lock() const noexcept RELOCO_TRY_ACQUIRE(true) {
    const unsigned long self = current_thread();
    if (owner_.load(std::memory_order_relaxed) == self) {
      ++depth_;
      return true;
    }
    const saved_type saved = block_signals();
    std::uint32_t observed = unlocked;
    if (!state_.compare_exchange_strong(observed, locked, std::memory_order_acquire, std::memory_order_relaxed)) {
      restore_signals(saved);
      return false;
    }
    enter(self, saved);
    return true;
  }

  void unlock() const noexcept RELOCO_RELEASE() {
    RELOCO_ASSERT(held_by_current_thread(), "loader_lock: unlock() by a thread that does not hold the lock");
    --depth_;
    if (depth_ != 0U) {
      return;
    }
    const saved_type saved = saved_;
    owner_.store(0, std::memory_order_relaxed);
    if (state_.exchange(unlocked, std::memory_order_release) == contended) {
      traits::wake_one(ctx_, state_);
    }
    restore_signals(saved);
  }

  /** @brief Whether the calling thread holds the lock (for assertions). */
  [[nodiscard]] bool held_by_current_thread() const noexcept {
    return owner_.load(std::memory_order_relaxed) == current_thread();
  }

  /** @brief Before `fork`: hold the lock so the child sees a consistent loader state. */
  void fork_prepare() const noexcept RELOCO_ACQUIRE() { lock(); }

  /** @brief In the parent after `fork` (successful or not). */
  void fork_parent() const noexcept RELOCO_RELEASE() { unlock(); }

  /**
   * @brief In the child after `fork`: the lock was held by the forking thread, now the child's only thread, under
   *        a different identity. Reinitializes it unlocked and restores the signal mask saved by `fork_prepare`.
   */
  void fork_child() const noexcept RELOCO_RELEASE() {
    const saved_type saved = saved_;
    depth_ = 0;
    owner_.store(0, std::memory_order_relaxed);
    state_.store(unlocked, std::memory_order_relaxed);
    restore_signals(saved);
  }

private:
  using saved_type = typename detail::saved_signals<Tag>::type;

  static constexpr std::uint32_t unlocked = 0;
  static constexpr std::uint32_t locked = 1;
  static constexpr std::uint32_t contended = 2;

  [[nodiscard]] unsigned long current_thread() const noexcept {
    return traits::current_thread(reloco::value_ref<const context_type>(ctx_));
  }

  [[nodiscard]] saved_type block_signals() const noexcept {
    if constexpr (os::can_mask_signals<Tag>) {
      return traits::block_signals(ctx_);
    } else {
      return saved_type{};
    }
  }

  void restore_signals(saved_type saved) const noexcept {
    if constexpr (os::can_mask_signals<Tag>) {
      traits::restore_signals(ctx_, saved);
    } else {
      static_cast<void>(saved);
    }
  }

  void enter(unsigned long self, saved_type saved) const noexcept {
    owner_.store(self, std::memory_order_relaxed);
    depth_ = 1;
    saved_ = saved;
  }

  reloco::value_ref<const context_type> ctx_;
  mutable os::wait_word state_{unlocked};
  mutable std::atomic<unsigned long> owner_{0};
  /// Recursion depth.
  RELOCO_UNSAFE("owner-only: read and written only by the thread that holds the lock (owner_), as a lock's bookkeeping is")
  mutable std::uint32_t depth_ = 0;
  /// Signal mask from before the outermost acquisition.
  RELOCO_UNSAFE("owner-only: written by the acquiring thread before it publishes itself in owner_, read by the owner")
  mutable saved_type saved_{};
};

} // namespace microlinker::rtld

/// A lock is shared by design: `ctx_` is a reference to the backend context, which `os_backend` requires to be Sync,
/// and the rest is atomics and owner-only bookkeeping.
template <typename Tag>
  requires microlinker::os::os_backend<Tag>
struct RELOCO_UNSAFE("ctx_ only reaches a Sync backend context; the owner-only fields are touched by the lock's "
                     "holder alone") reloco::is_sync<microlinker::rtld::loader_lock<Tag>> : std::true_type {};

namespace microlinker::rtld {

/** @brief Holds a `loader_lock` for a scope. */
template <typename Tag> class RELOCO_POINTER RELOCO_SCOPED_CAPABILITY loader_lock_guard {
public:
  explicit loader_lock_guard(const loader_lock<Tag> &lock RELOCO_LIFETIMEBOUND) noexcept RELOCO_ACQUIRE(lock)
      : lock_(lock) {
    lock_.lock();
  }
  loader_lock_guard(const loader_lock_guard &) = delete;
  loader_lock_guard(loader_lock_guard &&) = delete;
  loader_lock_guard &operator=(const loader_lock_guard &) = delete;
  loader_lock_guard &operator=(loader_lock_guard &&) = delete;
  ~loader_lock_guard() RELOCO_RELEASE() { lock_.unlock(); }

private:
  const loader_lock<Tag> &lock_;
};

/**
 * @brief A value only the holder of a `loader_lock` reaches: Rust's `ReentrantMutex<T>`. The lock is recursive, so
 *        the holder gets shared access (`const T &`), as `ReentrantMutexGuard` derefs to `&T`; mutation goes
 *        through `T`'s own interior mutability (a `reloco::ref_cell`, whose borrow count catches re-entry).
 */
template <typename Tag, typename T>
  requires os::os_backend<Tag>
class RELOCO_OWNER loader_mutex {
public:
  using context_type = typename os::os_backend_traits<Tag>::context_type;

  template <typename... Args>
  explicit loader_mutex(reloco::value_ref<const context_type> ctx RELOCO_LIFETIMEBOUND, Args &&...args) noexcept
      : lock_(ctx), value_(std::forward<Args>(args)...) {}
  loader_mutex(const loader_mutex &) = delete;
  loader_mutex(loader_mutex &&) = delete;
  loader_mutex &operator=(const loader_mutex &) = delete;
  loader_mutex &operator=(loader_mutex &&) = delete;
  ~loader_mutex() = default;

  /** @brief The lock held for a scope, lending the value. */
  class RELOCO_POINTER RELOCO_SCOPED_CAPABILITY guard {
  public:
    explicit guard(const loader_mutex &mutex RELOCO_LIFETIMEBOUND) noexcept RELOCO_ACQUIRE(mutex.lock_)
        : held_(mutex.lock_), value_(mutex.value_) {}
    guard(const guard &) = delete;
    guard(guard &&) = delete;
    guard &operator=(const guard &) = delete;
    guard &operator=(guard &&) = delete;
    ~guard() RELOCO_RELEASE() = default;

    [[nodiscard]] const T &operator*() const & noexcept RELOCO_LIFETIMEBOUND { return value_; }
    [[nodiscard]] const T *operator->() const & noexcept RELOCO_LIFETIMEBOUND { return &value_; }

  private:
    loader_lock_guard<Tag> held_;
    const T &value_;
  };

  /** @brief Whether the calling thread holds the lock. */
  [[nodiscard]] bool held_by_current_thread() const noexcept { return lock_.held_by_current_thread(); }

  /** @brief The lock itself, for the fork hooks, which hold it across `fork`. */
  [[nodiscard]] const loader_lock<Tag> &raw_lock() const & noexcept RELOCO_LIFETIMEBOUND { return lock_; }

  /**
   * @brief The value without the lock, for readers whose own protocol (a `lookup_gate`) keeps them clear of what
   *        the holder writes: Rust's `data_ptr()`. Unsafe: nothing but that protocol keeps the holder's writes away.
   */
  RELOCO_UNSAFE("callers keep clear of what the lock holder writes, by a protocol of their own such as a lookup_gate")
  [[nodiscard]] const T &unlocked_value() const & noexcept RELOCO_LIFETIMEBOUND { return value_; }

private:
  loader_lock<Tag> lock_;
  T value_;
};

} // namespace microlinker::rtld

/// Rust's `ReentrantLock<T>`: its guard, held by one thread at a time, is the only way to the T.
template <typename Tag, typename T>
  requires microlinker::os::os_backend<Tag>
struct RELOCO_UNSAFE("a T that may move to another thread may be reached by the lock's holders in turn")
    reloco::is_sync<microlinker::rtld::loader_mutex<Tag, T>> : reloco::is_send<T> {};

namespace microlinker::rtld {

template <typename Tag>
  requires os::os_backend<Tag>
class loader_state;
template <typename Tag> class lookup_write_guard;

/**
 * @brief Lets readers that must not take the loader lock (lazy binding) walk the lookup structures, while writers,
 *        which hold the loader lock, change them.
 *
 * A writer brackets each change of reader-visible state with a `lookup_write_guard`: it waits until no reader is
 * inside, and readers arriving meanwhile wait for it to finish. The windows are short and run no user code, so a
 * reader never waits for anything that could wait for it in turn: an initializer that joins a thread which is binding
 * a function lazily cannot deadlock, as it would with the loader lock. Writers nest; only the lock holder writes,
 * because a window needs the `lookup_writer`, which the lock guards. A reader on the thread that holds the loader
 * lock must not use the gate: it already excludes writers.
 *
 * Readers and the writer meet Dekker-style through sequentially consistent operations: a reader announces itself,
 * then checks for a writer; the writer announces itself, then checks for readers. Shared (`const`) like a lock.
 */
template <typename Tag>
  requires os::os_backend<Tag>
class RELOCO_POINTER lookup_gate {
public:
  using traits = os::os_backend_traits<Tag>;
  using context_type = typename traits::context_type;

  explicit lookup_gate(reloco::value_ref<const context_type> ctx RELOCO_LIFETIMEBOUND) noexcept : ctx_(ctx) {}
  lookup_gate(const lookup_gate &) = delete;
  lookup_gate(lookup_gate &&) = delete;
  lookup_gate &operator=(const lookup_gate &) = delete;
  lookup_gate &operator=(lookup_gate &&) = delete;
  ~lookup_gate() = default;

  void enter_read() const noexcept {
    for (;;) {
      readers_.fetch_add(1, std::memory_order_seq_cst);
      if (writing_.load(std::memory_order_seq_cst) == 0U) {
        return;
      }
      leave(); // step back so the writer can proceed, then wait for it to finish
      traits::wait(ctx_, writing_, 1U);
    }
  }

  void exit_read() const noexcept { leave(); }

private:
  friend class lookup_write_guard<Tag>; // needs a lookup_writer, so it runs under the loader lock

  void begin_write() const noexcept {
    if (depth_++ != 0U) {
      return;
    }
    writing_.store(1U, std::memory_order_seq_cst);
    for (std::uint32_t inside = readers_.load(std::memory_order_seq_cst); inside != 0U;
         inside = readers_.load(std::memory_order_seq_cst)) {
      traits::wait(ctx_, readers_, inside);
    }
  }

  void end_write() const noexcept {
    RELOCO_ASSERT(depth_ != 0U, "lookup_gate: end_write without begin_write");
    if (--depth_ != 0U) {
      return;
    }
    writing_.store(0U, std::memory_order_seq_cst);
    traits::wake_all(ctx_, writing_);
  }

  void leave() const noexcept {
    if (readers_.fetch_sub(1, std::memory_order_seq_cst) == 1U && writing_.load(std::memory_order_seq_cst) != 0U) {
      traits::wake_all(ctx_, readers_); // the last reader out lets the writer in
    }
  }

  reloco::value_ref<const context_type> ctx_;
  mutable os::wait_word readers_{0};
  mutable os::wait_word writing_{0};
  /// Nesting of the writer's windows.
  RELOCO_UNSAFE("loader-lock holder only: a write window needs the lookup_writer, which the loader lock guards")
  mutable std::uint32_t depth_ = 0;
};

} // namespace microlinker::rtld

/// A lock too: `ctx_` is a reference to the backend context, which `os_backend` requires to be Sync, and the rest is
/// atomics and the writers' nesting depth.
template <typename Tag>
  requires microlinker::os::os_backend<Tag>
struct RELOCO_UNSAFE("ctx_ only reaches a Sync backend context; depth_ is touched by the loader lock's holder alone")
    reloco::is_sync<microlinker::rtld::lookup_gate<Tag>> : std::true_type {};

namespace microlinker::rtld {

/**
 * @brief The right to open write windows of a `lookup_gate`. It belongs in what the loader lock guards (the
 *        `loader_state`), so whoever reaches it holds the lock. It can be neither copied nor moved out of there.
 */
template <typename Tag> class RELOCO_POINTER lookup_writer {
public:
  lookup_writer(const lookup_writer &) = delete;
  lookup_writer(lookup_writer &&) = delete;
  lookup_writer &operator=(const lookup_writer &) = delete;
  lookup_writer &operator=(lookup_writer &&) = delete;
  ~lookup_writer() = default;

private:
  friend class lookup_write_guard<Tag>;
  friend class loader_state<Tag>; // the only one that makes a writer, for its own gate
  explicit lookup_writer(const lookup_gate<Tag> &gate RELOCO_LIFETIMEBOUND) noexcept : gate_(gate) {}
  const lookup_gate<Tag> &gate_;
};

/** @brief A writer's window of a `lookup_gate` for a scope. Windows nest. */
template <typename Tag> class RELOCO_POINTER lookup_write_guard {
public:
  explicit lookup_write_guard(const lookup_writer<Tag> &writer) noexcept : gate_(writer.gate_) { gate_.begin_write(); }
  lookup_write_guard(const lookup_write_guard &) = delete;
  lookup_write_guard(lookup_write_guard &&) = delete;
  lookup_write_guard &operator=(const lookup_write_guard &) = delete;
  lookup_write_guard &operator=(lookup_write_guard &&) = delete;
  ~lookup_write_guard() { gate_.end_write(); }

private:
  const lookup_gate<Tag> &gate_;
};

/** @brief A reader's visit through a `lookup_gate` for a scope (a reader without the loader lock). */
template <typename Tag> class RELOCO_POINTER lookup_read_guard {
public:
  explicit lookup_read_guard(const lookup_gate<Tag> &gate RELOCO_LIFETIMEBOUND) noexcept : gate_(gate) {
    gate_.enter_read();
  }
  lookup_read_guard(const lookup_read_guard &) = delete;
  lookup_read_guard(lookup_read_guard &&) = delete;
  lookup_read_guard &operator=(const lookup_read_guard &) = delete;
  lookup_read_guard &operator=(lookup_read_guard &&) = delete;
  ~lookup_read_guard() { gate_.exit_read(); }

private:
  const lookup_gate<Tag> &gate_;
};

} // namespace microlinker::rtld
