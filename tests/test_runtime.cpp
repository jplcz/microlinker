// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The loader runtime (vendored FreeBSD string routines and compiler-rt builtins), built under microlinker_rt_*
// names, checked against straightforward reference implementations over many sizes, alignments and overlaps.

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

extern "C" {
void *microlinker_rt_memcpy(void *, const void *, std::size_t);
void *microlinker_rt_memmove(void *, const void *, std::size_t);
void *microlinker_rt_memset(void *, int, std::size_t);
int microlinker_rt_memcmp(const void *, const void *, std::size_t);
void *microlinker_rt_memchr(const void *, int, std::size_t);
std::size_t microlinker_rt_strlen(const char *);
std::size_t microlinker_rt_strnlen(const char *, std::size_t);
int microlinker_rt_strcmp(const char *, const char *);
int microlinker_rt_strncmp(const char *, const char *, std::size_t);
char *microlinker_rt_strchr(const char *, int);
char *microlinker_rt_strrchr(const char *, int);
std::size_t microlinker_rt_strlcpy(char *, const char *, std::size_t);
std::size_t microlinker_rt_strlcat(char *, const char *, std::size_t);
std::size_t microlinker_rt_strspn(const char *, const char *);
std::size_t microlinker_rt_strcspn(const char *, const char *);

int microlinker_rt_popcountdi2(std::int64_t);
int microlinker_rt_clzdi2(std::int64_t);
int microlinker_rt_ctzdi2(std::int64_t);
std::uint64_t microlinker_rt_udivmoddi4(std::uint64_t, std::uint64_t, std::uint64_t *);
std::int64_t microlinker_rt_divdi3(std::int64_t, std::int64_t);
std::int64_t microlinker_rt_moddi3(std::int64_t, std::int64_t);
std::uint64_t microlinker_rt_udivdi3(std::uint64_t, std::uint64_t);
std::uint64_t microlinker_rt_umoddi3(std::uint64_t, std::uint64_t);
}

namespace {

constexpr std::size_t max_length = 300;
constexpr std::size_t max_offset = 16;

std::uint8_t pattern(std::size_t i) { return static_cast<std::uint8_t>((i * 131U + 7U) & 0xffU); }

int sign(int value) { return (value > 0) - (value < 0); }

TEST(Runtime, MemcpyAllSizesAndAlignments) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    std::vector<std::uint8_t> src(max_length + max_offset * 2);
    for (std::size_t i = 0; i < src.size(); ++i) {
      src[i] = pattern(i);
    }
    for (std::size_t length = 0; length <= max_length; ++length) {
      for (std::size_t s = 0; s < max_offset; ++s) {
        for (std::size_t d = 0; d < max_offset; ++d) {
          std::vector<std::uint8_t> dst(src.size(), 0xee);
          void *result = microlinker_rt_memcpy(dst.data() + d, src.data() + s, length);
          ASSERT_EQ(result, dst.data() + d);
          for (std::size_t i = 0; i < dst.size(); ++i) {
            const bool inside = i >= d && i < d + length;
            ASSERT_EQ(dst[i], inside ? src[s + i - d] : 0xee) << "length " << length << " s " << s << " d " << d;
          }
        }
      }
    }
  }
}

TEST(Runtime, MemmoveOverlapsBothWays) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    for (std::size_t length = 0; length <= max_length; length += 7) {
      for (std::size_t s = 0; s < 2 * max_offset; ++s) {
        for (std::size_t d = 0; d < 2 * max_offset; ++d) {
          std::vector<std::uint8_t> buffer(max_length + 4 * max_offset);
          for (std::size_t i = 0; i < buffer.size(); ++i) {
            buffer[i] = pattern(i);
          }
          std::vector<std::uint8_t> expected = buffer;
          std::vector<std::uint8_t> copy(expected.begin() + static_cast<std::ptrdiff_t>(s),
                                         expected.begin() + static_cast<std::ptrdiff_t>(s + length));
          std::copy(copy.begin(), copy.end(), expected.begin() + static_cast<std::ptrdiff_t>(d));
          void *result = microlinker_rt_memmove(buffer.data() + d, buffer.data() + s, length);
          ASSERT_EQ(result, buffer.data() + d);
          ASSERT_EQ(buffer, expected) << "length " << length << " s " << s << " d " << d;
        }
      }
    }
  }
}

