// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/**
 * @file patch_loader.hpp
 * @brief Loads a library with replacements for functions (`patch_bundle.hpp`), puts them in place, and takes them back.
 *
 * @code
 * rtld::patch_loader<os::linux_backend_tag> patches(loader, context);
 * RELOCO_UNSAFE("the file is ours, and was made for this program") {
 *   auto fix = patches.apply("/usr/lib/patches/checksum-of-nothing.so");
 * }
 * patches.undo(*fix);
 * @endcode
 *
 * - All is checked before anything changes: that the library to be patched is loaded and has the build ID the bundle
 *   was made for, and that each function is there and was compiled to be replaced (`patchable.hpp`). If one cannot be
 *   replaced after all, those before it are put back.
 * - The functions change one after the other, while others run (`live_patch.hpp`): the new ones must get along with the
 *   old ones, also in calls that began before.
 * - Bundles stack. A later one for the same function counts, and gets the earlier replacement as its original. They are
 *   undone in reverse order: `busy` if a later one is still in place.
 * - The patched library stays loaded as long as a bundle for it is in place.
 *
 * Nothing is allocated: what has to be remembered is in the bundle's own table.
 */

#include <microlinker/config.hpp>
#include <microlinker/elf/image_view.hpp>
#include <microlinker/elf/symbols.hpp>
#include <microlinker/os/backend.hpp>
#include <microlinker/patch_bundle.hpp>
#include <microlinker/rtld/live_patch.hpp>
#include <microlinker/rtld/loader.hpp>

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>
#include <reloco/value_ref.hpp>

#include <cstddef>

namespace microlinker::rtld {

/** @brief How `patch_loader::apply` goes about it. */
struct patch_options {
  namespace_id ns = base_namespace; ///< Where the library to be patched is; the bundle is loaded there too.
  /// Prepares functions that need it (`live_patcher::prepare`: programs by GCC for x86). Only while no other thread
  /// can call them; otherwise `apply` refuses with `invalid_state`.
  bool prepare = false;
};

/** @brief See the file comment. */
template <typename Tag>
  requires os::os_backend<Tag> && os::can_patch_code<Tag>
class RELOCO_POINTER patch_loader {
  using context_type = typename os::os_backend_traits<Tag>::context_type;
  using state_type = loader_state<Tag>;
  static constexpr unsigned long word = sizeof(unsigned long);

public:
  patch_loader(reloco::value_ref<const loader<Tag>> objects RELOCO_LIFETIMEBOUND,
               reloco::value_ref<const context_type> context RELOCO_LIFETIMEBOUND) noexcept
      : loader_(objects), patcher_(context) {}

  /**
   * @brief Loads the library `path` and puts its functions in place. Returns its id.
   *
   * | Error | Why |
   * |---|---|
   * | `invalid_argument` | It has no table, or one that makes no sense |
   * | `not_found` | It, the library to be patched, or a function (`failed_function`) is not there |
   * | `executable_format_error` | The library to be patched has another build ID, or none |
   * | `unsupported_operation` | A function was not compiled to be replaced |
   * | `invalid_state` | A function needs `patch_options::prepare` |
   * | `already_exists` | The bundle is in place already, or has a function twice |
   *
   * Others come from the backend. If one comes after some functions were replaced, these are put back, but the library
   * stays loaded: a thread may be in it.
   */
  RELOCO_UNSAFE("callers pass a library that they trust and that was made for this program: its functions have the "
                "types of those they replace, and only unload() closes it")
  [[nodiscard]] reloco::result<object_id> apply(reloco::string_view path, patch_options options = {}) noexcept {
    failed_ = reloco::nullopt;
    const object_id bundle = RELOCO_TRY(loader_->try_open(path, open_mode{}, options.ns));
    bool changed = false;
    RELOCO_UNSAFE("this function's contract") {
      const auto done = install(bundle, options, changed);
      if (!done.has_value()) {
        if (!changed) {
          static_cast<void>(loader_->try_close(bundle));
        }
        return reloco::unexpected(done.error());
      }
      if (!*done) {
        static_cast<void>(loader_->try_close(bundle)); // it was still loaded: one open is enough
      }
    }
    return bundle;
  }

  /** @brief Puts back what was there before `bundle`. `busy` if something else has replaced one of its functions since;
   * then nothing changes. The library stays loaded, as threads may be in it; `apply` can put it in place again. */
  [[nodiscard]] reloco::result<void> undo(object_id bundle) noexcept {
    failed_ = reloco::nullopt;
    const object_id target = RELOCO_TRY(remove(bundle));
    return release(target);
  }

