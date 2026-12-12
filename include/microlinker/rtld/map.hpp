// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file map.hpp
 * @brief Mapping a shared object's `PT_LOAD` segments through the OS backend.
 *
 * `try_map_image<Tag>` reserves one range for the whole image, then for each `PT_LOAD` segment:
 *
 * - maps its file pages straight from the file when the backend can (`can_map_file`), otherwise reads them into
 *   the reservation (README design point 3: map rather than copy where possible);
 * - zeroes the `.bss` part of the last file page;
 * - leaves the remaining `.bss` pages as the reservation's anonymous zero pages, with the segment's protection.
 *
 * Gaps between segments stay inaccessible. The result records each segment's range and writability, so every
 * later access through `unsafe_image_view` is checked against it.
 *
 * Only position-independent images (`ET_DYN`) built for the host architecture are mapped. Fixed-address
 * executables are mapped by the kernel and adopted instead (`can_query_preloaded_images`). Segments that share
 * a page at run time (images linked for a smaller page size) are refused with `error::unsupported_operation`.
 */

#include <microlinker/arch/host.hpp>
#include <microlinker/config.hpp>
#include <microlinker/elf/constants.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/elf_file.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/rtld/memory.hpp>

#include <reloco/allocator.hpp>
#include <reloco/convert.hpp>
#include <reloco/endian.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/sso_vector.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>
#include <cstdint>
#include <utility>

namespace microlinker::rtld {

/** @brief `PT_LOAD` segments kept inline in a `mapped_image`; linkers emit two to five, more spill to the heap. */
inline constexpr std::size_t inline_load_segments = 5;

/** @brief A mapped image: where it is and what the loader needs from its program headers. */
struct mapped_image {
  explicit mapped_image(reloco::allocator_ref alloc) noexcept : segments(alloc) {}

  os::address_range reservation{};
  std::uint64_t vaddr_base = 0; ///< Link-time address of `reservation.base`.
  std::uint64_t load_bias = 0;  ///< Run-time address = link-time address + load bias (modulo 2^N).
  std::uint64_t entry = 0;      ///< Link-time entry point (`e_entry`).
  std::uint64_t phdr = 0;       ///< Link-time address of the program headers, 0 if they are not loaded.
  std::size_t phnum = 0;
  elf::table_range dynamic{};   ///< `PT_DYNAMIC`.
  elf::table_range relro{};     ///< `PT_GNU_RELRO`.
  elf::program_header tls{};    ///< `PT_TLS`, `type == pt_null` if absent.
  /// `PT_GNU_STACK` flags. Without the header the stack is taken as non-executable: every supported linker emits it.
  std::uint32_t stack_flags = elf::pf_r | elf::pf_w;
  reloco::sso_vector<elf::segment_access, inline_load_segments> segments;

