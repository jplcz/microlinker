# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

set(MICROLINKER_CROSS_TRIPLE aarch64-linux-gnu)
set(MICROLINKER_CROSS_PROCESSOR aarch64)
set(MICROLINKER_CROSS_QEMU qemu-aarch64)
include(${CMAKE_CURRENT_LIST_DIR}/clang-linux-cross.cmake)
