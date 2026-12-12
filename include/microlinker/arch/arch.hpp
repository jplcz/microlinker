// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file arch.hpp
 * @brief Per-architecture ELF facts: machine, class, relocation numbers and TLS layout.
 *
 * `arch_traits<arch_id::x>` is a compile-time description of one target, so relocation processing and TLS
 * setup are written once and instantiated per architecture. Every value comes from the architecture's psABI.
 *
 * Relocation types that an architecture does not define are `reloc_absent`. RISC-V, for example, has no
 * `GLOB_DAT`: GOT entries use the plain word relocation (`R_RISCV_32`/`R_RISCV_64`) instead.
 */

#include <microlinker/config.hpp>
#include <microlinker/elf/constants.hpp>
#include <microlinker/elf/elf_file.hpp>

#include <reloco/lifetime.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::arch {

/** @brief Architectures the loader supports. */
enum class arch_id : std::uint8_t {
  x86,
  x86_64,
  arm,
  aarch64,
  riscv32,
  riscv64,
};

/**
 * @brief TLS data structure variant (Drepper, "ELF Handling For Thread-Local Storage").
 *
 * Variant I places the TLS blocks after the thread pointer (Arm, AArch64, RISC-V); variant II places them
 * before it, with the TCB at the thread pointer (x86, x86-64).
 */
enum class tls_variant : std::uint8_t {
  variant_1,
  variant_2,
};

/** @brief Marks a relocation type the architecture does not define. */
inline constexpr std::uint32_t reloc_absent = 0xffffffffU;

/** @brief Dynamic relocation types the loader processes. */
struct RELOCO_COPYABLE dynamic_relocations {
  std::uint32_t none = reloc_absent;
  std::uint32_t word = reloc_absent;       ///< S + A, one address-sized word.
  std::uint32_t copy = reloc_absent;       ///< Copy the symbol's initial data into the executable.
  std::uint32_t glob_dat = reloc_absent;   ///< GOT entry: S (+ A).
  std::uint32_t jump_slot = reloc_absent;  ///< PLT GOT entry: S, or a lazy-binding stub.
  std::uint32_t relative = reloc_absent;   ///< B + A.
  std::uint32_t irelative = reloc_absent;  ///< Result of calling the resolver at B + A.
  std::uint32_t tls_dtpmod = reloc_absent; ///< TLS module id.
  std::uint32_t tls_dtpoff = reloc_absent; ///< Offset within the module's TLS block.
  std::uint32_t tls_tpoff = reloc_absent;  ///< Offset from the thread pointer (static TLS).
  std::uint32_t tls_desc = reloc_absent;   ///< TLS descriptor.
  std::uint32_t tls_tpoff_neg = reloc_absent; ///< `tls_tpoff` negated (i386's `R_386_TLS_TPOFF32`).
};

/**
 * @brief Compile-time facts about one architecture. Specialized below for every `arch_id`.
 *
 * Members of every specialization:
 * - `machine`, `file_class`: the `e_machine` and `EI_CLASS` of native images;
 * - `pointer_size`: bytes in an address;
 * - `uses_rela`: dynamic relocations carry an explicit addend (`DT_RELA`) rather than an implicit one (`DT_REL`);
 * - `relocations`: the `dynamic_relocations` numbers;
 * - `tls`: the TLS variant;
 * - `tls_tcb_size`: variant I only, bytes between the thread pointer and the first TLS block (0 for variant II);
 * - `tls_dtv_offset`: bias the psABI adds to DTP-relative offsets (`0x800` on RISC-V, 0 elsewhere);
 * - `tls_dtv_slot`: where the thread's DTV pointer lives, in bytes from the thread pointer. Fixed by the ABI
 *   microlinker shares with libc (`rtld_abi.h`): the word after the self pointer on x86, the first TCB word on
 *   Arm and AArch64, the word just below the thread pointer on RISC-V.
 */
template <arch_id Arch> struct arch_traits;

