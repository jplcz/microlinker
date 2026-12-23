# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# The CI images (built and pushed to GHCR by .github/workflows/ci-image.yml; context: ci/):
#   base   GCC, Clang (with lld and the libFuzzer and sanitizer runtimes), CMake, Ninja: gcc, clang, fuzz jobs
#   cross  base plus the Debian-style cross roots and qemu-user: the cross-* jobs
#   tidy   base plus the LLVM and Clang development packages, and the reloco-tidy plugin built from reloco at
#          RELOCO_COMMIT (RELOCO_TIDY_PLUGIN): the tidy job
# Build one locally with: docker build --target cross -t microlinker-ci:cross ci/
#
# Layer caching: PACKAGES_EPOCH (the workflow passes the ISO week) and RELOCO_COMMIT are part of the layers that
# use them, so a cached build still installs the week's packages (the Clang nightly) and reloco's newest checks.

FROM ubuntu:26.04 AS base
ARG CLANG_VERSION=24
ARG PACKAGES_EPOCH=unset
ENV CLANG_VERSION=${CLANG_VERSION}
COPY setup-ubuntu.sh /usr/local/bin/microlinker-ci-setup
RUN echo "packages: ${PACKAGES_EPOCH}" && sh /usr/local/bin/microlinker-ci-setup gcc clang fuzz \
    && rm -rf /var/lib/apt/lists/*

FROM base AS cross
RUN sh /usr/local/bin/microlinker-ci-setup cross-i686 cross-arm cross-aarch64 cross-riscv64 \
    && rm -rf /var/lib/apt/lists/*

FROM base AS tidy
RUN sh /usr/local/bin/microlinker-ci-setup tidy && rm -rf /var/lib/apt/lists/*
ARG RELOCO_REPOSITORY=https://github.com/jplcz/reloco.git
ARG RELOCO_COMMIT=master
RUN git init -q /opt/reloco \
    && git -C /opt/reloco fetch -q --depth 1 "${RELOCO_REPOSITORY}" "${RELOCO_COMMIT}" \
    && git -C /opt/reloco checkout -q FETCH_HEAD \
    && cmake -S /opt/reloco/reloco-tidy -B /opt/reloco/build-tidy -G Ninja -DCMAKE_BUILD_TYPE=Release \
             "-DCMAKE_CXX_COMPILER=clang++-${CLANG_VERSION}" \
    && cmake --build /opt/reloco/build-tidy \
    && echo "reloco-tidy from reloco $(git -C /opt/reloco rev-parse HEAD)" \
    && install -D -m 0644 /opt/reloco/build-tidy/libreloco-tidy.so /opt/reloco-tidy/libreloco-tidy.so \
    && rm -rf /opt/reloco
ENV RELOCO_TIDY_PLUGIN=/opt/reloco-tidy/libreloco-tidy.so
