# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

set(MICROLINKER_CROSS_TRIPLE riscv64-linux-gnu)
set(MICROLINKER_CROSS_PROCESSOR riscv64)
set(MICROLINKER_CROSS_QEMU qemu-riscv64)
include(${CMAKE_CURRENT_LIST_DIR}/clang-linux-cross.cmake)
