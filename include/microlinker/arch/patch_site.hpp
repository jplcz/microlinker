// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file patch_site.hpp
 * @brief The instructions of a patchable function (`patchable.hpp`), for every architecture on any host.
 *
 * Before the function there is room for a **slot**: a jump to the address in the word after it. The first instruction
 * of the function, after the landing pad (`endbr64`, `bti c`) if there is one, is a NOP. A function is replaced by
 * writing the slot, which nobody executes yet, and then the NOP becomes a branch to the slot. That is one aligned
 * write of two or four bytes, so each CPU sees the one or the other, and none has to stop.
 *
 * | Architecture | Slot | Entry |
 * |---|---|---|
 * | x86-64 | `jmp *word(%rip)` | `jmp slot` (2 bytes) for `66 90` |
 * | x86 | `jmp *word` | the same |
 * | AArch64 | `ldr x16, word; br x16` | `b slot` for `nop` |
 * | Arm | `ldr pc, word` | `b slot` for `nop` |
 * | Thumb | `ldr.w pc, word` | `b.n slot` for `nop` |
 * | RISC-V | `auipc t1, 0; l[wd] t1, word; jr t1` | `c.j slot` for `c.nop`, or `j slot` for `nop` |
 *
 * AArch64 and Arm allow exactly these instructions to change while other CPUs execute them, and RISC-V allows aligned
 * writes. For x86 no manual promises it, but `/hotpatch` of Windows and XRay of LLVM rely on two aligned bytes.
 */

#include <microlinker/arch/arch.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::arch {

/** @brief The most bytes before and after the address of a function that `find_patch_site` looks at. No more than the
 * room that a patchable function has: what is before that may not be mapped. */
template <arch_id Arch>
inline constexpr std::size_t patch_room_before = Arch == arch_id::x86_64 || Arch == arch_id::aarch64 ? 20U
                                                 : Arch == arch_id::x86                              ? 12U
                                                 : Arch == arch_id::arm     ? 10U // five NOPs of Thumb
                                                 : Arch == arch_id::riscv64 ? 26U
                                                                            : 18U;
inline constexpr std::size_t patch_room_after = 8;

/** @brief What is at the entry of a function. */
enum class patch_state : std::uint8_t {
  plain,      ///< The NOP.
  two_nops,   ///< x86: two NOPs of one byte. A CPU may be between them, so they must become one before others run.
  redirected, ///< The branch to the slot.
};

/** @brief Where the instructions of a patchable function are, and what they are. */
struct patch_site {
  unsigned long slot = 0;  ///< The first instruction of the slot.
  unsigned long word = 0;  ///< The address that the slot jumps to is stored here.
  unsigned long entry = 0; ///< The instruction that changes.
  unsigned long body = 0;  ///< What follows it: the function as it was.
  std::uint32_t nop = 0;
  std::uint32_t branch = 0;
  std::uint8_t entry_size = 0; ///< Bytes: 2 or 4.
  std::uint8_t slot_size = 0;  ///< Bytes, without the word.
  reloco::array<std::byte, 12> code{};
  patch_state state = patch_state::plain;
  bool slot_ready = false; ///< The slot has been written.
};

