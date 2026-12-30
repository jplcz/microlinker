// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file image_signature.hpp
 * @brief Loading only libraries with a valid signature (`loader_options::verifier`), checked by your crypto library.
 *
 * An `image_verifier` sees the contents of each file before anything of it is mapped, and says whether to load it. The
 * loader reads the file into memory once, has that checked, and loads from what was checked: changing the file
 * meanwhile, or later, changes nothing.
 *
 * `signed_by<Verifier>` checks a signature at the end of the file, where ELF does not mind it:
 *
 * @code
 * #define RELOCO_CRYPTO_OPENSSL            // or another one: reloco's own code is not meant for security
 * #include <reloco/signature.hpp>
 *
 * const microlinker::rtld::signed_by<reloco::ed25519_verifier> ours(public_key);
 * options.verifier = reloco::optional<const microlinker::rtld::image_verifier &>(ours);
 * @endcode
 *
 * What is signed is the file as the linker made it. `scripts/append-signature.py` puts the signature behind it. The
 * file then ends in: the key's name, the signature, and 16 bytes: the size of the signature (4), the size of the name
 * (2), the version, 1 (2), all little-endian, and `~MLSIG~` with a line feed.
 *
 * - A signature does not say what a file is called, nor that there is no newer one: whoever can replace files can put
 *   another signed library, or an old one, in the place of a library. Check `path` against what the library says it is,
 *   or its version, where that matters.
 * - What the kernel mapped before the loader ran (the program, for an interpreter) is not checked. Start programs
 * through `try_load_program` for that.
 */

#include <microlinker/config.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/endian.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>
#include <utility>

namespace microlinker::rtld {

/** @brief Decides which files are loaded. Called with the loader lock held; calling the loader fails (`error::busy`).
 */
class image_verifier {
public:
  image_verifier(const image_verifier &) = delete;
  image_verifier(image_verifier &&) = delete;
  image_verifier &operator=(const image_verifier &) = delete;
  image_verifier &operator=(image_verifier &&) = delete;

  /**
   * @brief Whether the file @p contents, all of it, may be loaded as @p path.
   * @return The part of @p contents, from its start on, that is as it should be: the loader looks at nothing else.
   * Nothing, or any error refuses the file, and with it what needs it, with `error::security_violation`: the search
   * does not go on elsewhere.
   */
  [[nodiscard]] virtual reloco::result<reloco::span<const std::byte>>
  verify(reloco::string_view path, reloco::span<const std::byte> contents RELOCO_LIFETIMEBOUND) const noexcept {
    static_cast<void>(path);
    return contents.first(0); // refused, too
  }

protected:
  constexpr image_verifier() noexcept = default;
  ~image_verifier() = default; ///< Never deleted through this interface.
};

/** @brief A file with a signature at its end, taken apart. Nothing of it is checked yet. */
struct RELOCO_POINTER signed_image {
  reloco::span<const std::byte> content{};  ///< What is signed: the file without what was appended.
  reloco::span<const std::byte> key_name{}; ///< Which key, for a verifier that has several. Anybody can write this.
  reloco::span<const std::byte> signature{};
};

inline constexpr std::size_t signature_trailer_size = 16;
inline constexpr reloco::array<std::uint8_t, 8> signature_magic{'~', 'M', 'L', 'S', 'I', 'G', '~', '\n'};
inline constexpr std::uint16_t signature_version = 1;

/** @brief The last 16 bytes of a file with a signature of @p signature_size bytes by a key with a name of @p name_size.
 */
[[nodiscard]] constexpr reloco::array<std::byte, signature_trailer_size>
signature_trailer(std::uint32_t signature_size, std::uint16_t name_size) noexcept {
  reloco::array<std::byte, signature_trailer_size> out{};
  for (unsigned at = 0; at < 4U; ++at) {
    out[at] = static_cast<std::byte>((signature_size >> (8U * at)) & 0xffU);
  }
  for (unsigned at = 0; at < 2U; ++at) {
    out[4U + at] = static_cast<std::byte>((unsigned{name_size} >> (8U * at)) & 0xffU);
    out[6U + at] = static_cast<std::byte>((unsigned{signature_version} >> (8U * at)) & 0xffU);
  }
  for (std::size_t at = 0; at < signature_magic.size(); ++at) {
    out[8U + at] = static_cast<std::byte>(signature_magic[at]);
  }
  return out;
}

/**
 * @brief Takes the file @p contents apart. `error::not_found` if there is no signature at its end,
 *        `error::invalid_argument` if there is one that is damaged or of a later version.
 */
[[nodiscard]] constexpr reloco::result<signed_image>
try_split_signature(reloco::span<const std::byte> contents RELOCO_LIFETIMEBOUND) noexcept {
  if (contents.size() < signature_trailer_size) {
    return reloco::unexpected(reloco::error::not_found);
  }
  std::size_t left = contents.size() - signature_trailer_size;
  const reloco::span<const std::byte> trailer = contents.subspan(left);
  for (std::size_t at = 0; at < signature_magic.size(); ++at) {
    if (trailer[8U + at] != static_cast<std::byte>(signature_magic[at])) {
      return reloco::unexpected(reloco::error::not_found);
    }
  }
  const auto number = [&trailer](std::size_t at, unsigned bytes) noexcept {
    std::uint32_t value = 0;
    for (unsigned byte = 0; byte < bytes; ++byte) {
      value |= static_cast<std::uint32_t>(trailer[at + byte]) << (8U * byte);
    }
    return value;
  };
  const std::size_t signature_size = number(0, 4);
  const std::size_t name_size = number(4, 2);
  if (number(6, 2) != signature_version || signature_size == 0U || signature_size > left ||
      name_size > left - signature_size) {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  left -= signature_size;
  const reloco::span<const std::byte> signature = contents.subspan(left, signature_size);
  left -= name_size;
  return signed_image{
      .content = contents.first(left), .key_name = contents.subspan(left, name_size), .signature = signature};
}

/**
 * @brief Loads only files with a signature by one key at their end.
 *
 * `Verifier` has a `signature_type` (an array of bytes) and `verify(message, signature) -> reloco::result<void>`, as
 * the verifiers of `<reloco/signature.hpp>`. It is made from what the constructor is given.
 */
template <typename Verifier> class signed_by final : public image_verifier {
public:
  template <typename... Args> explicit signed_by(const Args &...args) noexcept : key_(std::in_place, args...) {}

  [[nodiscard]] reloco::result<reloco::span<const std::byte>>
  verify(reloco::string_view path,
         reloco::span<const std::byte> contents RELOCO_LIFETIMEBOUND) const noexcept override {
    static_cast<void>(path);
    const signed_image image = RELOCO_TRY(try_split_signature(contents));
    typename Verifier::signature_type signature{};
    if (image.signature.size() != signature.size()) {
      return reloco::unexpected(reloco::error::security_violation);
    }
    signature.as_span().copy_from(image.signature);
    auto key = key_.try_borrow_mut();
    if (!key.has_value()) {
      return reloco::unexpected(reloco::error::busy);
    }
    RELOCO_RETURN_IF_ERROR((*key)->verify(image.content, signature));
    return image.content;
  }

private:
  reloco::ref_cell<Verifier> key_;
};

} // namespace microlinker::rtld
