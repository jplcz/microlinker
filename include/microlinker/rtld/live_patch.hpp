// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file live_patch.hpp
 * @brief Replaces functions while the program, or kernel, runs, without stopping any thread or CPU.
 *
 * @code
 * MICROLINKER_PATCHABLE int checksum(...);                    // patchable.hpp: compiled to be replaced
 *
 * rtld::live_patcher<os::linux_backend_tag> patcher(context);
 * RELOCO_UNSAFE("fixed_checksum has the same type, and its library stays loaded") {
 *   auto done = patcher.replace(address_of(checksum), address_of(fixed_checksum));   // from a library just loaded
 * }
 * patcher.restore(address_of(checksum));                      // back to how it was
 * @endcode
 *
 * - Each call of the function runs the old one or the new one. Calls that are running go on in the old one. Several
 *   functions change one after the other, so a new one must get along with the old others.
 * - `original()` gives an address to call the old function by, also from the new one.
 * - After `restore`, or after another replacement, threads may still be in what was the replacement. Unload it only
 * when that is impossible, for example when each thread has passed a point where it cannot be inside; or never.
 * - A program compiled by GCC for x86 needs `prepare` for each function, before other threads can call it: there the
 *   entry has two NOPs, and a thread could be between them. `needs_preparation()` tells. Elsewhere it does no harm.
 * - It works for direct calls, and for calls through pointers. A copy of the function that was inlined somewhere stays.
 * - What `original()` gives has no landing pad (`endbr64`, `bti`). Where the system enforces these, do not call it.
 *
 * The backend makes the code writable, and tells all CPUs that it has changed (`os::can_patch_code`). One patcher at a
 * time may work on a program.
 */

#include <microlinker/arch/host.hpp>
#include <microlinker/arch/patch_site.hpp>
#include <microlinker/config.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/rtld/memory.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/value_ref.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace microlinker::rtld {

