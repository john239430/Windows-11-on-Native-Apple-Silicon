#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only OR MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-kbd-backlight-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/AppleKbdBacklightCore.c" \
        "$root/tests/AppleKbdBacklightCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/AppleKbdBacklightCore.c" \
        "$root/AppleKbdBacklightLampArray.c" \
        "$root/tests/AppleKbdBacklightLampArrayTests.c" \
        -o "$out/$name-lamparray"
    "$out/$name-lamparray"
}

compiler=${CC:-cc}
build_and_run "$compiler" kbd-backlight
if command -v clang >/dev/null 2>&1; then
    build_and_run clang kbd-backlight-sanitize -fsanitize=address,undefined
fi
