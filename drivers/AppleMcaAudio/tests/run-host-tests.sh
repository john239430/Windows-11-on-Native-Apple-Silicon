#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the AppleMcaAudio hardware seams.  The TAS2764 suite includes
# the speaker-safety clamp tests: if those fail, do NOT deploy the driver.

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-mca-audio-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"

build_and_run() {
    compiler=$1
    name=$2
    source=$3
    test_source=$4
    shift 4

    # shellcheck disable=SC2086
    "$compiler" $CFLAGS "$@" "$root/$source" "$root/tests/$test_source" -o "$out/$name"
    "$out/$name"
}

# The speaker-safety suite needs a second translation unit (it cross-checks the
# thermal model's constants against the TAS2764 clamp) and libm for its
# double-precision reference implementation.
build_and_run_spksafe() {
    compiler=$1
    name=$2
    shift 2

    # shellcheck disable=SC2086
    "$compiler" $CFLAGS "$@" \
        "$root/AppleSpeakerSafetyCore.c" \
        "$root/AppleTas2764Core.c" \
        "$root/tests/AppleSpeakerSafetyCoreTests.c" \
        -lm -o "$out/$name"
    "$out/$name"
}

# The capture suites need more than one translation unit each:
#   - AppleMcaDmaCore cross-checks its SID-2 DART register arithmetic against
#     the SID-1 constants AppleDart already ships, and uses AppleAdmacCore's
#     cyclic descriptor helper;
#   - AppleMcaCaptureCore builds its plans out of AppleMcaCore and AppleAdmacCore
#     and cross-checks the amplifier I/V sense slot map in AppleTas2764Core.
build_and_run_multi() {
    compiler=$1
    name=$2
    shift 2

    sources=""
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do
        sources="$sources $root/$1"
        shift
    done
    [ $# -gt 0 ] && shift

    # shellcheck disable=SC2086
    "$compiler" $CFLAGS $sources "$@" -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" mca      AppleMcaCore.c      AppleMcaCoreTests.c
build_and_run "$compiler" admac    AppleAdmacCore.c    AppleAdmacCoreTests.c
build_and_run "$compiler" nco      AppleNcoCore.c      AppleNcoCoreTests.c
build_and_run "$compiler" tas2764  AppleTas2764Core.c  AppleTas2764CoreTests.c
build_and_run "$compiler" tas5770  AppleTas5770Core.c  AppleTas5770CoreTests.c
build_and_run "$compiler" cs42l84  AppleCs42l84Core.c  AppleCs42l84CoreTests.c
build_and_run "$compiler" sgv2     AppleMcaSgv2Core.c AppleMcaSgv2CoreTests.c
build_and_run_spksafe "$compiler" spksafe
build_and_run_multi "$compiler" atsp \
    AppleAtspCore.c AppleSpeakerSafetyCore.c tests/AppleAtspCoreTests.c -- -lm
build_and_run_multi "$compiler" mcadma \
    AppleMcaDmaCore.c AppleAdmacCore.c tests/AppleMcaDmaCoreTests.c
build_and_run_multi "$compiler" mcacapture \
    AppleMcaCaptureCore.c AppleMcaCore.c AppleAdmacCore.c AppleTas2764Core.c \
    tests/AppleMcaCaptureCoreTests.c
# The render suite links the speaker-safety supervisor on purpose: its whole
# subject is that no TX plan can be produced without a token that only the
# supervisor mints, and a stub supervisor would test nothing.
build_and_run_multi "$compiler" mcarender \
    AppleMcaRenderCore.c AppleMcaCaptureCore.c AppleMcaCore.c AppleAdmacCore.c \
    AppleTas2764Core.c AppleSpeakerSafetyCore.c \
    tests/AppleMcaRenderCoreTests.c -- -lm

if command -v clang >/dev/null 2>&1; then
    # -fno-sanitize-recover=undefined, and it is not decoration: without it
    # UBSan PRINTS a diagnostic and carries on, the binary exits 0, and the
    # suite reports a pass.  Every undefined-behaviour finding these builds
    # have ever made was discarded that way.
    san="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
    build_and_run clang mca-sanitize     AppleMcaCore.c     AppleMcaCoreTests.c     $san
    build_and_run clang admac-sanitize   AppleAdmacCore.c   AppleAdmacCoreTests.c   $san
    build_and_run clang nco-sanitize     AppleNcoCore.c     AppleNcoCoreTests.c     $san
    build_and_run clang tas2764-sanitize AppleTas2764Core.c AppleTas2764CoreTests.c $san
    build_and_run clang tas5770-sanitize AppleTas5770Core.c AppleTas5770CoreTests.c $san
    build_and_run clang cs42l84-sanitize AppleCs42l84Core.c AppleCs42l84CoreTests.c $san
    build_and_run clang sgv2-sanitize    AppleMcaSgv2Core.c AppleMcaSgv2CoreTests.c $san
    build_and_run_spksafe clang spksafe-sanitize $san
    build_and_run_multi clang atsp-sanitize \
        AppleAtspCore.c AppleSpeakerSafetyCore.c tests/AppleAtspCoreTests.c -- $san -lm
    build_and_run_multi clang mcadma-sanitize \
        AppleMcaDmaCore.c AppleAdmacCore.c tests/AppleMcaDmaCoreTests.c -- $san
    build_and_run_multi clang mcacapture-sanitize \
        AppleMcaCaptureCore.c AppleMcaCore.c AppleAdmacCore.c AppleTas2764Core.c \
        tests/AppleMcaCaptureCoreTests.c -- $san
    build_and_run_multi clang mcarender-sanitize \
        AppleMcaRenderCore.c AppleMcaCaptureCore.c AppleMcaCore.c \
        AppleAdmacCore.c AppleTas2764Core.c AppleSpeakerSafetyCore.c \
        tests/AppleMcaRenderCoreTests.c -- $san -lm
fi

# --- live-ADT topology contract -------------------------------------------
# Parses the pinned J414s ADT capture (sha256 93d96b4a...) with m1n1's ADT
# module.  No hardware is touched: nothing opens /dev/cu.usbmodem*, no proxy
# connection is made, m1n1/proxyclient is only imported as a decoding library.
# Skipped (not failed) when the private evidence capture is not present, so the
# suite still runs on a machine without it.
m1n1_proxyclient="${AURORA_M1N1_PROXYCLIENT:-$(cd "$root/../../.." && pwd)/m1n1/proxyclient}"
adt="${AURORA_ADT_PATH:-}"
if [ -d "$m1n1_proxyclient" ] && [ -n "$adt" ] && [ -r "$adt" ]; then
    PYTHONPATH="$m1n1_proxyclient" python3 \
        "$root/../../tools/verify-j414s-av-adt.py" --section audio "$adt"
else
    printf 'apple-mca-audio: SKIP live-ADT contract (set AURORA_ADT_PATH)\n'
fi

# --- static fail-closed contracts and the phase-1 decoder ------------------
# Both are pure Python over this checkout's own sources and need no hardware.
# They run here, rather than only by hand, because build-apple-mca-audio-
# package.sh gates the signed package on this script: a build whose safety
# invariants no longer hold must not reach a machine with speakers attached to
# it, and neither must a bring-up decoder that would mis-read the evidence
# those speakers are judged by.
python3 "$root/../../tests/test_j414s_av_memory_contract.py"
python3 "$root/../../tests/test_apple_mca_render_snapshot_decoder.py"

printf 'apple-mca-audio: all host tests passed\n'