  /** @brief Unloads the library of a bundle that is not in place any more. */
  RELOCO_UNSAFE("callers know that no thread is in one of its functions, or will return to one")
  [[nodiscard]] reloco::result<void> unload(object_id bundle) noexcept {
    if (is_applied(bundle)) {
      return reloco::unexpected(reloco::error::busy);
    }
    return loader_->try_close(bundle);
  }

  /** @brief Whether `bundle` is a bundle that is in place, even if later ones have replaced its functions. */
  [[nodiscard]] bool is_applied(object_id bundle) const noexcept {
    const auto state = loader_->state();
    const auto t = find_table(*state, bundle);
    return t.has_value() && t->applied;
  }

  /** @brief The place in the bundle's table of the function that the last `apply` or `undo` failed for, if it was one.
   */
  [[nodiscard]] reloco::optional<std::size_t> failed_function() const noexcept { return failed_; }

private:
  /// Where the words of `patch_bundle` and `patched_function` are.
  struct field {
    enum : unsigned long { magic, version, name, object, build_id, functions, count, applied, target };
  };
  struct function_field {
    enum : unsigned long { symbol, address, replacement, original, target, previous };
  };
  static constexpr unsigned long table_words = 9;
  static constexpr unsigned long function_words = 6;
  static_assert(sizeof(patch_bundle) == table_words * word && sizeof(patched_function) == function_words * word);
  static constexpr unsigned long longest_text = 4096;

  /// The table of a bundle: link-time addresses in it.
  struct table {
    unsigned long at = 0;
    unsigned long functions = 0;
    unsigned long count = 0;
    bool applied = false;

    [[nodiscard]] unsigned long function(unsigned long index, unsigned long f) const noexcept {
      return functions + (index * function_words + f) * word;
    }
  };

  [[nodiscard]] static reloco::result<table> find_table(const state_type &state, object_id id) noexcept {
    if (!state.is_loaded(id)) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const loaded_object &library = state.object(id);
    const elf::image_view view = library.view();
    const auto found = elf::try_find_symbol(view, library.dynamic, "microlinker_patch_bundle");
    table t;
    if (!found.has_value() || found->sym.size < table_words * word || found->sym.value % word != 0U) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    t.at = found->sym.value;
    if (RELOCO_TRY(view.try_read_word(t.at + field::magic * word)) != patch_bundle::expected_magic ||
        RELOCO_TRY(view.try_read_word(t.at + field::version * word)) != patch_bundle::expected_version) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    t.functions = RELOCO_TRY(view.try_read_word(t.at + field::functions * word)) - library.image.load_bias;
    t.count = RELOCO_TRY(view.try_read_word(t.at + field::count * word));
    t.applied = RELOCO_TRY(view.try_read_word(t.at + field::applied * word)) != 0U;
    if (t.count == 0U || t.count > view.size() / (function_words * word) || t.functions % word != 0U ||
        !view.try_bytes(t.functions, t.count * function_words * word, true).has_value()) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    return t;
  }

  /// The string that the word at `at` points to.
  RELOCO_LT_RETURN(image)
  [[nodiscard]] static reloco::result<reloco::string_view> text_at(const elf::image_view &view RELOCO_LT_INNER(image),
                                                                   unsigned long bias, unsigned long at) noexcept {
    const unsigned long pointer = RELOCO_TRY(view.try_read_word(at));
    if (pointer == 0U) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    unsigned long size = 0;
    while (RELOCO_TRY(view.try_read_u8(pointer - bias + size)) != 0U) {
      if (++size == longest_text) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
    }
    return view.try_string(pointer - bias, size + 1U, 0);
  }

  [[nodiscard]] static bool is_id(reloco::span<const std::byte> id, reloco::string_view digits) noexcept {
    if (id.empty() || digits.size() != id.size() * 2U) {
      return false;
    }
    for (std::size_t i = 0; i < digits.size(); ++i) {
      const unsigned have = std::to_integer<unsigned>(id[i / 2U]) >> (i % 2U == 0U ? 4U : 0U) & 0xFU;
      const char c = digits[i];
      const unsigned want = c >= '0' && c <= '9'   ? static_cast<unsigned>(c - '0')
                            : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a' + 10)
                            : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A' + 10)
                                                   : 16U;
      if (have != want) {
        return false;
      }
    }
    return true;
  }

