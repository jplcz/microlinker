// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// A library to be patched while it is loaded: it calls its own functions, and exports a pointer to one that has no
// dynamic symbol.

#include "fixture.hpp"

#include <microlinker/patchable.hpp>

extern "C" {

#if MICROLINKER_HAS_PATCHABLE
FIXTURE_SYMBOL MICROLINKER_PATCHABLE int target_scale(int v) { return v * 2; }
FIXTURE_SYMBOL MICROLINKER_PATCHABLE int target_shift(int v) { return v + 1; }
static MICROLINKER_PATCHABLE int hidden(int v) { return v - 1; }
#else
int target_scale(int v);
int target_shift(int v);
__attribute__((visibility("hidden"))) int hidden(int v);
// Clang has no patchable_function_entry for 32-bit Arm.
__asm__(".text\n.p2align 2\n.arm\n"
        "nop\nnop\nnop\nnop\nnop\n.globl target_scale\n.type target_scale, %function\ntarget_scale:\n"
        "nop\nadd r0, r0, r0\nbx lr\n.size target_scale, .-target_scale\n"
        "nop\nnop\nnop\nnop\nnop\n.globl target_shift\n.type target_shift, %function\ntarget_shift:\n"
        "nop\nadd r0, r0, #1\nbx lr\n.size target_shift, .-target_shift\n"
        "nop\nnop\nnop\nnop\nnop\n.globl hidden\n.hidden hidden\n.type hidden, %function\nhidden:\n"
        "nop\nsub r0, r0, #1\nbx lr\n.size hidden, .-hidden\n");
#endif

FIXTURE_SYMBOL int (*target_hidden)(int) = hidden;
FIXTURE_SYMBOL int target_plain(int v) { return v ^ 0x55; }

FIXTURE_SYMBOL int target_compute(int v) { return target_shift(target_scale(v)); }

} // extern "C"
