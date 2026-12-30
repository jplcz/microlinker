// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Live patches for patch_target; tests/CMakeLists.txt says which.

#include <microlinker/patch_bundle.hpp>

#include <reloco/array.hpp>

namespace {

using microlinker::replace_function;

constexpr const char *target_name = "libmicrolinker_patch_target.so";
constexpr const char *target_id = "00112233445566778899AABBccddeeff";

int (*scale_before)(int);
[[maybe_unused]] int scale(int v) {
  RELOCO_UNSAFE("the loader has set it, and nothing changes it") { return scale_before(v) + 100; }
}
[[maybe_unused]] int shift(int v) { return v + 10; }
[[maybe_unused]] int hidden(int v) { return v - 7; }

#if PATCH_FIRST
reloco::array functions{replace_function("target_scale", scale, &scale_before),
                        replace_function("target_shift", shift)};
#elif PATCH_SECOND
reloco::array functions{replace_function("target_scale", scale, &scale_before)};
#elif PATCH_ANY
reloco::array functions{replace_function("target_shift", shift)};
#elif PATCH_STATIC_FUNCTION
reloco::array functions{replace_function("target_shift", shift), microlinker::replace_function_at(1, hidden)};
#elif PATCH_NO_FUNCTION
reloco::array functions{replace_function("target_shift", shift), replace_function("target_nothing", scale)};
#elif PATCH_NOT_PATCHABLE
reloco::array functions{replace_function("target_shift", shift), replace_function("target_plain", scale)};
#elif PATCH_TWICE
reloco::array functions{replace_function("target_shift", shift), replace_function("target_shift", scale)};
#elif PATCH_OTHER_VERSION || PATCH_NO_OBJECT
reloco::array functions{replace_function("target_shift", shift)};
#endif

} // namespace

#if PATCH_ANY
MICROLINKER_PATCH_BUNDLE("any", target_name, "", functions);
#elif PATCH_OTHER_VERSION
MICROLINKER_PATCH_BUNDLE("other version", target_name, "00112233445566778899aabbccddeefe", functions);
#elif PATCH_NO_OBJECT
MICROLINKER_PATCH_BUNDLE("no object", "libnothing.so", "", functions);
#elif !PATCH_NO_TABLE
MICROLINKER_PATCH_BUNDLE("test", target_name, target_id, functions);
#endif
