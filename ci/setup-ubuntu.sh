#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Installs what CI jobs need on Ubuntu 26.04. ci/Dockerfile runs it to build the CI images; it also sets up a
# plain ubuntu:26.04 container to reproduce a job locally.
#   ci/setup-ubuntu.sh JOB...   (JOB: gcc clang fuzz tidy cross-i686 cross-arm cross-aarch64 cross-riscv64)
# Clang comes from apt.llvm.org (CLANG_VERSION, default 24: the version the presets name).
set -eu

[ $# -gt 0 ] || { echo "usage: setup-ubuntu.sh JOB..." >&2; exit 2; }
clang=${CLANG_VERSION:-24}
export DEBIAN_FRONTEND=noninteractive
install() { apt-get install -y -q --no-install-recommends "$@"; }

apt-get update -q
install ca-certificates git cmake ninja-build python3 binutils file g++ make wget gnupg lsb-release \
    software-properties-common

needs_clang=false
for job in "$@"; do
    [ "$job" = gcc ] || needs_clang=true
done
if $needs_clang && ! command -v "clang++-$clang" >/dev/null 2>&1; then
    wget -q -O /tmp/llvm.sh https://apt.llvm.org/llvm.sh
    bash /tmp/llvm.sh "$clang"
    rm -f /tmp/llvm.sh
fi
if $needs_clang; then
    install "clang-$clang" "lld-$clang" "llvm-$clang"
fi

for job in "$@"; do
    case "$job" in
    gcc | clang) ;;
    fuzz) install "libclang-rt-$clang-dev" ;; # libFuzzer and the sanitizer runtimes
    tidy) install "clang-tidy-$clang" "libclang-$clang-dev" "llvm-$clang-dev" ;; # reloco-tidy builds against these
    cross-i686) install g++-i686-linux-gnu qemu-user ;;
    cross-arm) install g++-arm-linux-gnueabihf qemu-user ;;
    cross-aarch64) install g++-aarch64-linux-gnu qemu-user ;;
    cross-riscv64) install g++-riscv64-linux-gnu qemu-user ;;
    *) echo "setup-ubuntu.sh: unknown job $job" >&2; exit 2 ;;
    esac
done