/** @brief See the file comment. Functions are given by their address, as in a pointer to them. */
template <os::can_patch_code Tag> class RELOCO_POINTER live_patcher {
  using traits = os::os_backend_traits<Tag>;
  static constexpr arch::arch_id host = arch::host_arch;

public:
  explicit live_patcher(reloco::value_ref<const typename traits::context_type> context RELOCO_LIFETIMEBOUND) noexcept
      : context_(context) {}

  /** @brief Whether `function` needs `prepare` before `replace`. */
  RELOCO_UNSAFE("callers pass the address of a function in this address space")
  [[nodiscard]] reloco::result<bool> needs_preparation(unsigned long function) const noexcept {
    RELOCO_UNSAFE("this function's contract") {
      const arch::patch_site site = RELOCO_TRY(find(function));
      return site.state == arch::patch_state::two_nops;
    }
  }

  /** @brief Makes one instruction of the two at the entry, where there are two. */
  RELOCO_UNSAFE("callers pass the address of a function that no other thread or CPU is calling yet")
  [[nodiscard]] reloco::result<void> prepare(unsigned long function) noexcept {
    RELOCO_UNSAFE("this function's contract") {
      const arch::patch_site site = RELOCO_TRY(find(function));
      if (site.state != arch::patch_state::two_nops) {
        return {};
      }
      const window open = RELOCO_TRY(window::try_open(context_, site));
      open.put_entry(site, site.nop);
      return open.synchronize();
    }
  }

  /** @brief From now on, who calls `function` gets `replacement`. If it was replaced before, the last one counts.
   * `unsupported_operation` if it was not compiled for that, `invalid_state` if it needs `prepare`. */
  RELOCO_UNSAFE(
      "callers pass the addresses of two functions of the same type; the second stays as long as a thread can "
      "be in it, which is longer than it is the replacement")
  [[nodiscard]] reloco::result<void> replace(unsigned long function, unsigned long replacement) noexcept {
    RELOCO_UNSAFE("this function's contract") {
      const arch::patch_site site = RELOCO_TRY(find(function));
      if (site.state == arch::patch_state::two_nops) {
        return reloco::unexpected(reloco::error::invalid_state);
      }
      const window open = RELOCO_TRY(window::try_open(context_, site));
      open.put_word(site, replacement);
      if (site.state == arch::patch_state::redirected) {
        return {}; // the slot reads the word each time
      }
      if (!site.slot_ready) {
        open.put_slot(site);
      }
      // Nobody may see the branch before the slot.
      RELOCO_TRY(open.synchronize());
      open.put_entry(site, site.branch);
      return open.synchronize();
    }
  }

  /** @brief From now on, who calls `function` gets the function itself. */
  RELOCO_UNSAFE("callers pass the address of a function in this address space")
  [[nodiscard]] reloco::result<void> restore(unsigned long function) noexcept {
    RELOCO_UNSAFE("this function's contract") {
      const arch::patch_site site = RELOCO_TRY(find(function));
      if (site.state != arch::patch_state::redirected) {
        return {};
      }
      const window open = RELOCO_TRY(window::try_open(context_, site));
      open.put_entry(site, site.nop);
      return open.synchronize();
    }
  }

  /** @brief What calls of `function` get now, if not the function itself. */
  RELOCO_UNSAFE("callers pass the address of a function in this address space")
  [[nodiscard]] reloco::result<reloco::optional<unsigned long>> replacement(unsigned long function) const noexcept {
    RELOCO_UNSAFE("this function's contract; the word is in the room before the function") {
      const arch::patch_site site = RELOCO_TRY(find(function));
      reloco::optional<unsigned long> now;
      if (site.state == arch::patch_state::redirected) {
        now = std::atomic_ref<unsigned long>(*reinterpret_cast<unsigned long *>(site.word))
                  .load(std::memory_order_relaxed);
      }
      return now;
    }
  }

  /** @brief The address of the function as it was, whether it is replaced or not. */
  RELOCO_UNSAFE("callers pass the address of a function in this address space")
  [[nodiscard]] reloco::result<unsigned long> original(unsigned long function) const noexcept {
    RELOCO_UNSAFE("this function's contract") {
      const arch::patch_site site = RELOCO_TRY(find(function));
      return site.body;
    }
  }

private:
  /** @brief The pages of a patch site, writable until its end. */
  class RELOCO_POINTER window {
  public:
    window(window &&other) noexcept
        : context_(other.context_), pages_(other.pages_), site_(other.site_), view_(other.view_), open_(other.open_) {
      other.open_ = false;
    }
    window(const window &) = delete;
    window &operator=(const window &) = delete;
    window &operator=(window &&) = delete;
    ~window() {
      if (open_) {
        RELOCO_UNSAFE("try_open_code has opened these pages, and this is the end of their use") {
          traits::close_code(context_, pages_, view_);
        }
      }
    }

    RELOCO_UNSAFE("callers pass a site that find() has found")
    [[nodiscard]] static reloco::result<window>
    try_open(reloco::value_ref<const typename traits::context_type> context RELOCO_LIFETIMEBOUND,
             const arch::patch_site &site) noexcept {
      const unsigned long page = traits::page_size(context);
      const unsigned long first = site.slot / page * page;
      const unsigned long last = reloco::next_multiple_of<unsigned long>(site.entry + site.entry_size, page);
      const os::address_range pages{first, last - first};
      RELOCO_UNSAFE("the pages have the code of the function, and only a few aligned bytes of them change") {
        const unsigned long view = RELOCO_TRY(traits::try_open_code(context, pages));
        return window(context, pages, {site.slot, site.entry + site.entry_size - site.slot}, view);
      }
    }

    RELOCO_UNSAFE("callers pass the site that this was opened for, and an instruction for it")
    void put_entry(const arch::patch_site &site, std::uint32_t instruction) const noexcept {
      RELOCO_UNSAFE("the entry is in the window and aligned to its size") {
        const unsigned long at = site.entry - pages_.base + view_;
        if (site.entry_size == 2U) {
          std::atomic_ref<std::uint16_t>(*reinterpret_cast<std::uint16_t *>(at))
              .store(static_cast<std::uint16_t>(instruction), std::memory_order_release);
        } else {
          std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t *>(at))
              .store(instruction, std::memory_order_release);
        }
      }
    }
    RELOCO_UNSAFE("callers pass the site that this was opened for, and the address of a function")
    void put_word(const arch::patch_site &site, unsigned long target) const noexcept {
      RELOCO_UNSAFE("the word is in the window and aligned to its size") {
        const unsigned long at = site.word - pages_.base + view_;
        std::atomic_ref<unsigned long>(*reinterpret_cast<unsigned long *>(at)).store(target, std::memory_order_release);
      }
    }
    RELOCO_UNSAFE("callers pass the site that this was opened for, whose slot nobody executes")
    void put_slot(const arch::patch_site &site) const noexcept {
      RELOCO_UNSAFE("the slot is in the window, and nobody reads it yet") {
        const auto bytes = unsafe_bytes({site.slot - pages_.base + view_, site.slot_size});
        for (std::size_t i = 0; i < bytes.size(); ++i) {
          bytes[i] = site.code[i];
        }
      }
    }
    [[nodiscard]] reloco::result<void> synchronize() const noexcept {
      return traits::synchronize_code(context_, site_);
    }

  private:
    window(reloco::value_ref<const typename traits::context_type> context RELOCO_LIFETIMEBOUND, os::address_range pages,
           os::address_range site, unsigned long view) noexcept
        : context_(context), pages_(pages), site_(site), view_(view) {}

    reloco::value_ref<const typename traits::context_type> context_;
    os::address_range pages_;
    os::address_range site_;
    unsigned long view_; // where pages_ can be written
    bool open_{true};
  };

  RELOCO_UNSAFE("callers pass the address of a function in this address space")
  [[nodiscard]] static reloco::result<arch::patch_site> find(unsigned long function) noexcept {
    constexpr std::size_t before = arch::patch_room_before<host>;
    const unsigned long base = host == arch::arch_id::arm ? function & ~1UL : function;
    if (base < before) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    // A copy: another CPU may be executing these bytes, but only a patcher changes them, and there is one.
    reloco::array<std::byte, before + arch::patch_room_after> text{};
    RELOCO_UNSAFE("this function's contract; code is readable, and so is what is before a function and behind its "
                  "first instruction") {
      const auto bytes = unsafe_bytes({base - before, text.size()});
      for (std::size_t i = 0; i < text.size(); ++i) {
        text[i] = bytes[i];
      }
    }
    return arch::find_patch_site<host>(function, text);
  }

  reloco::value_ref<const typename traits::context_type> context_;
};

} // namespace microlinker::rtld