  /// Finds what `bundle` is for, and checks its version.
  [[nodiscard]] static reloco::result<object_id> find_target(const state_type &state, object_id bundle,
                                                             namespace_id ns) noexcept {
    const loaded_object &library = state.object(bundle);
    const elf::image_view view = library.view();
    const table t = RELOCO_TRY(find_table(state, bundle));
    if (t.applied) {
      return reloco::unexpected(reloco::error::already_exists);
    }
    const reloco::string_view wanted = RELOCO_TRY(text_at(view, library.image.load_bias, t.at + field::object * word));
    const object_id id = wanted.empty() ? state.program() : RELOCO_TRY(state.try_find_loaded(wanted, ns));
    if (id == no_object || id == bundle) {
      return reloco::unexpected(reloco::error::not_found);
    }
    const reloco::string_view digits =
        RELOCO_TRY(text_at(view, library.image.load_bias, t.at + field::build_id * word));
    if (!digits.empty()) {
      const loaded_object &patched = state.object(id);
      const elf::image_view memory = patched.view();
      const elf::table_range where = patched.image.build_id;
      const auto bytes = memory.try_bytes(where.vaddr, where.size);
      if (where.size == 0U || !bytes.has_value() || !is_id(*bytes, digits)) {
        return reloco::unexpected(reloco::error::executable_format_error);
      }
    }
    return id;
  }

  /// The run-time address of function `index` of the bundle, which is in `patched`.
  [[nodiscard]] static reloco::result<unsigned long> find_function(const loaded_object &library,
                                                                   const loaded_object &patched, const table &t,
                                                                   unsigned long index) noexcept {
    const elf::image_view view = library.view();
    const elf::image_view code = patched.view();
    unsigned long at = 0;
    if (RELOCO_TRY(view.try_read_word(t.function(index, function_field::symbol))) != 0U) {
      const reloco::string_view wanted =
          RELOCO_TRY(text_at(view, library.image.load_bias, t.function(index, function_field::symbol)));
      const elf::symbol_match found = RELOCO_TRY(elf::try_find_symbol(code, patched.dynamic, wanted));
      if (found.sym.type() != elf::stt_func) {
        return reloco::unexpected(reloco::error::not_found);
      }
      at = found.sym.value;
    } else {
      const reloco::string_view digits =
          RELOCO_TRY(text_at(view, library.image.load_bias, t.at + field::build_id * word));
      at = RELOCO_TRY(view.try_read_word(t.function(index, function_field::address)));
      if (at == 0U || digits.empty()) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
    }
    // The patcher reads what is around the entry.
    constexpr unsigned long before = arch::patch_room_before<arch::host_arch>;
    if (at < before || !code.try_bytes(at - before, before + arch::patch_room_after).has_value()) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    return patched.image.runtime(at);
  }

  /// False if the bundle was loaded before, and undone.
  RELOCO_UNSAFE("apply's contract")
  [[nodiscard]] reloco::result<bool> install(object_id bundle, const patch_options &options, bool &changed) noexcept {
    object_id id = no_object;
    bool program = false;
    {
      const auto state = loader_->state();
      id = RELOCO_TRY(find_target(*state, bundle, options.ns));
      program = id == state->program();
    }
    if (!program) {
      RELOCO_TRY(loader_->try_hold(id));
    }
    RELOCO_UNSAFE("this function's contract") {
      const auto done = replace_all(bundle, id, options, changed);
      if (!done.has_value()) {
        static_cast<void>(release(id));
      }
      return done;
    }
  }

  RELOCO_UNSAFE("apply's contract; the object `id` is held")
  [[nodiscard]] reloco::result<bool> replace_all(object_id bundle, object_id id, const patch_options &options,
                                                 bool &changed) noexcept {
    const auto state = loader_->state(); // it also keeps other patchers out
    const loaded_object &library = state->object(bundle);
    const loaded_object &patched = state->object(id);
    const elf::image_view view = library.view();
    const table t = RELOCO_TRY(find_table(*state, bundle));
    if (t.applied) {
      return reloco::unexpected(reloco::error::already_exists);
    }
    bool first = true;
    RELOCO_UNSAFE("the functions are in a loaded object that is held") {
      for (unsigned long i = 0; i < t.count; ++i) {
        failed_ = i;
        RELOCO_TRY(prepare_entry(library, patched, t, i, options));
      }
      first = RELOCO_TRY(view.try_read_word(t.at + field::target * word)) == 0U;
      RELOCO_TRY(view.try_write_word(t.at + field::target * word, id + 1UL));
      for (unsigned long i = 0; i < t.count; ++i) {
        failed_ = i;
        const unsigned long function = RELOCO_TRY(view.try_read_word(t.function(i, function_field::target)));
        const unsigned long now = RELOCO_TRY(view.try_read_word(t.function(i, function_field::replacement)));
        const auto ready = options.prepare ? patcher_.prepare(function) : reloco::result<void>{};
        const auto done = ready.has_value() ? patcher_.replace(function, now) : ready;
        if (!done.has_value()) {
          static_cast<void>(put_back(view, t, i));
          return reloco::unexpected(done.error());
        }
        changed = true;
      }
    }
    failed_ = reloco::nullopt;
    RELOCO_TRY(view.try_write_word(t.at + field::applied * word, 1));
    return first;
  }