  /** @brief Run-time address of link-time address `vaddr`. */
  [[nodiscard]] std::uint64_t runtime(std::uint64_t vaddr) const noexcept { return vaddr + load_bias; }
};

/**
 * @brief A view of `image`'s memory, checked against its segments.
 *
 * Unsafe tier: `image` must still be mapped in this address space (it converts the reservation's integer
 * address into a pointer). Call inside `RELOCO_BEGIN_UNSAFE_BUFFER_USAGE` / `RELOCO_END_UNSAFE_BUFFER_USAGE`.
 */
[[nodiscard]] RELOCO_UNSAFE_BUFFER_USAGE inline elf::image_view
unsafe_image_view(const mapped_image &image RELOCO_LIFETIMEBOUND) noexcept {
  const reloco::span<std::byte> memory = unsafe_bytes(image.reservation);
  const reloco::span<const elf::segment_access> segments(image.segments);
  return elf::image_view(memory, image.vaddr_base, arch::host_traits::file_class, reloco::native_byte_order,
                         segments);
}

namespace detail {

[[nodiscard]] constexpr os::memory_protection protection_of(std::uint32_t flags) noexcept {
  return os::memory_protection{
      .read = (flags & elf::pf_r) != 0U, .write = (flags & elf::pf_w) != 0U, .execute = (flags & elf::pf_x) != 0U};
}

RELOCO_SAFE_MATH [[nodiscard]] inline reloco::result<std::uint64_t> try_page_up(std::uint64_t value,
                                                                               std::uint64_t page) noexcept {
  const std::uint64_t mask = RELOCO_TRY(reloco::checked_sub(page, std::uint64_t{1}));
  const std::uint64_t bumped = RELOCO_TRY(reloco::checked_add(value, mask));
  return bumped & ~mask;
}

[[nodiscard]] inline std::uint64_t page_down(std::uint64_t value, std::uint64_t page) noexcept {
  return value & ~(page - 1U);
}

/// Image layout gathered from the program headers before anything is mapped.
struct layout {
  std::uint64_t low = ~std::uint64_t{0};
  std::uint64_t high = 0;
  std::uint64_t alignment = 0;
  std::size_t loads = 0;
};

/// Releases a reservation unless the mapping succeeded.
template <typename Tag> class reservation_guard {
public:
  using traits = os::os_backend_traits<Tag>;

  reservation_guard(reloco::value_ref<typename traits::context_type> ctx RELOCO_LIFETIMEBOUND,
                    os::address_range range) noexcept
      : ctx_(ctx), range_(range) {}
  reservation_guard(const reservation_guard &) = delete;
  reservation_guard(reservation_guard &&) = delete;
  reservation_guard &operator=(const reservation_guard &) = delete;
  reservation_guard &operator=(reservation_guard &&) = delete;
  ~reservation_guard() {
    if (!committed_) {
      traits::release(ctx_, range_);
    }
  }

  void commit() noexcept { committed_ = true; }

private:
  reloco::value_ref<typename traits::context_type> ctx_;
  os::address_range range_{};
  bool committed_ = false;
};

/// Reads `out.size()` bytes of `file` at `offset`, looping over short reads.
template <typename Tag>
[[nodiscard]] reloco::result<void> try_read_exact(reloco::value_ref<typename os::os_backend_traits<Tag>::context_type> ctx,
                                                  typename os::os_backend_traits<Tag>::file_type file,
                                                  std::uint64_t offset, reloco::span<std::byte> out) noexcept {
  std::size_t done = 0;
  while (done < out.size()) {
    const reloco::span<std::byte> rest = RELOCO_TRY(out.try_subspan(done));
    const std::uint64_t at = RELOCO_TRY(reloco::checked_add(offset, std::uint64_t{done}));
    const std::size_t count = RELOCO_TRY(os::os_backend_traits<Tag>::try_read(ctx, file, at, rest));
    if (count == 0U) {
      return reloco::unexpected(reloco::error::io_error); // the file is shorter than its headers claim
    }
    done = RELOCO_TRY(reloco::checked_add(done, count));
  }
  return {};
}

[[nodiscard]] inline reloco::result<layout> try_layout(const elf::elf_file &file, std::uint64_t page) noexcept {
  layout result{.alignment = page};
  std::uint64_t previous_end = 0;
  for (std::size_t index = 0; index < file.program_header_count(); ++index) {
    const elf::program_header phdr = file.program_header_at(index);
    if (phdr.type != elf::pt_load || phdr.memsz == 0U) {
      continue;
    }
    const std::uint64_t start = page_down(phdr.vaddr, page);
    const std::uint64_t end_vaddr = RELOCO_TRY(reloco::checked_add(phdr.vaddr, phdr.memsz));
    const std::uint64_t end = RELOCO_TRY(try_page_up(end_vaddr, page));
    if (result.loads != 0U && start < previous_end) {
      return reloco::unexpected(reloco::error::unsupported_operation); // two segments share a run-time page
    }
    previous_end = end;
    result.low = start < result.low ? start : result.low;
    result.high = end > result.high ? end : result.high;
    result.alignment = phdr.align > result.alignment ? phdr.align : result.alignment;
    result.loads = RELOCO_TRY(reloco::checked_add(result.loads, std::size_t{1}));
  }
  if (result.loads == 0U) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  return result;
}

} // namespace detail

/**
 * @brief Maps `file` (already opened through the backend, headers parsed into `elf`) into a fresh reservation.
 *
 * `alloc` (normally the `loader_heap`) holds the segment list once it outgrows its inline storage.
 * @return The mapped image, or the backend's error, or `error::unsupported_operation` (not `ET_DYN`, wrong
 *         architecture or byte order, segments sharing a page), `error::invalid_argument` (no loadable
 *         segment), `error::allocation_failed` (segment list), `error::io_error` (file too
 *         short). Nothing stays mapped on failure.
 */
template <typename Tag>
  requires os::os_backend<Tag>
[[nodiscard]] reloco::result<mapped_image>
try_map_image(reloco::value_ref<typename os::os_backend_traits<Tag>::context_type> ctx,
              typename os::os_backend_traits<Tag>::file_type file, const elf::elf_file &elf RELOCO_COPIES,
              reloco::allocator_ref alloc) noexcept {
  using traits = os::os_backend_traits<Tag>;
  const elf::file_header header = elf.header();
  if (header.type != elf::et_dyn || !arch::matches<arch::host_arch>(elf) || elf.order() != reloco::native_byte_order) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }

