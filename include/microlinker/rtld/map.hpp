// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file map.hpp
 * @brief Mapping a shared object's `PT_LOAD` segments through the OS backend.
 *
 * `try_map_image<Tag>` reserves one range for the whole image, then places each `PT_LOAD` segment in it at its
 * exact address (the only thing done with a reservation; see backend.hpp):
 *
 * - its file pages are mapped straight from the file when the backend can (`can_map_file`), otherwise allocated
 *   (`try_allocate_at`) and read into (README design point 3: map rather than copy where possible);
 * - the `.bss` part of the last file page is zeroed;
 * - the remaining `.bss` pages are allocated zeroed (`try_allocate_at`), with the segment's access.
 *
 * Pages the loader writes before use (copied pages, a zeroed tail) are created readable and writable but not
 * executable, then given the segment's access (`can_change_protection`); every other page is created with its
 * final access. Gaps between segments stay unallocated. The result records each segment's range and writability, so every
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
#include <microlinker/elf/note.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/rtld/memory.hpp>

#include <microfmt/microfmt.hpp>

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

/**
 * @brief The address range one image owns (Rust's `MmapMut`): a reservation the loader made, or the pages the
 *        kernel mapped for an adopted image.
 *
 * Its operations act only on whole pages inside it, so they are safe: no safe reference reaches into the pages
 * (`unsafe_image_view` is unsafe), and nothing else owns them. Making one for any other range is not safe
 * (`adopt`). Move-only; it has no backend to release itself with, so it is released by `release` (forgetting one
 * only leaks address space, as `mem::forget` does).
 */
class image_pages {
public:
  image_pages() noexcept = default;
  image_pages(const image_pages &) = delete;
  image_pages &operator=(const image_pages &) = delete;
  image_pages(image_pages &&other) noexcept
      : range_(std::exchange(other.range_, os::address_range{})), adopted_(other.adopted_) {}
  image_pages &operator=(image_pages &&other) noexcept {
    range_ = std::exchange(other.range_, os::address_range{});
    adopted_ = other.adopted_;
    return *this;
  }
  ~image_pages() = default;

  /** @brief A fresh reservation of `size` bytes aligned to `alignment`: nothing accessible yet (`try_reserve`). */
  template <typename Tag>
    requires os::os_backend<Tag>
  [[nodiscard]] static reloco::result<image_pages>
  try_reserve(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx, std::size_t size,
              std::size_t alignment) noexcept {
    return image_pages(RELOCO_TRY(os::os_backend_traits<Tag>::try_reserve(ctx, size, alignment)), false);
  }

  /** @brief The pages someone else mapped for an image (the kernel, for the program and the loader itself). */
  RELOCO_UNSAFE("callers pass pages that stay mapped for as long as the loader uses them, and that nothing else "
                "changes the mapping of")
  [[nodiscard]] static image_pages adopt(os::address_range range) noexcept { return image_pages(range, true); }

  [[nodiscard]] os::address_range range() const noexcept { return range_; }
  /// Mapped by someone else: never placed into, nor unmapped.
  [[nodiscard]] bool adopted() const noexcept { return adopted_; }

  /** @brief Zeroed memory with `protection` at `pages`, replacing what the reservation held there. */
  template <typename Tag>
    requires os::os_backend<Tag>
  [[nodiscard]] reloco::result<void>
  try_allocate_at(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                  os::address_range pages, os::memory_protection protection, reloco::string_view name) noexcept {
    RELOCO_RETURN_IF_ERROR(try_check_placed<Tag>(ctx, pages));
    RELOCO_UNSAFE("pages are whole pages of this reservation (checked above), which this owns") {
      return os::os_backend_traits<Tag>::try_allocate_at(ctx, pages, protection, name);
    }
  }

  /** @brief `file` from `offset` mapped at `pages`, replacing what the reservation held there. */
  template <typename Tag>
    requires os::can_map_file<Tag>
  [[nodiscard]] reloco::result<void>
  try_map_file(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
               typename os::os_backend_traits<Tag>::file_type file, unsigned long offset, os::address_range pages,
               os::memory_protection protection, reloco::string_view name) noexcept {
    RELOCO_RETURN_IF_ERROR(try_check_placed<Tag>(ctx, pages));
    RELOCO_UNSAFE("pages are whole pages of this reservation (checked above), which this owns") {
      return os::os_backend_traits<Tag>::try_map_file(ctx, file, offset, pages, protection, name);
    }
  }

