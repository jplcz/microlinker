// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Runs a fuzz target without libFuzzer: on each file named on the command line, then on deterministic mutations
// of it (truncations, and bytes overwritten in the headers and anywhere else). A regression test that runs in
// every configuration, including cross builds under emulation; a crash or a sanitizer report fails it.
//
// Usage: fuzz_replay [--mutations N] FILE...

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size);

namespace {

/// xorshift64: the same mutations on every host.
std::uint64_t next(std::uint64_t &state) {
  state ^= state << 13U;
  state ^= state >> 7U;
  state ^= state << 17U;
  return state;
}

void run(const std::vector<std::uint8_t> &input) { LLVMFuzzerTestOneInput(input.data(), input.size()); }

} // namespace

int main(int argc, char **argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  unsigned long mutations = 200;
  std::size_t files = 0;
  for (std::size_t index = 0; index < args.size(); ++index) {
    if (args[index] == "--mutations" && index + 1U < args.size()) {
      mutations = std::strtoul(args[++index].c_str(), nullptr, 10);
      continue;
    }
    std::ifstream stream(args[index], std::ios::binary);
    if (!stream) {
      std::fprintf(stderr, "fuzz_replay: cannot read %s\n", args[index].c_str());
      return 2;
    }
    const std::vector<std::uint8_t> input((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    ++files;
    run(input);
    if (input.empty()) {
      continue;
    }
    std::uint64_t state = 0x9e3779b97f4a7c15ULL ^ input.size();
    for (unsigned long round = 0; round < mutations; ++round) {
      std::vector<std::uint8_t> mutated = input;
      switch (next(state) % 4U) {
      case 0: // truncated
        mutated.resize(next(state) % input.size());
        break;
      case 1: // the file and program headers: the first 4 KiB
        for (unsigned count = 1U + next(state) % 4U; count > 0U; --count) {
          const std::size_t limit = input.size() < 4096U ? input.size() : 4096U;
          mutated[next(state) % limit] = static_cast<std::uint8_t>(next(state));
        }
        break;
      case 2: // anywhere
        for (unsigned count = 1U + next(state) % 16U; count > 0U; --count) {
          mutated[next(state) % input.size()] = static_cast<std::uint8_t>(next(state));
        }
        break;
      default: { // one word set to an interesting value: 0, all ones, a large offset
        constexpr std::uint8_t values[] = {0x00, 0xff, 0x7f, 0x80};
        const std::uint8_t value = values[next(state) % 4U];
        const std::size_t at = next(state) % input.size();
        for (std::size_t byte = at; byte < at + 8U && byte < mutated.size(); ++byte) {
          mutated[byte] = value;
        }
        break;
      }
      }
      run(mutated);
    }
  }
  std::printf("fuzz_replay: %zu files, %lu mutations each\n", files, mutations);
  return files == 0U ? 2 : 0;
}
