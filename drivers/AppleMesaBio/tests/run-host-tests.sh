#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Everything about AppleMesaBio that can be checked without a Windows machine:
#
#   1. the portable core and the stub backend, built and run natively;
#   2. the WBDI ABI transcription in AppleMesaBioWbdi.h, checked against the
#      real SDK headers.
#
# The driver itself is built by ../build-macos.sh (clang-cl + lld-link against
# the vendored WDK); this script deliberately does not, so it stays runnable
# with nothing but a C compiler.

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-mesa-bio-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

# ---- 1. portable core + stub backend ----
build_and_run() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" \
        "$root/AppleMesaBioCore.c" \
        "$root/AppleMesaBioStub.c" \
        "$root/tests/AppleMesaBioCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
}

build_and_run_j804() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" \
        "$root/AppleMesaBioCore.c" \
        "$root/AppleMesaBioJ804Proto.c" \
        "$root/AppleMesaBioJ804Xart.c" \
        "$root/tests/AppleMesaBioJ804Tests.c" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" mesa-bio-core
build_and_run_j804 "$compiler" mesa-bio-j804

if command -v clang >/dev/null 2>&1; then
    build_and_run clang mesa-bio-core-sanitize -fsanitize=address,undefined
    build_and_run_j804 clang mesa-bio-j804-sanitize -fsanitize=address,undefined
fi

# ---- 2. WBDI ABI transcription ----
#
# Skipped rather than failed when the SDK is absent: this repo's toolchain
# workspace is not a checkout dependency, and a missing SDK is a different
# problem from a broken transcription.
asahi_root=${AURORA_ASAHI_WORKSPACE:-}
sdk=${SDK_ROOT:-${asahi_root:+$asahi_root/build/deps/windows-sdk-cpp-26100.6584/package/c}}
sdk_include=${sdk:+$sdk/Include/10.0.26100.0}

if [ -n "$sdk_include" ] && [ -f "$sdk_include/shared/winbio_ioctl.h" ] && command -v clang >/dev/null 2>&1; then
    # -Wno-gnu-folding-constant: the GUID checks compare fields of a
    # DEFINE_GUID'd static const, which clang folds rather than treating as a
    # constant expression. It still rejects a mismatch — see WbdiAbiCheck.c.
    clang --target=aarch64-pc-windows-msvc -ffreestanding -fsyntax-only \
        -std=c11 -Wall -Wno-gnu-folding-constant \
        -I "$sdk_include/shared" -I "$sdk_include/um" \
        "$root/tests/WbdiAbiCheck.c"
    echo "apple-mesa-bio: WBDI ABI transcription matches the SDK"
else
    echo "apple-mesa-bio: SKIP WBDI ABI check (no Windows SDK; set SDK_ROOT or AURORA_ASAHI_WORKSPACE)"
fi