namespace detail {

[[nodiscard]] constexpr std::uint32_t little(reloco::span<const std::byte> bytes, std::size_t at,
                                             std::size_t size) noexcept {
  std::uint32_t v = 0;
  for (std::size_t i = size; i-- != 0U;) {
    v = v << 8U | std::to_integer<std::uint32_t>(bytes[at + i]);
  }
  return v;
}
constexpr void put_little(reloco::span<std::byte> bytes, std::size_t at, std::uint32_t v) noexcept {
  for (std::size_t i = 0; i < 4U; ++i) {
    bytes[at + i] = static_cast<std::byte>(v >> (8U * i) & 0xFFU);
  }
}
[[nodiscard]] constexpr bool is_x86(arch_id arch) noexcept { return arch == arch_id::x86 || arch == arch_id::x86_64; }
[[nodiscard]] constexpr bool is_riscv(arch_id arch) noexcept {
  return arch == arch_id::riscv32 || arch == arch_id::riscv64;
}
/** @brief How long the NOP is that ends at `end`; 0 if there is none. */
[[nodiscard]] constexpr std::size_t nop_before(arch_id arch, reloco::span<const std::byte> text,
                                               std::size_t end) noexcept {
  if (is_x86(arch)) {
    return end >= 1U && text[end - 1U] == std::byte{0x90} ? 1U : 0U; // 66 90 is the other one's prefix, see below
  }
  if (end >= 4U) {
    const std::uint32_t v = little(text, end - 4U, 4);
    if ((arch == arch_id::aarch64 && v == 0xD503201FU) || (is_riscv(arch) && v == 0x00000013U) ||
        (arch == arch_id::arm && (v == 0xE320F000U || v == 0xE1A00000U || v == 0x8000F3AFU))) {
      return 4;
    }
  }
  if (end >= 2U) {
    const std::uint32_t v = little(text, end - 2U, 2);
    if ((is_riscv(arch) && v == 0x0001U) || (arch == arch_id::arm && (v == 0xBF00U || v == 0x46C0U))) {
      return 2;
    }
    // GCC fills the room before Thumb functions with NOPs of four bytes, and `text` may begin within one.
    if (arch == arch_id::arm && end == 2U && (v == 0xE320U || v == 0xE1A0U || v == 0x8000U)) {
      return 2;
    }
  }
  return 0;
}
/** @brief How long the landing pad for indirect jumps is that is at `at`. */
[[nodiscard]] constexpr std::size_t landing_pad(arch_id arch, reloco::span<const std::byte> text,
                                                std::size_t at) noexcept {
  const std::uint32_t v = little(text, at, 4);
  const bool pad = (arch == arch_id::x86_64 && v == 0xFA1E0FF3U) || (arch == arch_id::x86 && v == 0xFB1E0FF3U) ||
                   (arch == arch_id::aarch64 && (v & 0xFFFFFF3FU) == 0xD503241FU && v != 0xD503241FU) ||
                   (is_riscv(arch) && (v & 0xFFFU) == 0x017U);
  return pad ? 4U : 0U;
}

} // namespace detail

/**
 * @brief Finds the slot and the entry of the function at `function` (for Thumb, bit 0 is set as in a pointer).
 *
 * `text` has the bytes from `patch_room_before<Arch>` before the function to `patch_room_after` behind its beginning.
 * `unsupported_operation` if the function was not compiled to be patched, or changed by something else.
 */