  const std::uint64_t page = traits::page_size(reloco::value_ref<const typename traits::context_type>(*ctx));
  const detail::layout layout = RELOCO_TRY(detail::try_layout(elf, page));
  const std::size_t total = RELOCO_TRY(reloco::try_from<std::size_t>(layout.high - layout.low));
  const std::size_t alignment = RELOCO_TRY(reloco::try_from<std::size_t>(layout.alignment));
  const os::address_range reservation = RELOCO_TRY(traits::try_reserve(ctx, total, alignment));
  detail::reservation_guard<Tag> guard(ctx, reservation);

  mapped_image image(alloc);
  RELOCO_RETURN_IF_ERROR(image.segments.try_reserve(layout.loads));
  image.reservation = reservation;
  image.vaddr_base = layout.low;
  image.load_bias = std::uint64_t{reservation.base} - layout.low; // modular: the image may move down
  image.entry = header.entry;

  for (std::size_t index = 0; index < elf.program_header_count(); ++index) {
    const elf::program_header phdr = elf.program_header_at(index);
    switch (phdr.type) {
    case elf::pt_dynamic:
      image.dynamic = elf::table_range{.vaddr = phdr.vaddr, .size = phdr.memsz};
      continue;
    case elf::pt_gnu_relro:
      image.relro = elf::table_range{.vaddr = phdr.vaddr, .size = phdr.memsz};
      continue;
    case elf::pt_tls:
      image.tls = phdr;
      continue;
    case elf::pt_gnu_stack:
      image.stack_flags = phdr.flags;
      continue;
    case elf::pt_phdr:
      image.phdr = phdr.vaddr;
      image.phnum = elf.program_header_count();
      continue;
    case elf::pt_load:
      break;
    default:
      continue;
    }
    if (phdr.memsz == 0U) {
      continue;
    }

    const os::memory_protection protection = detail::protection_of(phdr.flags);
    const std::uint64_t start = detail::page_down(phdr.vaddr, page);
    const std::uint64_t file_end = RELOCO_TRY(reloco::checked_add(phdr.vaddr, phdr.filesz));
    const std::uint64_t memory_end = RELOCO_TRY(reloco::checked_add(phdr.vaddr, phdr.memsz));
    const std::uint64_t file_pages_end = RELOCO_TRY(detail::try_page_up(file_end, page));
    const std::uint64_t memory_pages_end = RELOCO_TRY(detail::try_page_up(memory_end, page));
    const std::uintptr_t base = reservation.base + static_cast<std::uintptr_t>(start - layout.low);
    // Bytes of the last file page past p_filesz that belong to .bss and must read as zero.
    const bool zero_tail = phdr.filesz != 0U && phdr.memsz > phdr.filesz && file_end != file_pages_end;
    const os::memory_protection writable{.read = true, .write = true, .execute = protection.execute};

    if (phdr.filesz != 0U) {
      const os::address_range file_pages{.base = base,
                                         .size = RELOCO_TRY(reloco::try_from<std::size_t>(file_pages_end - start))};
      bool copied = true;
      if constexpr (os::can_map_file<Tag>) {
        const std::uint64_t offset = detail::page_down(phdr.offset, page);
        RELOCO_RETURN_IF_ERROR(traits::try_map_file(ctx, file, offset, file_pages, zero_tail ? writable : protection));
        copied = false;
      } else {
        RELOCO_RETURN_IF_ERROR(traits::try_protect(ctx, file_pages, writable));
      }
      // The file pages were just mapped (or made writable) above, inside this image's own reservation.
      RELOCO_BEGIN_UNSAFE_BUFFER_USAGE
      const reloco::span<std::byte> pages = unsafe_bytes(file_pages);
      RELOCO_END_UNSAFE_BUFFER_USAGE
      const std::size_t in_page = RELOCO_TRY(reloco::try_from<std::size_t>(phdr.vaddr - start));
      const std::size_t file_size = RELOCO_TRY(reloco::try_from<std::size_t>(phdr.filesz));
      if (copied) {
        const reloco::span<std::byte> target = RELOCO_TRY(pages.try_subspan(in_page, file_size));
        RELOCO_RETURN_IF_ERROR(detail::try_read_exact<Tag>(ctx, file, phdr.offset, target));
      }
      if (zero_tail) {
        const std::size_t tail_start = RELOCO_TRY(reloco::checked_add(in_page, file_size));
        const reloco::span<std::byte> tail = RELOCO_TRY(pages.try_subspan(tail_start));
        for (std::byte &b : tail) {
          b = std::byte{0};
        }
      }
      if (copied || zero_tail) {
        RELOCO_RETURN_IF_ERROR(traits::try_protect(ctx, file_pages, protection));
      }
    }

    const std::uint64_t anonymous_start = phdr.filesz != 0U ? file_pages_end : start;
    if (memory_pages_end > anonymous_start) {
      const os::address_range bss{
          .base = reservation.base + static_cast<std::uintptr_t>(anonymous_start - layout.low),
          .size = RELOCO_TRY(reloco::try_from<std::size_t>(memory_pages_end - anonymous_start))};
      RELOCO_RETURN_IF_ERROR(traits::try_protect(ctx, bss, protection));
    }

    RELOCO_RETURN_IF_ERROR(image.segments.try_push_back(
        elf::segment_access{.vaddr = phdr.vaddr, .size = phdr.memsz, .writable = protection.write}));
  }

