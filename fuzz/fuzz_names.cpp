// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Fuzz target for the small formats around ELF files: search paths, which come from the files and from the
// environment, and signatures at the end of a file.
//
// Input: one byte that picks which, then the file with its signature; or lines with a list of directories, the
// directory of the object, and the name of a library.
// Checks beyond "no crash": the parts of a signed file are all of it, and in order; the entries of a list are all of
// it; a path that was built begins with its directory, ends with the name, and is not longer than allowed.

#include <microlinker/rtld/image_signature.hpp>
#include <microlinker/rtld/search.hpp>

#include <reloco/array.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace {

namespace rtld = microlinker::rtld;

void check(bool holds, [[maybe_unused]] const char *what) { RELOCO_ASSERT_MSG(holds, what); }

void signatures(reloco::span<const std::byte> file) {
  const auto image = rtld::try_split_signature(file);
  if (!image) {
    check(image.error() == reloco::error::not_found || image.error() == reloco::error::invalid_argument,
          "one of the two errors that are documented");
    return;
  }
  std::size_t at = 0;
  for (const auto part : {image->content, image->key_name, image->signature}) {
    check(file.subspan(at).starts_with(part), "the parts are in order");
    at += part.size();
  }
  check(file.size() - at == rtld::signature_trailer_size, "the parts are all of the file");
  const auto trailer = rtld::signature_trailer(static_cast<std::uint32_t>(image->signature.size()),
                                               static_cast<std::uint16_t>(image->key_name.size()));
  check(file.subspan(at).equals(trailer.as_span()), "the trailer says the same when it is written again");
}

void paths(reloco::string_view text) {
  auto line = [&text] {
    const std::size_t end = text.find('\n');
    const reloco::string_view out = text.substr(0, end);
    text = end == reloco::string_view::npos ? reloco::string_view() : text.substr(end + 1U);
    return out;
  };
  const reloco::string_view all = line();
  const reloco::string_view object = line();
  const reloco::string_view name = line();
  const reloco::string_view origin = rtld::directory_of(object);
  check(!origin.empty(), "every file is in a directory");
  check(object.ends_with(rtld::file_name_of(object)), "the file name is the end of the path");
  check(rtld::file_name_of(object).find('/') == reloco::string_view::npos, "a file name has no directory");

  std::size_t length = 0;
  std::size_t entries = 0;
  reloco::string_view list = all;
  reloco::string_view entry;
  rtld::path_buffer path;
  for (bool more = !all.empty(); rtld::next_path_entry(list, entry, more);) {
    check(entry.find(':') == reloco::string_view::npos, "an entry is one directory");
    length += entry.size();
    ++entries;
    const auto built = rtld::try_build_candidate(entry, origin, name, path);
    if (!built) {
      const bool too_long = built.error() == reloco::error::capacity_exceeded;
      check(too_long || built.error() == reloco::error::unsupported_operation, "one of the two errors");
      check(too_long || !rtld::trusted_entry(entry), "an entry without tokens is always understood");
      continue;
    }
    check(path.view().size() <= rtld::max_path_length, "a path has a largest length");
    check(path.view().ends_with(name), "the name is at the end");
    check(!rtld::trusted_entry(entry) || path.view().starts_with(entry), "a directory without tokens is used as it is");
  }
  check(entries == 0U ? all.empty() : length + entries - 1U == all.size(), "the entries are the whole list");
}

void fuzz_one(reloco::span<const std::byte> input) {
  if (input.empty()) {
    return;
  }
  const auto rest = input.subspan(1U);
  if (static_cast<char>(input[0]) == 's') {
    signatures(rest);
  } else {
    paths(reloco::string_view::from_bytes(rest));
  }
}

} // namespace

extern "C" RELOCO_UNSAFE_ATTR(
    "libFuzzer's entry point, which this fuzz target defines once") int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                                                                               std::size_t size) {
  reloco::span<const std::uint8_t> input;
  RELOCO_UNSAFE("libFuzzer passes size readable bytes at data, alive for the call") {
    input = reloco::span<const std::uint8_t>(data, size);
  }
  fuzz_one(input.as_bytes());
  return 0;
}
