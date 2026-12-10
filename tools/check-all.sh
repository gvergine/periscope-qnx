#!/bin/sh
# Everything that must pass before a merge, run locally (QNX builds need the
# SDP licence, so they cannot run in hosted CI):
#
#   host build + ctest, QNX builds for both architectures, unit tests and
#   e2e.sh on the QEMU VMs, and the boot test on both architectures.
#
#   tools/check-all.sh            (with qnxsdp-env.sh sourced)
#
# The VMs must have been made once with `tools/vm/vm.sh [-a aarch64le] create`.
#
# Copyright 2026 Giovanni Vergine
# SPDX-License-Identifier: Apache-2.0
set -eu

TOP=$(cd "$(dirname "$0")/.." && pwd)
VM=$TOP/tools/vm/vm.sh
cd "$TOP"

step() { printf '\n=== %s\n' "$*"; }

step "host build and tests"
cmake --preset host >/dev/null
cmake --build build/host
ctest --preset host

for arch in x86_64 aarch64le; do
    step "QNX $arch build"
    cmake --preset "qnx-$arch" >/dev/null
    cmake --build "build/qnx-$arch"

    step "QNX $arch: unit tests and e2e on QEMU"
    "$VM" -a "$arch" start
    "$VM" -a "$arch" test
    "$VM" -a "$arch" stop

    step "QNX $arch: boot test"
    "$VM" -a "$arch" -V boot test
    "$VM" -a "$arch" -V boot stop
done

printf '\ncheck-all: ok\n'