  /** @brief Gives `pages` `protection`. */
  template <typename Tag>
    requires os::can_change_protection<Tag>
  [[nodiscard]] reloco::result<void>
  try_protect(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx, os::address_range pages,
              os::memory_protection protection) noexcept {
    RELOCO_RETURN_IF_ERROR(try_check<Tag>(ctx, pages));
    RELOCO_UNSAFE("pages are whole pages of this image (checked above), which this owns") {
      return os::os_backend_traits<Tag>::try_protect(ctx, pages, protection);
    }
  }

  /** @brief Maps the pages of a published copy of `pages` that are identical over them (`can_share_relro`). */
  template <typename Tag>
    requires os::can_share_relro<Tag>
  [[nodiscard]] reloco::result<bool>
  try_attach_shared_relro(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                          const os::relro_key &key, os::address_range pages) const noexcept {
    RELOCO_RETURN_IF_ERROR(try_check<Tag>(ctx, pages));
    RELOCO_UNSAFE("pages are whole, mapped pages of this image (checked above), which this owns; a copy replaces "
                  "only pages with the same bytes") {
      return os::os_backend_traits<Tag>::try_attach_shared_relro(ctx, key, pages);
    }
  }

  /** @brief Publishes a copy of `pages` for other processes to attach (`can_share_relro`). */
  template <typename Tag>
    requires os::can_share_relro<Tag>
  [[nodiscard]] reloco::result<void>
  try_publish_shared_relro(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                           const os::relro_key &key, os::address_range pages) const noexcept {
    RELOCO_RETURN_IF_ERROR(try_check<Tag>(ctx, pages));
    RELOCO_UNSAFE("pages are whole, mapped pages of this image (checked above), which this owns: the backend "
                  "only reads them") {
      return os::os_backend_traits<Tag>::try_publish_shared_relro(ctx, key, pages);
    }
  }

  /** @brief Unmaps the reservation with everything placed in it, unless adopted; leaves this empty. */
  template <typename Tag>
    requires os::os_backend<Tag>
  void release(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx) && noexcept {
    const os::address_range range = std::exchange(range_, os::address_range{});
    if (!adopted_ && range.size != 0U) {
      RELOCO_UNSAFE("range is the reservation this owned, given up here: nothing reaches it afterwards") {
        os::os_backend_traits<Tag>::unreserve(ctx, range);
      }
    }
  }

private:
  image_pages(os::address_range range, bool adopted) noexcept : range_(range), adopted_(adopted) {}

  /// `pages` is whole pages inside the range.
  template <typename Tag>
  [[nodiscard]] reloco::result<void>
  try_check(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
            os::address_range pages) const noexcept {
    const std::size_t mask = os::os_backend_traits<Tag>::page_size(ctx) - 1U;
    const unsigned long end = RELOCO_TRY(reloco::checked_add(pages.base, static_cast<unsigned long>(pages.size)));
    const unsigned long own_end = reloco::saturating_sum(range_.base, range_.size);
    if (pages.size == 0U || (pages.base & mask) != 0U || (pages.size & mask) != 0U || pages.base < range_.base ||
        end > own_end) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    return {};
  }

  /// As `try_check`, and the range is the loader's own reservation, which it may place memory into.
  template <typename Tag>
  [[nodiscard]] reloco::result<void>
  try_check_placed(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                   os::address_range pages) const noexcept {
    if (adopted_) {
      return reloco::unexpected(reloco::error::invalid_state);
    }
    return try_check<Tag>(ctx, pages);
  }

  os::address_range range_{};
  bool adopted_ = false;
};

