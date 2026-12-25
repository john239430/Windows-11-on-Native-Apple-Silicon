#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Runs the real power-down code of the direct backends against a fake power
# manager.  A register access to a gated ISP block is an SError on the machine,
# so here it fails the test.  The functions are cut out of the driver sources:
# those files need the WDK, these functions do not.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$1

# Copy one function: from the line that names it to the closing brace.
cut_fn() {
    awk -v name="$2" '
        !on && $0 ~ "^(static )?(VOID|NTSTATUS) " name "\\(" { buf = ""; on = 1 }
        on == 1 { buf = buf $0 "\n"
                  if ($0 ~ /;$/ && buf !~ /\{/) { on = 0; next }
                  if ($0 ~ /^\{/) on = 2
                  next }
        on == 2 { buf = buf $0 "\n"; if ($0 ~ /^\}/) { printf "%s\n", buf; found = 1; exit } }
        END { exit !found }' "$root/$1" || { echo "$2 not found in $1" >&2; exit 1; }
}

{
    cut_fn AppleIspDirect.c DirectSubDomainsGate
    cut_fn AppleIspDirect.c AppleIspDirectSubDomainsUp
    cut_fn AppleIspDirect.c AppleIspDirectSubDomainsDown
    cut_fn AppleIspT8142.c AppleIspT8142Teardown
    cut_fn AppleIspT6031.c AppleIspT6031Teardown
    cut_fn AppleIsp.c AppleIspTeardownRuntime
} > "$out/power_teardown.inc"

"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -I"$out" \
    "$root/tests/AppleIspPowerTests.c" -o "$out/Power"
"$out/Power"
