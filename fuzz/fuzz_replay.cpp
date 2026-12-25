// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Runs a fuzz target without libFuzzer: on each file named on the command line, then on deterministic mutations
// of it (truncations, and bytes overwritten in the headers and anywhere else). A regression test that runs in
// every configuration, including cross builds under emulation; a crash or a sanitizer report fails it.
//
// Usage: fuzz_replay [--mutations N] FILE...

#include <microlinker/log.hpp>
#include <microlinker/os/linux.hpp>

#include <reloco/array.hpp>
#include <reloco/command_line.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

// The library is built freestanding (RELOCO_KERNEL): reloco's stdio and descriptor files are not there, so this
// driver reads its inputs with std::ifstream and reports through the loader's own logger (the Linux backend).

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size);

namespace {

/// xorshift64: the same mutations on every host.
std::uint64_t next(std::uint64_t &state) {
  state ^= state << 13U;
  state ^= state >> 7U;
  state ^= state << 17U;
  return state;
}

void run(reloco::span<const std::uint8_t> input) {
  RELOCO_UNSAFE("the fuzz target reads size bytes at data, which the span holds, for the call") {
    LLVMFuzzerTestOneInput(input.data(), input.size());
  }
}

/// The whole file at @p path; empty when it cannot be read.
reloco::optional<std::vector<std::uint8_t>> read_file(std::string_view path) {
  std::ifstream stream(std::string(path), std::ios::binary);
  if (!stream) {
    return reloco::nullopt;
  }
  return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
}

/// One mutation of @p input, applied to @p mutated (a copy of it).
void mutate(reloco::span<const std::uint8_t> input, std::vector<std::uint8_t> &mutated, std::uint64_t &state) {
  const reloco::span<std::uint8_t> bytes(mutated);
  switch (next(state) % 4U) {
  case 0: // truncated
    mutated.resize(next(state) % input.size());
    break;
  case 1: // the file and program headers: the first 4 KiB
    for (unsigned count = 1U + next(state) % 4U; count > 0U; --count) {
      const std::size_t limit = input.size() < 4096U ? input.size() : 4096U;
      bytes[next(state) % limit] = static_cast<std::uint8_t>(next(state));
    }
    break;
  case 2: // anywhere
    for (unsigned count = 1U + next(state) % 16U; count > 0U; --count) {
      bytes[next(state) % input.size()] = static_cast<std::uint8_t>(next(state));
    }
    break;
  default: { // one word set to an interesting value: 0, all ones, a large offset
    constexpr reloco::array<std::uint8_t, 4> values{0x00, 0xff, 0x7f, 0x80};
    const std::uint8_t value = values[next(state) % values.size()];
    const std::size_t at = next(state) % input.size();
    const std::size_t end = at + 8U < bytes.size() ? at + 8U : bytes.size();
    bytes.subspan(at, end - at).fill(value);
    break;
  }
  }
}

} // namespace

int main(int argc, char **argv) {
  using backend = microlinker::os::os_backend_traits<microlinker::os::linux_backend_tag>;
  const auto context = backend::try_create_context();
  if (!context) {
    return 2;
  }
  const microlinker::log::logger<microlinker::os::linux_backend_tag> log{reloco::value_ref(*context)};
  reloco::command_line args;
  RELOCO_UNSAFE("main's own argc and argv") { args = reloco::command_line(argc, argv); }
  const unsigned long mutations = args.integer_of<unsigned long>("--mutations").value_or(200UL);
  std::size_t files = 0;
  for (std::size_t n = 0;; ++n) {
    const auto path = args.positional(n, {"--mutations"});
    if (!path) {
      break;
    }
    const auto input = read_file(path->to_std());
    if (!input) {
      log.error("fuzz_replay: cannot read {}", *path);
      return 2;
    }
    ++files;
    const reloco::span<const std::uint8_t> original(*input);
    run(original);
    if (original.empty()) {
      continue;
    }
    std::uint64_t state = 0x9e3779b97f4a7c15ULL ^ original.size();
    for (unsigned long round = 0; round < mutations; ++round) {
      std::vector<std::uint8_t> mutated = *input;
      mutate(original, mutated, state);
      run(reloco::span<const std::uint8_t>(mutated));
    }
  }
  log.info("fuzz_replay: {} files, {} mutations each", files, mutations);
  return files == 0U ? 2 : 0;
}
