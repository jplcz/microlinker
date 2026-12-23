// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// A minimal in-memory backend: no POSIX, no files, just a capture buffer for debug_write. It doubles as a check
// that the backend contract can be implemented without any C library facility.

#include <microlinker/log.hpp>
#include <microlinker/os/backend.hpp>

#include <microfmt/microfmt.hpp>

#include <reloco/error.hpp>
#include <reloco/guarded_mutex.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace {

struct capture_backend_tag {};

} // namespace

template <> struct microlinker::os::os_backend_traits<capture_backend_tag> {
  struct context_type {
    reloco::guarded_mutex<microfmt::buffer_sink<1024>> output;
    mutable std::atomic<int> terminated_with{-1};
  };
  struct file_type {
    std::uint32_t id = 0;
  };

  static std::size_t page_size(reloco::value_ref<const context_type>) noexcept { return 4096; }
  static reloco::result<address_range> try_allocate(reloco::value_ref<const context_type>, std::size_t, std::size_t,
                                                    memory_protection, reloco::string_view) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  static void release(reloco::value_ref<const context_type>, address_range) noexcept {}
  static reloco::result<address_range> try_reserve(reloco::value_ref<const context_type>, std::size_t,
                                                   std::size_t) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  static reloco::result<void> try_allocate_at(reloco::value_ref<const context_type>, address_range, memory_protection,
                                              reloco::string_view) noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  static void unreserve(reloco::value_ref<const context_type>, address_range) noexcept {}
  static reloco::result<file_type> try_open(reloco::value_ref<const context_type>, reloco::string_view) noexcept {
    return reloco::unexpected(reloco::error::not_found);
  }
  static reloco::result<std::uint64_t> try_file_size(reloco::value_ref<const context_type>, file_type) noexcept {
    return reloco::unexpected(reloco::error::bad_file_descriptor);
  }
  static reloco::result<std::size_t> try_read(reloco::value_ref<const context_type>, file_type, std::uint64_t,
                                              reloco::span<std::byte>) noexcept {
    return reloco::unexpected(reloco::error::bad_file_descriptor);
  }
  static void close(reloco::value_ref<const context_type>, file_type) noexcept {}
  static reloco::result<void> try_set_thread_pointer(reloco::value_ref<const context_type>, unsigned long) noexcept {
    return {};
  }
  static void debug_write(reloco::value_ref<const context_type> ctx, reloco::string_view text) noexcept {
    auto output = ctx->output.lock();
    output->as_sink().write(text);
  }
  static void terminate(reloco::value_ref<const context_type> ctx, int status) noexcept {
    ctx->terminated_with.store(status);
  }
  static void wait(reloco::value_ref<const context_type>, const wait_word &, std::uint32_t) noexcept {}
  static void wake_one(reloco::value_ref<const context_type>, const wait_word &) noexcept {}
  static void wake_all(reloco::value_ref<const context_type>, const wait_word &) noexcept {}
  static unsigned long current_thread(reloco::value_ref<const context_type>) noexcept { return 1; }
};

namespace {

using capture = microlinker::os::os_backend_traits<capture_backend_tag>;
static_assert(microlinker::os::os_backend<capture_backend_tag>);
static_assert(!microlinker::os::can_map_file<capture_backend_tag>);

TEST(Log, FormatsWithMicrofmtAndWritesThroughBackend) {
  capture::context_type context;
  microlinker::log::logger<capture_backend_tag> log{reloco::value_ref(context)};
  log.info("loaded {} at {:#x}", "libc.so", 0x1000U);
  EXPECT_EQ(context.output.lock()->view(), reloco::string_view("microlinker: info: loaded libc.so at 0x1000\n"));
}

TEST(Log, DropsMessagesBelowThreshold) {
  capture::context_type context;
  microlinker::log::logger<capture_backend_tag> log{reloco::value_ref(context), microlinker::log::level::warn};
  log.info("hidden");
  log.debug("hidden");
  log.error("shown {}", 1);
  EXPECT_EQ(context.output.lock()->view(), reloco::string_view("microlinker: error: shown 1\n"));

  log.set_threshold(microlinker::log::level::off);
  log.error("hidden");
  EXPECT_EQ(context.output.lock()->view(), reloco::string_view("microlinker: error: shown 1\n"));
}

} // namespace