  /// Checks one function, and notes in the table what `undo` needs. Nothing that runs changes.
  RELOCO_UNSAFE("replace_all's contract")
  [[nodiscard]] reloco::result<void> prepare_entry(const loaded_object &library, const loaded_object &patched,
                                                   const table &t, unsigned long index,
                                                   const patch_options &options) noexcept {
    const elf::image_view view = library.view();
    const unsigned long function = RELOCO_TRY(find_function(library, patched, t, index));
    for (unsigned long i = 0; i < index; ++i) {
      if (RELOCO_TRY(view.try_read_word(t.function(i, function_field::target))) == function) {
        return reloco::unexpected(reloco::error::already_exists);
      }
    }
    const unsigned long now = RELOCO_TRY(view.try_read_word(t.function(index, function_field::replacement)));
    if (now == 0U || !view.try_bytes(now - library.image.load_bias, 1).has_value()) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    RELOCO_UNSAFE("the function and what is around it are in a loaded object") {
      if (RELOCO_TRY(patcher_.needs_preparation(function)) && !options.prepare) {
        return reloco::unexpected(reloco::error::invalid_state);
      }
      const unsigned long before = RELOCO_TRY(patcher_.replacement(function)).value_or(0UL);
      const unsigned long body = RELOCO_TRY(patcher_.original(function));
      RELOCO_TRY(view.try_write_word(t.function(index, function_field::target), function));
      RELOCO_TRY(view.try_write_word(t.function(index, function_field::previous), before));
      const unsigned long keep = RELOCO_TRY(view.try_read_word(t.function(index, function_field::original)));
      if (keep != 0U) {
        RELOCO_TRY(view.try_write_word(keep - library.image.load_bias, before != 0U ? before : body));
      }
    }
    return {};
  }

  /// The first `count` functions get what they had before, the last one first.
  RELOCO_UNSAFE("callers pass the table of a bundle whose functions were found, in an object that is held")
  [[nodiscard]] reloco::result<void> put_back(const elf::image_view &view, const table &t,
                                              unsigned long count) noexcept {
    while (count-- != 0U) {
      failed_ = count;
      const unsigned long function = RELOCO_TRY(view.try_read_word(t.function(count, function_field::target)));
      const unsigned long before = RELOCO_TRY(view.try_read_word(t.function(count, function_field::previous)));
      RELOCO_UNSAFE("this function's contract; what replaced it before is still loaded, as it could not be undone") {
        RELOCO_TRY(before != 0U ? patcher_.replace(function, before) : patcher_.restore(function));
      }
    }
    failed_ = reloco::nullopt;
    return {};
  }

  /// Returns the object that was patched.
  [[nodiscard]] reloco::result<object_id> remove(object_id bundle) noexcept {
    const auto state = loader_->state();
    const table t = RELOCO_TRY(find_table(*state, bundle));
    if (!t.applied) {
      return reloco::unexpected(reloco::error::invalid_state);
    }
    const loaded_object &library = state->object(bundle);
    const elf::image_view view = library.view();
    RELOCO_UNSAFE("it is applied: its table has functions of an object that is held since") {
      for (unsigned long i = 0; i < t.count; ++i) {
        failed_ = i;
        const unsigned long function = RELOCO_TRY(view.try_read_word(t.function(i, function_field::target)));
        const unsigned long now = RELOCO_TRY(patcher_.replacement(function)).value_or(0UL);
        // The second is what an undo that failed half way leaves.
        if (now != RELOCO_TRY(view.try_read_word(t.function(i, function_field::replacement))) &&
            now != RELOCO_TRY(view.try_read_word(t.function(i, function_field::previous)))) {
          return reloco::unexpected(reloco::error::busy);
        }
      }
      RELOCO_TRY(put_back(view, t, t.count));
    }
    RELOCO_TRY(view.try_write_word(t.at + field::applied * word, 0));
    return static_cast<object_id>(RELOCO_TRY(view.try_read_word(t.at + field::target * word)) - 1UL);
  }

  [[nodiscard]] reloco::result<void> release(object_id target) const noexcept {
    if (target == loader_->program()) {
      return {};
    }
    return loader_->try_close(target);
  }

  reloco::value_ref<const loader<Tag>> loader_;
  live_patcher<Tag> patcher_;
  reloco::optional<std::size_t> failed_{};
};

} // namespace microlinker::rtld
