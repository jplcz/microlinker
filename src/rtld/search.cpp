// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/rtld/search.hpp>

#include <cstddef>

namespace microlinker::rtld {

reloco::string_view directory_of(reloco::string_view path) noexcept {
  const std::size_t slash = path.rfind('/');
  if (slash == reloco::string_view::npos) {
    return ".";
  }
  if (slash == 0U) {
    return "/";
  }
  return path.substr(0, slash);
}

reloco::string_view file_name_of(reloco::string_view path) noexcept {
  const std::size_t slash = path.rfind('/');
  return slash == reloco::string_view::npos ? path : path.substr(slash + 1U);
}

bool next_path_entry(reloco::string_view &list, reloco::string_view &entry, bool &more) noexcept {
  if (!more) {
    return false;
  }
  const std::size_t colon = list.find(':');
  if (colon == reloco::string_view::npos) {
    entry = list;
    list = reloco::string_view();
    more = false;
  } else {
    entry = list.substr(0, colon);
    list = list.substr(colon + 1U);
  }
  return true;
}

bool trusted_entry(reloco::string_view entry) noexcept {
  return entry.starts_with('/') && entry.find('$') == reloco::string_view::npos;
}

namespace {

reloco::result<void> append(path_buffer &out, reloco::string_view part) noexcept {
  if (!out.try_append(part).has_value()) {
    return reloco::unexpected(reloco::error::capacity_exceeded);
  }
  return {};
}

} // namespace

reloco::result<void> try_build_candidate(reloco::string_view entry, reloco::string_view origin,
                                         reloco::string_view name, path_buffer &out) noexcept {
  out.clear();
  if (entry.empty()) {
    entry = "."; // an empty entry is the current directory, as in glibc
  }
  reloco::string_view rest = entry;
  while (!rest.empty()) {
    const std::size_t dollar = rest.find('$');
    if (dollar == reloco::string_view::npos) {
      RELOCO_RETURN_IF_ERROR(append(out, rest));
      break;
    }
    RELOCO_RETURN_IF_ERROR(append(out, rest.substr(0, dollar)));
    rest = rest.substr(dollar);
    if (rest.starts_with("${ORIGIN}")) {
      rest = rest.substr(9);
    } else if (rest.starts_with("$ORIGIN") &&
               (rest.size() == 7U || rest[7] == '/')) { // `$ORIGINAL` is a different (unsupported) token
      rest = rest.substr(7);
    } else {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    RELOCO_RETURN_IF_ERROR(append(out, origin));
  }
  if (!out.view().ends_with('/')) {
    RELOCO_RETURN_IF_ERROR(append(out, "/"));
  }
  RELOCO_RETURN_IF_ERROR(append(out, name));
  return {};
}

} // namespace microlinker::rtld
