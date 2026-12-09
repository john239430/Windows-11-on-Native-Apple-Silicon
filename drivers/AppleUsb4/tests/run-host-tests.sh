#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-usb4-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    test_source=$3
    shift 3

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" nhi AppleUsb4NhiCoreTests.c "$root/AppleUsb4NhiCore.c"
build_and_run "$compiler" acio AppleUsb4AcioCoreTests.c "$root/AppleUsb4AcioCore.c"
build_and_run "$compiler" router-tunnel AppleUsb4RouterTunnelCoreTests.c \
    "$root/AppleUsb4RouterCore.c" "$root/AppleUsb4TunnelCore.c"
build_and_run "$compiler" pcie-iommu-rebar AppleUsb4PcieCoreTests.c \
    "$root/AppleUsb4PcieCore.c"

# The sanitizers are the point of a pure core, not a bonus: this driver
# programs DMA descriptors from parsed hardware fields, and the failure mode
# for a wrong bound is reading memory that belongs to something else.
if command -v clang >/dev/null 2>&1; then
    build_and_run clang nhi-sanitize AppleUsb4NhiCoreTests.c "$root/AppleUsb4NhiCore.c" \
        -fsanitize=address,undefined
    build_and_run clang acio-sanitize AppleUsb4AcioCoreTests.c "$root/AppleUsb4AcioCore.c" \
        -fsanitize=address,undefined
    build_and_run clang router-tunnel-sanitize AppleUsb4RouterTunnelCoreTests.c \
        "$root/AppleUsb4RouterCore.c" "$root/AppleUsb4TunnelCore.c" \
        -fsanitize=address,undefined
    build_and_run clang pcie-iommu-rebar-sanitize AppleUsb4PcieCoreTests.c \
        "$root/AppleUsb4PcieCore.c" \
        -fsanitize=address,undefined
fi