template <arch_id Arch>
[[nodiscard]] constexpr reloco::result<patch_site> find_patch_site(unsigned long function,
                                                                   reloco::span<const std::byte> text) noexcept {
  using namespace detail;
  constexpr std::size_t before = patch_room_before<Arch>;
  constexpr unsigned long pointer = arch_traits<Arch>::pointer_size;
  constexpr auto no = [] { return reloco::unexpected(reloco::error::unsupported_operation); };
  const bool thumb = Arch == arch_id::arm && (function & 1U) != 0U;
  const unsigned long base = thumb ? function - 1U : function;
  if (text.size() != before + patch_room_after || base < before ||
      base % (is_x86(Arch) || is_riscv(Arch) || thumb ? 2U : 4U) != 0U) {
    return no();
  }
  patch_site site;
  site.word = (base - pointer) / pointer * pointer;
  if constexpr (Arch == arch_id::x86_64) {
    site.slot_size = 6; // jmp *0(%rip)
    put_little(site.code, 0, 0x000025FFU);
  } else if constexpr (Arch == arch_id::x86) {
    site.slot_size = 6; // jmp *word
    put_little(site.code, 0, 0x25FFU | static_cast<std::uint32_t>(site.word & 0xFFFFU) << 16U);
    put_little(site.code, 4, static_cast<std::uint32_t>(site.word >> 16U & 0xFFFFU));
  } else if constexpr (Arch == arch_id::aarch64) {
    site.slot_size = 8;
    put_little(site.code, 0, 0x58000050U); // ldr x16, .+8
    put_little(site.code, 4, 0xD61F0200U); // br x16
  } else if constexpr (Arch == arch_id::arm) {
    site.slot_size = 4; // ldr pc, [pc, #-4] or ldr.w pc, [pc, #0]
    put_little(site.code, 0, thumb ? 0xF000F8DFU : 0xE51FF004U);
  } else {
    site.slot_size = 12;
    put_little(site.code, 0, 0x00000317U);                                          // auipc t1, 0
    put_little(site.code, 4, Arch == arch_id::riscv64 ? 0x00C33303U : 0x00C32303U); // l[wd] t1, 12(t1)
    put_little(site.code, 8, 0x00030067U);                                          // jr t1
  }
  site.slot = site.word - site.slot_size;

  site.entry = base + landing_pad(Arch, text, before);
  const std::size_t at = before + static_cast<std::size_t>(site.entry - base);
  const std::uint32_t two = little(text, at, 2);
  const std::uint32_t four = little(text, at, 4);
  const std::uint32_t back = static_cast<std::uint32_t>(site.slot - site.entry); // negative
  if constexpr (is_x86(Arch)) {
    site.entry_size = 2;
    site.nop = 0x9066U;
    site.branch = 0xEBU | ((back - 2U) & 0xFFU) << 8U;
    site.state = two == 0x9090U ? patch_state::two_nops : patch_state::plain;
  } else if constexpr (Arch == arch_id::aarch64) {
    site.entry_size = 4;
    site.nop = 0xD503201FU;
    site.branch = 0x14000000U | (back >> 2U & 0x03FFFFFFU);
  } else if constexpr (Arch == arch_id::arm) {
    site.entry_size = thumb ? 2U : 4U;
    site.nop = thumb ? 0xBF00U : 0xE320F000U;
    site.branch = thumb ? 0xE000U | ((back - 4U) >> 1U & 0x7FFU) : 0xEA000000U | ((back - 8U) >> 2U & 0x00FFFFFFU);
  } else {
    // An instruction of four bytes has 11 in its lowest bits.
    site.entry_size = (two & 3U) == 3U ? 4U : 2U;
    if (site.entry_size == 2U) {
      site.nop = 0x0001U;
      site.branch = 0xA001U | (back >> 11U & 1U) << 12U | (back >> 4U & 1U) << 11U | (back >> 8U & 3U) << 9U |
                    (back >> 10U & 1U) << 8U | (back >> 6U & 1U) << 7U | (back >> 7U & 1U) << 6U |
                    (back >> 1U & 7U) << 3U | (back >> 5U & 1U) << 2U;
    } else {
      site.nop = 0x00000013U;
      site.branch = 0x6FU | (back >> 20U & 1U) << 31U | (back >> 1U & 0x3FFU) << 21U | (back >> 11U & 1U) << 20U |
                    (back >> 12U & 0xFFU) << 12U;
    }
  }
  site.body = site.entry + site.entry_size + (thumb ? 1U : 0U);
  if (site.entry % site.entry_size != 0U) {
    return no(); // could not change at one moment
  }
  const std::uint32_t now = site.entry_size == 2U ? two : four;
  if (now == site.branch) {
    site.state = patch_state::redirected;
  } else if (now != site.nop && site.state != patch_state::two_nops) {
    if (Arch != arch_id::arm || thumb || now != 0xE1A00000U) { // mov r0, r0: the NOP before ARMv6K
      return no();
    }
  }

  // The slot is there, or room for it.
  const std::size_t first = before - static_cast<std::size_t>(base - site.slot);
  site.slot_ready = true;
  for (std::size_t i = 0; i < site.slot_size; ++i) {
    site.slot_ready = site.slot_ready && text[first + i] == site.code[i];
  }
  if (site.slot_ready) {
    return site;
  }
  if (site.state == patch_state::redirected) {
    return no();
  }
  for (std::size_t end = before; end > first;) {
    const std::size_t n = nop_before(Arch, text, end);
    if (n == 0U) {
      return no();
    }
    end -= n;
  }
  return site;
}

} // namespace microlinker::arch
