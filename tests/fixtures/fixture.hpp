// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// What reloco-tidy reads in the fixtures. None of it changes the code: they stay freestanding objects whose symbols
// and relocations are exactly what their sources ask for.

#include <reloco/lifetime.hpp>

/// Marks a C symbol a fixture defines.
#define FIXTURE_SYMBOL                                                                                                 \
  RELOCO_UNSAFE_ATTR(                                                                                                  \
      "the name is this test suite's own, and is defined twice only where a test is about which of the "               \
      "definitions the loader under test picks")