TEST(Runtime, MemsetFillsExactlyTheRange) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    for (std::size_t length = 0; length <= max_length; ++length) {
      for (std::size_t d = 0; d < max_offset; ++d) {
        for (const int value : {0, 0x5a, 0x1ff}) { // only the low byte counts
          std::vector<std::uint8_t> dst(max_length + max_offset * 2, 0xee);
          ASSERT_EQ(microlinker_rt_memset(dst.data() + d, value, length), dst.data() + d);
          for (std::size_t i = 0; i < dst.size(); ++i) {
            const bool inside = i >= d && i < d + length;
            ASSERT_EQ(dst[i], inside ? static_cast<std::uint8_t>(value) : 0xee);
          }
        }
      }
    }
  }
}

TEST(Runtime, MemcmpAndMemchr) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    std::vector<std::uint8_t> a(max_length);
    for (std::size_t i = 0; i < a.size(); ++i) {
      a[i] = pattern(i);
    }
    for (std::size_t length = 1; length < max_length; length += 3) {
      std::vector<std::uint8_t> b = a;
      EXPECT_EQ(microlinker_rt_memcmp(a.data(), b.data(), length), 0);
      b[length - 1] = static_cast<std::uint8_t>(b[length - 1] + 1U);
      EXPECT_EQ(sign(microlinker_rt_memcmp(a.data(), b.data(), length)), sign(std::memcmp(a.data(), b.data(), length)));
      EXPECT_EQ(sign(microlinker_rt_memcmp(b.data(), a.data(), length)), sign(std::memcmp(b.data(), a.data(), length)));
      EXPECT_EQ(microlinker_rt_memchr(a.data(), a[length - 1], length), std::memchr(a.data(), a[length - 1], length));
    }
    const std::uint8_t high[] = {1, 0x80, 0xff};
    EXPECT_LT(microlinker_rt_memcmp(&high[0], &high[1], 1), 0); // compares as unsigned char
    EXPECT_EQ(microlinker_rt_memchr(high, 0x42, sizeof(high)), nullptr);
  }
}

TEST(Runtime, StringLengthNeverReadsPastTheTerminatorsPage) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    // A string ending at the last byte of a page followed by an inaccessible page: word-at-a-time scans must not
    // touch the next page.
    const long page = ::sysconf(_SC_PAGESIZE);
    ASSERT_GT(page, 0);
    const auto page_size = static_cast<std::size_t>(page);
    void *mapping = ::mmap(nullptr, 2 * page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(mapping, MAP_FAILED);
    auto *bytes = static_cast<char *>(mapping);
    ASSERT_EQ(::mprotect(bytes + page_size, page_size, PROT_NONE), 0);
    for (std::size_t length = 0; length < 64; ++length) {
      char *text = bytes + page_size - length - 1;
      std::memset(text, 'x', length);
      text[length] = '\0';
      EXPECT_EQ(microlinker_rt_strlen(text), length);
      EXPECT_EQ(microlinker_rt_strnlen(text, length + 10), length);
      EXPECT_EQ(microlinker_rt_strchr(text, '\0'), text + length);
      EXPECT_EQ(microlinker_rt_strrchr(text, 'x'), length == 0 ? nullptr : text + length - 1);
      EXPECT_EQ(microlinker_rt_memchr(text, '\0', length + 1), text + length);
      // Bounds larger than the string are fine as long as the terminator or match comes first: strnlen must stop at
      // the NUL (`strnlen(s, SIZE_MAX)` is a common idiom) and memchr must behave as if it read sequentially
      // (C11 7.24.5.1). Neither may touch the protected page after it.
      EXPECT_EQ(microlinker_rt_strnlen(text, SIZE_MAX), length);
      EXPECT_EQ(microlinker_rt_strnlen(text, length + 64), length);
      EXPECT_EQ(microlinker_rt_memchr(text, '\0', SIZE_MAX - reinterpret_cast<std::uintptr_t>(text)), text + length);
    }
    ::munmap(mapping, 2 * page_size);
  }
}