template <> struct arch_traits<arch_id::x86> {
  static constexpr std::uint16_t machine = elf::em_386;
  static constexpr elf::elf_class file_class = elf::elf_class::elf32;
  static constexpr std::size_t pointer_size = 4;
  static constexpr bool uses_rela = false;
  static constexpr dynamic_relocations relocations{
      .none = 0,        // R_386_NONE
      .word = 1,        // R_386_32
      .copy = 5,        // R_386_COPY
      .glob_dat = 6,    // R_386_GLOB_DAT
      .jump_slot = 7,   // R_386_JMP_SLOT
      .relative = 8,    // R_386_RELATIVE
      .irelative = 42,  // R_386_IRELATIVE
      .tls_dtpmod = 35, // R_386_TLS_DTPMOD32
      .tls_dtpoff = 36, // R_386_TLS_DTPOFF32
      .tls_tpoff = 14,  // R_386_TLS_TPOFF (negative offset; R_386_TLS_TPOFF32 = 37 is the positive form)
      .tls_desc = 41,   // R_386_TLS_DESC
      .tls_tpoff_neg = 37, // R_386_TLS_TPOFF32
  };
  static constexpr tls_variant tls = tls_variant::variant_2;
  static constexpr std::size_t tls_tcb_size = 0;
  static constexpr unsigned long tls_dtv_offset = 0;
  static constexpr std::ptrdiff_t tls_dtv_slot = 4;
};

template <> struct arch_traits<arch_id::x86_64> {
  static constexpr std::uint16_t machine = elf::em_x86_64;
  static constexpr elf::elf_class file_class = elf::elf_class::elf64;
  static constexpr std::size_t pointer_size = 8;
  static constexpr bool uses_rela = true;
  static constexpr dynamic_relocations relocations{
      .none = 0,        // R_X86_64_NONE
      .word = 1,        // R_X86_64_64
      .copy = 5,        // R_X86_64_COPY
      .glob_dat = 6,    // R_X86_64_GLOB_DAT
      .jump_slot = 7,   // R_X86_64_JUMP_SLOT
      .relative = 8,    // R_X86_64_RELATIVE
      .irelative = 37,  // R_X86_64_IRELATIVE
      .tls_dtpmod = 16, // R_X86_64_DTPMOD64
      .tls_dtpoff = 17, // R_X86_64_DTPOFF64
      .tls_tpoff = 18,  // R_X86_64_TPOFF64
      .tls_desc = 36,   // R_X86_64_TLSDESC
  };
  static constexpr tls_variant tls = tls_variant::variant_2;
  static constexpr std::size_t tls_tcb_size = 0;
  static constexpr unsigned long tls_dtv_offset = 0;
  static constexpr std::ptrdiff_t tls_dtv_slot = 8;
};

template <> struct arch_traits<arch_id::arm> {
  static constexpr std::uint16_t machine = elf::em_arm;
  static constexpr elf::elf_class file_class = elf::elf_class::elf32;
  static constexpr std::size_t pointer_size = 4;
  static constexpr bool uses_rela = false;
  static constexpr dynamic_relocations relocations{
      .none = 0,         // R_ARM_NONE
      .word = 2,         // R_ARM_ABS32
      .copy = 20,        // R_ARM_COPY
      .glob_dat = 21,    // R_ARM_GLOB_DAT
      .jump_slot = 22,   // R_ARM_JUMP_SLOT
      .relative = 23,    // R_ARM_RELATIVE
      .irelative = 160,  // R_ARM_IRELATIVE
      .tls_dtpmod = 17,  // R_ARM_TLS_DTPMOD32
      .tls_dtpoff = 18,  // R_ARM_TLS_DTPOFF32
      .tls_tpoff = 19,   // R_ARM_TLS_TPOFF32
      .tls_desc = 13,    // R_ARM_TLS_DESC
  };
  static constexpr tls_variant tls = tls_variant::variant_1;
  static constexpr std::size_t tls_tcb_size = 8;
  static constexpr unsigned long tls_dtv_offset = 0;
  static constexpr std::ptrdiff_t tls_dtv_slot = 0;
};

