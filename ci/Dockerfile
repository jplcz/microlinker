# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# The CI images (built and pushed to GHCR by .github/workflows/ci-image.yml; context: ci/):
#   base   GCC, Clang (with lld and the libFuzzer and sanitizer runtimes), CMake, Ninja: gcc, clang, fuzz jobs
#   cross  base plus the Debian-style cross roots and qemu-user: the cross-* jobs
# The tidy job runs in reloco's own image (ghcr.io/jplcz/reloco/tidy, reloco's ci/tidy.Dockerfile).
# Build one locally with: docker build --target cross -t microlinker-ci:cross ci/
#
# Layer caching: PACKAGES_EPOCH (the workflow passes the ISO week) is part of the layer that uses it, so a cached
# build still installs the week's packages (the Clang nightly).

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
