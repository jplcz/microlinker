// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Fuzz target for everything the loader reads from a file: the ELF headers, then, with the PT_LOAD segments laid
// out in a buffer as a loader would map them, PT_DYNAMIC (names, filtees, paths), the dynamic symbol table and
// its hash tables, symbol versions, notes, and the relocation engine itself (for images of the host's
// architecture), all against a view restricted to the segments.
//
// Every input must come back with a result or an error: no crash, no out-of-bounds access, no undefined
// behaviour, no hang. Built with libFuzzer (the `fuzz` preset), or as a replay of files and deterministic
// mutations of them (fuzz_replay.cpp, run by ctest in every configuration).

#include <microlinker/arch/arch.hpp>
#include <microlinker/elf/constants.hpp>
#include <microlinker/elf/dynamic.hpp>
#include <microlinker/elf/elf_file.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/elf/note.hpp>
#include <microlinker/elf/symbols.hpp>
#include <microlinker/elf/versions.hpp>
#include <microlinker/rtld/relocate.hpp>

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>
#include <vector>

// Buffers are std::vector: the library is built freestanding (RELOCO_KERNEL), where reloco's default allocator
// has no heap behind it. Every access goes through a reloco::span of one.

namespace {

namespace elf = microlinker::elf;
namespace rtld = microlinker::rtld;
namespace arch = microlinker::arch;

constexpr unsigned long max_image = 16UL << 20U;  // larger layouts are skipped, not mapped
constexpr unsigned long max_entries = 1UL << 14U; // symbols, relocations and versions walked per input

/// The segments of `file` laid out by link-time address, as a loader maps them (zero-filled past `p_filesz`).
struct laid_out {
  std::vector<std::byte> memory;
  std::vector<elf::segment_access> segments;
  unsigned long base = 0;
};

bool try_lay_out(const elf::elf_file &file, laid_out &out) {
  unsigned long low = ~0UL;
  unsigned long high = 0;
  for (std::size_t index = 0; index < file.program_header_count(); ++index) {
    const elf::program_header phdr = file.program_header_at(index);
    if (phdr.type != elf::pt_load || phdr.memsz == 0U) {
      continue;
    }
    if (phdr.vaddr + phdr.memsz < phdr.vaddr) { // the parser rejects wrapping ranges; check anyway
      return false;
    }
    low = phdr.vaddr < low ? phdr.vaddr : low;
    high = phdr.vaddr + phdr.memsz > high ? phdr.vaddr + phdr.memsz : high;
  }
  if (low >= high || high - low > max_image) {
    return false;
  }
  out.base = low;
  out.memory.assign(high - low, std::byte{0});
  const reloco::span<std::byte> memory(out.memory);
  for (std::size_t index = 0; index < file.program_header_count(); ++index) {
    const elf::program_header phdr = file.program_header_at(index);
    if (phdr.type != elf::pt_load || phdr.memsz == 0U) {
      continue;
    }
    auto bytes = file.try_segment_bytes(phdr);
    if (bytes.has_value()) {
      const std::size_t length = bytes->size() < phdr.memsz ? bytes->size() : phdr.memsz;
      memory.subspan(phdr.vaddr - low, length).copy_from(bytes->first(length));
    }
    out.segments.push_back(elf::segment_access{.vaddr = phdr.vaddr,
                                               .size = phdr.memsz,
                                               .writable = (phdr.flags & elf::pf_w) != 0U,
                                               .flags = static_cast<std::uint8_t>(phdr.flags & 0xffU)});
  }
  return true;
}

void walk_versions(const elf::image_view &view, const elf::dynamic_info &dynamic) {
  unsigned long visited = 0;
  auto definition_visitor = [&view, &dynamic,
                             &visited](const elf::version_definition &definition) noexcept -> reloco::result<bool> {
    static_cast<void>(elf::try_find_version_definition(view, dynamic, definition.name, definition.hash));
    static_cast<void>(elf::try_find_version_definition(view, dynamic, definition.index));
    return ++visited < max_entries;
  };
  static_cast<void>(elf::try_for_each_version_definition(view, dynamic, definition_visitor));
  visited = 0;
  auto requirement_visitor = [&view, &dynamic,
                              &visited](const elf::version_requirement &requirement) noexcept -> reloco::result<bool> {
    static_cast<void>(elf::try_find_version_requirement(view, dynamic, requirement.index));
    return ++visited < max_entries;
  };
  static_cast<void>(elf::try_for_each_version_requirement(view, dynamic, requirement_visitor));
}

void walk_symbols(const elf::image_view &view, const elf::dynamic_info &dynamic) {
  auto count = elf::try_symbol_count(view, dynamic);
  const unsigned long symbols = count.has_value() ? (*count < max_entries ? *count : max_entries) : 64UL;
  for (unsigned long index = 0; index < symbols; ++index) {
    auto sym = elf::try_read_symbol(view, dynamic, index);
    if (!sym.has_value()) {
      break;
    }
    auto name = elf::try_symbol_name(view, dynamic, *sym);
    if (!name.has_value()) {
      continue;
    }
    static_cast<void>(elf::try_version_index(view, dynamic, index));
    // Look every name up, by both hash functions' tables, unversioned and in a version that rarely exists.
    static_cast<void>(elf::try_find_symbol(view, dynamic, *name));
    static_cast<void>(elf::try_find_symbol(view, dynamic, *name,
                                           elf::version_request{.name = "FUZZ_1.0",
                                                                .hash = elf::sysv_hash("FUZZ_1.0"),
                                                                .hidden = (index & 1U) != 0U}));
  }
  static_cast<void>(elf::try_find_symbol(view, dynamic, "")); // and a name no table holds
}

/// Relocates the image in the buffer the way the loader would, with every symbol bound to a made-up address.
/// Images with IRELATIVE are left out: those call into the image, which a fuzzer must not do.
void relocate(const elf::image_view &view, const elf::dynamic_info &dynamic) {
  constexpr arch::arch_id host = arch::host_arch;
  constexpr arch::dynamic_relocations types = arch::arch_traits<host>::relocations;
  if (view.file_class() != arch::arch_traits<host>::file_class) {
    return;
  }
  const unsigned long word = view.word_size();
  struct table {
    elf::table_range range;
    bool rela;
  };
  const reloco::array<table, 3> tables{
      {{dynamic.rel, false}, {dynamic.rela, true}, {dynamic.jmprel, dynamic.jmprel_is_rela}}};
  for (const table &t : tables) {
    const unsigned long entry = word * (t.rela ? 3UL : 2UL);
    const unsigned long entries = t.range.size / entry;
    for (unsigned long index = 0; index < entries; ++index) {
      if (index >= max_entries) {
        return; // too many to scan: skip relocating
      }
      auto at = rtld::detail::try_record_address(t.range, index, entry);
      auto r = at.has_value() ? rtld::detail::try_read_relocation(view, *at, t.rela)
                              : reloco::result<rtld::detail::relocation>(reloco::unexpected(at.error()));
      if (r.has_value() && r->type == types.irelative) {
        return;
      }
    }
  }
  auto resolve = [](std::uint32_t index, const elf::symbol &sym,
                    rtld::symbol_lookup lookup) noexcept -> reloco::result<rtld::symbol_binding> {
    if (lookup == rtld::symbol_lookup::copy || (index % 7U) == 6U) {
      return reloco::unexpected(reloco::error::not_found); // COPY would read the made-up address
    }
    return rtld::symbol_binding{.address = 0x10000UL + index * 16UL,
                                .value = sym.value,
                                .size = sym.size,
                                .tls_module = index % 3U,
                                .tls_offset = index * 8UL,
                                .tls_static = (index & 1U) != 0U};
  };
  rtld::relocation_context context{};
  context.tls_self = rtld::symbol_binding{.tls_module = 1, .tls_offset = 64, .tls_static = true};
  static_cast<void>(rtld::try_relocate<host>(view, dynamic, 0x400000UL, resolve, context));
}

/// One input, as cargo-fuzz's `fuzz_target!(|data: &[u8]| ...)` sees it.
void fuzz_one(reloco::span<const std::byte> input) {
  // A private copy: the relocation pass writes, and the parser must not depend on the input staying put.
  std::vector<std::byte> bytes(input.size());
  reloco::span<std::byte>(bytes).copy_from(input);
  auto file = elf::elf_file::try_parse(reloco::span<const std::byte>(bytes));
  if (!file.has_value()) {
    return;
  }
  for (std::size_t index = 0; index < file->program_header_count(); ++index) {
    auto phdr = file->try_program_header(index);
    if (phdr.has_value()) {
      auto segment = file->try_segment_bytes(*phdr);
      if (segment.has_value() && phdr->type == elf::pt_note) {
        static_cast<void>(elf::find_gnu_build_id(*segment, phdr->vaddr, phdr->align));
      }
    }
  }
  laid_out image;
  if (!try_lay_out(*file, image)) {
    return;
  }
  const elf::image_view view(reloco::span<std::byte>(image.memory), image.base, file->file_class(), file->order(),
                             reloco::span<const elf::segment_access>(image.segments));
  for (std::size_t index = 0; index < file->program_header_count(); ++index) {
    const elf::program_header phdr = file->program_header_at(index);
    if (phdr.type != elf::pt_dynamic) {
      continue;
    }
    auto dynamic = elf::dynamic_info::try_parse(view, phdr.vaddr, phdr.memsz);
    if (!dynamic.has_value()) {
      continue;
    }
    for (std::size_t needed = 0; needed < dynamic->needed_count && needed < max_entries; ++needed) {
      static_cast<void>(dynamic->try_needed(view, needed));
    }
    for (std::size_t filtee = 0; filtee < dynamic->filtee_count && filtee < max_entries; ++filtee) {
      static_cast<void>(dynamic->try_filtee(view, filtee));
    }
    static_cast<void>(dynamic->try_soname(view));
    static_cast<void>(dynamic->try_rpath(view));
    static_cast<void>(dynamic->try_runpath(view));
    static_cast<void>(dynamic->bind_now());
    walk_symbols(view, *dynamic);
    walk_versions(view, *dynamic);
    relocate(view, *dynamic);
  }
}

} // namespace

extern "C" RELOCO_UNSAFE_ATTR("libFuzzer's entry point, which this fuzz target defines once") int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  reloco::span<const std::uint8_t> input;
  RELOCO_UNSAFE("libFuzzer passes size readable bytes at data, alive for the call") {
    input = reloco::span<const std::uint8_t>(data, size);
  }
  fuzz_one(input.as_bytes());
  return 0;
}