template <> struct arch_traits<arch_id::aarch64> {
  static constexpr std::uint16_t machine = elf::em_aarch64;
  static constexpr elf::elf_class file_class = elf::elf_class::elf64;
  static constexpr std::size_t pointer_size = 8;
  static constexpr bool uses_rela = true;
  static constexpr dynamic_relocations relocations{
      .none = 0,           // R_AARCH64_NONE
      .word = 257,         // R_AARCH64_ABS64
      .copy = 1024,        // R_AARCH64_COPY
      .glob_dat = 1025,    // R_AARCH64_GLOB_DAT
      .jump_slot = 1026,   // R_AARCH64_JUMP_SLOT
      .relative = 1027,    // R_AARCH64_RELATIVE
      .irelative = 1032,   // R_AARCH64_IRELATIVE
      .tls_dtpmod = 1028,  // R_AARCH64_TLS_DTPMOD
      .tls_dtpoff = 1029,  // R_AARCH64_TLS_DTPREL
      .tls_tpoff = 1030,   // R_AARCH64_TLS_TPREL
      .tls_desc = 1031,    // R_AARCH64_TLSDESC
  };
  static constexpr tls_variant tls = tls_variant::variant_1;
  static constexpr std::size_t tls_tcb_size = 16;
  static constexpr unsigned long tls_dtv_offset = 0;
  static constexpr std::ptrdiff_t tls_dtv_slot = 0;
};

template <> struct arch_traits<arch_id::riscv32> {
  static constexpr std::uint16_t machine = elf::em_riscv;
  static constexpr elf::elf_class file_class = elf::elf_class::elf32;
  static constexpr std::size_t pointer_size = 4;
  static constexpr bool uses_rela = true;
  static constexpr dynamic_relocations relocations{
      .none = 0,        // R_RISCV_NONE
      .word = 1,        // R_RISCV_32
      .copy = 4,        // R_RISCV_COPY
      .glob_dat = 1,    // no R_RISCV_GLOB_DAT: GOT entries use R_RISCV_32
      .jump_slot = 5,   // R_RISCV_JUMP_SLOT
      .relative = 3,    // R_RISCV_RELATIVE
      .irelative = 58,  // R_RISCV_IRELATIVE
      .tls_dtpmod = 6,  // R_RISCV_TLS_DTPMOD32
      .tls_dtpoff = 8,  // R_RISCV_TLS_DTPREL32
      .tls_tpoff = 10,  // R_RISCV_TLS_TPREL32
      .tls_desc = 12,   // R_RISCV_TLSDESC
  };
  static constexpr tls_variant tls = tls_variant::variant_1;
  static constexpr std::size_t tls_tcb_size = 0;
  static constexpr unsigned long tls_dtv_offset = 0x800;
  static constexpr std::ptrdiff_t tls_dtv_slot = -4;
};

template <> struct arch_traits<arch_id::riscv64> {
  static constexpr std::uint16_t machine = elf::em_riscv;
  static constexpr elf::elf_class file_class = elf::elf_class::elf64;
  static constexpr std::size_t pointer_size = 8;
  static constexpr bool uses_rela = true;
  static constexpr dynamic_relocations relocations{
      .none = 0,        // R_RISCV_NONE
      .word = 2,        // R_RISCV_64
      .copy = 4,        // R_RISCV_COPY
      .glob_dat = 2,    // no R_RISCV_GLOB_DAT: GOT entries use R_RISCV_64
      .jump_slot = 5,   // R_RISCV_JUMP_SLOT
      .relative = 3,    // R_RISCV_RELATIVE
      .irelative = 58,  // R_RISCV_IRELATIVE
      .tls_dtpmod = 7,  // R_RISCV_TLS_DTPMOD64
      .tls_dtpoff = 9,  // R_RISCV_TLS_DTPREL64
      .tls_tpoff = 11,  // R_RISCV_TLS_TPREL64
      .tls_desc = 12,   // R_RISCV_TLSDESC
  };
  static constexpr tls_variant tls = tls_variant::variant_1;
  static constexpr std::size_t tls_tcb_size = 0;
  static constexpr unsigned long tls_dtv_offset = 0x800;
  static constexpr std::ptrdiff_t tls_dtv_slot = -8;
};

/** @brief True when `file` was built for `Arch` (machine and class). */
template <arch_id Arch> [[nodiscard]] bool matches(const elf::elf_file &file RELOCO_COPIES) noexcept {
  return file.header().machine == arch_traits<Arch>::machine && file.file_class() == arch_traits<Arch>::file_class;
}

} // namespace microlinker::arch
