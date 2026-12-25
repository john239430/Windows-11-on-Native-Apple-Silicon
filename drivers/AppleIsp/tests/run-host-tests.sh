#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the six AppleIsp cores.  No hardware is touched: nothing
# opens /dev/cu.usbmodem*, no proxy connection is made, and the optional
# live-ADT step imports m1n1/proxyclient purely as a decoding library for a
# pinned capture file.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-isp-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"
compiler=${CC:-cc}

# Every suite links against AppleIspCore.c: it carries the mode table, the
# carveout constants and the config-0 pin that the other four cores depend on.
#
#   suite            extra translation unit
#   ---------------  -----------------------
#   Core             (none)
#   Ipc              AppleIspIpcCore.c
#   Cmd              AppleIspCmdCore.c   (also needs AppleIspIpcCore.c)
#   Boot             AppleIspBootCore.c
#   Iova             AppleIspIovaCore.c
#   Stream           AppleIspStreamCore.c (also needs AppleIspIpcCore.c)
run_suite() {
    name=$1
    shift

    # shellcheck disable=SC2086
    "$compiler" $CFLAGS "$@" "$root/AppleIspCore.c" \
        "$root/tests/AppleIsp${name}Tests.c" -o "$out/$name"
    "$out/$name"

    if command -v clang >/dev/null 2>&1; then
        # shellcheck disable=SC2086
        # -fno-sanitize-recover=undefined: UBSan otherwise prints its
        # diagnostic, returns 0, and the suite calls that a pass.
        clang $CFLAGS -fsanitize=address,undefined \
            -fno-sanitize-recover=undefined "$@" "$root/AppleIspCore.c" \
            "$root/tests/AppleIsp${name}Tests.c" -o "$out/$name-sanitize"
        "$out/$name-sanitize"
    fi
}

run_suite Core
run_suite IpcCore  "$root/AppleIspIpcCore.c"
run_suite CmdCore  "$root/AppleIspCmdCore.c" "$root/AppleIspIpcCore.c"
run_suite BootCore "$root/AppleIspBootCore.c"
# AppleIspIovaCore reuses drivers/AppleDart/AppleDartCore.c for the leaf-PTE
# codec rather than duplicating it, and the driver build compiles that same
# sibling file directly -- the AppleMcaAudio/AppleI2cCore precedent.
run_suite IovaCore "$root/AppleIspIovaCore.c" "$root/../AppleDart/AppleDartCore.c"
run_suite StreamCore "$root/AppleIspStreamCore.c" "$root/AppleIspIpcCore.c"

sh "$root/tests/power_teardown.sh" "$out"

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
        "$root/../../tools/verify-j414s-av-adt.py" --section isp "$adt"
else
    printf 'apple-isp: SKIP live-ADT contract (set AURORA_ADT_PATH)\n'
fi

printf 'apple-isp: all host tests passed\n'
