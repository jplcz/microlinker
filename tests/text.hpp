// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// Strings the tests compare, and what /proc/self/maps says.

#include <reloco/string_view.hpp>

#include <fstream>
#include <string>

namespace microlinker::test {

inline std::string str(reloco::string_view text) {
  std::string copy;
  copy.reserve(text.size());
  for (const char c : text) {
    copy.push_back(c);
  }
  return copy;
}

/// The directory of the file at `path`.
inline std::string directory(reloco::string_view path) {
  const std::string text = str(path);
  return text.substr(0, text.rfind('/'));
}

/// The /proc/self/maps line covering `address`, empty if none.
inline std::string maps_line_of(unsigned long address) {
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    const std::size_t dash = line.find('-');
    if (dash == std::string::npos) {
      continue;
    }
    const unsigned long long low = std::stoull(line.substr(0, dash), nullptr, 16);
    const unsigned long long high = std::stoull(line.substr(dash + 1U), nullptr, 16);
    if (address >= low && address < high) {
      return line;
    }
  }
  return {};
}

/// Permissions ("r--p", "rw-p", ...) of the mapping holding `address`, empty if none does.
inline std::string permissions_at(unsigned long address) {
  const std::string line = maps_line_of(address);
  const std::size_t space = line.find(' ');
  return space == std::string::npos ? std::string() : line.substr(space + 1U, 4);
}

} // namespace microlinker::test
