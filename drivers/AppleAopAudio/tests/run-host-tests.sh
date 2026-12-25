#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the AppleAopAudio protocol cores (J414s, T8152/J804, T8142/J813).  No hardware is
# touched: nothing opens /dev/cu.usbmodem*, no proxy connection is made, and
# the one Python step below imports m1n1/proxyclient purely as an ADT-decoding
# library against a pinned capture file.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-aop-audio-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"
compiler=${CC:-cc}

# The capture core needs a second translation unit: the ADMAC register model
# lives in ../AppleMcaAudio/AppleAdmacCore.c and is instance-agnostic, so it is
# compiled in rather than duplicated.  This is the established pattern here --
# AppleMcaAudio itself compiles ../AppleI2c/AppleI2cCore.c the same way, and
# build-macos.sh does exactly this for the .sys.
admac="$root/../AppleMcaAudio/AppleAdmacCore.c"
tas2764="$root/../AppleMcaAudio/AppleTas2764Core.c"
cs42l84="$root/../AppleMcaAudio/AppleCs42l84Core.c"
spksafe="$root/../AppleMcaAudio/AppleSpeakerSafetyCore.c"
for sibling in "$admac" "$tas2764" "$cs42l84" "$spksafe"; do
    [ -r "$sibling" ] || { echo "missing sibling core: $sibling" >&2; exit 2; }
done

# suite name : extra translation units
run_suite() {
    name=$1
    core=$2
    extra=${3:-}

    # shellcheck disable=SC2086
    "$compiler" $CFLAGS "$root/$core" $extra "$root/tests/${core%.c}Tests.c" \
        -o "$out/$name"
    "$out/$name"

    if command -v clang >/dev/null 2>&1; then
        # shellcheck disable=SC2086
        # -fno-sanitize-recover=undefined: UBSan otherwise prints its
        # diagnostic, returns 0, and the suite calls that a pass.
        clang $CFLAGS -fsanitize=address,undefined \
            -fno-sanitize-recover=undefined "$root/$core" $extra \
            "$root/tests/${core%.c}Tests.c" -o "$out/$name-sanitize"
        "$out/$name-sanitize"
    fi
}

run_suite aop-audio   AppleAopAudioCore.c
run_suite aop-afk     AppleAopAfkCore.c   "$root/AppleAopAudioCore.c"
run_suite aop-boot    AppleAopBootCore.c  "$root/AppleAopAudioCore.c"
run_suite aop-capture AppleAopCaptureCore.c "$admac"
run_suite aop-t8152   AppleAopT8152Core.c "-DNTASI_SPKSAFE_OUTPUT_AUTHORISED=1 $root/AppleAopAudioCore.c $tas2764 $cs42l84 $spksafe"
run_suite aop-t8142   AppleAopT8142Core.c "-DNTASI_SPKSAFE_OUTPUT_AUTHORISED=1 $root/AppleAopT8152Core.c $root/AppleAopAudioCore.c $tas2764 $cs42l84 $spksafe"
run_suite aop-t6030   AppleAopT6030Core.c "-DNTASI_SPKSAFE_OUTPUT_AUTHORISED=1 $root/AppleAopT8152Core.c $root/AppleAopAudioCore.c $tas2764 $cs42l84 $spksafe -lm"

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
        "$root/../../tools/verify-j414s-av-adt.py" --section mic "$adt"
else
    printf 'apple-aop-audio: SKIP live-ADT contract (set AURORA_ADT_PATH)\n'
fi

printf 'apple-aop-audio: all host tests passed\n'
