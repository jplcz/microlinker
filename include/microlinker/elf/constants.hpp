// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file constants.hpp
 * @brief ELF constants (System V gABI) used by the parser and the loader.
 *
 * Values are plain integer constants rather than enums: they are compared against untrusted header fields
 * that may hold any value, and most sets (machines, dynamic tags) are open-ended.
 */

#include <microlinker/config.hpp>

#include <cstddef>
#include <cstdint>

namespace microlinker::elf {

// e_ident layout.
inline constexpr std::size_t ei_nident = 16;
inline constexpr std::size_t ei_class = 4;
inline constexpr std::size_t ei_data = 5;
inline constexpr std::size_t ei_version = 6;
inline constexpr std::size_t ei_osabi = 7;
inline constexpr std::size_t ei_abiversion = 8;

inline constexpr std::uint8_t elfmag0 = 0x7f;
inline constexpr std::uint8_t elfmag1 = 'E';
inline constexpr std::uint8_t elfmag2 = 'L';
inline constexpr std::uint8_t elfmag3 = 'F';

inline constexpr std::uint8_t elfclass32 = 1;
inline constexpr std::uint8_t elfclass64 = 2;

inline constexpr std::uint8_t elfdata2lsb = 1;
inline constexpr std::uint8_t elfdata2msb = 2;

inline constexpr std::uint8_t ev_current = 1;

// e_type.
inline constexpr std::uint16_t et_none = 0;
inline constexpr std::uint16_t et_rel = 1;
inline constexpr std::uint16_t et_exec = 2;
inline constexpr std::uint16_t et_dyn = 3;
inline constexpr std::uint16_t et_core = 4;

// e_machine: the architectures the loader targets.
inline constexpr std::uint16_t em_386 = 3;
inline constexpr std::uint16_t em_arm = 40;
inline constexpr std::uint16_t em_x86_64 = 62;
inline constexpr std::uint16_t em_aarch64 = 183;
inline constexpr std::uint16_t em_riscv = 243;

// Header sizes per class.
inline constexpr std::size_t elf32_ehdr_size = 52;
inline constexpr std::size_t elf64_ehdr_size = 64;
inline constexpr std::size_t elf32_phdr_size = 32;
inline constexpr std::size_t elf64_phdr_size = 56;

// p_type.
inline constexpr std::uint32_t pt_null = 0;
inline constexpr std::uint32_t pt_load = 1;
inline constexpr std::uint32_t pt_dynamic = 2;
inline constexpr std::uint32_t pt_interp = 3;
inline constexpr std::uint32_t pt_note = 4;
inline constexpr std::uint32_t pt_shlib = 5;
inline constexpr std::uint32_t pt_phdr = 6;
inline constexpr std::uint32_t pt_tls = 7;
inline constexpr std::uint32_t pt_gnu_eh_frame = 0x6474e550;
inline constexpr std::uint32_t pt_gnu_stack = 0x6474e551;
inline constexpr std::uint32_t pt_gnu_relro = 0x6474e552;
inline constexpr std::uint32_t pt_gnu_property = 0x6474e553;

// p_flags.
inline constexpr std::uint32_t pf_x = 0x1;
inline constexpr std::uint32_t pf_w = 0x2;
inline constexpr std::uint32_t pf_r = 0x4;

// d_tag.
inline constexpr std::int64_t dt_null = 0;
inline constexpr std::int64_t dt_needed = 1;
inline constexpr std::int64_t dt_pltrelsz = 2;
inline constexpr std::int64_t dt_pltgot = 3;
inline constexpr std::int64_t dt_hash = 4;
inline constexpr std::int64_t dt_strtab = 5;
inline constexpr std::int64_t dt_symtab = 6;
inline constexpr std::int64_t dt_rela = 7;
inline constexpr std::int64_t dt_relasz = 8;
inline constexpr std::int64_t dt_relaent = 9;
inline constexpr std::int64_t dt_strsz = 10;
inline constexpr std::int64_t dt_syment = 11;
inline constexpr std::int64_t dt_init = 12;
inline constexpr std::int64_t dt_fini = 13;
inline constexpr std::int64_t dt_soname = 14;
inline constexpr std::int64_t dt_rpath = 15;
inline constexpr std::int64_t dt_symbolic = 16;
inline constexpr std::int64_t dt_rel = 17;
inline constexpr std::int64_t dt_relsz = 18;
inline constexpr std::int64_t dt_relent = 19;
inline constexpr std::int64_t dt_pltrel = 20;
inline constexpr std::int64_t dt_debug = 21;
inline constexpr std::int64_t dt_textrel = 22;
inline constexpr std::int64_t dt_jmprel = 23;
inline constexpr std::int64_t dt_bind_now = 24;
inline constexpr std::int64_t dt_init_array = 25;
inline constexpr std::int64_t dt_fini_array = 26;
inline constexpr std::int64_t dt_init_arraysz = 27;
inline constexpr std::int64_t dt_fini_arraysz = 28;
inline constexpr std::int64_t dt_runpath = 29;
inline constexpr std::int64_t dt_flags = 30;
inline constexpr std::int64_t dt_preinit_array = 32;
inline constexpr std::int64_t dt_preinit_arraysz = 33;
inline constexpr std::int64_t dt_relrsz = 35;
inline constexpr std::int64_t dt_relr = 36;
inline constexpr std::int64_t dt_relrent = 37;
inline constexpr std::int64_t dt_gnu_hash = 0x6ffffef5;
inline constexpr std::int64_t dt_versym = 0x6ffffff0;
inline constexpr std::int64_t dt_relacount = 0x6ffffff9;
inline constexpr std::int64_t dt_relcount = 0x6ffffffa;
inline constexpr std::int64_t dt_flags_1 = 0x6ffffffb;
inline constexpr std::int64_t dt_auxiliary = 0x7ffffffd; ///< An auxiliary filtee's name (string table offset).
inline constexpr std::int64_t dt_filter = 0x7fffffff;    ///< A standard filtee's name (string table offset).
inline constexpr std::int64_t dt_verdef = 0x6ffffffc;
inline constexpr std::int64_t dt_verdefnum = 0x6ffffffd;
inline constexpr std::int64_t dt_verneed = 0x6ffffffe;
inline constexpr std::int64_t dt_verneednum = 0x6fffffff;

// DT_FLAGS / DT_FLAGS_1 bits the loader honours.
inline constexpr unsigned long df_origin = 0x1;
inline constexpr unsigned long df_symbolic = 0x2;
inline constexpr unsigned long df_textrel = 0x4;
inline constexpr unsigned long df_bind_now = 0x8;
inline constexpr unsigned long df_static_tls = 0x10;
inline constexpr unsigned long df_1_now = 0x1;
inline constexpr unsigned long df_1_global = 0x2;
inline constexpr unsigned long df_1_nodelete = 0x8;
inline constexpr unsigned long df_1_noopen = 0x40;
inline constexpr unsigned long df_1_pie = 0x08000000;

} // namespace microlinker::elf
