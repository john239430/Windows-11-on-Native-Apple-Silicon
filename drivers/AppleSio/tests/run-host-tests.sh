#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-sio-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    source=$3
    test_source=$4
    shift 4

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/$source" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" sio-core AppleSioCore.c AppleSioCoreTests.c
build_and_run "$compiler" sio-dma AppleSioDmaCore.c AppleSioDmaCoreTests.c "$root/AppleSioCore.c"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang sio-core-sanitize AppleSioCore.c AppleSioCoreTests.c \
        -fsanitize=address,undefined
    build_and_run clang sio-dma-sanitize AppleSioDmaCore.c AppleSioDmaCoreTests.c \
        "$root/AppleSioCore.c" -fsanitize=address,undefined
fi