/** @brief A mapped image: where it is and what the loader needs from its program headers. */
struct mapped_image {
  explicit mapped_image(reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept : segments(alloc) {}

  image_pages pages;            ///< The pages the image occupies.
  unsigned long vaddr_base = 0; ///< Link-time address of `pages.range().base`.
  unsigned long load_bias = 0;  ///< Run-time address = link-time address + load bias (modulo 2^N).
  unsigned long entry = 0;      ///< Link-time entry point (`e_entry`).
  /// Link-time address of the program headers: `PT_PHDR`, else where a `PT_LOAD` maps them; 0 if not loaded.
  unsigned long phdr = 0;
  std::size_t phnum = 0;
  elf::table_range dynamic{};   ///< `PT_DYNAMIC`.
  elf::table_range relro{};     ///< `PT_GNU_RELRO`.
  elf::table_range build_id{};  ///< The GNU build ID (`NT_GNU_BUILD_ID` descriptor), empty if none.
  elf::program_header tls{};    ///< `PT_TLS`, `type == pt_null` if absent.
  /// `PT_GNU_STACK` flags. Without the header the stack is taken as non-executable: every supported linker emits it.
  std::uint32_t stack_flags = elf::pf_r | elf::pf_w;
  reloco::sso_vector<elf::segment_access, inline_load_segments> segments;

  /** @brief Run-time address of link-time address `vaddr`. */
  [[nodiscard]] unsigned long runtime(unsigned long vaddr) const noexcept { return vaddr + load_bias; }
};

/**
 * @brief A view of `image`'s memory, checked against its segments.
 *
 * Unsafe: `image` must still be mapped in this address space (it converts the reservation's integer address
 * into a pointer).
 */
RELOCO_UNSAFE("image must still be mapped in this address space while the view is used")
[[nodiscard]] inline elf::image_view unsafe_image_view(const mapped_image &image RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_UNSAFE("image must still be mapped in this address space while the view is used") {
    const reloco::span<std::byte> memory = unsafe_bytes(image.pages.range());
    const reloco::span<const elf::segment_access> segments(image.segments);
    return elf::image_view(memory, image.vaddr_base, arch::host_traits::file_class, reloco::native_byte_order,
                           segments);
  }
}

namespace detail {

[[nodiscard]] constexpr os::memory_protection protection_of(std::uint32_t flags) noexcept {
  return os::memory_protection{
      .read = (flags & elf::pf_r) != 0U, .write = (flags & elf::pf_w) != 0U, .execute = (flags & elf::pf_x) != 0U};
}

[[nodiscard]] inline reloco::result<unsigned long> try_page_up(unsigned long value,
                                                                               unsigned long page) noexcept {
  const unsigned long mask = RELOCO_TRY(reloco::checked_sub(page, 1UL));
  const unsigned long bumped = RELOCO_TRY(reloco::checked_add(value, mask));
  return bumped & ~mask;
}

[[nodiscard]] inline unsigned long page_down(unsigned long value, unsigned long page) noexcept {
  return value & ~(page - 1U);
}

/// Image layout gathered from the program headers before anything is mapped.
struct layout {
  unsigned long low = ~0UL;
  unsigned long high = 0;
  unsigned long alignment = 0;
  std::size_t loads = 0;
};

/// Holds a reservation while an image is placed in it, and releases it unless the mapping succeeded.
template <typename Tag> class RELOCO_OWNER reservation_guard {
public:
  using traits = os::os_backend_traits<Tag>;

  reservation_guard(reloco::value_ref<const typename traits::context_type> ctx RELOCO_LIFETIMEBOUND,
                    image_pages pages) noexcept
      : ctx_(ctx), pages_(std::move(pages)) {}
  reservation_guard(const reservation_guard &) = delete;
  reservation_guard(reservation_guard &&) = delete;
  reservation_guard &operator=(const reservation_guard &) = delete;
  reservation_guard &operator=(reservation_guard &&) = delete;
  ~reservation_guard() { std::move(pages_).template release<Tag>(ctx_); } // with every segment placed so far

  [[nodiscard]] image_pages &pages() & noexcept RELOCO_LIFETIMEBOUND { return pages_; }
  image_pages &pages() && = delete;

  /** @brief The reservation, kept: the mapping succeeded. */
  [[nodiscard]] image_pages commit() && noexcept { return std::move(pages_); }

private:
  reloco::value_ref<const typename traits::context_type> ctx_;
  image_pages pages_;
};

/// Reads `out.size()` bytes of `file` at `offset`, looping over short reads.
template <typename Tag>
[[nodiscard]] reloco::result<void>
try_read_exact(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
               typename os::os_backend_traits<Tag>::file_type file, unsigned long offset,
               reloco::span<std::byte> out) noexcept {
  std::size_t done = 0;
  while (done < out.size()) {
    const reloco::span<std::byte> rest = RELOCO_TRY(out.try_subspan(done));
    const unsigned long at = RELOCO_TRY(reloco::checked_add(offset, static_cast<unsigned long>(done)));
    const std::size_t count = RELOCO_TRY(os::os_backend_traits<Tag>::try_read(ctx, file, at, rest));
    if (count == 0U) {
      return reloco::unexpected(reloco::error::io_error); // the file is shorter than its headers claim
    }
    done = RELOCO_TRY(reloco::checked_add(done, count));
  }
  return {};
}

[[nodiscard]] inline reloco::result<layout> try_layout(const elf::elf_file &file, unsigned long page) noexcept {
  layout result{.alignment = page};
  unsigned long previous_end = 0;
  for (std::size_t index = 0; index < file.program_header_count(); ++index) {
    const elf::program_header phdr = file.program_header_at(index);
    if (phdr.type != elf::pt_load || phdr.memsz == 0U) {
      continue;
    }
    const unsigned long start = page_down(phdr.vaddr, page);
    const unsigned long end_vaddr = RELOCO_TRY(reloco::checked_add(phdr.vaddr, phdr.memsz));
    const unsigned long end = RELOCO_TRY(try_page_up(end_vaddr, page));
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

/**
 * @brief `<file>_seg<N>` plus `ro` / `rw` / `rx`, within the backend's `os::region_name_length<Tag>()`: the file
 *        name is shortened, never the suffix, which tells the segments apart.
 */
template <typename Tag> class RELOCO_OWNER segment_name {
public:
  segment_name(reloco::string_view file, std::size_t index, os::memory_protection protection) noexcept {
    microfmt::buffer_sink<suffix_capacity> suffix;
    microfmt::format_to(suffix.as_sink(), "_seg{}{}", index,
                        protection.write ? "rw" : (protection.execute ? "rx" : "ro"));
    const reloco::string_view tail = suffix.view();
    const std::size_t room = limit > tail.size() ? limit - tail.size() : 0U;
    const auto head = file.try_substr(0, room);
    microfmt::format_to(text_.as_sink(), "{}{}", head.has_value() ? *head : reloco::string_view(), tail);
  }
  segment_name(const segment_name &) = delete;
  segment_name(segment_name &&) = delete;
  segment_name &operator=(const segment_name &) = delete;
  segment_name &operator=(segment_name &&) = delete;
  ~segment_name() = default;

  [[nodiscard]] reloco::string_view view() const & noexcept RELOCO_LIFETIMEBOUND { return text_.view(); }
  reloco::string_view view() const && = delete;

private:
  static constexpr std::size_t limit = os::region_name_length<Tag>();
  static constexpr std::size_t suffix_capacity = 32; ///< `_seg` + a 64-bit index + two letters
  microfmt::buffer_sink<limit> text_;
};

} // namespace detail

/**
 * @brief Describes an image someone else already mapped (the kernel maps the program and the loader itself):
 *        `elf` parses its headers in memory, and run-time address = link-time address + `load_bias`.
 *
 * Nothing is mapped or unmapped: the result's pages are adopted. They span the loaded segments, page aligned, so
 * that image views reach them. Unsafe: nothing checks that the kernel mapped the image there.
 * @return The image, or `error::unsupported_operation` (wrong architecture or byte order, or an executable
 *         stack), `error::invalid_argument` (no loadable segment), `error::allocation_failed` (segment list).
 */
template <typename Tag>
  requires os::os_backend<Tag>
RELOCO_UNSAFE("callers pass the headers and load bias of an image the kernel mapped, which stays mapped")
[[nodiscard]] reloco::result<mapped_image>
try_adopt_image(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                const elf::elf_file &elf, unsigned long load_bias,
                reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND) noexcept {
  using traits = os::os_backend_traits<Tag>;
  const elf::file_header header = elf.header();
  if ((header.type != elf::et_dyn && header.type != elf::et_exec) || !arch::matches<arch::host_arch>(elf) ||
      elf.order() != reloco::native_byte_order) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  const unsigned long page = traits::page_size(ctx);
  const detail::layout layout = RELOCO_TRY(detail::try_layout(elf, page));
  mapped_image image(alloc);
  RELOCO_RETURN_IF_ERROR(image.segments.try_reserve(layout.loads));
  const os::address_range loaded{.base = layout.low + load_bias,
                                 .size = RELOCO_TRY(reloco::try_from<std::size_t>(layout.high - layout.low))};
  RELOCO_UNSAFE("the kernel mapped these segments (this function's contract), and keeps them mapped") {
    image.pages = image_pages::adopt(loaded);
  }
  image.vaddr_base = layout.low;
  image.load_bias = load_bias;
  image.entry = header.entry;
  for (std::size_t index = 0; index < elf.program_header_count(); ++index) {
    const elf::program_header phdr = elf.program_header_at(index);
    switch (phdr.type) {
    case elf::pt_dynamic:
      image.dynamic = elf::table_range{.vaddr = phdr.vaddr, .size = phdr.memsz};
      break;
    case elf::pt_gnu_relro:
      image.relro = elf::table_range{.vaddr = phdr.vaddr, .size = phdr.memsz};
      break;
    case elf::pt_tls:
      image.tls = phdr;
      break;
    case elf::pt_gnu_stack:
      image.stack_flags = phdr.flags;
      break;
    case elf::pt_phdr:
      image.phdr = phdr.vaddr;
      image.phnum = elf.program_header_count();
      break;
    case elf::pt_load:
      if (image.phdr == 0U && header.phoff >= phdr.offset && header.phoff - phdr.offset < phdr.filesz) {
        image.phdr = phdr.vaddr + (header.phoff - phdr.offset);
        image.phnum = elf.program_header_count();
      }
      if (phdr.memsz != 0U) {
        RELOCO_RETURN_IF_ERROR(image.segments.try_push_back(elf::segment_access{
            .vaddr = phdr.vaddr,
            .size = phdr.memsz,
            .writable = (phdr.flags & elf::pf_w) != 0U,
            .flags = static_cast<std::uint8_t>(phdr.flags & (elf::pf_r | elf::pf_w | elf::pf_x))}));
      }
      break;
    default:
      break;
    }
  }
  for (std::size_t index = 0; index < elf.program_header_count() && image.build_id.size == 0U; ++index) {
    const elf::program_header phdr = elf.program_header_at(index);
    if (phdr.type != elf::pt_note) {
      continue;
    }
    RELOCO_UNSAFE("image was just mapped into this address space and stays mapped while its notes are read")
    auto notes = unsafe_image_view(image).try_bytes(phdr.vaddr, phdr.filesz);
    if (notes.has_value()) {
      image.build_id = elf::find_gnu_build_id(*notes, phdr.vaddr, phdr.align);
    }
  }
  return reloco::result<mapped_image>(std::move(image));
}

/**
 * @brief Maps `file` (already opened through the backend, headers parsed into `elf`) into a fresh reservation.
 *
 * `alloc` (normally the `loader_heap`) holds the segment list once it outgrows its inline storage. `name` (the
 * library's file name) names the memory for the OS: each segment's memory is called `name_seg<N>` plus `ro`, `rw`
 * or `rx`, as Haiku's runtime_loader names its areas.
 * With `contents`, the whole file as it was read, the image is copied from there, and `file` is not looked at.
 * @return The mapped image, or the backend's error, or `error::unsupported_operation` (not `ET_DYN`, wrong
 *         architecture or byte order, segments sharing a page), `error::invalid_argument` (no loadable
 *         segment), `error::allocation_failed` (segment list), `error::io_error` (file too
 *         short). Nothing stays mapped on failure.
 */
template <typename Tag>
  requires os::os_backend<Tag>
[[nodiscard]] reloco::result<mapped_image>
try_map_image(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
              typename os::os_backend_traits<Tag>::file_type file, const elf::elf_file &elf,
              reloco::allocator_ref alloc RELOCO_LIFETIMEBOUND, reloco::string_view name = {},
              reloco::optional<reloco::span<const std::byte>> contents = {}) noexcept {
  using traits = os::os_backend_traits<Tag>;
  const elf::file_header header = elf.header();
  if (header.type != elf::et_dyn || !arch::matches<arch::host_arch>(elf) || elf.order() != reloco::native_byte_order) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }

  const unsigned long page = traits::page_size(reloco::value_ref<const typename traits::context_type>(ctx));
  const detail::layout layout = RELOCO_TRY(detail::try_layout(elf, page));
  const std::size_t total = RELOCO_TRY(reloco::try_from<std::size_t>(layout.high - layout.low));
  const std::size_t alignment = RELOCO_TRY(reloco::try_from<std::size_t>(layout.alignment));
  detail::reservation_guard<Tag> guard(ctx, RELOCO_TRY(image_pages::try_reserve<Tag>(ctx, total, alignment)));
  const os::address_range reservation = guard.pages().range();

  mapped_image image(alloc);
  RELOCO_RETURN_IF_ERROR(image.segments.try_reserve(layout.loads));
  image.vaddr_base = layout.low;
  image.load_bias = reservation.base - layout.low; // modular: the image may move down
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
    if (image.phdr == 0U && header.phoff >= phdr.offset) {
      // No PT_PHDR (usual in shared objects): the headers are in memory if a loaded segment's file bytes hold them.
      const unsigned long table_bytes = static_cast<unsigned long>(elf.program_header_count()) * header.phentsize;
      const unsigned long into = header.phoff - phdr.offset;
      if (into <= phdr.filesz && table_bytes <= phdr.filesz - into) {
        image.phdr = phdr.vaddr + into;
        image.phnum = elf.program_header_count();
      }
    }
    if (phdr.memsz == 0U) {
      continue;
    }

    const os::memory_protection protection = detail::protection_of(phdr.flags);
    const unsigned long start = detail::page_down(phdr.vaddr, page);
    const unsigned long file_end = RELOCO_TRY(reloco::checked_add(phdr.vaddr, phdr.filesz));
    const unsigned long memory_end = RELOCO_TRY(reloco::checked_add(phdr.vaddr, phdr.memsz));
    const unsigned long file_pages_end = RELOCO_TRY(detail::try_page_up(file_end, page));
    const unsigned long memory_pages_end = RELOCO_TRY(detail::try_page_up(memory_end, page));
    const unsigned long base = reservation.base + (start - layout.low);
    // Bytes of the last file page past p_filesz that belong to .bss and must read as zero.
    const bool zero_tail = phdr.filesz != 0U && phdr.memsz > phdr.filesz && file_end != file_pages_end;
    const detail::segment_name<Tag> segment_name(name, image.segments.size(), protection);

    if (phdr.filesz != 0U) {
      const os::address_range file_pages{.base = base,
                                         .size = RELOCO_TRY(reloco::try_from<std::size_t>(file_pages_end - start))};
      const bool copied = !os::can_map_file<Tag> || contents.has_value();
      // Pages written before use are created writable and not executable, then given their final access.
      const bool filled = copied || zero_tail;
      const bool reprotect = filled && !protection.write;
      if (reprotect && !os::can_change_protection<Tag>) {
        return reloco::unexpected(reloco::error::unsupported_operation); // could not be made read-only again
      }
      const os::memory_protection initial = filled ? os::memory_protection{.read = true, .write = true} : protection;
      if (copied) {
        RELOCO_RETURN_IF_ERROR(guard.pages().template try_allocate_at<Tag>(ctx, file_pages, initial,
                                                                            segment_name.view()));
      } else if constexpr (os::can_map_file<Tag>) {
        const unsigned long offset = detail::page_down(phdr.offset, page);
        RELOCO_RETURN_IF_ERROR(guard.pages().template try_map_file<Tag>(ctx, file, offset, file_pages, initial,
                                                                         segment_name.view()));
      }
      RELOCO_UNSAFE("The file pages were just placed above, inside this image's own reservation.")
      const reloco::span<std::byte> pages = unsafe_bytes(file_pages);
      const std::size_t in_page = RELOCO_TRY(reloco::try_from<std::size_t>(phdr.vaddr - start));
      const std::size_t file_size = RELOCO_TRY(reloco::try_from<std::size_t>(phdr.filesz));
      if (copied) {
        const reloco::span<std::byte> target = RELOCO_TRY(pages.try_subspan(in_page, file_size));
        if (contents.has_value()) {
          const std::size_t offset = RELOCO_TRY(reloco::try_from<std::size_t>(phdr.offset));
          target.copy_from(RELOCO_TRY(contents->try_subspan(offset, file_size)));
        } else {
          RELOCO_RETURN_IF_ERROR(detail::try_read_exact<Tag>(ctx, file, phdr.offset, target));
        }
      }
      if (zero_tail) {
        const std::size_t tail_start = RELOCO_TRY(reloco::checked_add(in_page, file_size));
        const reloco::span<std::byte> tail = RELOCO_TRY(pages.try_subspan(tail_start));
        for (std::byte &b : tail) {
          b = std::byte{0};
        }
      }
      if constexpr (os::can_change_protection<Tag>) {
        if (reprotect || (filled && protection.execute)) {
          RELOCO_RETURN_IF_ERROR(guard.pages().template try_protect<Tag>(ctx, file_pages, protection));
        }
      } else if (filled && protection.execute) {
        return reloco::unexpected(reloco::error::unsupported_operation); // could not be made executable
      }
    }

    const unsigned long anonymous_start = phdr.filesz != 0U ? file_pages_end : start;
    if (memory_pages_end > anonymous_start) {
      const os::address_range bss{
          .base = reservation.base + (anonymous_start - layout.low),
          .size = RELOCO_TRY(reloco::try_from<std::size_t>(memory_pages_end - anonymous_start))};
      RELOCO_RETURN_IF_ERROR(guard.pages().template try_allocate_at<Tag>(ctx, bss, protection, segment_name.view()));
    }

    RELOCO_RETURN_IF_ERROR(image.segments.try_push_back(
        elf::segment_access{.vaddr = phdr.vaddr,
                            .size = phdr.memsz,
                            .writable = protection.write,
                            .flags = static_cast<std::uint8_t>(phdr.flags & (elf::pf_r | elf::pf_w | elf::pf_x))}));
  }

