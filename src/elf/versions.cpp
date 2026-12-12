// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/elf/versions.hpp>

#include <reloco/int_ops.hpp>

#include <cstdint>

namespace microlinker::elf {

namespace {

// Elf_Verdef / Elf_Verdaux / Elf_Verneed / Elf_Vernaux have the same layout in ELF32 and ELF64.
inline constexpr std::uint16_t version_structure_revision = 1; // VER_DEF_CURRENT, VER_NEED_CURRENT

RELOCO_SAFE_MATH [[nodiscard]] reloco::result<std::uint64_t> try_at(std::uint64_t base, std::uint64_t offset) noexcept {
  return reloco::checked_add(base, offset);
}

[[nodiscard]] reloco::result<std::uint16_t> try_u16_at(const image_view &image, std::uint64_t base,
                                                       std::uint64_t offset) noexcept {
  const std::uint64_t at = RELOCO_TRY(try_at(base, offset));
  return image.try_read_u16(at);
}

[[nodiscard]] reloco::result<std::uint32_t> try_u32_at(const image_view &image, std::uint64_t base,
                                                       std::uint64_t offset) noexcept {
  const std::uint64_t at = RELOCO_TRY(try_at(base, offset));
  return image.try_read_u32(at);
}

[[nodiscard]] reloco::result<reloco::string_view> try_name(const image_view &image, const dynamic_info &dynamic,
                                                           std::uint32_t offset) noexcept {
  return image.try_string(dynamic.strtab.vaddr, dynamic.strtab.size, offset);
}

} // namespace

reloco::result<std::uint16_t> try_version_index(const image_view &image, const dynamic_info &dynamic,
                                                std::uint64_t symbol_index) noexcept {
  if (dynamic.versym == 0U) {
    return reloco::unexpected(reloco::error::not_found);
  }
  const std::uint64_t offset = RELOCO_TRY(reloco::checked_mul(symbol_index, std::uint64_t{2}));
  return try_u16_at(image, dynamic.versym, offset);
}

reloco::result<void> try_for_each_version_definition(const image_view &image, const dynamic_info &dynamic,
                                                     version_visitor<version_definition> visit) noexcept {
  if (dynamic.verdef == 0U) {
    return {};
  }
  std::uint64_t entry = dynamic.verdef;
  // DT_VERDEFNUM bounds the walk, so a cyclic vd_next chain cannot loop.
  for (std::uint64_t remaining = dynamic.verdefnum; remaining > 0U; --remaining) {
    if (RELOCO_TRY(try_u16_at(image, entry, 0)) != version_structure_revision) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    version_definition definition{};
    definition.flags = RELOCO_TRY(try_u16_at(image, entry, 2));
    definition.index = RELOCO_TRY(try_u16_at(image, entry, 4));
    const std::uint16_t aux_count = RELOCO_TRY(try_u16_at(image, entry, 6));
    definition.hash = RELOCO_TRY(try_u32_at(image, entry, 8));
    const std::uint32_t aux = RELOCO_TRY(try_u32_at(image, entry, 12));
    const std::uint32_t next = RELOCO_TRY(try_u32_at(image, entry, 16));
    if (aux_count == 0U) {
      return reloco::unexpected(reloco::error::invalid_argument); // a definition always names itself
    }
    const std::uint64_t aux_entry = RELOCO_TRY(try_at(entry, aux));
    const std::uint32_t name = RELOCO_TRY(try_u32_at(image, aux_entry, 0));
    definition.name = RELOCO_TRY(try_name(image, dynamic, name));
    if (!RELOCO_TRY(visit(definition)) || next == 0U) {
      break;
    }
    entry = RELOCO_TRY(try_at(entry, next));
  }
  return {};
}

reloco::result<void> try_for_each_version_requirement(const image_view &image, const dynamic_info &dynamic,
                                                      version_visitor<version_requirement> visit) noexcept {
  if (dynamic.verneed == 0U) {
    return {};
  }
  std::uint64_t entry = dynamic.verneed;
  // DT_VERNEEDNUM bounds the files, vn_cnt the versions of each, so cyclic chains cannot loop.
  for (std::uint64_t remaining = dynamic.verneednum; remaining > 0U; --remaining) {
    if (RELOCO_TRY(try_u16_at(image, entry, 0)) != version_structure_revision) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    const std::uint16_t aux_count = RELOCO_TRY(try_u16_at(image, entry, 2));
    const std::uint32_t file = RELOCO_TRY(try_u32_at(image, entry, 4));
    const std::uint32_t aux = RELOCO_TRY(try_u32_at(image, entry, 8));
    const std::uint32_t next = RELOCO_TRY(try_u32_at(image, entry, 12));
    version_requirement requirement{};
    requirement.file = RELOCO_TRY(try_name(image, dynamic, file));
    std::uint64_t aux_entry = RELOCO_TRY(try_at(entry, aux));
    for (std::uint16_t position = 0; position < aux_count; ++position) {
      requirement.hash = RELOCO_TRY(try_u32_at(image, aux_entry, 0));
      requirement.flags = RELOCO_TRY(try_u16_at(image, aux_entry, 4));
      const std::uint16_t other = RELOCO_TRY(try_u16_at(image, aux_entry, 6));
      const std::uint32_t name = RELOCO_TRY(try_u32_at(image, aux_entry, 8));
      const std::uint32_t aux_next = RELOCO_TRY(try_u32_at(image, aux_entry, 12));
      requirement.index = static_cast<std::uint16_t>(other & versym_index_mask);
      requirement.hidden = (other & versym_hidden) != 0U;
      requirement.name = RELOCO_TRY(try_name(image, dynamic, name));
      if (!RELOCO_TRY(visit(requirement))) {
        return {};
      }
      if (aux_next == 0U) {
        break;
      }
      aux_entry = RELOCO_TRY(try_at(aux_entry, aux_next));
    }
    if (next == 0U) {
      break;
    }
    entry = RELOCO_TRY(try_at(entry, next));
  }
  return {};
}

reloco::result<version_definition> try_find_version_definition(const image_view &image, const dynamic_info &dynamic,
                                                               std::uint16_t index) noexcept {
  version_definition found{};
  bool seen = false;
  auto match = [&found, &seen, index](const version_definition &definition) noexcept -> reloco::result<bool> {
    if (definition.index != index) {
      return true;
    }
    found = definition;
    seen = true;
    return false;
  };
  RELOCO_RETURN_IF_ERROR(try_for_each_version_definition(image, dynamic, match));
  if (!seen) {
    return reloco::unexpected(reloco::error::not_found);
  }
  return found;
}

reloco::result<version_definition> try_find_version_definition(const image_view &image, const dynamic_info &dynamic,
                                                               reloco::string_view name, std::uint32_t hash) noexcept {
  version_definition found{};
  bool seen = false;
  auto match = [&found, &seen, name, hash](const version_definition &definition) noexcept -> reloco::result<bool> {
    if (definition.hash != hash || definition.name != name) {
      return true;
    }
    found = definition;
    seen = true;
    return false;
  };
  RELOCO_RETURN_IF_ERROR(try_for_each_version_definition(image, dynamic, match));
  if (!seen) {
    return reloco::unexpected(reloco::error::not_found);
  }
  return found;
}

reloco::result<version_requirement> try_find_version_requirement(const image_view &image, const dynamic_info &dynamic,
                                                                 std::uint16_t index) noexcept {
  version_requirement found{};
  bool seen = false;
  auto match = [&found, &seen, index](const version_requirement &requirement) noexcept -> reloco::result<bool> {
    if (requirement.index != index) {
      return true;
    }
    found = requirement;
    seen = true;
    return false;
  };
  RELOCO_RETURN_IF_ERROR(try_for_each_version_requirement(image, dynamic, match));
  if (!seen) {
    return reloco::unexpected(reloco::error::not_found);
  }
  return found;
}

} // namespace microlinker::elf