TEST(Runtime, StringComparisonAndSearch) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    EXPECT_EQ(microlinker_rt_strcmp("libc.so.7", "libc.so.7"), 0);
    EXPECT_LT(microlinker_rt_strcmp("libc.so.6", "libc.so.7"), 0);
    EXPECT_GT(microlinker_rt_strcmp("libc.so.70", "libc.so.7"), 0);
    EXPECT_LT(microlinker_rt_strcmp("a", "\xff"), 0); // unsigned char comparison
    EXPECT_EQ(microlinker_rt_strncmp("libfoo.so.1", "libfoo.so.2", 10), 0);
    EXPECT_NE(microlinker_rt_strncmp("libfoo.so.1", "libfoo.so.2", 11), 0);
    EXPECT_EQ(microlinker_rt_strnlen("abcdef", 3), 3U);

    const char *path = "/usr/lib:/lib:/opt/lib";
    EXPECT_EQ(microlinker_rt_strchr(path, ':'), path + 8);
    EXPECT_EQ(microlinker_rt_strrchr(path, ':'), path + 13);
    EXPECT_EQ(microlinker_rt_strchr(path, '#'), nullptr);
    EXPECT_EQ(microlinker_rt_strcspn(path, ":"), 8U);
    EXPECT_EQ(microlinker_rt_strspn("/usr", "/rsu"), 4U);
    EXPECT_EQ(microlinker_rt_strspn("abc", ""), 0U);
  }
}

TEST(Runtime, StrlcpyAndStrlcatTruncateSafely) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    std::array<char, 8> buffer{};
    EXPECT_EQ(microlinker_rt_strlcpy(buffer.data(), "libmicrolinker", buffer.size()), 14U); // source length
    EXPECT_STREQ(buffer.data(), "libmicr");
    EXPECT_EQ(microlinker_rt_strlcpy(buffer.data(), "ld", buffer.size()), 2U);
    EXPECT_EQ(microlinker_rt_strlcat(buffer.data(), ".so.1.2", buffer.size()), 9U); // would-be length
    EXPECT_STREQ(buffer.data(), "ld.so.1");
    EXPECT_EQ(microlinker_rt_strlcpy(buffer.data(), "x", 0), 1U); // size 0 writes nothing
    EXPECT_STREQ(buffer.data(), "ld.so.1");
  }
}

TEST(Runtime, IntegerBuiltins) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    EXPECT_EQ(microlinker_rt_popcountdi2(0), 0);
    EXPECT_EQ(microlinker_rt_popcountdi2(-1), 64);
    EXPECT_EQ(microlinker_rt_popcountdi2(0x0f0f'0000'0000'0101), 10);
    EXPECT_EQ(microlinker_rt_clzdi2(1), 63);
    EXPECT_EQ(microlinker_rt_ctzdi2(std::int64_t{1} << 40), 40);

    const std::uint64_t values[] = {0, 1, 7, 0xffff'ffffU, 0x1'0000'0000U, 0x1234'5678'9abc'def0U, ~std::uint64_t{0}};
    for (const std::uint64_t a : values) {
      for (const std::uint64_t b : values) {
        if (b == 0) {
          continue;
        }
        std::uint64_t remainder = 0;
        EXPECT_EQ(microlinker_rt_udivmoddi4(a, b, &remainder), a / b);
        EXPECT_EQ(remainder, a % b);
        EXPECT_EQ(microlinker_rt_udivdi3(a, b), a / b);
        EXPECT_EQ(microlinker_rt_umoddi3(a, b), a % b);
        const auto sa = static_cast<std::int64_t>(a >> 1U) - 3;
        const auto sb = -static_cast<std::int64_t>(b >> 2U) - 1;
        EXPECT_EQ(microlinker_rt_divdi3(sa, sb), sa / sb);
        EXPECT_EQ(microlinker_rt_moddi3(sa, sb), sa % sb);
      }
    }
  }
}

} // namespace

#include <microlinker/rtld_abi.h>

extern "C" int microlinker_rtld_abi_c_check(const microlinker_rtld_ops *ops);

namespace {

TEST(RtldAbi, VersionedTableReportsOnlyMembersItContains) {
  RELOCO_UNSAFE("test code: the runtime's C string functions, called on buffers the test owns and within their sizes") {
    microlinker_rtld_ops ops{};
    ops.version = MICROLINKER_RTLD_ABI_VERSION;
    ops.size = static_cast<std::uint32_t>(offsetof(microlinker_rtld_ops, fork_child)); // an older, shorter table
    EXPECT_EQ(microlinker_rtld_abi_c_check(&ops), 0);
    ops.size = sizeof(ops);
    EXPECT_EQ(microlinker_rtld_abi_c_check(&ops), 1);
    EXPECT_EQ(microlinker_rtld_abi_c_check(nullptr), 0);
  }
}

} // namespace
