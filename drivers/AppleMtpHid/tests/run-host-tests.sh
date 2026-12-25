#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only OR MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-mtp-hid-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" \
        "$root/AppleDockChannel.c" \
        "$root/AppleKeyboardFn.c" \
        "$root/AppleMtpStream.c" \
        "$root/AppleMtpScmTransport.c" \
        "$root/AppleMtpProtocol.c" \
        "$root/AppleMtpBootstrap.c" \
        "$root/AppleMtpHid.c" \
        "$root/AppleTrackpadHaptics.c" \
        "$root/tests/AppleMtpHidTests.c" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" apple-mtp-hid

if command -v clang >/dev/null 2>&1; then
    ASAN_OPTIONS=halt_on_error=1 \
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        build_and_run clang apple-mtp-hid-sanitize \
            -fno-omit-frame-pointer -fsanitize=address,undefined
fi

echo "AppleMtpHid: host + ASan/UBSan tests passed"
