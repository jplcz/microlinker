// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Signed libraries (rtld/image_signature.hpp): what is loaded, what is refused, and that what is loaded is what was
// checked. reloco's own Ed25519 stands in for a crypto library: good enough for a test, and for nothing else.

#include <microlinker/os/linux.hpp>
#include <microlinker/rtld/allocator.hpp>
#include <microlinker/rtld/image_signature.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/array.hpp>
#include <reloco/optional.hpp>
#include <reloco/signature.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include "loader_support.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

using microlinker::test::maps_line_of;
using microlinker::test::str;
namespace fs = std::filesystem;
namespace rtld = microlinker::rtld;
using tag = microlinker::os::linux_backend_tag;
using backend = microlinker::os::os_backend_traits<tag>;
using loader = rtld::loader<tag>;
using signed_by_us = rtld::signed_by<reloco::ed25519_verifier>;

[[nodiscard]] reloco::span<const std::byte> bytes_of(const std::string &text RELOCO_LIFETIMEBOUND) {
  return reloco::span<const char>(text).as_bytes();
}

[[nodiscard]] std::string read(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream all;
  all << in.rdbuf();
  return all.str();
}

void write(const fs::path &path, const std::string &contents) { std::ofstream(path, std::ios::binary) << contents; }

template <typename Bytes> void append(std::string &out, const Bytes &bytes) {
  for (const std::byte b : bytes) {
    out.push_back(static_cast<char>(b));
  }
}

[[nodiscard]] reloco::array<std::byte, 32> secret(std::uint8_t of) {
  reloco::array<std::byte, 32> key{};
  key.fill(std::byte{of});
  return key;
}

class ImageSignature : public ::testing::Test {
protected:
  void SetUp() override {
    auto context = backend::try_create_context();
    ASSERT_TRUE(context.has_value());
    context_ = *context;
    RELOCO_UNSAFE("context_ is declared before heap_, and is set only here") {
      heap_ = microlinker::test::pinned_heap<tag>(context_);
    }
    std::string pattern = (fs::temp_directory_path() / "microlinker-signed-XXXXXX").string();
    RELOCO_UNSAFE("pattern ends in NUL and is only changed in place") { ASSERT_NE(::mkdtemp(pattern.data()), nullptr); }
    directory_ = pattern;
    auto key = signer_.public_key();
    ASSERT_TRUE(key.has_value());
    public_key_ = *key;
  }
  void TearDown() override { fs::remove_all(directory_); }

  /// `contents` with its signature behind it.
  [[nodiscard]] std::string sign(const std::string &contents, const std::string &key_name = "test") {
    auto signature = signer_.sign(bytes_of(contents));
    EXPECT_TRUE(signature.has_value());
    std::string out = contents + key_name;
    append(out, *signature);
    append(out, rtld::signature_trailer(64, static_cast<std::uint16_t>(key_name.size())));
    return out;
  }
  /// A copy of the library `from`, signed or not, in the test's directory.
  [[nodiscard]] fs::path copy(const std::string &from, bool with_signature) {
    fs::path to = directory_ / fs::path(from).filename();
    const std::string contents = read(from);
    write(to, with_signature ? sign(contents) : contents);
    return to;
  }

  struct outcome {
    reloco::error error = reloco::error::not_found;
    int which = 0;
    std::string message;
    std::string mapping; ///< What the kernel says its code is mapped from.
  };
  [[nodiscard]] outcome open(const fs::path &path, const rtld::image_verifier &verifier, bool immutable = false,
                             reloco::string_view symbol = "scope_which") const {
    rtld::loader_options options{.publish_to_debugger = false};
    options.verifier = reloco::optional<const rtld::image_verifier &>(verifier);
    options.verified_files_are_immutable = immutable;
    loader ld(reloco::value_ref(std::as_const(context_)), heap_->ref(), options);
    const std::string name = path.string();
    outcome result;
    auto id = ld.try_open(name, {});
    if (!id.has_value()) {
      result.error = id.error();
      result.message = str(ld.state()->last_error());
      return result;
    }
    auto address = ld.try_lookup_in(*id, symbol);
    EXPECT_TRUE(address.has_value());
    if (address.has_value()) {
      result.mapping = maps_line_of(*address);
      RELOCO_UNSAFE("the fixture defines the symbol with this type, and stays loaded while the test uses it") {
        result.which = std::bit_cast<int (*)()>(*address)();
      }
    }
    return result;
  }

  backend::context_type context_{};
  reloco::unique_ptr<rtld::loader_heap<tag>> heap_;
  fs::path directory_;
  reloco::array<std::byte, 32> secret_ = secret(7);
  reloco::ed25519_signer signer_{secret_};
  reloco::ed25519_verifier::public_key_type public_key_{};
};

TEST_F(ImageSignature, LoadsASignedLibraryFromWhatWasChecked) {
  const signed_by_us ours(public_key_);
  const fs::path library = copy(MICROLINKER_FIXTURE_SCOPE_A, true);
  const outcome loaded = open(library, ours);
  EXPECT_EQ(loaded.which, 1) << loaded.message;
  EXPECT_EQ(loaded.mapping.find(directory_.string()), std::string::npos) << loaded.mapping;
  // A file that cannot change is mapped, and its pages are shared.
  const outcome mapped = open(library, ours, true);
  EXPECT_EQ(mapped.which, 1) << mapped.message;
  EXPECT_NE(mapped.mapping.find(directory_.string()), std::string::npos) << mapped.mapping;
}