  image.pages = std::move(guard).commit(); // nothing below fails

  // The build ID, from notes that lie in the loaded segments (it keys shared RELRO).
  for (std::size_t index = 0; index < elf.program_header_count() && image.build_id.size == 0U; ++index) {
    const elf::program_header phdr = elf.program_header_at(index);
    if (phdr.type != elf::pt_note) {
      continue;
    }
    RELOCO_UNSAFE("image was just mapped into this address space and stays mapped while its notes are read")
    auto notes = unsafe_image_view(image).try_bytes(phdr.vaddr, phdr.filesz);
    if (notes.has_value()) {
      image.build_id = elf::find_gnu_build_id(*notes, phdr.vaddr, phdr.align);
    }
  }

  return reloco::result<mapped_image>(std::move(image));
}

/**
 * @brief The whole pages of `image`'s RELRO region, at run time: what protecting or sharing it covers (a partial
 *        last page holds ordinary data too). Empty if there is no RELRO or it is less than a page.
 */
[[nodiscard]] inline os::address_range relro_pages(const mapped_image &image, unsigned long page) noexcept {
  if (image.relro.size == 0U || image.relro.vaddr + image.relro.size < image.relro.vaddr) {
    return {};
  }
  const unsigned long start = image.relro.vaddr & ~(page - 1U);
  const unsigned long end = (image.relro.vaddr + image.relro.size) & ~(page - 1U);
  if (end <= start) {
    return {};
  }
  return os::address_range{.base = image.runtime(start), .size = end - start};
}

namespace detail {

template <typename Tag>
  requires os::can_change_protection<Tag>
[[nodiscard]] reloco::result<void>
try_protect_relro_now(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                      mapped_image &image) noexcept {
  using traits = os::os_backend_traits<Tag>;
  if (image.relro.size == 0U) {
    return {};
  }
  const unsigned long page = traits::page_size(reloco::value_ref<const typename traits::context_type>(ctx));
  const unsigned long relro_end = RELOCO_TRY(reloco::checked_add(image.relro.vaddr, image.relro.size));
  const unsigned long start = detail::page_down(image.relro.vaddr, page);
  const unsigned long end = detail::page_down(relro_end, page);
  if (end <= start) {
    return {}; // less than a page: nothing can be protected without also protecting ordinary data
  }

  // The writable segment holding the region; it is split into up to three entries below.
  std::size_t holder = image.segments.size();
  for (std::size_t index = 0; index < image.segments.size(); ++index) {
    const elf::segment_access &segment = image.segments[index];
    const unsigned long segment_end = RELOCO_TRY(reloco::checked_add(segment.vaddr, segment.size));
    if (segment.writable && image.relro.vaddr >= segment.vaddr && image.relro.vaddr < segment_end) {
      holder = index;
      break;
    }
  }
  if (holder == image.segments.size()) {
    return reloco::unexpected(reloco::error::invalid_argument); // PT_GNU_RELRO outside every writable segment
  }
  RELOCO_RETURN_IF_ERROR(image.segments.try_reserve(image.segments.size() + 2U));

  const unsigned long runtime_start = image.runtime(start);
  const unsigned long base = RELOCO_TRY(reloco::try_from<unsigned long>(runtime_start));
  const std::size_t length = RELOCO_TRY(reloco::try_from<std::size_t>(end - start));
  RELOCO_RETURN_IF_ERROR(image.pages.template try_protect<Tag>(ctx, os::address_range{.base = base, .size = length},
                                                               os::memory_protection{.read = true}));

  // Capacity is reserved, so nothing below can fail.
  const elf::segment_access segment = image.segments[holder];
  const unsigned long segment_end = reloco::saturating_sum(segment.vaddr, segment.size);
  const unsigned long window_start = start > segment.vaddr ? start : segment.vaddr;
  const unsigned long window_end = end < segment_end ? end : segment_end;
  image.segments[holder] =
      elf::segment_access{
          .vaddr = window_start, .size = window_end - window_start, .writable = false, .flags = segment.flags};
  if (window_start > segment.vaddr) {
    static_cast<void>(image.segments.try_push_back(elf::segment_access{
        .vaddr = segment.vaddr, .size = window_start - segment.vaddr, .writable = true, .flags = segment.flags}));
  }
  if (window_end < segment_end) {
    static_cast<void>(image.segments.try_push_back(elf::segment_access{
        .vaddr = window_end, .size = segment_end - window_end, .writable = true, .flags = segment.flags}));
  }
  return {};
}

} // namespace detail

/**
 * @brief Makes `image`'s `PT_GNU_RELRO` pages read-only, in memory and in its segment list (so `image_view` refuses
 *        writes there too). Call once the image is relocated.
 *
 * As in glibc, the start is rounded down and the end rounded down to whole pages: the partial page at the end is
 * shared with ordinary data and stays writable. `try_layout` guarantees no other segment shares those pages.
 * Nothing changes if any step fails. Without `can_change_protection` nothing is done: RELRO stays writable.
 */
template <typename Tag>
  requires os::os_backend<Tag>
[[nodiscard]] reloco::result<void>
try_protect_relro(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                  mapped_image &image) noexcept {
  if constexpr (os::can_change_protection<Tag>) {
    return detail::try_protect_relro_now<Tag>(ctx, image);
  } else {
    static_cast<void>(ctx);
    static_cast<void>(image);
    return {};
  }
}

namespace detail {

template <typename Tag>
  requires os::can_change_protection<Tag>
[[nodiscard]] reloco::result<void>
try_set_text_writable_now(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                          mapped_image &image, bool writable) noexcept {
  using traits = os::os_backend_traits<Tag>;
  const unsigned long page = traits::page_size(reloco::value_ref<const typename traits::context_type>(ctx));
  const unsigned long load_bias = image.load_bias; // read before the segments are borrowed to change them
  for (elf::segment_access &segment : image.segments) {
    if ((segment.flags & elf::pf_w) != 0U || segment.writable == writable) {
      continue;
    }
    const unsigned long start = detail::page_down(segment.vaddr, page);
    const unsigned long end = RELOCO_TRY(detail::try_page_up(RELOCO_TRY(reloco::checked_add(segment.vaddr, segment.size)), page));
    os::memory_protection protection = detail::protection_of(segment.flags);
    protection.write = writable;
    RELOCO_RETURN_IF_ERROR(image.pages.template try_protect<Tag>(
        ctx,
        os::address_range{.base = start + load_bias, .size = RELOCO_TRY(reloco::try_from<std::size_t>(end - start))},
        protection));
    segment.writable = writable;
  }
  return {};
}

} // namespace detail

/**
 * @brief Opens (`writable`) or closes the segments without `PF_W` of an image with text relocations
 *        (`DT_TEXTREL`), around relocating it.
 *
 * Opening adds write access to each such segment's pages and keeps its other access, as FreeBSD's rtld does, so an
 * IFUNC resolver in the image can still run while it is relocated; a backend that refuses writable and executable
 * pages (W^X) fails it. Closing restores the access the segment's flags give. Call before `try_protect_relro`.
 * Without `can_change_protection` it fails with `error::unsupported_operation`: such objects cannot be loaded.
 */
template <typename Tag>
  requires os::os_backend<Tag>
[[nodiscard]] reloco::result<void>
try_set_text_writable(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                      mapped_image &image, bool writable) noexcept {
  if constexpr (os::can_change_protection<Tag>) {
    return detail::try_set_text_writable_now<Tag>(ctx, image, writable);
  } else {
    static_cast<void>(ctx);
    static_cast<void>(image);
    static_cast<void>(writable);
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
}

/** @brief Unmaps an image mapped by `try_map_image` (an adopted one stays): its pages are released. */
template <typename Tag>
  requires os::os_backend<Tag>
void unmap_image(reloco::value_ref<const typename os::os_backend_traits<Tag>::context_type> ctx,
                 mapped_image &image) noexcept {
  std::exchange(image.pages, image_pages{}).template release<Tag>(ctx); // with every segment placed in it
}

} // namespace microlinker::rtld
