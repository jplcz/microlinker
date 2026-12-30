// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <microlinker/rtld/search.hpp>

#include <reloco/string_view.hpp>

#include "text.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

namespace rtld = microlinker::rtld;

std::vector<std::string> entries(reloco::string_view list) {
  std::vector<std::string> result;
  reloco::string_view entry{};
  bool more = !list.empty();
  while (rtld::next_path_entry(list, entry, more)) {
    result.push_back(microlinker::test::str(entry));
  }
  return result;
}

std::string build(reloco::string_view entry, reloco::string_view origin, reloco::string_view name) {
  rtld::path_buffer out{};
  auto built = rtld::try_build_candidate(entry, origin, name, out);
  return built.has_value() ? microlinker::test::str(out.view()) : std::string("<error>");
}

TEST(Search, SplitsPathsIntoDirectoryAndFileName) {
  EXPECT_EQ(rtld::directory_of("/usr/lib/libc.so.7"), "/usr/lib");
  EXPECT_EQ(rtld::directory_of("/libc.so"), "/");
  EXPECT_EQ(rtld::directory_of("libc.so"), ".");
  EXPECT_EQ(rtld::directory_of("lib/libc.so"), "lib");
  EXPECT_EQ(rtld::file_name_of("/usr/lib/libc.so.7"), "libc.so.7");
  EXPECT_EQ(rtld::file_name_of("libc.so"), "libc.so");
}

TEST(Search, SplitsColonSeparatedLists) {
  EXPECT_EQ(entries(""), std::vector<std::string>{});
  EXPECT_EQ(entries("/lib"), std::vector<std::string>{"/lib"});
  EXPECT_EQ(entries("/lib:/usr/lib"), (std::vector<std::string>{"/lib", "/usr/lib"}));
  EXPECT_EQ(entries("a::b"), (std::vector<std::string>{"a", "", "b"}));
  EXPECT_EQ(entries("a:"), (std::vector<std::string>{"a", ""}));
}

TEST(Search, BuildsCandidatesAndExpandsOrigin) {
  EXPECT_EQ(build("/usr/lib", "/opt/app", "libz.so.1"), "/usr/lib/libz.so.1");
  EXPECT_EQ(build("/usr/lib/", "/opt/app", "libz.so.1"), "/usr/lib/libz.so.1");
  EXPECT_EQ(build("", "/opt/app", "libz.so.1"), "./libz.so.1"); // empty entry: current directory
  EXPECT_EQ(build("$ORIGIN", "/opt/app", "libz.so.1"), "/opt/app/libz.so.1");
  EXPECT_EQ(build("$ORIGIN/../lib", "/opt/app/bin", "libz.so.1"), "/opt/app/bin/../lib/libz.so.1");
  EXPECT_EQ(build("${ORIGIN}/deps", "/opt/app", "libz.so.1"), "/opt/app/deps/libz.so.1");
  EXPECT_EQ(build("/a/$ORIGIN/b/$ORIGIN", "o", "x"), "/a/o/b/o/x");
}

TEST(Search, RejectsUnsupportedTokensAndOverlongPaths) {
  EXPECT_EQ(build("$LIB", "/opt", "x"), "<error>");
  EXPECT_EQ(build("/usr/$PLATFORM", "/opt", "x"), "<error>");
  EXPECT_EQ(build("$ORIGINAL", "/opt", "x"), "<error>"); // not $ORIGIN followed by "AL"
  const std::string long_dir(rtld::max_path_length, 'd');
  EXPECT_EQ(build(reloco::string_view(long_dir.data(), long_dir.size()), "/opt", "x"), "<error>");
}

TEST(Search, APathIsAsLongAsItMayBe) {
  rtld::path_buffer path;
  const std::string longest(rtld::max_path_length - 2U, 'd'); // and "/x"
  const reloco::string_view directory(longest.data(), longest.size());
  ASSERT_TRUE(rtld::try_build_candidate(directory, "/opt", "x", path).has_value());
  EXPECT_EQ(path.view().size(), rtld::max_path_length);
  const auto longer = rtld::try_build_candidate(directory, "/opt", "xy", path);
  ASSERT_FALSE(longer.has_value());
  EXPECT_EQ(longer.error(), reloco::error::capacity_exceeded);
}

} // namespace