TEST_F(ImageSignature, RefusesWhatIsNotSigned) {
  const signed_by_us ours(public_key_);
  const fs::path library = copy(MICROLINKER_FIXTURE_SCOPE_A, false);
  const outcome refused = open(library, ours);
  EXPECT_EQ(refused.which, 0);
  EXPECT_EQ(refused.error, reloco::error::security_violation);
  EXPECT_NE(refused.message.find("no valid signature"), std::string::npos) << refused.message;
}

TEST_F(ImageSignature, RefusesEveryChange) {
  const signed_by_us ours(public_key_);
  const fs::path library = copy(MICROLINKER_FIXTURE_SCOPE_A, true);
  const std::string good = read(library);
  // One bit, at places all over the file but its ELF header (another machine's file is skipped, not refused) and in
  // the signature. The key's name may be anything: nothing relies on it.
  const std::size_t behind = good.size() - rtld::signature_trailer_size - 64U;
  for (std::size_t at = 64; at < good.size(); at += at < behind ? 397U : 1U) {
    std::string bad = good;
    bad.at(at) = static_cast<char>(bad.at(at) ^ 4);
    if (at < behind && at >= behind - 4U) {
      continue;
    }
    write(library, bad);
    const outcome refused = open(library, ours);
    ASSERT_EQ(refused.which, 0) << at;
  }
  write(library, good + "x");
  EXPECT_EQ(open(library, ours).error, reloco::error::security_violation);
  write(library, good);
  EXPECT_EQ(open(library, ours).which, 1);
}

TEST_F(ImageSignature, RefusesAnotherKey) {
  auto other = public_key_;
  const auto their_secret = secret(8);
  reloco::ed25519_signer someone(their_secret);
  other = someone.public_key().value();
  const signed_by_us theirs(other);
  const fs::path library = copy(MICROLINKER_FIXTURE_SCOPE_A, true);
  EXPECT_EQ(open(library, theirs).error, reloco::error::security_violation);
}

TEST_F(ImageSignature, WhatALibraryNeedsIsCheckedToo) {
  const signed_by_us ours(public_key_);
  const fs::path user = copy(MICROLINKER_FIXTURE_DEEP_USER, true);
  static_cast<void>(copy(MICROLINKER_FIXTURE_SCOPE_B, false));
  const outcome refused = open(user, ours);
  EXPECT_EQ(refused.error, reloco::error::security_violation);
  EXPECT_NE(refused.message.find("scope_b"), std::string::npos) << refused.message;
  static_cast<void>(copy(MICROLINKER_FIXTURE_SCOPE_B, true));
  EXPECT_EQ(open(user, ours).which, 2);
}

/// Accepts everything, and overwrites the file while it is at it.
class meddler final : public rtld::image_verifier {
public:
  [[nodiscard]] reloco::result<reloco::span<const std::byte>>
  verify(reloco::string_view path,
         reloco::span<const std::byte> contents RELOCO_LIFETIMEBOUND) const noexcept override {
    write(str(path), std::string(contents.size(), 'x'));
    return contents;
  }
};

TEST_F(ImageSignature, ChangingTheFileAfterTheCheckChangesNothing) {
  const meddler anything;
  const fs::path library = copy(MICROLINKER_FIXTURE_SCOPE_A, false);
  EXPECT_EQ(open(library, anything).which, 1);
  EXPECT_EQ(read(library).at(0), 'x');
}

TEST(SignedImage, IsTakenApart) {
  std::string file = "contents";
  file += "key";
  file += "signature";
  append(file, rtld::signature_trailer(9, 3));
  // As scripts/append-signature.py writes it.
  EXPECT_EQ(file.substr(20), std::string("\x09\0\0\0\x03\0\x01\0~MLSIG~\n", 16));
  auto image = rtld::try_split_signature(bytes_of(file));
  ASSERT_TRUE(image.has_value());
  EXPECT_TRUE(image->content.equals(bytes_of("contents")));
  EXPECT_TRUE(image->key_name.equals(bytes_of("key")));
  EXPECT_TRUE(image->signature.equals(bytes_of("signature")));
}

TEST(SignedImage, RefusesSizesThatDoNotFit) {
  const auto error_of = [](const std::string &file) {
    auto image = rtld::try_split_signature(bytes_of(file));
    return image.has_value() ? reloco::error::already_exists : image.error();
  };
  const auto with = [](std::uint32_t signature, std::uint16_t name) {
    std::string file(12, 'c');
    append(file, rtld::signature_trailer(signature, name));
    return file;
  };
  EXPECT_EQ(error_of(with(8, 4)), reloco::error::already_exists); // nothing is left to sign, but it fits
  EXPECT_EQ(error_of(with(8, 5)), reloco::error::invalid_argument);
  EXPECT_EQ(error_of(with(13, 0)), reloco::error::invalid_argument);
  EXPECT_EQ(error_of(with(0xffffffffU, 0xffff)), reloco::error::invalid_argument);
  EXPECT_EQ(error_of(with(0, 3)), reloco::error::invalid_argument);
  std::string later = with(8, 4);
  later.at(12 + 6) = 2;
  EXPECT_EQ(error_of(later), reloco::error::invalid_argument);
  EXPECT_EQ(error_of(with(8, 4).substr(13)), reloco::error::not_found);
  EXPECT_EQ(error_of(with(8, 4) + "x"), reloco::error::not_found);
  EXPECT_EQ(error_of(""), reloco::error::not_found);
}

} // namespace
