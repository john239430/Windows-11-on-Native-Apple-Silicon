#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-nvme-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2
    sources=""
    while [ "$#" -gt 0 ] && [ "$1" != "--" ]; do
        sources="$sources $root/$1"
        shift
    done
    [ "$#" -gt 0 ] && shift

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" $sources -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" nvme \
    AppleNvmeCore.c tests/AppleNvmeCoreTests.c --
build_and_run "$compiler" nvme-controller \
    AppleNvmeCore.c AppleNvmeControllerCore.c \
    tests/AppleNvmeControllerCoreTests.c --
build_and_run "$compiler" nvme-block \
    AppleNvmeCore.c AppleNvmeBlockCore.c \
    tests/AppleNvmeBlockCoreTests.c --
build_and_run "$compiler" nvme-prp \
    AppleNvmePrpCore.c tests/AppleNvmePrpCoreTests.c --
build_and_run "$compiler" nvme-scsi-policy \
    AppleNvmeScsiPolicyCore.c tests/AppleNvmeScsiPolicyCoreTests.c --
build_and_run "$compiler" nvme-hibernate \
    AppleNvmeScsiPolicyCore.c AppleNvmeHibernateCore.c \
    tests/AppleNvmeHibernateCoreTests.c --
build_and_run "$compiler" ans-e2e \
    AppleNvmeCore.c AppleNvmeControllerCore.c AppleNvmeBlockCore.c \
    ../AppleDart/AppleSartCore.c ../AppleDart/AppleSartRuntimeCore.c \
    ../AppleRtkit/AppleAscCore.c ../AppleRtkit/AppleRtkitCore.c \
    ../AppleRtkit/AppleRtkitRuntimeCore.c \
    tests/AppleAnsEndToEndTests.c --
# Header-only: the REG_BINARY start-telemetry ABI (the desktop-readable
# channel, as opposed to the StorPort event-log records).
build_and_run "$compiler" nvme-start-telemetry \
    tests/AppleNvmeStartTelemetryTests.c --
# The RTKit runtime seam lives in ../AppleRtkit but ANS bring-up is its only
# hardware consumer, and the stage-12 timeout is decided inside it. Run it from
# here too so one command covers the whole bring-up path; the AppleRtkit runner
# still owns it and runs it as well.
build_and_run "$compiler" nvme-rtkit-runtime \
    ../AppleRtkit/AppleAscCore.c ../AppleRtkit/AppleRtkitCore.c \
    ../AppleRtkit/AppleRtkitRuntimeCore.c \
    ../AppleRtkit/tests/AppleRtkitRuntimeCoreTests.c --

if command -v clang >/dev/null 2>&1; then
    build_and_run clang nvme-sanitize \
        AppleNvmeCore.c tests/AppleNvmeCoreTests.c -- \
        -fsanitize=address,undefined
    build_and_run clang nvme-controller-sanitize \
        AppleNvmeCore.c AppleNvmeControllerCore.c \
        tests/AppleNvmeControllerCoreTests.c -- \
        -fsanitize=address,undefined
    build_and_run clang nvme-block-sanitize \
        AppleNvmeCore.c AppleNvmeBlockCore.c \
        tests/AppleNvmeBlockCoreTests.c -- \
        -fsanitize=address,undefined
    build_and_run clang nvme-prp-sanitize \
        AppleNvmePrpCore.c tests/AppleNvmePrpCoreTests.c -- \
        -fsanitize=address,undefined
    build_and_run clang nvme-scsi-policy-sanitize \
        AppleNvmeScsiPolicyCore.c tests/AppleNvmeScsiPolicyCoreTests.c -- \
        -fsanitize=address,undefined
    build_and_run clang nvme-hibernate-sanitize \
        AppleNvmeScsiPolicyCore.c AppleNvmeHibernateCore.c \
        tests/AppleNvmeHibernateCoreTests.c -- \
        -fsanitize=address,undefined
    build_and_run clang ans-e2e-sanitize \
        AppleNvmeCore.c AppleNvmeControllerCore.c AppleNvmeBlockCore.c \
        ../AppleDart/AppleSartCore.c ../AppleDart/AppleSartRuntimeCore.c \
        ../AppleRtkit/AppleAscCore.c ../AppleRtkit/AppleRtkitCore.c \
        ../AppleRtkit/AppleRtkitRuntimeCore.c \
        tests/AppleAnsEndToEndTests.c -- \
        -fsanitize=address,undefined
    build_and_run clang nvme-start-telemetry-sanitize \
        tests/AppleNvmeStartTelemetryTests.c -- \
        -fsanitize=address,undefined
    build_and_run clang nvme-rtkit-runtime-sanitize \
        ../AppleRtkit/AppleAscCore.c ../AppleRtkit/AppleRtkitCore.c \
        ../AppleRtkit/AppleRtkitRuntimeCore.c \
        ../AppleRtkit/tests/AppleRtkitRuntimeCoreTests.c -- \
        -fsanitize=address,undefined
fi
