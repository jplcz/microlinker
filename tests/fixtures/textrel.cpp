// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Text relocations (test_relocations.cpp): a pointer stored in .text, so the dynamic relocation that fills it
// writes into a segment without PF_W and the object carries DT_TEXTREL (linked with -z notext).

#if __SIZEOF_POINTER__ == 8
#define TEXTREL_WORD ".quad"
#else
#define TEXTREL_WORD ".long"
#endif

__asm__(".text\n"
        ".p2align 3\n"
        ".globl textrel_slot\n"
        ".hidden textrel_slot\n"
        ".type textrel_slot, %object\n"
        "textrel_slot:\n"
        "  " TEXTREL_WORD " textrel_value\n"
        ".size textrel_slot, . - textrel_slot\n");

extern "C" {

__attribute__((visibility("hidden"))) int textrel_value = 1234;
__attribute__((visibility("hidden"))) extern int *const textrel_slot;

int textrel_read() { return *textrel_slot; }
const int *const *textrel_slot_address() { return &textrel_slot; }

} // extern "C"
