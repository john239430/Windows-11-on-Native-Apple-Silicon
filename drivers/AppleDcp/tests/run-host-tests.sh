#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-dcp-tests.XXXXXX")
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

build_and_run_dcpep_runtime() {
    compiler=$1
    name=$2
    shift 2

    # AppleDcpIomfbCore.c is linked in for the real-client integration test:
    # the IOMFB client and the dcpep runtime were only ever tested apart,
    # which is how the void-call (A373) argument rejection reached hardware.
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" \
        "$root/AppleDcpDcpepCore.c" "$root/AppleDcpDcpepRuntimeCore.c" \
        "$root/AppleDcpIomfbCore.c" \
        "$root/../AppleRtkit/AppleAscCore.c" \
        "$root/../AppleRtkit/AppleRtkitCore.c" \
        "$root/../AppleRtkit/AppleRtkitRuntimeCore.c" \
        "$root/tests/AppleDcpDcpepRuntimeCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
}

build_and_run_policy() {
    compiler=$1
    name=$2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$root/AppleDcpIbootCore.c" "$root/AppleDcpIbootPolicyCore.c" \
        "$root/tests/AppleDcpIbootPolicyCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
}

build_and_run_iboot_runtime() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" \
        "$root/AppleDcpIbootCore.c" \
        "$root/AppleDcpIbootRuntimeCore.c" \
        "$root/../AppleRtkit/AppleAfkCore.c" \
        "$root/tests/AppleDcpIbootRuntimeCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
}

build_and_run_transport_lifetime() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" \
        "$root/../AppleDart/AppleDartCore.c" \
        "$root/../AppleDart/AppleDartHandoffCore.c" \
        "$root/../AppleRtkit/AppleAscCore.c" \
        "$root/../AppleRtkit/AppleRtkitCore.c" \
        "$root/../AppleRtkit/AppleRtkitRuntimeCore.c" \
        "$root/../AppleRtkit/AppleAfkCore.c" \
        "$root/../AppleRtkit/AppleAfkRuntimeCore.c" \
        "$root/AppleDcpRtkitTransportCore.c" \
        "$root/AppleDcpAfkTransportCore.c" \
        "$root/tests/AppleDcpTransportLifetimeTests.c" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" dcpep AppleDcpDcpepCore.c AppleDcpDcpepCoreTests.c
build_and_run "$compiler" av-audio AppleDcpAvAudioCore.c AppleDcpAvAudioCoreTests.c
build_and_run "$compiler" dptx AppleDcpDptxCore.c AppleDcpDptxCoreTests.c
build_and_run "$compiler" iboot AppleDcpIbootCore.c AppleDcpIbootCoreTests.c
build_and_run "$compiler" iomfb AppleDcpIomfbCore.c AppleDcpIomfbCoreTests.c
build_and_run "$compiler" iomfb-v27 AppleDcpIomfbV27Core.c AppleDcpIomfbV27CoreTests.c
build_and_run "$compiler" iomfb-h17g AppleDcpIomfbV26Core.c AppleDcpIomfbV26CoreTests.c
build_and_run "$compiler" iomfb-h17g-client AppleDcpIomfbV26ClientCore.c AppleDcpIomfbV26ClientCoreTests.c "$root/AppleDcpIomfbCore.c"
build_and_run_policy "$compiler" iboot-policy
build_and_run_iboot_runtime "$compiler" iboot-runtime
build_and_run_dcpep_runtime "$compiler" dcpep-runtime
build_and_run_transport_lifetime "$compiler" transport-lifetime

if command -v clang >/dev/null 2>&1; then
    build_and_run clang dcpep-sanitize AppleDcpDcpepCore.c \
        AppleDcpDcpepCoreTests.c -fsanitize=address,undefined
    build_and_run clang av-audio-sanitize AppleDcpAvAudioCore.c \
        AppleDcpAvAudioCoreTests.c -fsanitize=address,undefined
    build_and_run clang dptx-sanitize AppleDcpDptxCore.c \
        AppleDcpDptxCoreTests.c -fsanitize=address,undefined
    build_and_run clang iboot-sanitize AppleDcpIbootCore.c \
        AppleDcpIbootCoreTests.c -fsanitize=address,undefined
    build_and_run clang iomfb-sanitize AppleDcpIomfbCore.c \
        AppleDcpIomfbCoreTests.c -fsanitize=address,undefined
    build_and_run clang iomfb-v27-sanitize AppleDcpIomfbV27Core.c \
        AppleDcpIomfbV27CoreTests.c -fsanitize=address,undefined
    build_and_run clang iomfb-h17g-sanitize AppleDcpIomfbV26Core.c \
        AppleDcpIomfbV26CoreTests.c -fsanitize=address,undefined
    build_and_run clang iomfb-h17g-client-sanitize AppleDcpIomfbV26ClientCore.c \
        AppleDcpIomfbV26ClientCoreTests.c "$root/AppleDcpIomfbCore.c" -fsanitize=address,undefined
    build_and_run_dcpep_runtime clang dcpep-runtime-sanitize \
        -fsanitize=address,undefined
    build_and_run_iboot_runtime clang iboot-runtime-sanitize \
        -fsanitize=address,undefined
    build_and_run_transport_lifetime clang transport-lifetime-sanitize \
        -fsanitize=address,undefined
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$root/AppleDcpIbootCore.c" "$root/AppleDcpIbootPolicyCore.c" \
        "$root/tests/AppleDcpIbootPolicyCoreTests.c" \
        -fsanitize=address,undefined -o "$out/iboot-policy-sanitize"
    "$out/iboot-policy-sanitize"
fi
