#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host test of the DLL's CreateDevice gate (umd/compat/tritonFdGate.c): one
# check per row of umd/compat/FAILURE-MODES-test-admission.md.
#
#   1. Source checks on the Win32 part (compat/tritonFirstDraw.c), which needs
#      windows.h and cannot be built here: rows 8, 12, 15 and 16.
#   2. tests/tritonFdGateTests.c with strict warnings: rows 1-14 and 17.
#   3. The same under ASan/UBSan when clang is available.
#
# Writes only under a fresh folder in $TMPDIR. Exit 0 only when all pass.

set -u

here=$(cd "$(dirname "$0")" && pwd)
umd=$(dirname "$here")
repo=$(dirname "$umd")
gate=$umd/compat/tritonFirstDraw.c

out=$(mktemp -d "${TMPDIR:-/tmp}/aurora-fdgate-tests.XXXXXX")
cleanup() { rm -rf "$out"; }
trap cleanup EXIT HUP INT TERM

failed=0
ok() { echo "fdgate-source row $1: OK ($2)"; }
bad() { echo "fdgate-source row $1: FAIL ($2)"; failed=1; }

# The body of tritonFirstDrawGate(): from its definition line to the first
# closing brace in column 0.
awk '/^tritonFirstDrawGate\(void\)$/ { on = 1 } on { print } on && /^}$/ { exit }' \
    "$gate" > "$out/gate-body.c"
if [ ! -s "$out/gate-body.c" ]; then
    bad 8 "tritonFirstDrawGate(void) not found in $gate"
fi

# Row 8: the gate reads no environment before (or instead of) its verdict.
if grep -Eq 'GetEnvironmentVariable|getenv[[:space:]]*\(' "$out/gate-body.c"; then
    bad 8 "tritonFirstDrawGate() reads the process environment"
else
    ok 8 "tritonFirstDrawGate() reads no environment variable"
fi

# Row 12: the latch is taken only under the ADMIT_DWM verdict, once.
defs=$(grep -c 'tritonFdLatchDecide' "$gate")
guard=$(awk '/if \(/ { last = $0 } /InitOnceExecuteOnce\(&g_fd_latch_once/ { print last; n++ }
             END { if (n != 1) print "count " n }' "$out/gate-body.c")
case $guard in
*'verdict == TRITON_FD_ADMIT_DWM'*)
    if [ "$defs" -eq 2 ]; then
        ok 12 "the latch is reached only under verdict == TRITON_FD_ADMIT_DWM"
    else
        bad 12 "tritonFdLatchDecide appears $defs times (want definition + one call)"
    fi ;;
*)
    bad 12 "the latch call is not guarded by verdict == TRITON_FD_ADMIT_DWM: ${guard:-none}" ;;
esac

# Row 15: inside the DLL's sources the variable's name is a string literal
# only in the gate's tail and in the bridge-mode choice.
found=$(cd "$umd" && grep -rl --include='*.c' --include='*.h' --exclude-dir=tests \
            '"HONEYKRISP_RT_DEVICE"' . | sed 's|^\./||' | LC_ALL=C sort | tr '\n' ' ')
if [ "$found" = "compat/tritonBridge.c compat/tritonFirstDraw.c " ]; then
    ok 15 "HONEYKRISP_RT_DEVICE literal only in compat/tritonBridge.c, compat/tritonFirstDraw.c"
else
    bad 15 "HONEYKRISP_RT_DEVICE literal in: ${found:-nothing}"
fi

# Row 16: the gate returns 0 (refuse) or 2 (the switch path, helper thread),
# and 2 from exactly one place, the tail shared by dwm.exe and the test.
returns=$(grep -o 'return[^;]*;' "$out/gate-body.c" | LC_ALL=C sort | uniq -c |
          awk '{ $1 = $1; print }' | tr '\n' '|')
others=$(grep -o 'return[^;]*;' "$out/gate-body.c" | grep -cv '^return [02];$')
twos=$(grep -o 'return[^;]*;' "$out/gate-body.c" | grep -c '^return 2;$')
if [ "$others" -eq 0 ] && [ "$twos" -eq 1 ]; then
    ok 16 "returns: $returns"
else
    bad 16 "returns: $returns (want only 'return 0;' and one 'return 2;')"
fi

# Row 19: on the J715 the driver key is found through the service AppleAgxWddmJ715's Enum key,
# named once, and opened only when no ACPI key opened, after the loop over those keys.
awk '/^tritonFdReadKey\(/ { on = 1 } on { print } on && /^}$/ { exit }' "$gate" > "$out/readkey-body.c"
named=$(grep -c 'Services\\\\AppleAgxWddmJ715\\\\Enum' "$gate")
loop=$(grep -n 'for (i = 0; i < ARRAYSIZE(g_fd_device_keys)' "$out/readkey-body.c" | cut -d: -f1)
guard=$(grep -n 'if (!acpi_opened &&' "$out/readkey-body.c" | cut -d: -f1)
opens=$(grep -n 'FD_J715_SERVICE_ENUM' "$out/readkey-body.c" | cut -d: -f1)
if [ "$named" -eq 1 ] && [ -n "$loop" ] && [ -n "$guard" ] && [ -n "$opens" ] &&
   [ "$(echo "$guard" | wc -l)" -eq 1 ] && [ "$(echo "$opens" | wc -l)" -eq 1 ] &&
   [ "$loop" -lt "$guard" ] && [ "$opens" -ge "$guard" ] && [ "$opens" -le $((guard + 2)) ]; then
    ok 19 "the J715 service Enum key is read only under !acpi_opened, after the ACPI keys"
else
    bad 19 "J715 service lookup: named=$named loop=${loop:-none} guard=${guard:-none} opens=${opens:-none}"
fi

flags="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"
inc="-I$umd/compat -I$repo/drivers/AppleAgxWddm/core"
srcs="$umd/compat/tritonFdGate.c $here/tritonFdGateTests.c"
compiler=${CC:-/usr/bin/cc}
sanitizer=${SANITIZER_CC:-clang}

# shellcheck disable=SC2086 # word splitting of the flag lists is intended
if "$compiler" $flags $inc $srcs -o "$out/fdgate"; then
    "$out/fdgate" || failed=1
else
    echo "fdgate: FAIL (does not build with $compiler)"
    failed=1
fi

if command -v "$sanitizer" >/dev/null 2>&1; then
    echo "fdgate: re-running under ASan/UBSan"
    # shellcheck disable=SC2086
    if "$sanitizer" $flags -fsanitize=address,undefined -fno-sanitize-recover=all \
           -fno-omit-frame-pointer -g $inc $srcs -o "$out/fdgate-san"; then
        "$out/fdgate-san" || failed=1
    else
        echo "fdgate-san: FAIL (does not build with $sanitizer)"
        failed=1
    fi
else
    echo "fdgate: $sanitizer not found; sanitizer pass skipped"
fi

if [ "$failed" -ne 0 ]; then
    echo "fdgate host tests: FAIL"
    exit 1
fi
echo "fdgate host tests: OK"