  guard.commit();
  return reloco::result<mapped_image>(std::move(image));
}

/**
 * @brief Makes `image`'s `PT_GNU_RELRO` pages read-only, in memory and in its segment list (so `image_view` refuses
 *        writes there too). Call once the image is relocated.
 *
 * As in glibc, the start is rounded down and the end rounded down to whole pages: the partial page at the end is
 * shared with ordinary data and stays writable. `try_layout` guarantees no other segment shares those pages.
 * Nothing changes if any step fails.
 */
template <typename Tag>
  requires os::os_backend<Tag>
[[nodiscard]] reloco::result<void> try_protect_relro(
    reloco::value_ref<typename os::os_backend_traits<Tag>::context_type> ctx, mapped_image &image) noexcept {
  using traits = os::os_backend_traits<Tag>;
  if (image.relro.size == 0U) {
    return {};
  }
  const std::uint64_t page = traits::page_size(reloco::value_ref<const typename traits::context_type>(*ctx));
  const std::uint64_t relro_end = RELOCO_TRY(reloco::checked_add(image.relro.vaddr, image.relro.size));
  const std::uint64_t start = detail::page_down(image.relro.vaddr, page);
  const std::uint64_t end = detail::page_down(relro_end, page);
  if (end <= start) {
    return {}; // less than a page: nothing can be protected without also protecting ordinary data
  }

  // The writable segment holding the region; it is split into up to three entries below.
  std::size_t holder = image.segments.size();
  for (std::size_t index = 0; index < image.segments.size(); ++index) {
    const elf::segment_access &segment = image.segments[index];
    const std::uint64_t segment_end = RELOCO_TRY(reloco::checked_add(segment.vaddr, segment.size));
    if (segment.writable && image.relro.vaddr >= segment.vaddr && image.relro.vaddr < segment_end) {
      holder = index;
      break;
    }
  }
  if (holder == image.segments.size()) {
    return reloco::unexpected(reloco::error::invalid_argument); // PT_GNU_RELRO outside every writable segment
  }
  RELOCO_RETURN_IF_ERROR(image.segments.try_reserve(image.segments.size() + 2U));

  const std::uint64_t runtime_start = image.runtime(start);
  const std::uintptr_t base = RELOCO_TRY(reloco::try_from<std::uintptr_t>(runtime_start));
  const std::size_t length = RELOCO_TRY(reloco::try_from<std::size_t>(end - start));
  RELOCO_RETURN_IF_ERROR(traits::try_protect(ctx, os::address_range{.base = base, .size = length},
                                             os::memory_protection{.read = true}));

  // Capacity is reserved, so nothing below can fail.
  const elf::segment_access segment = image.segments[holder];
  const std::uint64_t segment_end = segment.vaddr + segment.size;
  const std::uint64_t window_start = start > segment.vaddr ? start : segment.vaddr;
  const std::uint64_t window_end = end < segment_end ? end : segment_end;
  image.segments[holder] =
      elf::segment_access{.vaddr = window_start, .size = window_end - window_start, .writable = false};
  if (window_start > segment.vaddr) {
    static_cast<void>(image.segments.try_push_back(
        elf::segment_access{.vaddr = segment.vaddr, .size = window_start - segment.vaddr, .writable = true}));
  }
  if (window_end < segment_end) {
    static_cast<void>(image.segments.try_push_back(
        elf::segment_access{.vaddr = window_end, .size = segment_end - window_end, .writable = true}));
  }
  return {};
}

/** @brief Unmaps an image mapped by `try_map_image`. */
template <typename Tag>
  requires os::os_backend<Tag>
void unmap_image(reloco::value_ref<typename os::os_backend_traits<Tag>::context_type> ctx,
                 const mapped_image &image RELOCO_COPIES) noexcept {
  os::os_backend_traits<Tag>::release(ctx, image.reservation);
}

} // namespace microlinker::rtld
